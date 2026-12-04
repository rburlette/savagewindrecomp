// Small Windows-only diagnostic copy guard. Never touches reserved/unmapped guest pages.
// Compiled once as a shared translation unit so all PC VR hooks on a thread share one hot TLS page cache.
#include "labo_guest_memory.h"

#include <stdatomic.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif

#ifndef GUEST_LO
#include "../rt.h"
#endif

#ifdef _WIN32
// The platform layer bumps this before and after any change that can take access away from guest pages
// (platform/windows.c: plat_protect, plat_reset_guest, the debug watchpoint). Otherwise guest pages are only ever
// committed while the game runs, so a page found accessible stays so until the next bump.
uint64_t plat_guest_access_generation(void);

// Pages found accessible in a generation, per thread (direct-mapped by page number). A hit copies with memcpy: the OS
// queries and Read/WriteProcessMemory cost microseconds per call, thousands of times per frame from the PC VR hooks.
enum { LABO_GUEST_CACHE_PAGES = 1024 };
_Static_assert((LABO_GUEST_CACHE_PAGES & (LABO_GUEST_CACHE_PAGES - 1)) == 0,
               "LABO_GUEST_CACHE_PAGES must be a power of two");
typedef struct { uint64_t page, generation; bool writable; } LaboGuestCachedPage;
static _Thread_local LaboGuestCachedPage labo_guest_cache[LABO_GUEST_CACHE_PAGES];

static unsigned labo_guest_page_shift(void) {
    static _Atomic unsigned cached_shift;
    unsigned shift = atomic_load_explicit(&cached_shift, memory_order_relaxed);
    if (!shift) {
        SYSTEM_INFO system_info;
        GetSystemInfo(&system_info);
        uint64_t bytes = system_info.dwPageSize ? system_info.dwPageSize : 4096;
        if (bytes < 4096 || (bytes & (bytes - 1))) bytes = 4096;
        shift = (unsigned)__builtin_ctzll(bytes);
        atomic_store_explicit(&cached_shift, shift, memory_order_relaxed);
    }
    return shift;
}

static void labo_guest_remember(uint64_t first_page, uint64_t pages, uint64_t generation, bool write) {
    for (uint64_t i = 0; i < pages; ++i) {
        const uint64_t page = first_page + i;
        LaboGuestCachedPage *cached = &labo_guest_cache[page & (LABO_GUEST_CACHE_PAGES - 1)];
        if (cached->page == page && cached->generation == generation && cached->writable)
            continue;  // keep a writable entry
        *cached = (LaboGuestCachedPage){.page = page, .generation = generation, .writable = write};
    }
}

static bool labo_guest_permission(DWORD protection, bool write) {
    if (protection & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    const DWORD access = protection & 0xff;  // (the access kind, without the modifier bits)
    const bool writable = access == PAGE_READWRITE || access == PAGE_WRITECOPY ||
                          access == PAGE_EXECUTE_READWRITE || access == PAGE_EXECUTE_WRITECOPY;
    return writable || (!write && (access == PAGE_READONLY || access == PAGE_EXECUTE_READ));
}

static bool labo_guest_region(uint64_t at, bool write, uint64_t *end) {
    MEMORY_BASIC_INFORMATION mi;
    const SIZE_T queried = VirtualQuery((void *)(uintptr_t)at, &mi, sizeof mi);
    if (queried != sizeof mi || mi.State != MEM_COMMIT ||
        !labo_guest_permission(mi.Protect, write)) return false;
    const uint64_t base = (uint64_t)(uintptr_t)mi.BaseAddress;
    const uint64_t size = (uint64_t)mi.RegionSize;
    if (base > at || size <= at - base || size > UINT64_MAX - base) return false;
    *end = base + size;
    return true;
}
#endif

bool labo_guest_copy(uint64_t address, void *buffer, size_t bytes, bool write) {
    if (!buffer || !bytes || address < GUEST_LO || address >= GUEST_HI || bytes > GUEST_HI - address)
        return false;
#ifdef _WIN32
    const unsigned page_shift = labo_guest_page_shift();
    const uint64_t page_bytes = UINT64_C(1) << page_shift;
    const uint64_t first_page = address >> page_shift;
    const uint64_t last_page = (address + bytes - 1) >> page_shift;
    const uint64_t first = first_page << page_shift;
    const uint64_t pages = last_page - first_page + 1;
    // Read before validating: a bump during validation leaves the entries already expired.
    const uint64_t generation = plat_guest_access_generation();
    bool cached = pages <= 16;
    for (uint64_t i = 0; cached && i < pages; ++i) {
        const uint64_t page = first_page + i;
        const LaboGuestCachedPage *entry = &labo_guest_cache[page & (LABO_GUEST_CACHE_PAGES - 1)];
        cached = entry->page == page && entry->generation == generation && (!write || entry->writable);
    }
    if (cached) {
        if (write) memcpy((void *)(uintptr_t)address, buffer, bytes);
        else memcpy(buffer, (const void *)(uintptr_t)address, bytes);
        return true;
    }
    // VirtualQuery scans the remaining same-protection region, which can cost milliseconds inside the multi-GiB guest
    // heap. Query only the pages of a small copy instead: fresh OS attributes, cached only for this generation.
    if (pages <= 16) {
        PSAPI_WORKING_SET_EX_INFORMATION info[16] = {0};
        for (uint64_t i = 0; i < pages; ++i)
            info[i].VirtualAddress = (void *)(uintptr_t)(first + i * page_bytes);
        const bool queried = QueryWorkingSetEx(GetCurrentProcess(), info,
                                               (DWORD)(pages * sizeof info[0]));
        for (uint64_t i = 0; i < pages; ++i) {
            if (queried && info[i].VirtualAttributes.Valid) {
                if (!labo_guest_permission((DWORD)info[i].VirtualAttributes.Win32Protection, write))
                    return false;
            } else {
                // Nonresident, guarded and uncommitted pages can all have invalid attributes.
                uint64_t end;
                if (!labo_guest_region(first + i * page_bytes, write, &end)) return false;
            }
        }
    } else {
        // Larger callers retain the original region walk without stack growth.
        for (uint64_t at = address; at < address + bytes;)
            if (!labo_guest_region(at, write, &at)) return false;
    }
    SIZE_T copied = 0;
    const bool ok = write ? WriteProcessMemory(GetCurrentProcess(), (void *)(uintptr_t)address, buffer, bytes, &copied)
                          : ReadProcessMemory(GetCurrentProcess(), (void *)(uintptr_t)address, buffer, bytes, &copied);
    if (ok && copied == bytes && pages <= 16) labo_guest_remember(first_page, pages, generation, write);
    return ok && copied == bytes;
#else
    (void)write;
    return false;
#endif
}
