#define _GNU_SOURCE
#include "wwp_images.h"
#include "wwp_runtime.h"
#include <ctype.h>
#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

// Isolated in-process execution engine for statically lifted Landgen.exe.
// Landgen.exe shares ImageBase=0x00400000 with w2.exe and has no relocations,
// so running it inside its own 32 MB guest arena avoids all address collisions
// while routing all file I/O transparently through WWPProcess's VFS.

#define LG_ARENA_SIZE   0x02000000u  // 32 MB
#define LG_CMDLINE_VA   0x00060000u
#define LG_ENV_VA       0x00064000u
#define LG_MODNAME_VA   0x00068000u
#define LG_TEB_VA       0x00050000u
#define LG_STACK_TOP    0x003f0000u
#define LG_HEAP_START   0x00600000u
#define LG_HEAP_LIMIT   0x01f00000u
#define LG_MAX_FILES    64

typedef struct {
    FILE* fp;
    bool is_write;
} LGFileSlot;

typedef struct {
    CpuContext cpu;          // MUST be first (cast from CpuContext* via module_id == 1)
    WWPProcess* parent;
    uint32_t heap_next;
    uint32_t free_blocks[27];
    uint32_t last_error;
    uint32_t exit_code;
    jmp_buf exit_jb;
    LGFileSlot files[LG_MAX_FILES];
    char cwd[512];
} LGProcess;

static unsigned lg_size_bucket(uint32_t total) {
    unsigned b = 0;
    uint32_t cap = 32u;
    while (cap < total && b < 26) { cap <<= 1; b++; }
    return b;
}

static uint32_t lg_heap_alloc(LGProcess* lg, uint32_t bytes, bool zero) {
    if (bytes == 0) bytes = 1;
    uint32_t total = (bytes + 16u + 15u) & ~15u;
    unsigned b = lg_size_bucket(total);
    uint32_t cap = 32u << b;
    uint32_t blk = 0;
    if (lg->free_blocks[b]) {
        blk = lg->free_blocks[b];
        lg->free_blocks[b] = mem_rd32(lg->cpu.mem, blk + 8u);
    } else {
        if (lg->heap_next + cap >= LG_HEAP_LIMIT) return 0;
        blk = lg->heap_next;
        lg->heap_next += cap;
    }
    mem_wr32(lg->cpu.mem, blk + 0u, 0x4C474850u); // 'LGHP'
    mem_wr32(lg->cpu.mem, blk + 4u, bytes);
    mem_wr32(lg->cpu.mem, blk + 8u, b);
    uint32_t ptr = blk + 16u;
    if (zero) memset(lg->cpu.mem + ptr, 0, bytes);
    return ptr;
}

static uint32_t lg_heap_size(LGProcess* lg, uint32_t ptr) {
    if (ptr < LG_HEAP_START + 16u || ptr >= LG_HEAP_LIMIT) return 0;
    uint32_t blk = ptr - 16u;
    if (mem_rd32(lg->cpu.mem, blk) != 0x4C474850u) return 0;
    return mem_rd32(lg->cpu.mem, blk + 4u);
}

static bool lg_heap_free(LGProcess* lg, uint32_t ptr) {
    if (!ptr || ptr < LG_HEAP_START + 16u || ptr >= LG_HEAP_LIMIT) return true;
    uint32_t blk = ptr - 16u;
    if (mem_rd32(lg->cpu.mem, blk) != 0x4C474850u) return true;
    unsigned b = mem_rd32(lg->cpu.mem, blk + 8u);
    if (b >= 27) return true;
    mem_wr32(lg->cpu.mem, blk + 0u, 0x46524545u);
    mem_wr32(lg->cpu.mem, blk + 8u, lg->free_blocks[b]);
    lg->free_blocks[b] = blk;
    return true;
}

static uint32_t lg_heap_realloc(LGProcess* lg, uint32_t ptr, uint32_t bytes, bool zero) {
    if (!ptr) return lg_heap_alloc(lg, bytes, zero);
    uint32_t old_sz = lg_heap_size(lg, ptr);
    uint32_t np = lg_heap_alloc(lg, bytes, zero);
    if (!np) return 0;
    uint32_t copy_n = old_sz < bytes ? old_sz : bytes;
    if (copy_n) memcpy(lg->cpu.mem + np, lg->cpu.mem + ptr, copy_n);
    lg_heap_free(lg, ptr);
    return np;
}

