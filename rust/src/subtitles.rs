//! Typed subtitle timeline and safe SRT/ASS writers; ASR inference is a separate worker.
use crate::{AppError, AppResult};
use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct SubtitleCue {
    pub start_ms: u64,
    pub end_ms: u64,
    pub text: String,
    #[serde(default)]
    pub secondary_text: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub confidence: Option<f64>,
}
#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ReadabilityReport {
    pub total_cues: usize,
    pub max_chars_per_second: f64,
    pub average_chars_per_second: f64,
    pub long_cues: usize,
    pub overlapping_cues: usize,
}
fn parse_stamp(raw: &str) -> Option<u64> {
    let time = raw.trim().replace(',', ".");
    let (time, frac) = time.rsplit_once('.')?;
    if frac.len() != 3 {
        return None;
    }
    let millis = frac.parse::<u64>().ok()?;
    let parts: Vec<_> = time.split(':').collect();
    let (hours, minutes, seconds) = match parts.as_slice() {
        [minutes, seconds] => (
            0u64,
            minutes.parse::<u64>().ok()?,
            seconds.parse::<u64>().ok()?,
        ),
        [hours, minutes, seconds] => (
            hours.parse::<u64>().ok()?,
            minutes.parse::<u64>().ok()?,
            seconds.parse::<u64>().ok()?,
        ),
        _ => return None,
    };
    if minutes > 59 || seconds > 59 || millis > 999 {
        return None;
    }
    hours
        .checked_mul(3_600_000)?
        .checked_add(minutes * 60_000)?
        .checked_add(seconds * 1_000)?
        .checked_add(millis)
}
fn format_srt(ms: u64) -> String {
    let seconds = ms / 1000;
    let millis = ms % 1000;
    format!(
        "{:02}:{:02}:{:02},{:03}",
        seconds / 3600,
        (seconds / 60) % 60,
        seconds % 60,
        millis
    )
}
fn format_ass(ms: u64) -> String {
    let whole = ms / 10;
    let rem = ms % 10;
    let centis = whole + u64::from(rem > 5 || (rem == 5 && whole % 2 != 0));
    let sec = centis / 100;
    format!(
        "{}:{:02}:{:02}.{:02}",
        sec / 3600,
        (sec / 60) % 60,
        sec % 60,
        centis % 100
    )
}
pub fn parse_srt(data: &str) -> AppResult<Vec<SubtitleCue>> {
    let input = data
        .trim_start_matches('\u{feff}')
        .replace("\r\n", "\n")
        .replace('\r', "\n");
    let mut cues = Vec::new();
    for (block_index, block) in input.split("\n\n").enumerate() {
        let rows: Vec<_> = block
            .lines()
            .map(str::trim_end)
            .filter(|l| !l.trim().is_empty())
            .collect();
        if rows.is_empty() {
            continue;
        }
        if rows[0].starts_with("WEBVTT") {
            continue;
        }
        let timing_index = rows.iter().position(|r| r.contains("-->"));
        let Some(timing_index) = timing_index else {
            continue;
        };
        let (start, end) = rows[timing_index]
            .split_once("-->")
            .ok_or_else(|| AppError::Invalid("invalid cue time separator".into()))?;
        let start = parse_stamp(start).ok_or_else(|| {
            AppError::Invalid(format!("invalid cue start in block {block_index}"))
        })?;
        let end = end
            .split_whitespace()
            .next()
            .and_then(parse_stamp)
            .ok_or_else(|| AppError::Invalid(format!("invalid cue end in block {block_index}")))?;
        if start >= end {
            return Err(AppError::Invalid(format!(
                "nonpositive cue duration in block {block_index}"
            )));
        }
        let text = rows.get(timing_index + 1..).unwrap_or_default().join("\n");
        if text.trim().is_empty() {
            continue;
        }
        cues.push(SubtitleCue {
            start_ms: start,
            end_ms: end,
            text,
            secondary_text: None,
            confidence: None,
        });
    }
    Ok(cues)
}
pub fn to_srt(cues: &[SubtitleCue]) -> AppResult<String> {
    validate(cues)?;
    let mut out = String::new();
    for (i, cue) in cues.iter().enumerate() {
        out.push_str(&format!(
            "{}\n{} --> {}\n{}",
            i + 1,
            format_srt(cue.start_ms),
            format_srt(cue.end_ms),
            cue.text.trim()
        ));
        if let Some(secondary) = cue
            .secondary_text
            .as_deref()
            .filter(|v| !v.trim().is_empty())
        {
            out.push('\n');
            out.push_str(secondary.trim());
        }
        out.push_str("\n\n");
    }
    Ok(out)
}
/// Normalize an independent Bilibili upload copy, never the timeline used by
/// local rendering or dubbing. Observed API 79008 rejects oversized cues.
/// 180 UTF-16 units is a conservative compatibility ceiling, not an API claim.
pub(crate) fn bili_upload_srt(raw: &[u8]) -> AppResult<Vec<u8>> {
    const LIMIT: usize = 180;
    let text = std::str::from_utf8(raw).map_err(|_| AppError::Invalid("Bilibili SRT is not UTF-8".into()))?;
    let cues = parse_srt(text.trim_start_matches('\u{feff}'))?;
    validate(&cues)?;
    if cues.is_empty() { return Err(AppError::Invalid("Bilibili SRT has no cues".into())); }
    if cues.iter().all(|cue| cue.text.encode_utf16().count() <= LIMIT) { return Ok(raw.to_vec()); }
    let mut out = Vec::new();
    for cue in cues {
        let units = cue.text.encode_utf16().count();
        if units <= LIMIT { out.push(cue); continue; }
        let mut chunks: Vec<String> = Vec::new();
        let mut rest = cue.text.as_str();
        while !rest.is_empty() {
            let mut used = 0;
            let mut end = 0;
            let mut preferred = 0;
            for (i,ch) in rest.char_indices() {
                let n = ch.len_utf16();
                if used+n > LIMIT { break; }
                used += n;
                end = i+ch.len_utf8();
                if used >= LIMIT/2 && (ch.is_whitespace() || "，。！？；、,.!?;".contains(ch)) {
                    preferred = end;
                }
            }
            if end < rest.len() && preferred > 0 { end = preferred; }
            if end == 0 { return Err(AppError::Invalid("Bilibili SRT cannot split cue".into())); }
            let chunk = rest[..end].trim();
            if !chunk.is_empty() { chunks.push(chunk.to_owned()); }
            rest = &rest[end..];
        }
        let count = chunks.len() as u64;
        let duration = cue.end_ms-cue.start_ms;
        if count == 0 || duration < count*100 {
            return Err(AppError::Invalid("Bilibili oversized subtitle has insufficient duration for safe splitting".into()));
        }
        let mut start = cue.start_ms;
        // Allocate time proportionally while reserving at least 100 ms per cue.
        let weights: Vec<u64> = chunks.iter().map(|s| s.encode_utf16().count() as u64).collect();
        let total: u64 = weights.iter().sum();
        let extra = duration-count*100;
        let mut cumulative=0;
        for (i,chunk) in chunks.into_iter().enumerate() {
            cumulative+=weights[i];
            let end = if i+1==weights.len() {cue.end_ms} else {cue.start_ms+100*(i as u64+1)+((extra as u128*cumulative as u128)/total as u128) as u64};
            out.push(SubtitleCue{start_ms:start,end_ms:end,text:chunk,secondary_text:None,confidence:None});
            start=end;
        }
    }
    Ok(to_srt(&out)?.into_bytes())
}
pub fn validate(cues: &[SubtitleCue]) -> AppResult<()> {
    if cues.len() > 250_000 {
        return Err(AppError::Invalid("too many subtitle cues".into()));
    }
    for (index, cue) in cues.iter().enumerate() {
        if cue.start_ms >= cue.end_ms {
            return Err(AppError::Invalid(format!("invalid timing for cue {index}")));
        }
        if cue.text.len() > 20_000 {
            return Err(AppError::Invalid(format!("cue {index} too long")));
        }
    }
    Ok(())
}
pub fn readability(cues: &[SubtitleCue]) -> ReadabilityReport {
    let mut total = 0f64;
    let mut max = 0f64;
    let mut long = 0usize;
    let mut overlaps = 0usize;
    for (i, cue) in cues.iter().enumerate() {
        let seconds = (cue.end_ms.saturating_sub(cue.start_ms) as f64 / 1000.0).max(0.1);
        let cps = cue.text.chars().filter(|c| !c.is_whitespace()).count() as f64 / seconds;
        total += cps;
        max = max.max(cps);
        if cps > 20.0 {
            long += 1;
        }
        if i > 0 && cue.start_ms < cues[i - 1].end_ms {
            overlaps += 1;
        }
    }
    ReadabilityReport {
        total_cues: cues.len(),
        max_chars_per_second: max,
        average_chars_per_second: if cues.is_empty() {
            0.0
        } else {
            total / cues.len() as f64
        },
        long_cues: long,
        overlapping_cues: overlaps,
    }
}
fn escape_ass_text(input: &str) -> String {
    // Override blocks must never be evaluated from untrusted AI model text.
    input
        .replace('\\', "／")
        .replace('{', "（")
        .replace('}', "）")
        .replace("\r\n", "\n")
        .replace('\r', "\n")
        .replace('\n', r"\N")
}
// Keep the original Python layout policy: width-based portrait layout,
// character-width wrapping, separate bilingual styles and proportional margins.
fn char_width_units(ch: char) -> f64 {
    use icu_properties::{CodePointMapData, props::{EastAsianWidth, GeneralCategory, GeneralCategoryGroup}};
    if ch.is_whitespace() { return 0.28; }
    if matches!(CodePointMapData::<EastAsianWidth>::new().get(ch), EastAsianWidth::Wide | EastAsianWidth::Fullwidth) { return 0.9; }
    if ch.is_ascii() {
        return if "ilI.,'`!|:;".contains(ch) { 0.3 } else if "MW@#%&".contains(ch) { 0.84 } else { 0.56 };
    }
    if GeneralCategoryGroup::Punctuation.contains(CodePointMapData::<GeneralCategory>::new().get(ch)) { 0.42 } else { 0.68 }
}
fn text_width_units(text: &str) -> f64 { text.chars().map(char_width_units).sum() }

