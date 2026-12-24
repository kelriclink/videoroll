#include "videoroll/asr_geometry_fixture.h"
#include <math.h>
#define WINDOW 45.0
#define OVERLAP 4.0
bool vr_asr_geometry_fixture(int64_t duration_ms,vr_asr_virtual_flags f,vr_asr_virtual_geometry *out){
    if(!out)return false;
    double duration=(double)duration_ms/1000.0;
    if(!isfinite(duration)||duration<=0.0||duration>48.0*3600.0)return false;
    bool direct=!f.local&&!f.cloudflare&&!f.groq&&f.external_options;
    bool wav=f.cloudflare||f.local||direct;
    double window,overlap;
    if(f.local){window=120.;overlap=5.;}
    else if(direct){window=duration;overlap=0.;}
    else if(f.cloudflare){window=30.;overlap=0.;}
    else if(f.groq){window=WINDOW;overlap=5.;}
    else{window=WINDOW;overlap=OVERLAP;}
    double stride=window-overlap;
    size_t count=1U+(size_t)ceil(fmax(duration-window,0.0)/stride);
    *out=(vr_asr_virtual_geometry){duration,window,overlap,stride,count,direct,wav};
    return true;
}
bool vr_asr_geometry_slot(const vr_asr_virtual_geometry *g,size_t index,vr_asr_virtual_slot *out){
    if(!g||!out||index>=g->count)return false;
    double start=(double)index*g->stride;
    if(start>=g->duration)return false;
    double seconds=fmin(g->duration-start,g->window);
    *out=(vr_asr_virtual_slot){start,seconds,(uint64_t)round(start*1000.0)};
    return true;
}
bool vr_asr_identity_fixture(unsigned shape,unsigned presence,unsigned *projected){
    if(!projected||shape>6U||presence>31U||(shape<3U&&presence))return false;
    *projected=shape==4U?presence&16U:presence;
    return true;
}
bool vr_asr_equality_fixture(uint32_t revision,uint64_t cached_offset,uint64_t offset,
                            unsigned marker,unsigned semantic,unsigned legacy,unsigned *result){
    if(!result||marker>2U||semantic>2U||legacy>2U)return false;
    *result=0;
    if(revision==8U&&cached_offset==offset&&(marker==semantic||marker==legacy))
        *result=marker==semantic?1U:2U;
    return true;
}
