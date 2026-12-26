/* Pure normalized-refusal projection, no network/DB/auth or raw-target owner. */
#include "videoroll/subtitle_browser_gateway.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static bool refusal(const char *p){return vr_bilibili_delete_normalized_refusal(p,strlen(p));}
int main(void){
    static const char *const deny[]={"/bilibili/private","/bilibili/publish/settings",
        "/bilibili/accounts","/bilibili/accounts/","/bilibili/accounts/01234567-1234-5678-9abc-123456789abc/check"};
    static const char *const hold[]={"/bilibili/accounts/01234567-1234-5678-9abc-123456789abc",
        "/bilibili/accounts/01234567123456789abc123456789abc","/bilibili/accounts/not-a-uuid",
        "/bilibili/accounts/%73etting","/bilibili/../private","/bilibili/./private",
        "/bilibili/private%3Ftail","/bilibili/a\\b","/bilibili/\001", "/bilibili/", "/bilibili", "/subtitle/private",
        "/bilibili/a/b/c/d/e/f/g/h/i"};
    for(size_t i=0;i<sizeof(deny)/sizeof(*deny);i++)assert(refusal(deny[i]));
    for(size_t i=0;i<sizeof(hold)/sizeof(*hold);i++)assert(!refusal(hold[i]));
    static const char embedded[]="/bilibili/private\0suffix";
    assert(!vr_bilibili_delete_normalized_refusal(embedded,sizeof(embedded)-1U));
    assert(!vr_bilibili_delete_normalized_refusal(NULL,0U));
    static const char raw[]="/api/v1/bilibili/private";
    vr_browser_gateway_proof no_raw={.trusted_complete_raw_target=false,.browser_authenticated=true};
    assert(vr_browser_gateway_classify(&no_raw,"DELETE",6U,raw,sizeof(raw)-1U).decision==VR_SUBTITLE_GATEWAY_HELD);
    /* Original raw-policy test only: synthetic fully known input, no owner or
     * dispatch authority, no DB use. Reuse table semantics for these cases. */
    vr_browser_gateway_proof synthetic={.trusted_complete_raw_target=true,.browser_authenticated=true};
    assert(vr_browser_gateway_classify(&synthetic,"DELETE",6U,raw,sizeof(raw)-1U).decision==VR_SUBTITLE_GATEWAY_OUTER_REFUSAL);
    const char known[]="/api/v1/bilibili/accounts/01234567-1234-5678-9abc-123456789abc";
    assert(vr_browser_gateway_classify(&synthetic,"DELETE",6U,known,sizeof(known)-1U).decision==VR_SUBTITLE_GATEWAY_HANDLER_PLAN);
    puts("PASS refusal-only normalized policy, known/malformed hold, original table preserved");
    return 0;
}