static void lg_mkdir_p(const char* path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* s = tmp + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            mkdir(tmp, 0755);
            *s = '/';
        }
    }
    mkdir(tmp, 0755);
}

bool wwp_load_landgen_image(WWPProcess* p, const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > (long)WWP_LANDGEN_IMAGE_SIZE + 0x10000) { fclose(f); return false; }
    uint8_t* buf = (uint8_t*)calloc(1, WWP_LANDGEN_IMAGE_SIZE);
    if (!buf) { fclose(f); return false; }
    size_t got = fread(buf, 1, (size_t)sz < WWP_LANDGEN_IMAGE_SIZE ? (size_t)sz : WWP_LANDGEN_IMAGE_SIZE, f);
    fclose(f);
    free(p->landgen_image);
    p->landgen_image = buf;
    p->landgen_image_size = (uint32_t)got;
    return got > 0;
}

void wwp_set_landgen_image(WWPProcess* p, const uint8_t* data, uint32_t size) {
    free(p->landgen_image);
    p->landgen_image = (uint8_t*)calloc(1, WWP_LANDGEN_IMAGE_SIZE);
    if (!p->landgen_image) { p->landgen_image_size = 0; return; }
    uint32_t copy_n = size < WWP_LANDGEN_IMAGE_SIZE ? size : WWP_LANDGEN_IMAGE_SIZE;
    memcpy(p->landgen_image, data, copy_n);
    p->landgen_image_size = copy_n;
}

