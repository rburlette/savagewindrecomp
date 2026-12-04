// PC VR game-site loader (included by runtime/gamelib.c, so standalone tests like test_gamelib_sites link with no extra objects).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "gamelib.h"
#include "game_sites.h"

static inline void pc_vr_take_sites(const GameLibTables *tables) {
    // PC VR's core group: all there, or none (without all of them PC VR stays off).
    static const struct {
        const char *name;
        size_t offset;
    } core[] = {
#define GAME_SITE_ENTRY(name) {#name, offsetof(GameSites, name)},
        GAME_SITES_PC_VR(GAME_SITE_ENTRY)
#undef GAME_SITE_ENTRY
    };
    size_t found = 0;
    for (size_t i = 0; i < sizeof core / sizeof core[0]; ++i) {
        uint32_t k = 0;
        while (k < *tables->nsites && strcmp(tables->sites[k].name, core[i].name)) ++k;
        *(uint64_t *)((char *)&g_site + core[i].offset) = k < *tables->nsites ? tables->sites[k].addr : 0;
        found += k < *tables->nsites;
    }
    if (found != sizeof core / sizeof core[0]) {
        for (size_t i = 0; i < sizeof core / sizeof core[0]; ++i)
            *(uint64_t *)((char *)&g_site + core[i].offset) = 0;
    }
    // PC VR optional sites: individually cleared when absent.
    static const struct {
        const char *name;
        size_t offset;
    } optional[] = {
#define GAME_SITE_ENTRY(name) {#name, offsetof(GameSites, name)},
        GAME_SITES_PC_VR_OPTIONAL(GAME_SITE_ENTRY)
#undef GAME_SITE_ENTRY
    };
    for (size_t i = 0; i < sizeof optional / sizeof optional[0]; ++i) {
        uint32_t k = 0;
        while (k < *tables->nsites && strcmp(tables->sites[k].name, optional[i].name)) ++k;
        *(uint64_t *)((char *)&g_site + optional[i].offset) = k < *tables->nsites ? tables->sites[k].addr : 0;
    }
}
