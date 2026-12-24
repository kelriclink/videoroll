#include "videoroll/agent_evidence_projection_fixture.h"
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unicode/utf8.h>

#define SPAN(s) ((vr_agent_evidence_span){(s),sizeof(s)-1U})

static bool valid(vr_agent_evidence_span s,size_t *bytes){
    if(!s.data||s.length>VR_AGENT_EVIDENCE_BYTES-*bytes)return false;
    for(int32_t i=0;i<(int32_t)s.length;){
        UChar32 cp;U8_NEXT((const uint8_t *)s.data,i,(int32_t)s.length,cp);
        if(cp<0)return false;
    }
    *bytes+=s.length;return true;
}
static bool same(vr_agent_evidence_span a,vr_agent_evidence_span b){
    return a.length==b.length&&memcmp(a.data,b.data,a.length)==0;
}
static vr_agent_evidence_span prefix(vr_agent_evidence_span s,size_t cap){
    int32_t i=0;size_t chars=0U;
    while(i<(int32_t)s.length&&chars<cap){
        UChar32 cp;U8_NEXT((const uint8_t *)s.data,i,(int32_t)s.length,cp);++chars;
    }
    s.length=(size_t)i;return s;
}
static bool hit_list(vr_agent_evidence_hits list,size_t *bytes){
    if(list.count>VR_AGENT_EVIDENCE_LIST_LIMIT||(list.count&&!list.items))return false;
    for(size_t i=0;i<list.count;++i){
        const vr_agent_evidence_hit *h=&list.items[i];
        if(!isfinite(h->score)||!valid(h->kind,bytes)||!valid(h->title,bytes)||
           !valid(h->content,bytes)||!valid(h->scope,bytes))return false;
        if(h->source_ref.data){
            if(!valid(h->source_ref,bytes))return false;
        }else if(h->source_ref.length)return false;
    }
    return true;
}

static void collect(vr_agent_evidence_merge *r,vr_agent_evidence_hits list,size_t cap,bool trim){
    for(size_t i=0;i<list.count&&r->count<cap;++i){
        const vr_agent_evidence_hit *hit=&list.items[i];bool duplicate=false;
        for(size_t j=0;j<r->count;++j)
            if(!memcmp(hit->id,r->items[j].id,16U)){duplicate=true;break;}
        if(duplicate)continue;
        vr_agent_evidence_hit copy=*hit;
        if(trim){copy.title=prefix(copy.title,200U);copy.content=prefix(copy.content,650U);}
        r->items[r->count++]=copy;
    }
}
bool vr_agent_evidence_initial(bool original,vr_agent_evidence_hits exact,bool native,
        vr_agent_evidence_hits rows,vr_agent_evidence_merge *out){
    if(!out)return false;
    *out=(vr_agent_evidence_merge){0};size_t bytes=0U;
    if((original&&!hit_list(exact,&bytes))||(native&&!hit_list(rows,&bytes)))return false;
    if(original)collect(out,exact,5U,true);
    if(native)collect(out,rows,5U,true);
    return true;
}
bool vr_agent_evidence_extra(vr_agent_evidence_hits initial,vr_agent_evidence_hits extra,
        vr_agent_evidence_merge *out){
    if(!out)return false;
    *out=(vr_agent_evidence_merge){0};size_t bytes=0U;
    if(!hit_list(initial,&bytes)||!hit_list(extra,&bytes))return false;
    collect(out,initial,10U,false);collect(out,extra,10U,false);return true;
}
bool vr_agent_evidence_serial_result(vr_agent_evidence_hits rows,vr_agent_evidence_serial *out){
    if(!out)return false;
    *out=(vr_agent_evidence_serial){0};size_t bytes=0U;
    if(!hit_list(rows,&bytes))return false;
    out->action=SPAN("search_knowledge");out->query=SPAN("fixture-query-marker");
    for(size_t i=0;i<rows.count;++i){
        const vr_agent_evidence_hit *h=&rows.items[i];
        vr_agent_evidence_serial_row *p=&out->items[i];
        memcpy(p->id,h->id,16U);p->title=h->title;p->content=prefix(h->content,650U);
        p->source=h->source_ref;p->score=h->score;
    }
    out->count=rows.count;return true;
}

static bool marker(vr_agent_evidence_span s){
    static const vr_agent_evidence_span qualified[]={
        {"",0U},{"fixture-marker-A",16U},{"fixture-marker-a",16U},{"fixture-marker-B",16U},
        {"fixture-marker-C",16U},{"fixture-marker-D",16U},{"fixture-marker-A\0tail",21U}
    };
    if(!s.data)return false;
    for(size_t i=0;i<sizeof(qualified)/sizeof(*qualified);++i)
        if(same(s,qualified[i]))return true;
    return false;
}
static bool web_row(const vr_agent_evidence_web *row,size_t *bytes){
    return valid(row->title,bytes)&&valid(row->marker,bytes)&&marker(row->marker)&&valid(row->snippet,bytes);
}
static bool web_list(vr_agent_evidence_web_list list,size_t *bytes){
    if(list.count>VR_AGENT_EVIDENCE_LIST_LIMIT||(list.count&&!list.items))return false;
    for(size_t i=0;i<list.count;++i)if(!web_row(&list.items[i],bytes))return false;
    return true;
}
static void web_append(vr_agent_evidence_web_result *out,vr_agent_evidence_web row){
    for(size_t i=0;i<out->count;++i)if(same(row.marker,out->items[i].marker))return;
    /* At most seven different qualified markers can reach this dedup path. */
    out->items[out->count++]=row;
}
vr_agent_evidence_status vr_agent_evidence_web_merge(bool allow_web,bool page_enabled,
        vr_agent_evidence_web_list initial,const vr_agent_evidence_web *page,
        bool allow_wiki,vr_agent_evidence_web_list wiki,vr_agent_evidence_web_result *out){
    if(!out)return VR_AGENT_EVIDENCE_HELD;
    *out=(vr_agent_evidence_web_result){0};size_t bytes=0U;
    if(!web_list(initial,&bytes))return VR_AGENT_EVIDENCE_HELD;
    bool replace=allow_web&&page_enabled&&initial.count&&page;
    if(replace){
        if(!web_row(page,&bytes))return VR_AGENT_EVIDENCE_HELD;
        if(!same(page->marker,initial.items[0].marker))return VR_AGENT_EVIDENCE_PAGE_MISMATCH;
    }
    if(allow_wiki&&!web_list(wiki,&bytes))return VR_AGENT_EVIDENCE_HELD;
    if(!allow_wiki){
        if(initial.count)memcpy(out->items,initial.items,initial.count*sizeof(*initial.items));
        out->count=initial.count;
        if(replace)out->items[0]=*page;
        return VR_AGENT_EVIDENCE_OK;
    }
    for(size_t i=0;i<initial.count;++i)web_append(out,replace&&i==0U?*page:initial.items[i]);
    for(size_t i=0;i<wiki.count;++i)web_append(out,wiki.items[i]);
    return VR_AGENT_EVIDENCE_OK;
}
