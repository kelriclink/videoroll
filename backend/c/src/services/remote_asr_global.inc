/* B253 actual durable ASR window consumer. Private job-scoped owner
 * shared by independently minted chunk grants. No constructor/dispatch. */
#define GLOBAL_VAD_MAX 10000U
#define GLOBAL_BYTES_MAX (32U*1024U*1024U)
static unsigned char global_marker;
typedef struct {vr_asr_overlap_cue cue;char *owned_text,*owned_secondary;} global_owned_cue;
struct vr_remote_asr_global {
    const unsigned char *marker;
    pthread_t thread;pid_t pid;
    vr_native_subtitle_lease lease;
    char source_sha256[65],fingerprint[65],profile_language[65]; /* sealed original copies */
    const atomic_bool *cancel;
    double duration,window,overlap,hard;size_t chars,total_windows,next_index;
    bool original_asr_only,exact_job_config,initialized,held,finished,quarantined;
    global_owned_cue *raw,*raw_owned;size_t raw_count,raw_capacity,raw_bytes;
    vr_semantic_word words[NORM_WORDS];char *owned_word_text[NORM_WORDS];size_t word_count;bool words_enabled;
    vr_asr_timing_span *vad,*vad_owned;size_t vad_count,vad_capacity;
    char *first_language,*language_owned;bool multiple_languages,missing_language;
    vr_asr_overlap_cue *final_cues;size_t final_count;char *final_language;
};
static bool global_authority(void){return false;}
/* One-use private allocation receipts, distinct from data pointers.
 * A corrupt registered tuple is quarantined, not disposed guesses. */
