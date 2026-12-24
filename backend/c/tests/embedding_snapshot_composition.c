#include "videoroll/embedding_snapshot_composition.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse(const char *line,vr_esc_input *in){
    yyjson_doc *doc=yyjson_read(line,strlen(line),0);if(!doc)return false;
    yyjson_val *root=yyjson_doc_get_root(doc);
    bool ok=yyjson_is_arr(root)&&yyjson_arr_size(root)==4U;
    uint64_t v[4]={0};
    for(size_t i=0;ok&&i<4U;++i){
        yyjson_val *x=yyjson_arr_get(root,i);ok=yyjson_is_uint(x);
        if(ok)v[i]=yyjson_get_uint(x);
    }
    ok=ok&&v[0]<=VR_ESC_WRAPPER_HELD&&v[1]<=VR_ESC_COLLISION&&v[2]<=4095U;
    if(ok)*in=(vr_esc_input){
        .request=(vr_esc_request)v[0],.manifest=(vr_esc_manifest)v[1],
        .root_ok=(v[2]&1U)!=0,.probe_ok=(v[2]&2U)!=0,.prior_exists=(v[2]&4U)!=0,
        .force=(v[2]&8U)!=0,.prior_manifest_qualified=(v[2]&16U)!=0,.stage_ok=(v[2]&32U)!=0,
        .backup_ok=(v[2]&64U)!=0,.stage_move_ok=(v[2]&128U)!=0,.restore_ok=(v[2]&256U)!=0,
        .backup_cleanup_ok=(v[2]&512U)!=0,.inspect_ok=(v[2]&1024U)!=0,
        .stage_cleanup_ok=(v[2]&2048U)!=0,.size_marker=v[3]};
    yyjson_doc_free(doc);return ok;
}
static bool emit(const vr_esc_result *r){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return false;
    yyjson_mut_val *root=yyjson_mut_obj(d),*tuple=yyjson_mut_obj(d),*body=yyjson_mut_obj(d);
    bool ok=root&&tuple&&body;
    if(ok){
        yyjson_mut_doc_set_root(d,root);
        ok=yyjson_mut_obj_add_val(d,root,"tuple",tuple)&&yyjson_mut_obj_add_uint(d,root,"phases",r->phases)&&
           yyjson_mut_obj_add_uint(d,root,"status",r->status)&&yyjson_mut_obj_add_val(d,root,"body",body)&&
           yyjson_mut_obj_add_bool(d,tuple,"ready",r->tuple.ready)&&yyjson_mut_obj_add_uint(d,tuple,"status",r->tuple.status);
    }
    if(ok&&r->tuple.ready){
        ok=yyjson_mut_obj_add_str(d,tuple,"repo",r->tuple.repo)&&yyjson_mut_obj_add_str(d,tuple,"name",r->tuple.name)&&
           yyjson_mut_obj_add_str(d,tuple,"revision",r->tuple.revision)&&yyjson_mut_obj_add_bool(d,tuple,"force",r->tuple.force);
    }else if(ok)ok=yyjson_mut_obj_add_str(d,tuple,"detail",r->tuple.detail);
    if(ok&&r->has_state){
        yyjson_mut_val *s=yyjson_mut_obj(d);
        ok=s&&yyjson_mut_obj_add_val(d,root,"state",s)&&
           yyjson_mut_obj_add_uint(d,s,"dest",(uint64_t)r->state.dest)&&yyjson_mut_obj_add_bool(d,s,"backup",r->state.old_backup)&&
           yyjson_mut_obj_add_bool(d,s,"staging",r->state.new_staging)&&yyjson_mut_obj_add_uint(d,s,"attempts",r->state.attempts);
    }else if(ok)ok=yyjson_mut_obj_add_null(d,root,"state");
    if(ok&&r->ledger){
        yyjson_doc *parsed=yyjson_read(r->ledger,strlen(r->ledger),0);
        ok=parsed!=NULL;
        if(ok){
            yyjson_mut_val *v=yyjson_val_mut_copy(d,yyjson_doc_get_root(parsed));
            ok=v&&yyjson_mut_obj_add_val(d,root,"ledger",v);
        }
        yyjson_doc_free(parsed);
    }else if(ok)ok=yyjson_mut_obj_add_null(d,root,"ledger");
    if(ok&&r->status==200U){
        ok=yyjson_mut_obj_add_str(d,body,"name",r->tuple.name)&&yyjson_mut_obj_add_str(d,body,"path",r->path_marker)&&
           yyjson_mut_obj_add_uint(d,body,"size_bytes",r->size_marker);
    }else if(ok)ok=yyjson_mut_obj_add_str(d,body,"detail",r->detail);
    char *s=ok?yyjson_mut_write(d,0,NULL):NULL;
    ok=s&&puts(s)>=0;free(s);yyjson_mut_doc_free(d);return ok;
}
int main(void){
    char line[256];
    while(fgets(line,sizeof(line),stdin)){
        if(!strchr(line,'\n')&&!feof(stdin))return 2;
        vr_esc_input in;vr_esc_result r;
        if(!parse(line,&in)||!vr_embedding_snapshot_composition(&in,&r)){
            if(puts("HOLD")<0)return 2;
        }else{
            bool ok=emit(&r);free(r.ledger);if(!ok)return 2;
        }
    }
    return ferror(stdin)?2:0;
}
