/* Standalone Linux test of private cache internals; from backend/c:
 * cc -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iinclude \
 *   -Ithird_party/yyjson/src tests/render_cache_policy.c src/services/render_event_cache.c \
 *   -lm -o /tmp/cache-policy && /tmp/cache-policy
 */
#include "../src/services/local_render.c"
#include <assert.h>

int main(void) {
    const uint64_t budget=512U*1024U*1024U;
    assert(vr_render_cache_batch(360,150,budget)==256U);
    assert(vr_render_cache_batch(1920,250,budget)==128U);
    assert(vr_render_cache_batch(3840,2160,budget)==12U);
    assert(vr_render_cache_batch(3840,2160,budget/8U)==1U);
    vr_render_cache_plan plan={.count=5,.output_frame_count=101};
    assert(!vr_render_cache_worthwhile(&plan,360,150,budget));
    assert(!vr_render_cache_worthwhile(&plan,1920,250,budget));
    plan.output_frame_count=3201;
    assert(vr_render_cache_worthwhile(&plan,360,150,budget));
    plan.count=600; /* Below the 20% churn cap, but PNG cost dominates. */
    assert(!vr_render_cache_worthwhile(&plan,360,150,budget));

    enum { N=8192 };
    static cache_frame frames[N];
    static size_t slots[2*N];
    static char keys[N][65];
    /* Force pairs to collide on the first 32 bits; vary the last nibble. */
    for (unsigned i=0;i<N;++i)
        snprintf(keys[i],65,"%08x%056x",(i/2U)*2654435761U,i);
    double start=monotonic();
    for (size_t i=0;i<N;++i) {
        size_t j=0;
        while (j<i&&strcmp(keys[i],keys[j])) ++j;
        assert(j==i);
    }
    double linear=monotonic()-start;
    start=monotonic();
    for (size_t i=0;i<N;++i) assert(cache_texture(frames,i,keys[i],slots,2*N)==i);
    double indexed=monotonic()-start;
    for (size_t i=0;i<N;++i) assert(cache_texture(frames,i,keys[i],slots,2*N)==i);
    printf("PASS cache policy, %u unique keys + repeats: scan %.3f ms, index %.3f ms\n",
           N,linear*1000.0,indexed*1000.0);
    return 0;
}
