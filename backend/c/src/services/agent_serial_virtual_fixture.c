#include "videoroll/agent_serial_virtual_fixture.h"

static bool limits_valid(const vr_serial_virtual_limits *l){
    return l&&l->max_steps>=1U&&l->max_steps<=8U&&l->max_web<=4U;
}
static bool retrieval(vr_serial_virtual_action action){
    return action==VR_SERIAL_ACTION_KNOWLEDGE||action==VR_SERIAL_ACTION_WEB;
}
static bool pending_action(vr_serial_virtual_action action){
    return action==VR_SERIAL_ACTION_FINISH||retrieval(action);
}
static bool action_known(vr_serial_virtual_action action){
    return action==VR_SERIAL_ACTION_OTHER||pending_action(action);
}
static bool role_known(vr_serial_virtual_role role){
    return role==VR_SERIAL_ROLE_OTHER||role==VR_SERIAL_ROLE_ASSISTANT||role==VR_SERIAL_ROLE_USER;
}

vr_serial_virtual_status vr_serial_virtual_size(uint64_t measured_bytes){
    if(measured_bytes>VR_AGENT_SERIAL_VIRTUAL_ENCODED_LIMIT)return VR_SERIAL_VIRTUAL_HELD;
    return measured_bytes>256U*1024U?VR_SERIAL_VIRTUAL_SIZE:VR_SERIAL_VIRTUAL_OK;
}

vr_serial_virtual_status vr_serial_virtual_validate(const vr_serial_virtual_limits *limits,
        const vr_serial_virtual_shape *v,uint64_t measured_bytes){
    if(!limits_valid(limits)||!v||v->gate_count>VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT||
       v->role_count>VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT||v->step_count>VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT||
       v->knowledge_count>VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT||v->web_count>VR_AGENT_SERIAL_VIRTUAL_LIST_LIMIT||
       (!v->gate_present&&v->gate_count)||(v->role_count&&!v->roles)||(v->step_count&&!v->steps)||
       (v->pending_present&&!action_known(v->pending_action)))return VR_SERIAL_VIRTUAL_HELD;

    size_t knowledge_steps=0U,web_steps=0U;
    bool invalid_steps=false,invalid_roles=false;
    for(size_t i=0;i<v->step_count;++i){
        const vr_serial_virtual_step *s=&v->steps[i];
        if(!action_known(s->action))return VR_SERIAL_VIRTUAL_HELD;
        if(s->action==VR_SERIAL_ACTION_KNOWLEDGE)++knowledge_steps;
        if(s->action==VR_SERIAL_ACTION_WEB)++web_steps;
        if(s->index!=i||!retrieval(s->action))invalid_steps=true;
    }
    for(size_t i=0;i<v->role_count;++i)if(!role_known(v->roles[i]))return VR_SERIAL_VIRTUAL_HELD;
    for(size_t i=0;i+1U<v->role_count;i+=2U)
        if(v->roles[i]!=VR_SERIAL_ROLE_ASSISTANT||v->roles[i+1U]!=VR_SERIAL_ROLE_USER)invalid_roles=true;

    /* Source SerialCheckpoint::validate. Structural limits within the typed
     * qualification are evaluated before the original size decision. */
    size_t n=limits->max_steps;
    if(v->revision!=1U||v->calls.model>n+(size_t)limits->gate+1U||
       v->calls.model<v->step_count+(size_t)v->gate_present+(size_t)v->pending_present||
       v->calls.knowledge<knowledge_steps||v->calls.web<web_steps||
       (!limits->gate&&v->gate_present)||
       (limits->gate&&!v->gate_present&&(v->step_count||v->pending_present))||
       (v->pending_present&&!pending_action(v->pending_action))||
       invalid_roles||v->calls.knowledge>n+1U||v->calls.web>limits->max_web||
       v->step_count>n||v->role_count!=v->step_count*2U||
       (v->gate_present&&v->gate_count>12U)||invalid_steps||
       v->knowledge_count>n*5U||v->web_count>n*20U)return VR_SERIAL_VIRTUAL_INVALID;
    return vr_serial_virtual_size(measured_bytes);
}

vr_serial_virtual_status vr_serial_virtual_reserve(const vr_serial_virtual_limits *limits,
        vr_serial_virtual_counts *calls,vr_serial_virtual_kind kind){
    if(!limits_valid(limits)||!calls)return VR_SERIAL_VIRTUAL_HELD;
    uint64_t *count=NULL,limit=0U;
    switch(kind){
    case VR_SERIAL_RESERVE_MODEL:count=&calls->model;limit=limits->max_steps+(size_t)limits->gate+1U;break;
    case VR_SERIAL_RESERVE_KNOWLEDGE:count=&calls->knowledge;limit=limits->max_steps+1U;break;
    case VR_SERIAL_RESERVE_WEB:count=&calls->web;limit=limits->max_web;break;
    case VR_SERIAL_RESERVE_WIKI:case VR_SERIAL_RESERVE_PAGE:return VR_SERIAL_VIRTUAL_UNSUPPORTED;
    default:return VR_SERIAL_VIRTUAL_HELD;
    }
    if(*count>=limit)return VR_SERIAL_VIRTUAL_BUDGET;
    ++*count;return VR_SERIAL_VIRTUAL_OK;
}