void wwp_landgen_import_call(CpuContext* c, uint32_t slot, const char* dll, const char* name) {
    LGProcess* lg = (LGProcess*)c;
    (void)dll;

    if (!strcmp(name, "ExitProcess") || !strcmp(name, "TerminateProcess")) {
        lg->exit_code = !strcmp(name, "ExitProcess") ? wwp_arg(c, 0) : wwp_arg(c, 1);
        longjmp(lg->exit_jb, 1);
    }
    if (!strcmp(name, "GetLastError")) { wwp_ret(c, 0, lg->last_error); return; }
    if (!strcmp(name, "GetCurrentProcess")) { wwp_ret(c, 0, 0xffffffffu); return; }
    if (!strcmp(name, "GetVersion")) { wwp_ret(c, 0, 0x0a280105u); return; } // WinXP 5.1
    if (!strcmp(name, "GetACP") || !strcmp(name, "GetOEMCP")) { wwp_ret(c, 0, 1252u); return; }
    if (!strcmp(name, "GetCommandLineA")) { wwp_ret(c, 0, LG_CMDLINE_VA); return; }
    if (!strcmp(name, "GetEnvironmentStrings")) { wwp_ret(c, 0, LG_ENV_VA); return; }
    if (!strcmp(name, "GetEnvironmentStringsW")) { wwp_ret(c, 0, LG_ENV_VA + 0x1000u); return; }
    if (!strcmp(name, "FreeEnvironmentStringsA") || !strcmp(name, "FreeEnvironmentStringsW")) {
        wwp_ret(c, 1, 1u); return;
    }
    if (!strcmp(name, "GetModuleHandleA")) {
        uint32_t nm = wwp_arg(c, 0);
        wwp_ret(c, 1, nm == 0u ? WWP_LANDGEN_IMAGE_BASE : 0x70000000u);
        return;
    }
    if (!strcmp(name, "GetModuleFileNameA")) {
        uint32_t dst = wwp_arg(c, 1), sz = wwp_arg(c, 2);
        const char* s = "C:\\WWP\\Landgen.exe";
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", s);
        wwp_ret(c, 3, (uint32_t)strlen(s));
        return;
    }
    if (!strcmp(name, "GetStartupInfoA")) {
        uint32_t lp = wwp_arg(c, 0);
        if (lp) { memset(c->mem + lp, 0, 68); mem_wr32(c->mem, lp, 68u); }
        wwp_ret(c, 1, 0u);
        return;
    }
    if (!strcmp(name, "SetHandleCount")) { wwp_ret(c, 1, wwp_arg(c, 0)); return; }
    if (!strcmp(name, "GetStdHandle")) {
        uint32_t kind = wwp_arg(c, 0);
        if (kind == (uint32_t)-10) wwp_ret(c, 1, 0x10u);
        else if (kind == (uint32_t)-11) wwp_ret(c, 1, 0x11u);
        else if (kind == (uint32_t)-12) wwp_ret(c, 1, 0x12u);
        else wwp_ret(c, 1, UINT32_MAX);
        return;
    }
    if (!strcmp(name, "SetStdHandle")) { wwp_ret(c, 2, 1u); return; }
    if (!strcmp(name, "GetFileType")) {
        uint32_t h = wwp_arg(c, 0);
        wwp_ret(c, 1, (h == 0x10u || h == 0x11u || h == 0x12u) ? 2u : 1u);
        return;
    }
    if (!strcmp(name, "HeapCreate")) { wwp_ret(c, 3, 0x50000001u); return; }
    if (!strcmp(name, "HeapDestroy")) { wwp_ret(c, 1, 1u); return; }
    if (!strcmp(name, "HeapAlloc")) {
        uint32_t flags = wwp_arg(c, 1), bytes = wwp_arg(c, 2);
        wwp_ret(c, 3, lg_heap_alloc(lg, bytes, (flags & 8u) != 0));
        return;
    }
    if (!strcmp(name, "HeapReAlloc")) {
        uint32_t flags = wwp_arg(c, 1), ptr = wwp_arg(c, 2), bytes = wwp_arg(c, 3);
        wwp_ret(c, 4, lg_heap_realloc(lg, ptr, bytes, (flags & 8u) != 0));
        return;
    }
    if (!strcmp(name, "HeapFree")) {
        wwp_ret(c, 3, lg_heap_free(lg, wwp_arg(c, 2)) ? 1u : 0u);
        return;
    }
    if (!strcmp(name, "HeapSize")) {
        wwp_ret(c, 3, lg_heap_size(lg, wwp_arg(c, 2)));
        return;
    }
    if (!strcmp(name, "VirtualAlloc")) {
        uint32_t addr = wwp_arg(c, 0), bytes = wwp_arg(c, 1), flType = wwp_arg(c, 2);
        if (addr && (flType & 0x1000u) && !(flType & 0x2000u)) {
            wwp_ret(c, 4, addr);
            return;
        }
        wwp_ret(c, 4, lg_heap_alloc(lg, bytes ? bytes : 4096u, true));
        return;
    }
    if (!strcmp(name, "VirtualFree")) {
        uint32_t addr = wwp_arg(c, 0), ft = wwp_arg(c, 2);
        if (ft & 0x8000u) lg_heap_free(lg, addr);
        wwp_ret(c, 3, 1u);
        return;
    }
    if (!strcmp(name, "CreateFileA")) {
        uint32_t path_va = wwp_arg(c, 0);
        uint32_t access = wwp_arg(c, 1);
        uint32_t disp = wwp_arg(c, 4);
        const char* raw_path = path_va ? (const char*)(c->mem + path_va) : "";
        char path_buf[1024];
        if (lg->cwd[0] && raw_path[0] && raw_path[1] != ':' && raw_path[0] != '\\' && raw_path[0] != '/') {
            snprintf(path_buf, sizeof(path_buf), "%s/%s", lg->cwd, raw_path);
        } else {
            snprintf(path_buf, sizeof(path_buf), "%s", raw_path);
        }
        bool want_write = (access & 0x40000000u) != 0 || disp == 1u || disp == 2u || disp == 4u || disp == 5u;
        FILE* fp = NULL;
        if (want_write) {
            char hp[1024];
            if (wwp_resolve_path(lg->parent, path_buf, true, hp, sizeof(hp))) {
                char dirp[1024];
                snprintf(dirp, sizeof(dirp), "%s", hp);
                char* sl = strrchr(dirp, '/');
                if (sl) { *sl = '\0'; lg_mkdir_p(dirp); }
                if (disp == 2u || disp == 5u) {
                    fp = fopen(hp, "w+b");
                } else {
                    fp = fopen(hp, "r+b");
                    if (!fp && disp != 3u) fp = fopen(hp, "w+b");
                }
            }
        } else {
            fp = wwp_vfs_open_read(lg->parent, path_buf);
        }
        if (!fp) {
            lg->last_error = 2u;
            wwp_ret(c, 7, UINT32_MAX);
            return;
        }
        int idx = -1;
        for (int i = 1; i < LG_MAX_FILES; i++) {
            if (!lg->files[i].fp) { idx = i; break; }
        }
        if (idx < 0) {
            fclose(fp);
            lg->last_error = 4u;
            wwp_ret(c, 7, UINT32_MAX);
            return;
        }
        lg->files[idx].fp = fp;
        lg->files[idx].is_write = want_write;
        wwp_ret(c, 7, 0x1000u + (uint32_t)idx);
        return;
    }
    if (!strcmp(name, "CloseHandle")) {
        uint32_t h = wwp_arg(c, 0);
        if (h >= 0x1001u && h < 0x1000u + LG_MAX_FILES && lg->files[h - 0x1000u].fp) {
            fclose(lg->files[h - 0x1000u].fp);
            lg->files[h - 0x1000u].fp = NULL;
            lg->files[h - 0x1000u].is_write = false;
        }
        wwp_ret(c, 1, 1u);
        return;
    }
    if (!strcmp(name, "ReadFile")) {
        uint32_t h = wwp_arg(c, 0), buf = wwp_arg(c, 1), n = wwp_arg(c, 2), got_va = wwp_arg(c, 3);
        if (h >= 0x1001u && h < 0x1000u + LG_MAX_FILES && lg->files[h - 0x1000u].fp) {
            size_t got = fread(c->mem + buf, 1, n, lg->files[h - 0x1000u].fp);
            if (got_va) mem_wr32(c->mem, got_va, (uint32_t)got);
            wwp_ret(c, 5, 1u);
            return;
        }
        if (got_va) mem_wr32(c->mem, got_va, 0u);
        wwp_ret(c, 5, 0u);
        return;
    }
    if (!strcmp(name, "WriteFile")) {
        uint32_t h = wwp_arg(c, 0), buf = wwp_arg(c, 1), n = wwp_arg(c, 2), got_va = wwp_arg(c, 3);
        if (h == 0x11u || h == 0x12u) {
            if (got_va) mem_wr32(c->mem, got_va, n);
            wwp_ret(c, 5, 1u);
            return;
        }
        if (h >= 0x1001u && h < 0x1000u + LG_MAX_FILES && lg->files[h - 0x1000u].fp) {
            size_t got = fwrite(c->mem + buf, 1, n, lg->files[h - 0x1000u].fp);
            if (got_va) mem_wr32(c->mem, got_va, (uint32_t)got);
            wwp_ret(c, 5, 1u);
            return;
        }
        if (got_va) mem_wr32(c->mem, got_va, 0u);
        wwp_ret(c, 5, 0u);
        return;
    }
    if (!strcmp(name, "SetFilePointer")) {
        uint32_t h = wwp_arg(c, 0);
        int32_t dist = (int32_t)wwp_arg(c, 1);
        uint32_t hi_va = wwp_arg(c, 2), method = wwp_arg(c, 3);
        if (h >= 0x1001u && h < 0x1000u + LG_MAX_FILES && lg->files[h - 0x1000u].fp) {
            int whence = (method == 1u) ? SEEK_CUR : (method == 2u ? SEEK_END : SEEK_SET);
            fseek(lg->files[h - 0x1000u].fp, (long)dist, whence);
            long pos = ftell(lg->files[h - 0x1000u].fp);
            if (hi_va) mem_wr32(c->mem, hi_va, 0u);
            wwp_ret(c, 4, (uint32_t)pos);
            return;
        }
        wwp_ret(c, 4, UINT32_MAX);
        return;
    }
    if (!strcmp(name, "FlushFileBuffers") || !strcmp(name, "SetEndOfFile")) {
        uint32_t h = wwp_arg(c, 0);
        if (h >= 0x1001u && h < 0x1000u + LG_MAX_FILES && lg->files[h - 0x1000u].fp) {
            fflush(lg->files[h - 0x1000u].fp);
        }
        wwp_ret(c, 1, 1u);
        return;
    }
    if (!strcmp(name, "GetCPInfo")) {
        uint32_t lp = wwp_arg(c, 1);
        if (lp) { memset(c->mem + lp, 0, 20); mem_wr32(c->mem, lp, 1u); c->mem[lp + 4u] = '?'; }
        wwp_ret(c, 2, 1u);
        return;
    }
    if (!strcmp(name, "MultiByteToWideChar")) {
        uint32_t src = wwp_arg(c, 2), dst = wwp_arg(c, 4);
        int32_t slen = (int32_t)wwp_arg(c, 3), dlen = (int32_t)wwp_arg(c, 5);
        if (slen < 0) slen = (int32_t)strlen((const char*)(c->mem + src)) + 1;
        if (dlen == 0) { wwp_ret(c, 6, (uint32_t)slen); return; }
        int32_t n = slen < dlen ? slen : dlen;
        for (int32_t i = 0; i < n; i++) mem_wr16(c->mem, dst + (uint32_t)i * 2u, c->mem[src + (uint32_t)i]);
        wwp_ret(c, 6, (uint32_t)n);
        return;
    }
    if (!strcmp(name, "WideCharToMultiByte")) {
        uint32_t src = wwp_arg(c, 2), dst = wwp_arg(c, 4);
        int32_t slen = (int32_t)wwp_arg(c, 3), dlen = (int32_t)wwp_arg(c, 5);
        if (slen < 0) {
            slen = 0;
            while (mem_rd16(c->mem, src + (uint32_t)slen * 2u)) slen++;
            slen++;
        }
        if (dlen == 0) { wwp_ret(c, 8, (uint32_t)slen); return; }
        int32_t n = slen < dlen ? slen : dlen;
        for (int32_t i = 0; i < n; i++) c->mem[dst + (uint32_t)i] = (uint8_t)(mem_rd16(c->mem, src + (uint32_t)i * 2u) & 0xffu);
        wwp_ret(c, 8, (uint32_t)n);
        return;
    }
    if (!strcmp(name, "GetStringTypeA") || !strcmp(name, "GetStringTypeW")) {
        bool w = !strcmp(name, "GetStringTypeW");
        uint32_t src = wwp_arg(c, w ? 1 : 2), dst = wwp_arg(c, w ? 3 : 4);
        int32_t len = (int32_t)wwp_arg(c, w ? 2 : 3);
        if (len < 0) len = w ? 1 : (int32_t)strlen((const char*)(c->mem + src)) + 1;
        for (int32_t i = 0; i < len; i++) {
            unsigned ch = w ? mem_rd16(c->mem, src + (uint32_t)i * 2u) : c->mem[src + (uint32_t)i];
            uint16_t t = 0;
            if (isupper(ch)) t |= 0x0001u | 0x0100u;
            if (islower(ch)) t |= 0x0002u | 0x0100u;
            if (isdigit(ch)) t |= 0x0004u;
            if (isspace(ch)) t |= 0x0008u;
            if (ispunct(ch)) t |= 0x0010u;
            if (iscntrl(ch)) t |= 0x0020u;
            if (ch == ' ' || ch == '\t') t |= 0x0040u;
            if (isxdigit(ch)) t |= 0x0080u;
            mem_wr16(c->mem, dst + (uint32_t)i * 2u, t);
        }
        wwp_ret(c, w ? 4 : 5, 1u);
        return;
    }
    if (!strcmp(name, "LCMapStringA") || !strcmp(name, "LCMapStringW")) {
        bool w = !strcmp(name, "LCMapStringW");
        uint32_t flags = wwp_arg(c, 1), src = wwp_arg(c, 2), dst = wwp_arg(c, 4);
        int32_t slen = (int32_t)wwp_arg(c, 3), dlen = (int32_t)wwp_arg(c, 5);
        if (slen < 0) slen = w ? 1 : (int32_t)strlen((const char*)(c->mem + src)) + 1;
        if (dlen == 0) { wwp_ret(c, 6, (uint32_t)slen); return; }
        int32_t n = slen < dlen ? slen : dlen;
        for (int32_t i = 0; i < n; i++) {
            unsigned ch = w ? mem_rd16(c->mem, src + (uint32_t)i * 2u) : c->mem[src + (uint32_t)i];
            if (flags & 0x100u) ch = (unsigned)tolower((int)ch);
            else if (flags & 0x200u) ch = (unsigned)toupper((int)ch);
            if (w) mem_wr16(c->mem, dst + (uint32_t)i * 2u, (uint16_t)ch);
            else c->mem[dst + (uint32_t)i] = (uint8_t)ch;
        }
        wwp_ret(c, 6, (uint32_t)n);
        return;
    }
    if (!strcmp(name, "LoadLibraryA")) { wwp_ret(c, 1, 0x70000000u); return; }
    if (!strcmp(name, "GetProcAddress")) { wwp_ret(c, 2, 0u); return; }
    if (!strcmp(name, "UnhandledExceptionFilter")) { wwp_ret(c, 1, 0u); return; }
    if (!strcmp(name, "RtlUnwind")) { wwp_ret(c, 4, 0u); return; }

    char msg[256];
    snprintf(msg, sizeof(msg), "unhandled Landgen.exe import %s (slot 0x%08x)", name, slot);
    recomp_unimplemented(c, slot, msg);
}

