#ifndef VR_RAG_SUBTITLE_H
#define VR_RAG_SUBTITLE_H

#include "subtitle_external_ledger.h"
#include "videoroll/rag_context_fixture.h"

/* Only the native lexical branch of rag::prepare_with_glossary. */
yyjson_doc *vr_subtitle_rag_snapshot(const vr_external_subtitle_profile *p);
bool vr_rag_subtitle_supported(yyjson_val *settings,yyjson_val *rag,bool openai);
bool vr_rag_subtitle_prepare(vr_subtitle_execution *s,const vr_asr_overlap_cue *source,
    size_t count,bool openai,vr_rag_context_result *out,vr_error *error);
bool vr_rag_subtitle_metadata(yyjson_mut_doc *d,yyjson_mut_val *o,const vr_rag_context_result *rag);

#endif
