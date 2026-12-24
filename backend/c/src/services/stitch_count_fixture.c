#include "videoroll/stitch_count_fixture.h"
#include <math.h>
/* Finite table independently checked against original Rust Unicode operations.
 * No generic normalization or actual text API. Class zero means empty. */
static const unsigned classes[]={0,0,1,1,1,1,2,2,3,3,4,4,5,6,6,0};
bool vr_stitch_marker_class(unsigned marker,unsigned *class_id){
    if(!class_id||marker>=sizeof(classes)/sizeof(classes[0]))return false;
    *class_id=classes[marker];return true;
}
static bool valid(const vr_stitch_marker *v,size_t n){
    if(n>VR_STITCH_FIXTURE_MAX||(n&&!v))return false;
    for(size_t i=0;i<n;i++){
        unsigned cl;
        if(!vr_stitch_marker_class(v[i].marker,&cl)||v[i].end_ms>VR_STITCH_FIXTURE_TIME_MAX||
           v[i].start_ms>=v[i].end_ms||(i&&v[i].start_ms<v[i-1U].start_ms))return false;
    }
    return true;
}
static double sec(uint32_t ms){return (double)ms/1000.;}
bool vr_stitch_count_fixture(const vr_stitch_marker *left,size_t nl,
                             const vr_stitch_marker *right,size_t nr,
                             uint32_t start_ms,uint32_t overlap_ms,vr_stitch_counts *out){
    if(!out||start_ms>VR_STITCH_FIXTURE_TIME_MAX||overlap_ms>120000U||!valid(left,nl)||!valid(right,nr))return false;
    *out=(vr_stitch_counts){false,nl,nr}; /* failure: unchanged left, no right appended */
    if(!nr||!nl||sec(left[nl-1U].end_ms)<=sec(right[0].start_ms)){
        *out=(vr_stitch_counts){true,nl,0};return true;
    }
    double start=sec(start_ms),overlap=sec(overlap_ms);
    if(overlap<=0.)return true;
    size_t lo=0,hi=0;
    while(lo<nl&&sec(left[lo].start_ms)<start-2.0)++lo;
    while(hi<nr&&sec(right[hi].start_ms)<=start+overlap+0.5)++hi;
    if(nl-lo>256U||hi>256U)return true;
    size_t best_n=0,a=0,b=0;double best_dist=0.;
    for(size_t i=0;i<nl-lo;i++){
        for(size_t j=0;j<hi;j++){
            size_t n=0;
            while(i+n<nl-lo&&j+n<hi&&classes[left[lo+i+n].marker]!=0U&&
                  classes[left[lo+i+n].marker]==classes[right[j+n].marker]&&
                  fabs(sec(left[lo+i+n].start_ms)-sec(right[j+n].start_ms))<=0.45&&
                  fabs(sec(left[lo+i+n].end_ms)-sec(right[j+n].end_ms))<=0.65){
                ++n;
            }
            if(n<2U||i+n!=nl-lo||j!=0U)continue;
            size_t k=n/2U,cut_left=lo+i+k,cut_right=j+k;
            double dist=fabs(sec(left[cut_left].start_ms)-(start+overlap/2.));
            if(!best_n||n>best_n||(n==best_n&&dist<best_dist)){
                best_n=n;best_dist=dist;a=cut_left;b=cut_right;
            }
        }
    }
    if(!best_n)return true;
    for(size_t i=a;i<nl;i++)if(sec(left[i].start_ms)>start+overlap+0.5)return true;
    for(size_t i=0;i<b;i++)if(sec(right[i].end_ms)<start-0.5)return true;
    if(a>0U&&sec(right[b].start_ms)<sec(left[a-1U].start_ms))return true;
    *out=(vr_stitch_counts){true,a,b};return true;
}
