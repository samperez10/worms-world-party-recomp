#include "wwp_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Offline-ready GOG Galaxy SDK stub (4 C++ GalaxyFactory exports).
// Cleanly reports offline status via IErrorManager::GetLastError() so w2.exe
// skips GOG Galaxy Client auth/leaderboards and runs 100% locally / LAN.

#define GALAXY_OFF_IGALAXY  0u   //  0..31
#define GALAXY_OFF_IERRMGR  32u  // 32..47
#define GALAXY_OFF_IERROR   48u  // 48..63

typedef struct {
    uint32_t vtbl_galaxy;
    uint32_t vtbl_errmgr;
    uint32_t vtbl_error;
    uint32_t galaxy_obj_va;
    uint32_t errmgr_obj_va;
    uint32_t error_obj_va;
    uint32_t err_name_va;
    uint32_t err_msg_va;
    uint32_t active_instance;
    uint32_t last_error;
    uint32_t err_reads;
} WWPGalaxyState;

static WWPGalaxyState* ensure_galaxy(WWPProcess* p) {
    if (p->galaxy_state) return (WWPGalaxyState*)p->galaxy_state;
    WWPGalaxyState* st = (WWPGalaxyState*)calloc(1, sizeof(WWPGalaxyState));

    st->vtbl_galaxy = wwp_heap_alloc(p, 32u * 4u, true);
    st->vtbl_errmgr = wwp_heap_alloc(p, 16u * 4u, true);
    st->vtbl_error  = wwp_heap_alloc(p, 16u * 4u, true);

    for (uint32_t i = 0; i < 32u; i++) mem_wr32(p->cpu.mem, st->vtbl_galaxy + i * 4u, WWP_COM_GALAXY_BASE + (GALAXY_OFF_IGALAXY + i) * 4u);
    for (uint32_t i = 0; i < 16u; i++) mem_wr32(p->cpu.mem, st->vtbl_errmgr + i * 4u, WWP_COM_GALAXY_BASE + (GALAXY_OFF_IERRMGR + i) * 4u);
    for (uint32_t i = 0; i < 16u; i++) mem_wr32(p->cpu.mem, st->vtbl_error  + i * 4u, WWP_COM_GALAXY_BASE + (GALAXY_OFF_IERROR  + i) * 4u);

    st->galaxy_obj_va = wwp_heap_alloc(p, 8, true);
    st->errmgr_obj_va = wwp_heap_alloc(p, 8, true);
    st->error_obj_va  = wwp_heap_alloc(p, 8, true);
    mem_wr32(p->cpu.mem, st->galaxy_obj_va, st->vtbl_galaxy);
    mem_wr32(p->cpu.mem, st->errmgr_obj_va, st->vtbl_errmgr);
    mem_wr32(p->cpu.mem, st->error_obj_va,  st->vtbl_error);

    st->err_name_va = wwp_heap_alloc(p, 32, true);
    st->err_msg_va  = wwp_heap_alloc(p, 64, true);
    strcpy((char*)(p->cpu.mem + st->err_name_va), "OfflineError");
    strcpy((char*)(p->cpu.mem + st->err_msg_va),  "GOG Galaxy running in offline mode");

    p->galaxy_state = st;
    return st;
}

void wwp_galaxy_destroy(WWPProcess* p) {
    if (!p || !p->galaxy_state) return;
    free(p->galaxy_state);
    p->galaxy_state = NULL;
}

bool wwp_galaxy_call(WWPProcess* p, const char* name) {
    CpuContext* c = &p->cpu;
    WWPGalaxyState* st = ensure_galaxy(p);

    // All 4 GalaxyFactory static methods take 0 args (__cdecl, pop return address only -> wwp_ret(c, 0, val))
    if (strstr(name, "CreateInstance")) {
        st->active_instance = st->galaxy_obj_va;
        st->last_error = 0u;
        wwp_ret(c, 0, st->active_instance);
        return true;
    }
    if (strstr(name, "GetInstance")) {
        wwp_ret(c, 0, st->active_instance);
        return true;
    }
    if (strstr(name, "ResetInstance")) {
        st->active_instance = 0u;
        wwp_ret(c, 0, 0u);
        return true;
    }
    if (strstr(name, "GetErrorManager")) {
        wwp_ret(c, 0, st->errmgr_obj_va);
        return true;
    }
    return false;
}

bool wwp_galaxy_com_call(WWPProcess* p, uint32_t va) {
    CpuContext* c = &p->cpu;
    WWPGalaxyState* st = ensure_galaxy(p);
    uint32_t idx = (va - WWP_COM_GALAXY_BASE) / 4u;

    // 1. IGalaxy (__thiscall: ecx = this, stack has explicit args only)
    if (idx < GALAXY_OFF_IERRMGR) {
        switch (idx) {
        case 0: // ~IGalaxy(flags)
            wwp_ret(c, 1, c->ecx);
            return true;
        case 1: // Init(clientID, clientSecret, throwExceptions) -> 3 stack args
            st->last_error = st->error_obj_va;
            st->err_reads = 0u;
            wwp_ret(c, 3, 0u);
            return true;
        case 2: // InitLocal(clientID, clientSecret, path, throwExceptions) -> 4 stack args
            st->last_error = st->error_obj_va;
            wwp_ret(c, 4, 0u);
            return true;
        case 3: // Shutdown() -> 0 stack args
            st->active_instance = 0u;
            wwp_ret(c, 0, 0u);
            return true;
        default:
            // All getters (GetUser, GetFriends, GetStats, GetListenerRegistrar, ProcessData, etc.) take 0 args
            wwp_ret(c, 0, 0u);
            return true;
        }
    }

    // 2. IErrorManager (__thiscall)
    if (idx >= GALAXY_OFF_IERRMGR && idx < GALAXY_OFF_IERROR) {
        uint32_t m = idx - GALAXY_OFF_IERRMGR;
        if (m == 0u) { wwp_ret(c, 1, c->ecx); return true; } // ~IErrorManager
        if (m == 1u) { // GetLastError()
            uint32_t err = (st->last_error && st->err_reads < 2u) ? st->last_error : 0u;
            if (st->last_error) st->err_reads++;
            wwp_ret(c, 0, err);
            return true;
        }
        wwp_ret(c, 0, 0u);
        return true;
    }

    // 3. IError (__thiscall)
    if (idx >= GALAXY_OFF_IERROR) {
        uint32_t m = idx - GALAXY_OFF_IERROR;
        if (m == 0u) { wwp_ret(c, 1, c->ecx); return true; } // ~IError
        if (m == 1u) { wwp_ret(c, 0, st->err_name_va); return true; } // GetName()
        if (m == 2u) { wwp_ret(c, 0, st->err_msg_va); return true; }  // GetMsg()
        if (m == 3u) { wwp_ret(c, 0, 0u); return true; }              // GetType()
        wwp_ret(c, 0, 0u);
        return true;
    }
    return false;
}