static bool global_coherent(const vr_remote_asr_global *g){
    if(g->quarantined||g->raw!=g->raw_owned||g->vad!=g->vad_owned||g->first_language!=g->language_owned||
       g->raw_count>g->raw_capacity||g->raw_capacity>VR_ASR_OVERLAP_MAX_CUES||
       (g->raw_capacity!=0)!= (g->raw!=NULL)||g->raw_bytes>GLOBAL_BYTES_MAX||
       g->vad_count>g->vad_capacity||g->vad_capacity>GLOBAL_VAD_MAX||
       (g->vad_capacity!=0)!=(g->vad!=NULL)||g->word_count>NORM_WORDS||
       (!g->finished&&(g->final_cues||g->final_count||g->final_language)))return false;
    if(!g->initialized&&(g->next_index||g->raw||g->raw_count||g->raw_bytes||g->vad||g->vad_count||
       g->word_count||g->first_language||g->multiple_languages||g->missing_language||g->words_enabled))return false;
    for(size_t i=0;i<g->raw_count;++i){
        const global_owned_cue *c=&g->raw[i];
        if(!c->owned_text||c->cue.text!=c->owned_text||c->cue.secondary_text!=c->owned_secondary)return false;
    }
    for(size_t i=0;i<NORM_WORDS;++i){
        if(i<g->word_count){if(!g->owned_word_text[i]||g->words[i].text!=g->owned_word_text[i])return false;}
        else if(g->owned_word_text[i]||g->words[i].text)return false;
    }
    return true;
}
static void global_clear_work(vr_remote_asr_global *g){
    for(size_t i=0;i<g->raw_count;++i){free(g->raw[i].owned_text);free(g->raw[i].owned_secondary);}
    free(g->raw_owned);g->raw=g->raw_owned=NULL;g->raw_count=g->raw_capacity=g->raw_bytes=0;
    for(size_t i=0;i<g->word_count;++i)free(g->owned_word_text[i]);
    memset(g->words,0,sizeof(g->words));memset(g->owned_word_text,0,sizeof(g->owned_word_text));
    g->word_count=0;g->words_enabled=false;
    free(g->vad_owned);g->vad=g->vad_owned=NULL;g->vad_count=g->vad_capacity=0;
    free(g->language_owned);g->first_language=g->language_owned=NULL;
}
static norm_global_state global_hold(vr_remote_asr_global *g){
    if(g&&!g->finished&&!g->held){
        if(!global_coherent(g)){g->held=true;g->quarantined=true;return GLOBAL_HELD;}
        g->held=true;if(g->initialized)global_clear_work(g);
    }
    return GLOBAL_HELD;
}
static bool global_lease(const vr_native_subtitle_lease *a,const vr_native_subtitle_lease *b){
    return uuid(a->task_id)&&uuid(a->workflow_id)&&uuid(a->job_id)&&uuid(a->lease_token)&&
        uuid(b->task_id)&&uuid(b->workflow_id)&&uuid(b->job_id)&&uuid(b->lease_token)&&
        !strcmp(a->task_id,b->task_id)&&!strcmp(a->workflow_id,b->workflow_id)&&
        !strcmp(a->job_id,b->job_id)&&!strcmp(a->lease_token,b->lease_token)&&a->generation==b->generation&&
        a->attempts>=0&&a->max_attempts>=a->attempts&&a->attempts==b->attempts&&a->max_attempts==b->max_attempts&&
        strnlen(a->operation_key,sizeof(a->operation_key))<sizeof(a->operation_key)&&
        strnlen(b->operation_key,sizeof(b->operation_key))<sizeof(b->operation_key)&&!strcmp(a->operation_key,b->operation_key);
}
static bool global_identity(const vr_remote_asr_global *g,const vr_remote_asr_admission *a,
    const vr_remote_asr_wire_owner *o,const atomic_bool *cancel){
    return g&&cancel&&g->cancel==cancel&&g->marker==&global_marker&&pthread_equal(g->thread,pthread_self())&&g->pid==getpid()&&
       g->original_asr_only&&g->exact_job_config&&
       global_lease(&g->lease,&a->owner->lease)&&checkpoint_hex(g->source_sha256)&&checkpoint_hex(g->fingerprint)&&
       checkpoint_hex(o->source_video_sha256)&&checkpoint_hex(o->checkpoint_fingerprint)&&
       !strcmp(g->source_sha256,o->source_video_sha256)&&!strcmp(g->fingerprint,o->checkpoint_fingerprint)&&
       o->language&&strnlen(g->profile_language,sizeof(g->profile_language))<sizeof(g->profile_language)&&strnlen(o->language,65U)<65U&&
       !strcmp(g->profile_language,o->language);
}
static bool global_owner_state(const vr_remote_asr_global *g,const vr_remote_asr_wire_owner *o){
    if(g->held||g->finished||g->raw_count>VR_ASR_OVERLAP_MAX_CUES||g->raw_bytes>GLOBAL_BYTES_MAX||
       g->word_count>NORM_WORDS||g->vad_count>GLOBAL_VAD_MAX||
       !isfinite(g->duration)||g->duration!=o->source_duration||g->duration<=0||
       !isfinite(g->window)||g->window!=o->checkpoint_window_seconds||
       !isfinite(g->overlap)||g->overlap!=o->checkpoint_overlap_seconds||g->window<=g->overlap||g->overlap<0||
       !isfinite(g->hard)||g->hard!=o->max_segment_seconds||g->hard<1||g->hard>30||
       g->chars!=o->max_segment_chars||g->chars<10||g->chars>500||
       g->next_index!=o->checkpoint_index||g->next_index>=g->total_windows)return false;
    double count=1.0+ceil(fmax(g->duration-g->window,0.0)/(g->window-g->overlap));
    return isfinite(count)&&count>=1&&count<=100000.0&&(size_t)count==g->total_windows&&
        (double)g->next_index*(g->window-g->overlap)==o->window_start&&o->window_start<g->duration;
}
static bool global_raw_append(vr_remote_asr_global *g,const vr_remote_asr_normalized *n){
    if(n->cue_count>VR_ASR_OVERLAP_MAX_CUES-g->raw_count||(!n->cues&&n->cue_count))return false;
    if(!n->cue_count)return true;
    size_t capacity=g->raw_count+n->cue_count;
    global_owned_cue *next=realloc(g->raw_owned,capacity*sizeof(*next));
    if(!next)return false;g->raw=g->raw_owned=next;g->raw_capacity=capacity;
    for(size_t i=0;i<n->cue_count;++i){
        const norm_cue *s=&n->cues[i];if(!s->text)return false;
        size_t bytes=strlen(s->text),secondary=s->secondary_text?strlen(s->secondary_text):0U;
        if(bytes>GLOBAL_BYTES_MAX-g->raw_bytes||secondary>GLOBAL_BYTES_MAX-g->raw_bytes-bytes)return false;
        char *text=norm_copy(s->text,bytes),*sub=s->secondary_text?norm_copy(s->secondary_text,secondary):NULL;
        if(!text||(s->secondary_text&&!sub)){free(text);free(sub);return false;}
        global_owned_cue *dst=&g->raw[g->raw_count++];
        *dst=(global_owned_cue){.cue={.start_ms=s->start_ms,.end_ms=s->end_ms,
            .text=text,.secondary_text=sub,.has_confidence=s->confidence.present,.confidence=s->confidence.value},
            .owned_text=text,.owned_secondary=sub};
        g->raw_bytes+=bytes+secondary;
    }return true;
}
static bool global_language(vr_remote_asr_global *g,const vr_remote_asr_normalized *n){
    if(!n->cue_count)return true;
    size_t lo,hi,scalars,nonwhite;bool ascii;
    if(!n->language){g->missing_language=true;return true;}
    size_t len=strlen(n->language);
    if(!norm_bounds(n->language,len,&lo,&hi,&scalars,&nonwhite,&ascii))return false;
    if(hi<=lo||!strcmp(n->language,"auto")){g->missing_language=true;return true;}
    char *p=norm_copy(n->language,len);if(!p)return false;
    /* Rust to_ascii_lowercase changes ASCII only, preserves whitespace and
     * non-ASCII language bytes after the nonempty trim check. */
    for(size_t i=0;i<len;++i)if(p[i]>='A'&&p[i]<='Z')p[i]=(char)(p[i]+32);
    if(!g->first_language)g->first_language=g->language_owned=p;
    else{if(strcmp(g->first_language,p))g->multiple_languages=true;free(p);}
    return true;
}
typedef enum {SPLICE_HELD,SPLICE_REJECTED,SPLICE_ACCEPTED} splice_state;
static size_t global_partition(const vr_semantic_word *w,size_t n,double edge,bool inclusive){
    size_t lo=0,hi=n;
    while(lo<hi){size_t mid=lo+(hi-lo)/2;
        if(inclusive?w[mid].start<=edge:w[mid].start<edge)lo=mid+1;else hi=mid;}
    return lo;
}
/* NFKC is identity on ASCII, then Rust alphanumeric filter and lowercase.
 * Non-ASCII comparison is held, not an assumed mismatch/word fallback. */