int wwp_run_landgen(WWPProcess* p, const char* cmdline, const char* cwd) {
    if (!p || !p->landgen_image || p->landgen_image_size == 0) {
        fprintf(stderr, "[WWP Landgen] ERROR: landgen image not loaded!\n");
        return -1;
    }
    uint8_t* arena = (uint8_t*)calloc(1, LG_ARENA_SIZE);
    if (!arena) return -1;

    memcpy(arena + WWP_LANDGEN_IMAGE_BASE, p->landgen_image, p->landgen_image_size);

    LGProcess lg;
    memset(&lg, 0, sizeof(lg));
    lg.cpu.mem = arena;
    lg.cpu.esp = LG_STACK_TOP;
    lg.cpu.ebp = LG_STACK_TOP;
    lg.cpu.fpu_cw = 0x027fu;
    lg.cpu.mxcsr = 0x1f80u;
    lg.cpu.fs0 = UINT32_MAX;
    lg.cpu.teb_self = LG_TEB_VA;
    lg.cpu.module_id = 1u;
    lg.parent = p;
    lg.heap_next = LG_HEAP_START;
    if (cwd && cwd[0]) {
        // Normalize C:\WWP prefix away so relative paths stay clean
        const char* r = cwd;
        if (!strncasecmp(r, "C:\\WWP\\", 7) || !strncasecmp(r, "C:/WWP/", 7)) r += 7;
        else if (!strcasecmp(r, "C:\\WWP") || !strcasecmp(r, "C:/WWP")) r = "";
        snprintf(lg.cwd, sizeof(lg.cwd), "%s", r);
    }

    mem_wr32(arena, LG_TEB_VA + 0x00u, UINT32_MAX);
    mem_wr32(arena, LG_TEB_VA + 0x04u, LG_STACK_TOP);
    mem_wr32(arena, LG_TEB_VA + 0x08u, 0x00100000u);
    mem_wr32(arena, LG_TEB_VA + 0x18u, LG_TEB_VA);

    snprintf((char*)(arena + LG_CMDLINE_VA), 2048, "%s", cmdline ? cmdline : "landgen.exe");
    arena[LG_ENV_VA] = 0;
    arena[LG_ENV_VA + 1] = 0;
    arena[LG_ENV_VA + 0x1000] = 0;
    arena[LG_ENV_VA + 0x1001] = 0;

    fprintf(stderr, "[WWP Landgen] Running in-process: %s\n", (char*)(arena + LG_CMDLINE_VA));
    if (setjmp(lg.exit_jb) == 0) {
        push32(&lg.cpu, 0xdead1a9du);
        recomp_dispatch(&lg.cpu, WWP_LANDGEN_ENTRY);
    }

    for (int i = 0; i < LG_MAX_FILES; i++) {
        if (lg.files[i].fp) fclose(lg.files[i].fp);
    }
    free(arena);
    p->landgen_runs++;
    fprintf(stderr, "[WWP Landgen] Finished (exit=%u, total_runs=%u)\n", lg.exit_code, p->landgen_runs);
    return (int)lg.exit_code;
}
