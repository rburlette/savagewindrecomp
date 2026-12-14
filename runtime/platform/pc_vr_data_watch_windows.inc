// Part of windows.c (D133): PC VR's data-watch audit: CPU data breakpoints.
// Included where it stands by windows.c, so it compiles in windows.c's translation unit as before.

// [pc-vr-audit] (debug) CPU data breakpoints on up to four 8-byte words, read or write, set on every thread the
// process has when armed (threads started later are not covered); runtime/dispatch.c rt_data_watch_hit reports them.
static _Atomic bool g_data_watch_armed;
static _Atomic uint64_t g_data_watch_addr[4];
static pthread_mutex_t data_watch_arm_lock = PTHREAD_MUTEX_INITIALIZER;

static DWORD WINAPI data_watch_arm(void *unused) {
    (void)unused;
    uint64_t addresses[4];
    DWORD64 dr7 = 0;
    for (unsigned i = 0; i < 4; i++) {
        addresses[i] = atomic_load_explicit(&g_data_watch_addr[i], memory_order_acquire);
        if (addresses[i]) dr7 |= (1ull << (2 * i)) | (0xbull << (16 + 4 * i));  // local; read/write, 8 bytes
    }
    atomic_store_explicit(&g_data_watch_armed, true, memory_order_release);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    unsigned armed = 0, failed = 0;
    THREADENTRY32 te = {.dwSize = sizeof te};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!h) { ++failed; continue; }
        bool set = false;
        if (SuspendThread(h) != (DWORD)-1) {
            CONTEXT ctx = {.ContextFlags = CONTEXT_DEBUG_REGISTERS};
            if (GetThreadContext(h, &ctx)) {
                ctx.Dr0 = addresses[0];
                ctx.Dr1 = addresses[1];
                ctx.Dr2 = addresses[2];
                ctx.Dr3 = addresses[3];
                ctx.Dr6 = 0;
                ctx.Dr7 = dr7;
                set = SetThreadContext(h, &ctx) != 0;
            }
            ResumeThread(h);
        }
        set ? ++armed : ++failed;
        CloseHandle(h);
    }
    CloseHandle(snap);
    fprintf(stderr, "[pc-vr-audit] data watch armed on %u threads (%u failed): %llx %llx %llx %llx\n", armed, failed,
            (unsigned long long)addresses[0], (unsigned long long)addresses[1],
            (unsigned long long)addresses[2], (unsigned long long)addresses[3]);
    return 0;
}

bool plat_data_watch(const uint64_t addr[4]) {
    // Serialise arming and wait for the helper thread to finish so two concurrent `watch` commands can never
    // mutually suspend each other or race on g_data_watch_addr.
    pthread_mutex_lock(&data_watch_arm_lock);
    for (unsigned i = 0; i < 4; i++) atomic_store_explicit(&g_data_watch_addr[i], addr[i] & ~7ull, memory_order_release);
    HANDLE t = CreateThread(NULL, 0, data_watch_arm, NULL, 0, NULL);  // (a thread cannot set its own debug registers)
    if (!t) {
        pthread_mutex_unlock(&data_watch_arm_lock);
        return false;
    }
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    pthread_mutex_unlock(&data_watch_arm_lock);
    return true;
}

static bool pc_vr_data_watch_exception(EXCEPTION_POINTERS *ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !atomic_load(&g_data_watch_armed) ||
        !(ep->ContextRecord->Dr6 & 0xf))
        return false;
    extern void rt_data_watch_hit(unsigned slot, uint64_t pc, const uint64_t regs[4]);
    const CONTEXT *x = ep->ContextRecord;
    const uint64_t regs[4] = {x->Rax, x->Rcx, x->Rdx, x->R8};
    const DWORD64 status = x->Dr6;
    const unsigned slot = status & 1 ? 0 : status & 2 ? 1 : status & 4 ? 2 : 3;
    const DWORD64 hit_address = slot == 0 ? x->Dr0 : slot == 1 ? x->Dr1 : slot == 2 ? x->Dr2 : x->Dr3;
    uint64_t watch_addr[4];
    for (unsigned i = 0; i < 4; i++) watch_addr[i] = atomic_load_explicit(&g_data_watch_addr[i], memory_order_acquire);
    if (hit_address == watch_addr[slot]) rt_data_watch_hit(slot, x->Rip, regs);
    DWORD64 dr7 = 0;
    for (unsigned i = 0; i < 4; i++)
        if (watch_addr[i]) dr7 |= (1ull << (2 * i)) | (0xbull << (16 + 4 * i));
    ep->ContextRecord->Dr0 = watch_addr[0];
    ep->ContextRecord->Dr1 = watch_addr[1];
    ep->ContextRecord->Dr2 = watch_addr[2];
    ep->ContextRecord->Dr3 = watch_addr[3];
    ep->ContextRecord->Dr7 = dr7;
    ep->ContextRecord->Dr6 = 0;
    return true;
}

#include "../pc_vr.h"
#include "pc_vr_renderer_cpu.h"
#include "pc_vr_ideal_cpu.h"