static bool global_normalize_word(const vr_semantic_word *w,char out[VR_SEMANTIC_MAX_WORD_BYTES+1U]){
    if(!w->text||w->bytes>VR_SEMANTIC_MAX_WORD_BYTES)return false;
    size_t k=0;for(size_t i=0;i<w->bytes;++i){
        unsigned char c=(unsigned char)w->text[i];if(!c||c>=128)return false;
        if(c>='A'&&c<='Z')c=(unsigned char)(c+32);
        if((c>='a'&&c<='z')||(c>='0'&&c<='9'))out[k++]=(char)c;
    }out[k]=0;return true;
}
static bool global_ordered(const vr_semantic_word *w,size_t n){
    for(size_t i=0;i<n;++i)if(!isfinite(w[i].start)||!isfinite(w[i].end)||(i&&w[i].start<w[i-1].start))return false;
    return true;
}
/* Exact Rust stitch_word_window, read-only candidate cut first. Bounds
 * derive from original 256 maximum seam comparison, not marker fixtures. */
static splice_state global_splice(const vr_semantic_word *all,size_t an,const vr_semantic_word *next,size_t nn,
    double start,double overlap,size_t *keep,size_t *skip){
    *keep=an;*skip=0;
    if(!nn||!an||all[an-1].end<=next[0].start)return SPLICE_ACCEPTED;
    if(overlap<=0)return SPLICE_REJECTED;
    if(!global_ordered(all,an)||!global_ordered(next,nn))return SPLICE_HELD;
    size_t lo=global_partition(all,an,start-2.0,false),hi=global_partition(next,nn,start+overlap+0.5,true);
    if(an-lo>256U||hi>256U)return SPLICE_REJECTED;
    char left[NORM_WORDS][VR_SEMANTIC_MAX_WORD_BYTES+1U],right[NORM_WORDS][VR_SEMANTIC_MAX_WORD_BYTES+1U];
    for(size_t i=lo;i<an;++i)if(!global_normalize_word(&all[i],left[i-lo]))return SPLICE_HELD;
    for(size_t j=0;j<hi;++j)if(!global_normalize_word(&next[j],right[j]))return SPLICE_HELD;
    size_t best=0,a=0,b=0;double best_dist=0;
    for(size_t i=0;i<an-lo;++i){
        for(size_t j=0;j<hi;++j){
            size_t k=0;
            while(i+k<an-lo&&j+k<hi&&left[i+k][0]&&!strcmp(left[i+k],right[j+k])&&
                fabs(all[lo+i+k].start-next[j+k].start)<=0.45&&
                fabs(all[lo+i+k].end-next[j+k].end)<=0.65)++k;
            if(k<2||i+k!=an-lo||j!=0)continue;
            size_t l=lo+i+k/2,r=j+k/2;double dist=fabs(all[l].start-(start+overlap/2.0));
            if(!best||k>best||(k==best&&dist<best_dist)){best=k;best_dist=dist;a=l;b=r;}
        }
    }
    if(!best)return SPLICE_REJECTED;
    for(size_t i=a;i<an;++i)if(all[i].start>start+overlap+0.5)return SPLICE_REJECTED;
    for(size_t i=0;i<b;++i)if(next[i].end<start-0.5)return SPLICE_REJECTED;
    if(a&&next[b].start<all[a-1].start)return SPLICE_REJECTED;
    *keep=a;*skip=b;return SPLICE_ACCEPTED;
}
static void global_disable_words(vr_remote_asr_global *g){
    for(size_t i=0;i<g->word_count;++i)free(g->owned_word_text[i]);
    memset(g->words,0,sizeof(g->words));memset(g->owned_word_text,0,sizeof(g->owned_word_text));
    g->word_count=0;g->words_enabled=false;
    free(g->vad_owned);g->vad=g->vad_owned=NULL;g->vad_count=g->vad_capacity=0;
}
static bool global_add_words(vr_remote_asr_global *g,const vr_remote_asr_normalized *n,double start){
    if(!g->words_enabled)return true;
    if(n->word_count>NORM_WORDS||n->vad_span_count>VR_ASR_TIMING_MAX_SPANS||(!n->vad_spans&&n->vad_span_count))return false;
    if(!n->has_words){global_disable_words(g);return true;}
    vr_semantic_word next[NORM_WORDS];size_t nn=0;
    for(size_t i=0;i<n->word_count;++i){
        vr_semantic_word w=n->words[i].word;
        w.start=fmin(w.start+start,g->duration);w.end=fmin(w.end+start,g->duration);
        if(w.end>w.start)next[nn++]=w;
    }
    /* Rust rejects >250k pre-stitch; this qualified bounded subset never
     * reaches it, so a 256 native cap must HOLD, never fake original false. */
    size_t keep=0,skip=0;
    splice_state st=global_splice(g->words,g->word_count,next,nn,start,g->overlap,&keep,&skip);
    if(st==SPLICE_REJECTED){global_disable_words(g);return true;}
    if(st!=SPLICE_ACCEPTED||keep>NORM_WORDS||skip>nn||nn-skip>NORM_WORDS-keep||
       n->vad_span_count>GLOBAL_VAD_MAX-g->vad_count)return false;
    vr_semantic_word copied[NORM_WORDS];size_t added=0;
    for(size_t i=skip;i<nn;++i){
        copied[added]=next[i];copied[added].text=norm_copy(next[i].text,next[i].bytes);
        if(!copied[added].text)goto fail;
        ++added;
    }
    if(n->vad_span_count){
        size_t capacity=g->vad_count+n->vad_span_count;
        vr_asr_timing_span *spans=realloc(g->vad_owned,capacity*sizeof(*spans));
        if(!spans)goto fail;g->vad=g->vad_owned=spans;g->vad_capacity=capacity;
        memcpy(g->vad+g->vad_count,n->vad_spans,n->vad_span_count*sizeof(*spans));g->vad_count+=n->vad_span_count;
    }
    for(size_t i=keep;i<g->word_count;++i){free(g->owned_word_text[i]);g->owned_word_text[i]=NULL;g->words[i]=(vr_semantic_word){0};}
    for(size_t i=0;i<added;++i){g->words[keep+i]=copied[i];g->owned_word_text[keep+i]=(char *)copied[i].text;}
    g->word_count=keep+added;return true;
fail:
    for(size_t i=0;i<added;++i)free((void *)copied[i].text);return false;
}
static int global_span_cmp(const void *aa,const void *bb){
    const vr_asr_timing_span *a=aa,*b=bb;
    if(a->start_ms!=b->start_ms)return a->start_ms<b->start_ms?-1:1;
    return a->end_ms==b->end_ms?0:a->end_ms<b->end_ms?-1:1;
}
static bool global_word_finish(vr_remote_asr_global *g,vr_asr_overlap_cue **out,size_t *count){
    if(!g->word_count)return false;
    vr_semantic_span groups[NORM_WORDS];size_t gn=0,cursor=0;
    if(!vr_semantic_groups(g->words,g->word_count,g->hard,g->chars,groups,&gn))return false;
    vr_asr_overlap_cue *merged=calloc(gn?gn:1U,sizeof(*merged));if(!merged)return false;
    size_t built=0;bool ok=false;
    for(size_t i=0;i<gn;++i){
        if(groups[i].lo!=cursor||groups[i].hi<=cursor||groups[i].hi>g->word_count)goto done;
        vr_semantic_description d={0};if(!vr_semantic_describe(g->words+cursor,groups[i].hi-cursor,&d))goto done;
        vr_asr_overlap_cue *c=&merged[built++];
        *c=(vr_asr_overlap_cue){.start_ms=norm_u64(round(d.start*1000.0)),.end_ms=norm_u64(round(d.end*1000.0)),
            .text=norm_copy(d.text,d.bytes),.has_confidence=d.has_confidence,.confidence=d.confidence};
        if(!c->text)goto done;cursor=groups[i].hi;
    }
    if(cursor!=g->word_count||!vr_asr_overlap_reconcile_typed(merged,built,out,count))goto done;
    if(*count){
        /* Original global VAD lexicographic union, including clipped spans. */
        if(g->vad_count)qsort(g->vad,g->vad_count,sizeof(*g->vad),global_span_cmp);
        size_t nu=0;
        for(size_t i=0;i<g->vad_count;++i){
            vr_asr_timing_span span=g->vad[i];
            if(nu&&span.start_ms<=g->vad[nu-1].end_ms){if(span.end_ms>g->vad[nu-1].end_ms)g->vad[nu-1].end_ms=span.end_ms;}
            else g->vad[nu++]=span;
        }
        vr_asr_timing_span *times=malloc(*count*sizeof(*times));if(!times)goto done;
        for(size_t i=0;i<*count;++i)times[i]=(vr_asr_timing_span){(*out)[i].start_ms,(*out)[i].end_ms};
        bool refined=vr_asr_timing_refine(times,*count,g->vad,nu,norm_u64(g->duration*1000.0));
        if(refined)for(size_t i=0;i<*count;++i){(*out)[i].start_ms=times[i].start_ms;(*out)[i].end_ms=times[i].end_ms;}
        free(times);if(!refined)goto done;
    }
    ok=true;
done:
    vr_asr_overlap_typed_free(merged,built);
    if(!ok){vr_asr_overlap_typed_free(*out,*count);*out=NULL;*count=0;}
    return ok;
}
static bool global_raw_project(const vr_remote_asr_global *g,bool reconcile,vr_asr_overlap_cue **out,size_t *count){
    if(!g->raw_count)return reconcile?vr_asr_overlap_reconcile_typed(NULL,0,out,count):true;
    vr_asr_overlap_cue *rows=calloc(g->raw_count,sizeof(*rows));if(!rows)return false;
    for(size_t i=0;i<g->raw_count;++i)rows[i]=g->raw[i].cue;
    if(reconcile){bool ok=vr_asr_overlap_reconcile_typed(rows,g->raw_count,out,count);free(rows);return ok;}
    /* Genuine empty word-derived fallback transfers no aliased ownership:
     * clone raw cues into the final typed owner, retaining original order. */
    size_t owned=0;
    for(size_t i=0;i<g->raw_count;++i){
        const vr_asr_overlap_cue *c=&g->raw[i].cue;
        rows[i].text=norm_copy(c->text,strlen(c->text));
        rows[i].secondary_text=c->secondary_text?norm_copy(c->secondary_text,strlen(c->secondary_text)):NULL;
        owned=i+1;
        if(!rows[i].text||(c->secondary_text&&!rows[i].secondary_text)){
            vr_asr_overlap_typed_free(rows,owned);return false;
        }
    }
    *out=rows;*count=g->raw_count;return true;
}
static bool global_finish(vr_remote_asr_global *g,const vr_remote_asr_admission *a,const atomic_bool *cancel){
    vr_asr_overlap_cue *out=NULL;size_t count=0;
    if(g->words_enabled&&g->word_count){
        if(!global_word_finish(g,&out,&count))return false;
        if(!count){
            /* Rust preserves original raw cues if the word-derived result
             * is genuinely empty, not if the qualified algorithm held. */
            vr_asr_overlap_typed_free(out,count);out=NULL;
            if(!global_raw_project(g,false,&out,&count))return false;
        }
    }else if(!global_raw_project(g,true,&out,&count))return false;
    const char *language=NULL;
    if(!g->missing_language&&!g->multiple_languages&&g->first_language)language=g->first_language;
    else if(!g->multiple_languages&&g->profile_language[0]&&strcmp(g->profile_language,"auto"))language=g->profile_language;
    char *selected=language?norm_copy(language,strlen(language)):NULL;
    if((language&&!selected)||!live(a->deadline,cancel)){
        free(selected);vr_asr_overlap_typed_free(out,count);return false;
    }
    g->final_cues=out;g->final_count=count;g->final_language=selected;g->finished=true;
    global_clear_work(g);return true;
}
static norm_global_state global_consume(vr_remote_asr_admission *a,const vr_remote_asr_wire_owner *o,
    vr_remote_asr_normalized *n,const atomic_bool *cancel){
    if(!global_authority()||!thread_owner(a)||!o||!n||n->global_consumed||a->poisoned||!a->terminal||
       a->running||a->locked||a->session||o->admission!=a||o->lease_owner!=a->owner||!atomic_load(&o->consumed)||
       n->window_state!=WINDOW_READY||n->timing_state!=TIMING_READY)return GLOBAL_HELD;
    bool fresh=n->checkpoint_state==CHECKPOINT_COMMITTED&&n->checkpoint_commit_ack&&a->sequence&&
        a->wire_claimed_sequence==a->sequence&&n->cache_state==CACHE_NONE;
    bool cached=n->checkpoint_state==CHECKPOINT_RESTORED&&!n->checkpoint_commit_ack&&!a->sequence&&
        !a->wire_claimed_sequence&&n->cache_state==CACHE_RESTORED;
    if(!fresh&&!cached)return GLOBAL_HELD;
    n->global_consumed=true;vr_remote_asr_global *g=o->global;
    /* No arbitrary global caller can mint a new receipt; verify private
     * marker/thread before touching any mutable aggregate state. */
    if(!global_identity(g,a,o,cancel))return GLOBAL_HELD; /* never mutate mismatched owner */
    if(!global_coherent(g)){if(!g->finished){g->held=true;g->quarantined=true;}return GLOBAL_HELD;}
    if(!global_owner_state(g,o)||!live(a->deadline,cancel))return global_hold(g);
    if(!g->initialized){g->initialized=true;g->words_enabled=true;}
    if(!global_raw_append(g,n)||!global_language(g,n)||!global_add_words(g,n,o->window_start)||
       !live(a->deadline,cancel))return global_hold(g);
    ++g->next_index;
    if(g->next_index<g->total_windows)return GLOBAL_ACCEPTED;
    if(!global_finish(g,a,cancel))return global_hold(g);
    /* Final output is aggregate data only, not a progress/job completion. */
    return GLOBAL_FINAL;
}
