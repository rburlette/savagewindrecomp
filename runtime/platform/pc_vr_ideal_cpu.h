// Diagnostic targets are Windows logical processor numbers in group 0.
#pragma once
#include <stdint.h>
#include <stdlib.h>

typedef struct {
    unsigned translator, recorder;
} PcVrIdealCpus;

// Each nonempty entry contains the eligible logical processors on one physical P-core.
static inline PcVrIdealCpus pc_vr_ideal_cpus(const char *pair, const uint64_t cores[64]) {
    char *end;
    if (!pair || *pair < '0' || *pair > '9') return (PcVrIdealCpus){0};
    unsigned long t = strtoul(pair, &end, 10);
    if (t >= 64 || *end != ',' || end[1] < '0' || end[1] > '9') return (PcVrIdealCpus){0};
    unsigned long r = strtoul(end + 1, &end, 10);
    if (r >= 64 || *end) return (PcVrIdealCpus){0};
    uint64_t wanted = (1ull << t) | (1ull << r), seen = 0;
    for (unsigned i = 0; i < 64; ++i) {
        if ((cores[i] & wanted) == wanted) return (PcVrIdealCpus){0};  // Same core, including SMT siblings.
        seen |= cores[i];
    }
    if ((seen & wanted) != wanted) return (PcVrIdealCpus){0};
    return (PcVrIdealCpus){(unsigned)t, (unsigned)r};
}
