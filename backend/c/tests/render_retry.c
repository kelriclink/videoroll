#include "../src/services/local_render.h"

int main(void) {
    bool hw=true;
    const uint64_t original=1000000;
    uint64_t rate=original;
    if (!vr_local_render_retry(&hw,&rate,original)||!hw||rate) return 1;
    if (!vr_local_render_retry(&hw,&rate,original)||hw||rate!=original) return 2;
    if (!vr_local_render_retry(&hw,&rate,original)||hw||rate) return 3;
    if (vr_local_render_retry(&hw,&rate,original)) return 4;
    hw=true;
    if (!vr_local_render_retry(&hw,&rate,0)||hw||rate) return 5;
    if (vr_local_render_retry(&hw,&rate,0)) return 6;
    return 0;
}
