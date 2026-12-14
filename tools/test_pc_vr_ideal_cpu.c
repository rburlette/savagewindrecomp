#include <assert.h>
#include "../runtime/platform/pc_vr_ideal_cpu.h"

int main(void) {
    const uint64_t cores[64] = {[0] = 3, [6] = 0xc0, [8] = 0x300, [63] = 1ull << 63};
    PcVrIdealCpus p = pc_vr_ideal_cpus("6,8", cores);
    assert(p.translator == 6 && p.recorder == 8);
    p = pc_vr_ideal_cpus("63,0", cores);
    assert(p.translator == 63 && p.recorder == 0);
    p = pc_vr_ideal_cpus("0,7", cores);
    assert(p.translator == 0 && p.recorder == 7);
    const char *bad[] = {NULL, "", "6", "6,", "6,8,9", "6,8x", "-1,8", "6,-1", "6,64", "64,8",
                         "6,6", "6,7", "0,1", "8,9", "3,8", "6,5"};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) {
        p = pc_vr_ideal_cpus(bad[i], cores);
        assert(p.translator == 0 && p.recorder == 0);
    }
    return 0;
}