// PC VR: soft-pin critical threads (guest-main, nvn-queue, vk-record) to Performance cores on hybrid Intel CPUs
// via SetThreadSelectedCpuSets so Windows 11 does not demote render translation onto E-cores under sustained PL1 load.
static void pc_vr_pin_performance_cores(PcVrThreadRole role) {
    if (!pc_vr_enabled()) return;
    typedef BOOL(WINAPI *GetCpuSetInfoFn)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
    typedef BOOL(WINAPI *SetThreadCpuSetsFn)(HANDLE, const ULONG *, ULONG);
    static ULONG pcore_ids[128];
    static ULONG pcore_count;
    static PcVrIdealCpus ideal;
    static SetThreadCpuSetsFn set_fn;
    static int init_done;
    if (!__atomic_load_n(&init_done, __ATOMIC_ACQUIRE)) {
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&lock);
        if (!init_done) {
            HMODULE k32 = GetModuleHandleA("kernel32.dll");
            GetCpuSetInfoFn get_fn = k32 ? (GetCpuSetInfoFn)(void *)GetProcAddress(k32, "GetSystemCpuSetInformation") : NULL;
            set_fn = k32 ? (SetThreadCpuSetsFn)(void *)GetProcAddress(k32, "SetThreadSelectedCpuSets") : NULL;
            if (get_fn && set_fn) {
                ULONG bytes = 0;
                get_fn(NULL, 0, &bytes, GetCurrentProcess(), 0);
                BYTE *buf = bytes ? malloc(bytes) : NULL;
                if (buf && get_fn((PSYSTEM_CPU_SET_INFORMATION)buf, bytes, &bytes, GetCurrentProcess(), 0)) {
                    BYTE min_eff = 255, max_eff = 0;
                    for (ULONG o = 0; o < bytes;) {
                        PSYSTEM_CPU_SET_INFORMATION info = (PSYSTEM_CPU_SET_INFORMATION)(buf + o);
                        if (!info->Size) break;
                        if (info->Type == CpuSetInformation) {
                            BYTE eff = info->CpuSet.EfficiencyClass;
                            if (eff < min_eff) min_eff = eff;
                            if (eff > max_eff) max_eff = eff;
                        }
                        o += info->Size;
                    }
                    if (max_eff > min_eff) {
                        const char *targets = getenv("SAVAGEWIND_PC_VR_IDEAL_CPUS");
                        uint64_t cores[64] = {0};
                        for (ULONG o = 0; o < bytes && pcore_count < 128;) {
                            PSYSTEM_CPU_SET_INFORMATION info = (PSYSTEM_CPU_SET_INFORMATION)(buf + o);
                            if (!info->Size) break;
                            if (info->Type == CpuSetInformation && info->CpuSet.EfficiencyClass == max_eff) {
                                pcore_ids[pcore_count++] = info->CpuSet.Id;
                                unsigned core = info->CpuSet.CoreIndex, lp = info->CpuSet.LogicalProcessorIndex;
                                if (targets && !info->CpuSet.Group && core < 64 && lp < 64 &&
                                    (!info->CpuSet.Allocated || info->CpuSet.AllocatedToTargetProcess))
                                    cores[core] |= 1ull << lp;
                            }
                            o += info->Size;
                        }
                        if (targets) {
                            if (GetActiveProcessorGroupCount() == 1) ideal = pc_vr_ideal_cpus(targets, cores);
                            if (ideal.translator == ideal.recorder)
                                fprintf(stderr, "[pc-vr] ideal CPUs unavailable, specify two distinct P-cores in group 0\n");
                        }
                        if (pcore_count)
                            fprintf(stderr, "[pc-vr] hybrid CPU: pinning critical threads to %lu P-core logical processors (eff=%u)\n",
                                    (unsigned long)pcore_count, (unsigned)max_eff);
                    }
                }
                free(buf);
            }
            __atomic_store_n(&init_done, 1, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&lock);
    }
    if (!pcore_count || !set_fn) return;
    HANDLE thread = GetCurrentThread();
    bool hint = role != PC_VR_OTHER && ideal.translator != ideal.recorder;
    const bool producer = role == PC_VR_TRANSLATOR;
    const char *name = producer ? "translator" : "recorder";
    unsigned lp = producer ? ideal.translator : ideal.recorder;
    DWORD previous = (DWORD)-1;
    if (hint) {
        // With the CPU sets already selected, Windows can leave the previous ideal unchanged.
        GROUP_AFFINITY allowed;
        if (GetThreadGroupAffinity(thread, &allowed) && !allowed.Group && (allowed.Mask & (1ull << lp)))
            previous = SetThreadIdealProcessor(thread, lp);
        if (previous == (DWORD)-1)
            fprintf(stderr, "[pc-vr] renderer ideal %s unavailable, keeping default preference\n", name);
    }
    // Keep the full P-core set even if the hint was unavailable. Verify the final preference.
    BOOL selected = set_fn(thread, pcore_ids, pcore_count);
    if (previous == (DWORD)-1) return;
    PROCESSOR_NUMBER actual;
    if (!selected || !GetThreadIdealProcessorEx(thread, &actual)) {
        fprintf(stderr, "[pc-vr] renderer ideal %s CPU sets or query failed (error %lu)\n", name, GetLastError());
        return;
    }
    fprintf(stderr, "[pc-vr] renderer ideal %s target=%u previous=%lu readback=%u:%u P-set=%lu\n",
            name, lp, previous, (unsigned)actual.Group, (unsigned)actual.Number, pcore_count);
}