fn wrap_ass_lines(text: &str, limit: f64) -> Vec<String> {
    let mut lines = Vec::new();
    for raw in text.replace('\r', "").split('\n') {
        let mut current = String::new();
        let mut units = 0.0;
        let mut tokens = Vec::<String>::new();
        let mut last_space = None;
        for ch in raw.trim().chars() {
            let space = ch.is_whitespace();
            if last_space != Some(space) { tokens.push(String::new()); last_space = Some(space); }
            tokens.last_mut().unwrap().push(ch);
        }
        for token in tokens {
            if token.chars().all(char::is_whitespace) {
                if current.is_empty() || current.ends_with(' ') { continue; }
                if units + 0.28 <= limit { current.push(' '); units += 0.28; }
                else { lines.push(current.trim_end().to_owned()); current.clear(); units = 0.0; }
                continue;
            }
            let width = text_width_units(&token);
            if !current.is_empty() && units + width <= limit {
                current.push_str(&token); units += width; continue;
            }
            if !current.is_empty() { lines.push(current.trim_end().to_owned()); current.clear(); units = 0.0; }
            if width <= limit { current = token; units = width; continue; }
            for ch in token.chars() {
                let width = char_width_units(ch);
                if !current.is_empty() && units + width > limit {
                    lines.push(std::mem::take(&mut current)); units = 0.0;
                }
                current.push(ch); units += width;
            }
        }
        if !current.trim().is_empty() { lines.push(current.trim_end().to_owned()); }
    }
    lines
}

