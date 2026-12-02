//! Native Python-shaped translation advanced settings (57 fields).
//! Base defaults are generated from the actual Python settings model, not guessed.
use crate::{AppError, AppResult, api::AppState, subtitle_providers_v1 as providers};
use axum::{Json, Router, extract::State, routing::get};
use serde_json::{Map, Value, json};
use sqlx::Transaction;

fn bad(msg: &str) -> AppError {
    AppError::Invalid(msg.into())
}
const KEY: &str = "subtitle.translate";
fn defaults() -> Value {
    serde_json::from_str(include_str!("translate_defaults_v1.json")).expect("valid defaults")
}
fn present(v: Option<&Value>) -> Option<&Value> {
    v.filter(|v| {
        !v.is_null()
            && match v {
                Value::String(s) => !s.is_empty(),
                Value::Number(n) => n.as_f64().is_some_and(|x| x != 0.),
                _ => true,
            }
    })
}
fn pick(v: Option<&Value>, default: &Value) -> Value {
    present(v).cloned().unwrap_or_else(|| default.clone())
}
fn n(v: Option<&Value>, default: f64) -> f64 {
    v.and_then(Value::as_f64)
        .filter(|x| *x != 0.)
        .unwrap_or(default)
}
fn i(v: Option<&Value>, default: i64) -> i64 {
    v.and_then(Value::as_i64)
        .filter(|x| *x != 0)
        .unwrap_or(default)
}
fn b(v: Option<&Value>, default: bool) -> bool {
    v.and_then(Value::as_bool).unwrap_or(default)
}
fn csv(s: &str, default: &str) -> String {
    let s = if s.is_empty() { default } else { s };
    let mut unique = Vec::<String>::new();
    let mut result = Vec::<String>::new();
    for term in s.replace('\n', ",").split(',') {
        let term = term.split_whitespace().collect::<Vec<_>>().join(" ");
        let key = term.to_lowercase();
        if key.is_empty() || unique.contains(&key) {
            continue;
        }
        unique.push(key);
        result.push(term.chars().take(80).collect());
        if result.len() >= 20 {
            break;
        }
    }
    result.join(",")
}
pub(crate) fn view(raw: &Value) -> Value {
    let mut result = defaults();
    if !raw.is_object() {
        return result;
    }
    let old = result.clone();
    for key in [
        "default_provider",
        "default_target_lang",
        "default_style",
        "summary_model_provider_id",
        "summary_model_id",
        "index_domain",
        "index_glossary",
        "index_instruction",
        "rag_embedding_provider",
        "rag_embedding_model",
        "rag_embedding_model_dir",
        "rag_embedding_device",
        "rag_search_url",
        "rag_search_language",
        "rag_domain",
    ] {
        result[key] = pick(raw.get(key), &old[key]);
    }
    for key in [
        "default_batch_size",
        "default_parallelism",
        "default_max_retries",
        "index_max_tokens",
        "index_batch_size",
        "index_context_chars",
        "rag_top_k",
        "rag_embedding_dimensions",
        "rag_dictionary_top_k",
        "rag_search_pageno",
        "rag_agent_parallelism",
    ] {
        result[key] = json!(i(raw.get(key), old[key].as_i64().unwrap_or(1)));
    }
    for key in [
        "default_enable_summary",
        "default_auto_shrink",
        "default_auto_recover",
        "default_merge_short_scenes",
        "default_share_memory",
        "default_resume_checkpoints",
        "rag_enabled",
        "rag_auto_discover_terms",
        "rag_auto_learn_terms",
        "rag_dictionary_enabled",
        "rag_dictionary_auto_promote",
        "rag_wiki_enabled",
        "rag_search_enabled",
        "rag_agent_skills_enabled",
        "rag_agent_builtin_skills_enabled",
        "rag_agent_user_skills_enabled",
    ] {
        result[key] = json!(b(raw.get(key), old[key].as_bool().unwrap_or(false)));
    }
    for key in [
        "rag_min_score",
        "rag_dictionary_min_quality",
        "rag_agent_timeout_seconds",
        "index_timeout_seconds",
        "rag_embedding_timeout_seconds",
    ] {
        result[key] = json!(n(raw.get(key), old[key].as_f64().unwrap_or(0.)));
    }
    result["index_temperature"] = raw
        .get("index_temperature")
        .filter(|v| !v.is_null())
        .cloned()
        .unwrap_or(json!(0.0));
    // Python read uses the original default when rag_top_k is zero.
    for key in ["rag_top_k", "rag_dictionary_top_k"] {
        if result[key] == 0 {
            result[key] = old[key].clone();
        }
    }
    for (key, default) in [
        ("rag_search_categories", "general"),
        ("rag_search_engines", ""),
        ("rag_search_fallback_engines", "bing,baidu"),
    ] {
        let value = raw.get(key).and_then(Value::as_str).unwrap_or("");
        result[key] = json!(csv(value, default));
    }
    let language = result["rag_search_language"]
        .as_str()
        .unwrap_or("all")
        .trim()
        .chars()
        .take(32)
        .collect::<String>();
    result["rag_search_language"] = json!(language);
    let time = raw
        .get("rag_search_time_range")
        .and_then(Value::as_str)
        .unwrap_or("")
        .trim()
        .to_lowercase();
    result["rag_search_time_range"] = json!(if matches!(time.as_str(), "day" | "month" | "year") {
        time
    } else {
        String::new()
    });
    result["rag_search_safesearch"] = json!(i(raw.get("rag_search_safesearch"), 0).clamp(0, 2));
    result["rag_search_pageno"] = json!(
        result["rag_search_pageno"]
            .as_i64()
            .unwrap_or(1)
            .clamp(1, 100)
    );
    let embed = raw
        .get("rag_embedding_openai")
        .filter(|v| v.is_object())
        .unwrap_or(&Value::Null);
    result["rag_embedding_api_key_set"] = json!(
        embed
            .get("api_key_enc")
            .and_then(Value::as_str)
            .is_some_and(|x| !x.is_empty())
    );
    result["rag_embedding_base_url"] = json!(providers::normalize_openai_url(
        pick(embed.get("base_url"), &old["rag_embedding_base_url"])
            .as_str()
            .unwrap_or("https://api.openai.com/v1")
    ));
    result["rag_embedding_timeout_seconds"] = json!(n(
        present(embed.get("timeout_seconds"))
            .or_else(|| present(raw.get("rag_embedding_timeout_seconds"))),
        old["rag_embedding_timeout_seconds"].as_f64().unwrap_or(60.)
    ));
    result
}
fn int_bounds(key: &str) -> Option<(i64, i64)> {
    match key {
        "index_max_tokens" => Some((128, 16384)),
        "index_batch_size" => Some((1, 30)),
        "index_context_chars" => Some((4000, 100000)),
        "default_batch_size" => Some((1, 50)),
        "default_parallelism" => Some((1, 8)),
        "default_max_retries" => Some((0, 10)),
        "rag_top_k" | "rag_dictionary_top_k" => Some((0, 30)),
        "rag_embedding_dimensions" => Some((1, 4096)),
        "rag_agent_parallelism" => Some((1, 8)),
        "rag_search_pageno" => Some((1, 100)),
        "rag_search_safesearch" => Some((0, 2)),
        _ => None,
    }
}
fn float_bounds(key: &str) -> Option<(f64, f64)> {
    match key {
        "index_temperature" => Some((0., 2.)),
        "index_timeout_seconds" => Some((15., 300.)),
        "rag_min_score" | "rag_dictionary_min_quality" => Some((0., 1.)),
        "rag_embedding_timeout_seconds" => Some((1., 600.)),
        "rag_agent_timeout_seconds" => Some((10., 900.)),
        _ => None,
    }
}
fn set_secret(map: &mut Map<String, Value>, value: &Value) -> AppResult<()> {
    let token = value
        .as_str()
        .ok_or_else(|| bad("API key must be string"))?
        .trim();
    if token.is_empty() {
        map.remove("api_key_enc");
    } else {
        map.insert("api_key_enc".into(), json!(format!("dbplain:v1:{token}")));
    }
    Ok(())
}
pub(crate) fn patch(data: &mut Map<String, Value>, body: &Value) -> AppResult<()> {
    let body = body
        .as_object()
        .ok_or_else(|| bad("translation settings requires object"))?;
    let baseline = defaults();
    let mut embed = data
        .get("rag_embedding_openai")
        .and_then(Value::as_object)
        .cloned()
        .unwrap_or_default();
    for (key, value) in body {
        if value.is_null() {
            continue;
        }
        if matches!(key.as_str(), "default_auto_shrink" | "default_auto_recover" | "default_merge_short_scenes" | "default_share_memory" | "default_resume_checkpoints" | "default_enable_summary") && !value.is_boolean() {
            return Err(bad("translation settings requires boolean"));
        }
        if let Some((low, high)) = int_bounds(key) {
            let x = value
                .as_i64()
                .ok_or_else(|| bad("translation settings requires integer"))?;
            if !(low..=high).contains(&x) {
                return Err(bad("translation integer out of range"));
            }
        }
        if let Some((low, high)) = float_bounds(key) {
            let x = value
                .as_f64()
                .ok_or_else(|| bad("translation settings requires number"))?;
            if !x.is_finite() || !(low..=high).contains(&x) {
                return Err(bad("translation number out of range"));
            }
        }
        match key.as_str() {
            "summary_model_provider_id" | "summary_model_id" => {
                let id=value.as_str().filter(|s|s.len()<=1024 && !s.chars().any(char::is_control))
                    .ok_or_else(||bad("invalid summary model identifier"))?;
                data.insert(key.clone(),json!(id.trim()));
            }
            "rag_embedding_api_key" => set_secret(&mut embed, value)?,
            key if key.starts_with("openai_") || key.starts_with("cerebras_") || key == "openai" => {
                return Err(bad("retired model connection settings; use model services"));
            }
            "rag_embedding_base_url" => {
                embed.insert(
                    "base_url".into(),
                    json!(providers::normalize_openai_url(
                        value
                            .as_str()
                            .ok_or_else(|| bad("embedding URL must be string"))?
                    )),
                );
            }
            "rag_embedding_timeout_seconds" => {
                embed.insert("timeout_seconds".into(), value.clone());
                data.insert(key.clone(), value.clone());
            }
            "rag_embedding_api_key_set" => {}
            _ if baseline.get(key).is_some() => {
                data.insert(key.clone(), value.clone());
            }
            _ => {}
        }
    }
    data.insert("rag_embedding_openai".into(), json!(embed));
    data.remove("openai");
    data.retain(|key,_| !key.starts_with("openai_") && !key.starts_with("cerebras_"));
    if data
        .get("default_provider")
        .and_then(Value::as_str)
        .is_some_and(|x| !matches!(x, "openai" | "index_translate" | "mock" | "noop"))
    {
        return Err(bad("unsupported default translation provider"));
    }
    for (key, max) in [
        ("index_domain", 90),
        ("index_glossary", 4000),
        ("index_instruction", 2000),
    ] {
        if let Some(v) = data.get(key).and_then(Value::as_str) {
            data.insert(key.into(), json!(v.chars().take(max).collect::<String>()));
        }
    }
    for (key, min, max) in [
        ("default_batch_size", 1, 50),
        ("default_parallelism", 1, 8),
        ("default_max_retries", 0, 10),
        ("rag_top_k", 0, 30),
        ("rag_embedding_dimensions", 1, 4096),
        ("rag_dictionary_top_k", 0, 30),
        ("rag_agent_parallelism", 1, 8),
        ("rag_search_safesearch", 0, 2),
        ("rag_search_pageno", 1, 100),
    ] {
        let base = baseline[key].as_i64().unwrap_or(min);
        data.insert(key.into(), json!(i(data.get(key), base).clamp(min, max)));
    }
    for (key, min, max) in [
        ("rag_min_score", 0., 1.),
        ("rag_dictionary_min_quality", 0., 1.),
        ("rag_agent_timeout_seconds", 10., 900.),
        ("rag_embedding_timeout_seconds", 1., 600.),
    ] {
        let base = baseline[key].as_f64().unwrap_or(min);
        let x = if key == "rag_dictionary_min_quality" {
            data.get(key).and_then(Value::as_f64).unwrap_or(base)
        } else {
            n(data.get(key), base)
        };
        data.insert(key.into(), json!(x.clamp(min, max)));
    }
    let provider = data
        .get("rag_embedding_provider")
        .and_then(Value::as_str)
        .unwrap_or("openai")
        .trim()
        .to_lowercase();
    data.insert(
        "rag_embedding_provider".into(),
        json!(if matches!(provider.as_str(), "openai" | "local") {
            provider
        } else {
            "openai".into()
        }),
    );
    for key in [
        "rag_embedding_model",
        "rag_embedding_model_dir",
        "rag_embedding_device",
        "rag_search_url",
        "rag_search_language",
        "rag_search_time_range",
        "rag_domain",
    ] {
        if let Some(v) = data.get(key).and_then(Value::as_str) {
            data.insert(key.into(), json!(v.trim()));
        }
    }
    for (key, default) in [
        ("rag_search_categories", "general"),
        ("rag_search_engines", ""),
        ("rag_search_fallback_engines", "bing,baidu"),
    ] {
        let value = data.get(key).and_then(Value::as_str).unwrap_or("");
        data.insert(key.into(), json!(csv(value, default)));
    }
    let language = data
        .get("rag_search_language")
        .and_then(Value::as_str)
        .filter(|v| !v.is_empty())
        .unwrap_or("all")
        .trim()
        .chars()
        .take(32)
        .collect::<String>();
    data.insert("rag_search_language".into(), json!(language));
    let range = data
        .get("rag_search_time_range")
        .and_then(Value::as_str)
        .unwrap_or("")
        .trim()
        .to_lowercase();
    data.insert(
        "rag_search_time_range".into(),
        json!(if matches!(range.as_str(), "day" | "month" | "year") {
            range
        } else {
            String::new()
        }),
    );
    Ok(())
}
// Preserve the read-only legacy field names for older API consumers, but
// project them exclusively from the selected native model service.
async fn selected_view(state: &AppState, raw: &Value) -> AppResult<Value> {
    let mut result=view(raw);
    let profile=crate::settings::effective(&state.db,"subtitle.auto_profile").await?;
    let catalog=crate::providers::read_catalog(&state.db).await?;
    if let Ok((id,model_id))=crate::providers::selected_model(&profile,"","") {
        if let Some(p)=catalog.iter().find(|p|p["id"]==id) {
            if let Some(m)=p["models"].as_array().and_then(|rows|rows.iter().find(|m|m["id"]==model_id)) {
                result["openai_api_key_set"]=json!(p["api_key_enc"].as_str().is_some_and(|v|!v.is_empty()));
                result["openai_base_url"]=p["base_url"].clone();
                result["openai_model"]=json!(model_id);
                result["openai_temperature"]=m["temperature"].clone();
                result["openai_timeout_seconds"]=p["timeout_seconds"].clone();
                result["openai_max_retries"]=p["max_retries"].clone();
                result["openai_api_type"]=p["api_type"].clone();
                result["openai_enable_thinking"]=m["enable_thinking"].clone();
                result["cerebras_reasoning_effort"]=m["reasoning_effort"].clone();
                result["cerebras_reasoning_format"]=m["reasoning_format"].clone();
            }
        }
    }
    Ok(result)
}
async fn read(State(state): State<AppState>) -> AppResult<Json<Value>> {
    let raw: Option<Value> = sqlx::query_scalar("SELECT value_json FROM app_settings WHERE key=$1")
        .bind(KEY)
        .fetch_optional(&state.db.pool)
        .await?;
    Ok(Json(selected_view(&state,&raw.unwrap_or_else(|| json!({}))).await?))
}
async fn write(State(state): State<AppState>, Json(body): Json<Value>) -> AppResult<Json<Value>> {
    if !matches!(
        std::env::var("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES")
            .ok()
            .as_deref(),
        Some("1" | "true")
    ) {
        return Err(AppError::Conflict(
            "V1 translation settings writes disabled".into(),
        ));
    }
    let mut tx: Transaction<'_, sqlx::Postgres> = state.db.pool.begin().await?;
    let before: Option<Value> =
        sqlx::query_scalar("SELECT value_json FROM app_settings WHERE key=$1 FOR UPDATE")
            .bind(KEY)
            .fetch_optional(&mut *tx)
            .await?;
    let mut stored = before
        .and_then(|v| v.as_object().cloned())
        .unwrap_or_default();
    patch(&mut stored, &body)?;
    let summary_provider=stored.get("summary_model_provider_id").and_then(Value::as_str).unwrap_or("");
    let summary_model=stored.get("summary_model_id").and_then(Value::as_str).unwrap_or("");
    if !summary_provider.is_empty() || !summary_model.is_empty() {
        if summary_provider.is_empty() || summary_model.is_empty() || summary_provider=="index_translate" || summary_provider=="legacy" {
            return Err(bad("select both summary provider and model, or inherit the translation model"));
        }
        crate::providers::resolve(&state.db,&state.config,summary_provider,summary_model).await?;
    }
    sqlx::query(
        "INSERT INTO app_settings(key,value_json,version) VALUES($1,$2,1)
      ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,updated_at=now()",
    )
    .bind(KEY)
    .bind(json!(stored))
    .execute(&mut *tx)
    .await?;
    tx.commit().await?;
    Ok(Json(selected_view(&state,&json!(stored)).await?))
}
pub fn router() -> Router<AppState> {
    Router::new().route("/subtitle/translate/settings", get(read).put(write))
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn normalizes() {
        assert_eq!(view(&json!({})).as_object().unwrap().len(), 65);
        for key in ["default_auto_shrink","default_auto_recover","default_merge_short_scenes","default_share_memory","default_resume_checkpoints"] {
            assert_eq!(view(&json!({}))[key], true);
            let mut m=Map::new();
            let mut payload=Map::new();
            payload.insert(key.into(),json!(false));
            patch(&mut m,&Value::Object(payload.clone())).unwrap();
            assert_eq!(view(&json!(m.clone()))[key],false);
            payload.insert(key.into(),json!("false"));
            assert!(patch(&mut m,&Value::Object(payload)).is_err());
        }
        assert_eq!(view(&json!({}))["default_parallelism"],4);
        let mut parallel=Map::new();
        patch(&mut parallel,&json!({"default_parallelism":6,"summary_model_provider_id":"fixture","summary_model_id":"summary"})).unwrap();
        assert_eq!(view(&json!(parallel.clone()))["default_parallelism"],6);
        assert_eq!(view(&json!(parallel.clone()))["summary_model_id"],"summary");
        assert!(patch(&mut parallel,&json!({"default_parallelism":9})).is_err());
        let mut m = Map::new();
        patch(
            &mut m,
            &json!({
              "index_max_tokens":5000,
              "rag_search_categories":"general, general, code"
            }),
        )
        .unwrap();
        let view = view(&json!(m));
        assert_eq!(view["index_max_tokens"], 5000);
        let mut old=Map::new();
        old.insert("openai".into(),json!({"model":"retired"}));
        assert!(patch(&mut old,&json!({"openai_model":"local-test"})).is_err());
        patch(&mut old,&json!({"default_batch_size":10})).unwrap();
        assert!(!old.contains_key("openai"));
        assert_eq!(view["rag_search_categories"], "general,code");
    }
}
