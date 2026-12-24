#define _POSIX_C_SOURCE 200809L
#include "videoroll/realtime_clock_contract.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void){
    vr_realtime_clock clock={0};char *line=NULL;size_t capacity=0;ssize_t length;int result=0;
    while((length=getline(&line,&capacity,stdin))>=0){
        if(length>4096){result=2;break;}
        yyjson_doc *input=yyjson_read(line,(size_t)length,0);
        yyjson_val *root=input?yyjson_doc_get_root(input):NULL;
        const char *command=yyjson_get_str(yyjson_obj_get(root,"command"));
        const char *status="held";uint64_t scheduled=0;bool fired=false,valid=true;
        if(command&&!strcmp(command,"init")){
            yyjson_val *values=yyjson_obj_get(root,"anchors");
            uint64_t anchors[VR_REALTIME_CLOCK_COUNT];
            valid=yyjson_is_arr(values)&&yyjson_arr_size(values)==VR_REALTIME_CLOCK_COUNT;
            for(size_t i=0;valid&&i<VR_REALTIME_CLOCK_COUNT;++i){
                yyjson_val *value=yyjson_arr_get(values,i);
                valid=yyjson_is_uint(value);if(valid)anchors[i]=yyjson_get_uint(value);
            }
            if(valid&&vr_realtime_clock_init(&clock,anchors))status="initialized";
        }else if(command&&!strcmp(command,"tick")){
            yyjson_val *branch=yyjson_obj_get(root,"branch"),*now=yyjson_obj_get(root,"now");
            yyjson_val *dirty=yyjson_obj_get(root,"raw_dirty"),*topics=yyjson_obj_get(root,"topics");
            vr_realtime_topics subscribed={0};
            valid=yyjson_is_uint(branch)&&yyjson_get_uint(branch)<=VR_REALTIME_CLOCK_COUNT&&
                yyjson_is_uint(now)&&yyjson_is_bool(dirty)&&yyjson_is_arr(topics)&&
                yyjson_arr_size(topics)<=VR_REALTIME_TOPIC_LIMIT;
            for(size_t i=0;valid&&i<yyjson_arr_size(topics);++i){
                yyjson_val *topic=yyjson_arr_get(topics,i);
                size_t n=yyjson_get_len(topic);const char *s=yyjson_get_str(topic);
                valid=s&&n<=VR_REALTIME_TOPIC_BYTES&&!memchr(s,0,n);
                if(valid){memcpy(subscribed.values[subscribed.count],s,n);++subscribed.count;}
            }
            if(valid){
                vr_realtime_tick tick=vr_realtime_clock_consume(&clock,
                    (vr_realtime_clock_branch)yyjson_get_uint(branch),yyjson_get_uint(now),
                    &subscribed,yyjson_get_bool(dirty),&scheduled);
                fired=tick==VR_REALTIME_TICK_FIRED;
                status=fired?"fired":tick==VR_REALTIME_TICK_WAIT?"wait":"held";
            }
        }else valid=false;
        yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
        yyjson_mut_val *out=doc?yyjson_mut_obj(doc):NULL;
        if(valid&&out){
            yyjson_mut_doc_set_root(doc,out);
            valid=yyjson_mut_obj_add_str(doc,out,"status",status)&&
                yyjson_mut_obj_add_bool(doc,out,"initialized",clock.initialized);
            yyjson_mut_val *next=valid?yyjson_mut_obj_add_arr(doc,out,"next"):NULL;
            valid=next!=NULL;
            for(size_t i=0;valid&&i<VR_REALTIME_CLOCK_COUNT;++i)
                valid=yyjson_mut_arr_add_uint(doc,next,clock.next[i]);
            if(valid)valid=fired?yyjson_mut_obj_add_uint(doc,out,"scheduled",scheduled):
                yyjson_mut_obj_add_null(doc,out,"scheduled");
        }else valid=false;
        char *serialized=valid?yyjson_mut_write(doc,0,NULL):NULL;
        if(serialized)puts(serialized);else result=2;
        free(serialized);yyjson_mut_doc_free(doc);yyjson_doc_free(input);
        if(result)break;
    }
    free(line);return result;
}
