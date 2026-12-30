#include "../src/services/render_admission.h"
#include <stdio.h>

int main(void) {
    struct timespec now={100,100};
    uint64_t total=0,used=0;
#define CHECK(text,s,ns,expected) do { \
    if (vr_render_memory_sample(text,sizeof(text)-1U,(struct timespec){s,ns},now,&total,&used)!=(expected)) { \
        fprintf(stderr,"unexpected sample result at %d\n",__LINE__);return 1; \
    } \
} while (0)
    CHECK(" 6000  300\n",95,100,true);
    if (total!=6000 || used!=300) return 1;
    CHECK("1 1",95,99,false);
    CHECK("1 1",100,101,false);
    CHECK("18446744073709551615 0",100,100,true);
    CHECK("18446744073709551616 0",100,100,false);
    CHECK("-1 0",100,100,false);
    CHECK("10+1",100,100,false);
    CHECK("10 1\0x",100,100,false);
    CHECK("0 0",100,100,false);
    CHECK("2 3",100,100,false);
    CHECK("2 1 0",100,100,false);
    return 0;
}