pub fn video_ass(
    cues: &[SubtitleCue], width: u32, height: u32, bilingual: bool,
    primary_percent: u32, secondary_percent: u32,
) -> AppResult<String> {
    validate(cues)?;
    if !(25..=300).contains(&primary_percent) || !(25..=300).contains(&secondary_percent) {
        return Err(AppError::Invalid("invalid subtitle font scale".into()));
    }
    // Match Python's minimum virtual canvas and round-to-even.
    if width > 16384 || height > 16384 { return Err(AppError::Invalid("invalid ASS canvas dimensions".into())); }
    let w = width.max(320);
    let h = height.max(320);
    let portrait = h > w;
    let round = |v: f64| v.round_ties_even() as u32;
    let margin_x = round(w as f64 * if portrait { 0.055 } else { 0.052 }).max(36);
    let margin_v = round(h as f64 * if portrait { 0.06 } else { 0.055 }).max(48);
    let base = round(w.min(h) as f64 * if portrait { 0.052 } else { 0.054 }).max(32);
    let primary = round(base as f64 * (primary_percent as f64 / 100.0)).max(12);
    let secondary = round(round(base as f64 * 0.68).max(22) as f64 * (secondary_percent as f64 / 100.0)).max(10);
    let limit = |size: u32| ((w.saturating_sub(2 * margin_x)) as f64 / size as f64).max(10.0);
    let style = |name: &str, size: u32| {
        let outline = round(size as f64 * 0.035).max(1);
        format!("Style: {name},Noto Sans CJK SC,{size},&H00FFFFFF,&H000000FF,&H00000000,&H64000000,0,0,0,0,100,100,0,0,1,{outline},0,2,{margin_x},{margin_x},{margin_v},1\n")
    };
    let mut result = format!("[Script Info]\nScriptType: v4.00+\nPlayResX: {w}\nPlayResY: {h}\nWrapStyle: 2\nScaledBorderAndShadow: yes\n\n[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n");
    result.push_str(&style("Default", primary));
    if bilingual { result.push_str(&style("Secondary", secondary)); }
    result.push_str("\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
    for cue in cues {
        // Escape model-supplied ASS overrides before inserting trusted style tags.
        let main = wrap_ass_lines(&cue.text, limit(primary));
        let aux = if bilingual { wrap_ass_lines(cue.secondary_text.as_deref().unwrap_or(""), limit(secondary)) } else { Vec::new() };
        let mut lines = Vec::new();
        for line in main {
            let escaped = escape_ass_text(&line);
            lines.push(if aux.is_empty() { escaped } else { format!(r"{{\rDefault}}{escaped}") });
        }
        for line in aux { lines.push(format!(r"{{\rSecondary}}{}", escape_ass_text(&line))); }
        if lines.is_empty() { continue; }
        result.push_str(&format!("Dialogue: 0,{},{},Default,,0,0,0,,{}\n", format_ass(cue.start_ms), format_ass(cue.end_ms), lines.join(r"\N")));
    }
    Ok(result)
}

pub fn to_ass(
    cues: &[SubtitleCue],
    width: u32,
    height: u32,
    font: &str,
    primary_size: u32,
    bilingual: bool,
) -> AppResult<String> {
    to_ass_scaled(cues,width,height,font,primary_size,bilingual,100,100)
}
/// Independently scale the two unscaled base sizes.
pub fn to_ass_scaled(
    cues:&[SubtitleCue],width:u32,height:u32,font:&str,base_size:u32,
    bilingual:bool,primary_percent:u32,secondary_percent:u32,
)->AppResult<String>{
    validate(cues)?;
    if !(160..=16384).contains(&width) || !(120..=16384).contains(&height) {
        return Err(AppError::Invalid("invalid ASS canvas dimensions".into()));
    }
    if !(12..=120).contains(&base_size) || !(25..=300).contains(&primary_percent) || !(25..=300).contains(&secondary_percent) {
        return Err(AppError::Invalid("invalid subtitle font size or scale".into()));
    }
    let primary_size=((base_size*primary_percent+50)/100).max(12);
    let secondary_base=(base_size as f64*0.68).round() as u32;
    let secondary_size=((secondary_base*secondary_percent+50)/100).max(10);
    let sanitized_font: String = font
        .chars()
        .filter(|c| c.is_alphanumeric() || *c == ' ' || *c == '-' || *c == '_')
        .take(80)
        .collect();
    let font = if sanitized_font.is_empty() {
        "Arial"
    } else {
        sanitized_font.as_str()
    };
    let mut result = format!(
        "[Script Info]\nScriptType: v4.00+\nPlayResX: {width}\nPlayResY: {height}\nWrapStyle: 0\nScaledBorderAndShadow: yes\n\n"
    );
    result.push_str(&format!(
        "[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\nStyle: Default,{font},{primary_size},&H00FFFFFF,&H00FFFFFF,&H00111111,&H99000000,0,0,0,0,100,100,0,0,1,2,0,2,25,25,32,1\n\n"
    ));
    result.push_str("[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
    for cue in cues {
        let mut text = escape_ass_text(&cue.text);
        if bilingual
            && let Some(secondary) = cue
                .secondary_text
                .as_deref()
                .filter(|v| !v.trim().is_empty())
        {
            text.push_str(&format!(
                r"\N{{\fs{secondary_size}}}{}{{\fs{primary_size}}}",
                escape_ass_text(secondary)
            ));
        }
        result.push_str(&format!(
            "Dialogue: 0,{},{},Default,,0,0,0,,{}\n",
            format_ass(cue.start_ms),
            format_ass(cue.end_ms),
            text,
        ));
    }
    Ok(result)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn srt_roundtrip_and_chinese_line() {
        let s = "1\r\n00:00:01,200 --> 00:00:02,500\r\n你好 Rust\r\n\r\n2\r\n00:00:03,000 --> 00:00:04,000\r\n测试\r\n";
        let cues = parse_srt(s).unwrap();
        assert_eq!(cues.len(), 2);
        assert_eq!(cues[0].start_ms, 1200);
        assert_eq!(parse_srt(&to_srt(&cues).unwrap()).unwrap(), cues);
    }
    #[test]
    fn ass_escapes_model_provided_override_tags() {
        let cues = vec![SubtitleCue {
            start_ms: 100,
            end_ms: 3000,
            text: "你好{\\pos(0,0)}".into(),
            secondary_text: Some("world".into()),
            confidence: None,
        }];
        let ass = to_ass(&cues, 1920, 1080, "Arial", 48, true).unwrap();
        assert!(ass.contains("Dialogue: 0,0:00:00.10,0:00:03.00"));
        assert!(!ass.contains(r"{\pos(0,0)}"));
        assert!(ass.contains("world"));
    }
    #[test]
    fn independent_font_scales(){
        let cues=[SubtitleCue{start_ms:0,end_ms:1000,text:"中文".into(),secondary_text:Some("English".into()),confidence:None}];
        let ass=to_ass_scaled(&cues,1920,1080,"Arial",48,true,150,50).unwrap();
        assert!(ass.contains("Style: Default,Arial,72,"));
        assert!(ass.contains(r"\N{\fs17}English{\fs72}"));
        let other=to_ass_scaled(&cues,1920,1080,"Arial",48,true,50,50).unwrap();
        assert!(other.contains(r"\N{\fs17}English{\fs24}"));
        assert!(to_ass_scaled(&cues,1920,1080,"Arial",48,true,24,100).is_err());
        assert!(to_ass_scaled(&cues,1920,1080,"Arial",48,true,100,301).is_err());
        assert_eq!(to_ass(&cues,1920,1080,"Arial",48,true).unwrap(),
            to_ass_scaled(&cues,1920,1080,"Arial",48,true,100,100).unwrap());
    }
    #[test]
    fn python_layout_portrait_landscape_square_and_scaling() {
        let cues=[SubtitleCue{start_ms:0,end_ms:1000,text:"这是一段非常长的中文测试字幕用于验证竖屏字幕自动换行以及安全边距".into(),secondary_text:Some("This is a long English secondary subtitle line for layout verification.".into()),confidence:None}];
        for (w,h,size,margin_x,margin_v) in [(1080,1920,56,59,115),(720,1280,37,40,77),(1920,1080,58,100,59),(1080,1080,58,56,59),(3840,2160,117,200,119)] {
            let ass=video_ass(&cues,w,h,true,100,100).unwrap();
            assert!(ass.contains(&format!("PlayResX: {w}\nPlayResY: {h}\nWrapStyle: 2")));
            assert!(ass.contains(&format!("Style: Default,Noto Sans CJK SC,{size},")));
            assert!(ass.contains(&format!(",2,{margin_x},{margin_x},{margin_v},1")));
            assert!(ass.contains(r"\N{\rSecondary}"));
        }
        let ass=video_ass(&cues,1920,1080,true,150,125).unwrap();
        assert!(ass.contains("Style: Default,Noto Sans CJK SC,87,"));
        assert!(ass.contains("Style: Secondary,Noto Sans CJK SC,49,"));
        assert!(wrap_ass_lines("中文中文中文中文", 3.6).iter().all(|line|text_width_units(line)<=3.6+1e-8));
        assert_eq!(wrap_ass_lines("one two three", 4.0), vec!["one two","three"]);
        let escaped=video_ass(&[SubtitleCue{start_ms:0,end_ms:1000,text:r"{\pos(0,0)}".into(),secondary_text:None,confidence:None}],1080,1920,false,100,100).unwrap();
        assert!(!escaped.contains(r"{\pos(0,0)}"));
    }
    #[test]
    fn bili_upload_splits_oversized_cue_without_changing_source() {
        let text="中文，".repeat(120);
        let cue=SubtitleCue{start_ms:123,end_ms:10123,text:text.clone(),secondary_text:None,confidence:None};
        let source=to_srt(&[cue]).unwrap();
        let upload=bili_upload_srt(source.as_bytes()).unwrap();
        let cues=parse_srt(std::str::from_utf8(&upload).unwrap()).unwrap();
        assert!(cues.len()>1);
        assert!(cues.iter().all(|c|c.text.encode_utf16().count()<=180 && c.end_ms-c.start_ms>=100));
        assert_eq!(cues[0].start_ms,123);
        assert_eq!(cues.last().unwrap().end_ms,10123);
        assert!(cues.windows(2).all(|p|p[0].end_ms==p[1].start_ms));
        assert_eq!(cues.iter().map(|c|c.text.as_str()).collect::<String>(),text);
        assert_eq!(bili_upload_srt(&upload).unwrap(),upload);
        let ordinary=b"1\n00:00:00,000 --> 00:00:01,000\nhello\n\n";
        assert_eq!(bili_upload_srt(ordinary).unwrap(),ordinary);
    }
    #[test]
    fn malformed_timestamp_is_not_silently_clamped() {
        assert!(parse_srt("1\n00:99:00,000 --> 00:00:05,000\ntext").is_err());
        let bad = SubtitleCue {
            start_ms: 1000,
            end_ms: 1000,
            text: "x".into(),
            secondary_text: None,
            confidence: None,
        };
        assert!(to_srt(&[bad]).is_err());
    }
}
