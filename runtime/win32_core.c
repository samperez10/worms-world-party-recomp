#define _GNU_SOURCE
#include "wwp_runtime.h"
#include "wwp_images.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint32_t monotonic_ms(void) {
    return (uint32_t)(monotonic_us() / 1000ull);
}

uint64_t wwp_now_us(WWPProcess* p) {
    uint64_t elapsed = monotonic_us() - p->boot_us;
#ifdef WWP_ANDROID_APP
    if (elapsed >= p->paused_us) elapsed -= p->paused_us;
    else elapsed = 0ull;
    return elapsed;
#else
    return elapsed + p->time_offset_ms * 1000ull;
#endif
}

uint32_t wwp_now_ms(WWPProcess* p) {
#ifdef WWP_ANDROID_APP
    return (uint32_t)(wwp_now_us(p) / 1000ull);
#else
    return (monotonic_ms() - p->boot_ms) + (uint32_t)p->time_offset_ms;
#endif
}

// ---------------- Heap Allocator (32-byte header with size + power-of-2 freelist) ----------------
static unsigned size_bucket(uint32_t total) {
    unsigned b = 0;
    uint32_t cap = 32u;
    while (cap < total && b < 26) { cap <<= 1; b++; }
    return b;
}

uint32_t wwp_heap_alloc(WWPProcess* p, uint32_t bytes, bool zero) {
    if (bytes == 0) bytes = 1;
    uint32_t total = (bytes + 16u + 15u) & ~15u;
    unsigned b = size_bucket(total);
    uint32_t cap = 32u << b;
    uint32_t blk = 0;
    if (p->free_blocks[b]) {
        blk = p->free_blocks[b];
        p->free_blocks[b] = mem_rd32(p->cpu.mem, blk + 8u);
    } else {
        if (p->heap_next + cap >= WWP_HEAP_LIMIT) return 0;
        blk = p->heap_next;
        p->heap_next += cap;
    }
    mem_wr32(p->cpu.mem, blk + 0u, 0x57414850u); // 'WAHP'
    mem_wr32(p->cpu.mem, blk + 4u, bytes);
    mem_wr32(p->cpu.mem, blk + 8u, b);
    uint32_t ptr = blk + 16u;
    if (zero) memset(p->cpu.mem + ptr, 0, bytes);
    return ptr;
}

uint32_t wwp_heap_size(WWPProcess* p, uint32_t ptr) {
    if (ptr < WWP_HEAP_START + 16u || ptr >= WWP_HEAP_LIMIT) return 0;
    uint32_t blk = ptr - 16u;
    if (mem_rd32(p->cpu.mem, blk) != 0x57414850u) return 0;
    return mem_rd32(p->cpu.mem, blk + 4u);
}

bool wwp_heap_free(WWPProcess* p, uint32_t ptr) {
    if (!ptr) return true;
    if (ptr < WWP_HEAP_START + 16u || ptr >= WWP_HEAP_LIMIT) return true;
    uint32_t blk = ptr - 16u;
    if (mem_rd32(p->cpu.mem, blk) != 0x57414850u) return true;
    unsigned b = mem_rd32(p->cpu.mem, blk + 8u);
    if (b >= 27) return true;
    mem_wr32(p->cpu.mem, blk + 0u, 0x46524545u); // 'FREE'
    mem_wr32(p->cpu.mem, blk + 8u, p->free_blocks[b]);
    p->free_blocks[b] = blk;
    return true;
}

uint32_t wwp_heap_realloc(WWPProcess* p, uint32_t ptr, uint32_t bytes, bool zero) {
    if (!ptr) return wwp_heap_alloc(p, bytes, zero);
    uint32_t old_sz = wwp_heap_size(p, ptr);
    uint32_t np = wwp_heap_alloc(p, bytes, zero);
    if (!np) return 0;
    uint32_t copy_sz = old_sz < bytes ? old_sz : bytes;
    if (copy_sz) memcpy(p->cpu.mem + np, p->cpu.mem + ptr, copy_sz);
    wwp_heap_free(p, ptr);
    return np;
}

// ---------------- Dynamic GetProcAddress Thunk Table ----------------
uint32_t wwp_register_thunk(WWPProcess* p, const char* dll, const char* name) {
    for (uint32_t i = 0; i < p->thunk_count; i++) {
        if (!strcasecmp(p->thunks[i].dll, dll) && !strcmp(p->thunks[i].name, name)) {
            return WWP_THUNK_BASE + i * 4u;
        }
    }
    if (p->thunk_count >= WWP_MAX_THUNKS) return 0;
    uint32_t idx = p->thunk_count++;
    snprintf(p->thunks[idx].dll, sizeof(p->thunks[idx].dll), "%s", dll);
    snprintf(p->thunks[idx].name, sizeof(p->thunks[idx].name), "%s", name);
    return WWP_THUNK_BASE + idx * 4u;
}

// ---------------- Case-Insensitive VFS & Writable Overlay ----------------
static void mkdir_p(const char* path) {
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

static bool resolve_ci_under(const char* root, const char* rel, char* out, size_t cap) {
    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", root);
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", rel);
    char* saveptr = NULL;
    char* seg = strtok_r(copy, "/", &saveptr);
    while (seg) {
        if (strcmp(seg, ".") == 0 || seg[0] == '\0') {
            seg = strtok_r(NULL, "/", &saveptr);
            continue;
        }
        char direct[1024];
        snprintf(direct, sizeof(direct), "%s/%s", cur, seg);
        struct stat st;
        if (stat(direct, &st) == 0) {
            snprintf(cur, sizeof(cur), "%s", direct);
        } else {
            DIR* d = opendir(cur);
            if (!d) return false;
            bool found = false;
            struct dirent* de;
            while ((de = readdir(d)) != NULL) {
                if (strcasecmp(de->d_name, seg) == 0) {
                    snprintf(direct, sizeof(direct), "%s/%s", cur, de->d_name);
                    snprintf(cur, sizeof(cur), "%s", direct);
                    found = true;
                    break;
                }
            }
            closedir(d);
            if (!found) return false;
        }
        seg = strtok_r(NULL, "/", &saveptr);
    }
    snprintf(out, cap, "%s", cur);
    return true;
}

void wwp_normalize_win_path(WWPProcess* p, const char* win_path, char* out_rel, size_t cap) {
    char tmp[1024];
    size_t n = 0;
    if (win_path) {
        for (const char* s = win_path; *s && n + 1 < sizeof(tmp); s++) {
            tmp[n++] = (*s == '\\') ? '/' : *s;
        }
    }
    tmp[n] = '\0';

    char combined[1024];
    const char* raw_r = tmp;
    bool is_abs = false;
    if (strncasecmp(raw_r, "c:/wwp", 6) == 0 && (raw_r[6] == '\0' || raw_r[6] == '/')) {
        raw_r += 6; is_abs = true;
    } else if (strncasecmp(raw_r, "c:/w2", 5) == 0 && (raw_r[5] == '\0' || raw_r[5] == '/')) {
        raw_r += 5; is_abs = true;
    } else if (raw_r[0] && raw_r[1] == ':') {
        raw_r += 2; is_abs = true;
    } else if (raw_r[0] == '/') {
        is_abs = true;
    }

    if (!is_abs && p && p->cur_dir[0]) {
        char cd[512];
        size_t cn = 0;
        for (const char* s = p->cur_dir; *s && cn + 1 < sizeof(cd); s++) {
            cd[cn++] = (*s == '\\') ? '/' : *s;
        }
        cd[cn] = '\0';
        const char* cr = cd;
        if (strncasecmp(cr, "c:/wwp", 6) == 0 && (cr[6] == '\0' || cr[6] == '/')) cr += 6;
        else if (strncasecmp(cr, "c:/w2", 5) == 0 && (cr[5] == '\0' || cr[5] == '/')) cr += 5;
        else if (cr[0] && cr[1] == ':') cr += 2;
        while (*cr == '/') cr++;
        if (cr[0]) {
            snprintf(combined, sizeof(combined), "%s/%s", cr, raw_r);
            raw_r = combined;
        }
    }
    while (*raw_r == '/') raw_r++;

    char norm_copy[1024];
    snprintf(norm_copy, sizeof(norm_copy), "%s", raw_r);
    char* segs[64];
    int depth = 0;
    char* saveptr = NULL;
    for (char* seg = strtok_r(norm_copy, "/", &saveptr); seg; seg = strtok_r(NULL, "/", &saveptr)) {
        if (seg[0] == '\0' || strcmp(seg, ".") == 0) continue;
        if (strcmp(seg, "..") == 0) { if (depth > 0) depth--; continue; }
        if (depth < 64) segs[depth++] = seg;
    }
    size_t np = 0;
    for (int i = 0; i < depth; i++) {
        if (i > 0 && np + 1 < cap) out_rel[np++] = '/';
        size_t sl = strlen(segs[i]);
        if (np + sl >= cap) sl = cap > np + 1 ? cap - np - 1 : 0;
        if (sl) { memcpy(out_rel + np, segs[i], sl); np += sl; }
    }
    if (cap > 0) out_rel[np < cap ? np : cap - 1] = '\0';
}

static bool wwp_set_cur_dir(WWPProcess* p, const char* win_dir) {
    if (!win_dir || !win_dir[0]) { p->last_error = 3u; return false; }
    char rel[1024];
    wwp_normalize_win_path(p, win_dir, rel, sizeof(rel));
    if (rel[0]) {
        char abs_check[1024];
        snprintf(abs_check, sizeof(abs_check), "C:\\WWP\\%s", rel);
        bool is_dir = false;
        if (!wwp_vfs_stat(p, abs_check, &is_dir, NULL) || !is_dir) {
            p->last_error = 3u; // ERROR_PATH_NOT_FOUND
            return false;
        }
        char win_rel[512];
        size_t i = 0;
        for (; rel[i] && i + 1 < sizeof(win_rel); i++) win_rel[i] = (rel[i] == '/') ? '\\' : rel[i];
        win_rel[i] = '\0';
        snprintf(p->cur_dir, sizeof(p->cur_dir), "C:\\WWP\\%s", win_rel);
    } else {
        snprintf(p->cur_dir, sizeof(p->cur_dir), "C:\\WWP");
    }
    return true;
}

bool wwp_resolve_path(WWPProcess* p, const char* win_path, bool for_write, char* out, size_t cap) {
    if (!win_path || !win_path[0]) return false;
    char norm_rel[1024];
    wwp_normalize_win_path(p, win_path, norm_rel, sizeof(norm_rel));
    const char* r = norm_rel;

    if (p->save_dir && p->save_dir[0]) {
        char candidate[1024];
        if (!for_write && resolve_ci_under(p->save_dir, r, candidate, sizeof(candidate))) {
            snprintf(out, cap, "%s", candidate);
            return true;
        }
        if (for_write) {
            // Walk segments case-insensitively under save_dir so "Data/land.dat" and "data/land.dat"
            // NEVER create duplicate sibling directories on case-sensitive Linux/Android filesystems!
            char cur[1024];
            snprintf(cur, sizeof(cur), "%s", p->save_dir);
            mkdir_p(cur);
            char wcopy[1024];
            snprintf(wcopy, sizeof(wcopy), "%s", r);
            char* wsave = NULL;
            char* seg = strtok_r(wcopy, "/", &wsave);
            while (seg) {
                char* next_seg = strtok_r(NULL, "/", &wsave);
                char direct[1024];
                snprintf(direct, sizeof(direct), "%s/%s", cur, seg);
                struct stat st;
                if (stat(direct, &st) == 0) {
                    snprintf(cur, sizeof(cur), "%s", direct);
                } else {
                    bool matched = false;
                    DIR* d = opendir(cur);
                    if (d) {
                        struct dirent* de;
                        while ((de = readdir(d)) != NULL) {
                            if (strcasecmp(de->d_name, seg) == 0) {
                                snprintf(direct, sizeof(direct), "%s/%s", cur, de->d_name);
                                snprintf(cur, sizeof(cur), "%s", direct);
                                matched = true;
                                break;
                            }
                        }
                        closedir(d);
                    }
                    if (!matched) {
                        snprintf(cur, sizeof(cur), "%s", direct);
                        if (next_seg) mkdir_p(cur);
                    }
                }
                seg = next_seg;
            }
            snprintf(out, cap, "%s", cur);
            return true;
        }
    }
    if (p->game_dir && p->game_dir[0]) {
        if (resolve_ci_under(p->game_dir, r, out, cap)) return true;
        snprintf(out, cap, "%s/%s", p->game_dir, r);
        if (for_write) {
            char dir[1024];
            snprintf(dir, sizeof(dir), "%s", out);
            char* slash = strrchr(dir, '/');
            if (slash) { *slash = '\0'; mkdir_p(dir); }
        }
        return false;
    }
    return false;
}

// ---------------- PE .rsrc Resource Tree Reader ----------------
static bool rsrc_name_matches(const uint8_t* mem, uint32_t rsrc_base, uint32_t name_field,
                              uint32_t want_id, const char* want_name) {
    if (want_name) {
        if (!(name_field & 0x80000000u)) return false;
        uint32_t va = rsrc_base + (name_field & 0x7fffffffu);
        uint16_t len = mem_rd16(mem, va);
        if (strlen(want_name) != len) return false;
        for (uint16_t i = 0; i < len; i++) {
            char ch = (char)(mem_rd16(mem, va + 2u + i * 2u) & 0xffu);
            if (tolower((unsigned char)ch) != tolower((unsigned char)want_name[i])) return false;
        }
        return true;
    }
    return !(name_field & 0x80000000u) && name_field == want_id;
}

static bool rsrc_find_entry(const uint8_t* mem, uint32_t rsrc_base, uint32_t dir_va,
                            uint32_t want_id, const char* want_name,
                            bool first_any, uint32_t* out_offset) {
    uint16_t n_named = mem_rd16(mem, dir_va + 12u);
    uint16_t n_id = mem_rd16(mem, dir_va + 14u);
    uint32_t total = (uint32_t)n_named + (uint32_t)n_id;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t e_va = dir_va + 16u + i * 8u;
        uint32_t name_field = mem_rd32(mem, e_va);
        uint32_t off_field = mem_rd32(mem, e_va + 4u);
        if (first_any || rsrc_name_matches(mem, rsrc_base, name_field, want_id, want_name)) {
            *out_offset = off_field;
            return true;
        }
    }
    return false;
}

bool wwp_find_resource(WWPProcess* p, uint32_t type_id, const char* type_name,
                      uint32_t res_id, const char* res_name,
                      uint32_t* out_data_va, uint32_t* out_size) {
    const uint8_t* mem = p->cpu.mem;
    uint32_t base = WWP_EXE_IMAGE_BASE;
    uint32_t pe_off = mem_rd32(mem, base + 0x3cu);
    uint32_t rsrc_rva = mem_rd32(mem, base + pe_off + 0x88u); // DataDirectory[2] = RESOURCE
    if (!rsrc_rva) return false;
    uint32_t rsrc_base = base + rsrc_rva;

    uint32_t lvl1 = 0, lvl2 = 0, lvl3 = 0;
    if (!rsrc_find_entry(mem, rsrc_base, rsrc_base, type_id, type_name, false, &lvl1)) return false;
    if (!(lvl1 & 0x80000000u)) return false;
    if (!rsrc_find_entry(mem, rsrc_base, rsrc_base + (lvl1 & 0x7fffffffu), res_id, res_name, false, &lvl2)) return false;
    if (!(lvl2 & 0x80000000u)) return false;
    if (!rsrc_find_entry(mem, rsrc_base, rsrc_base + (lvl2 & 0x7fffffffu), 0, NULL, true, &lvl3)) return false;
    if (lvl3 & 0x80000000u) return false;
    uint32_t data_entry = rsrc_base + lvl3;
    uint32_t data_rva = mem_rd32(mem, data_entry + 0u);
    uint32_t data_sz = mem_rd32(mem, data_entry + 4u);
    if (out_data_va) *out_data_va = base + data_rva;
    if (out_size) *out_size = data_sz;
    return true;
}

// ---------------- Virtual Registry (Pre-seeded with WA 3.8.1 OpenGL 32-bit Software Palette) ----------------
static void reg_set_dword(WWPProcess* p, const char* key, const char* name, uint32_t val) {
    for (int i = 0; i < WWP_MAX_REG_ENTRIES; i++) {
        if (p->reg_entries[i].used && !strcasecmp(p->reg_entries[i].key, key) && !strcasecmp(p->reg_entries[i].name, name)) {
            p->reg_entries[i].type = 4;
            p->reg_entries[i].dword_val = val;
            return;
        }
    }
    for (int i = 0; i < WWP_MAX_REG_ENTRIES; i++) {
        if (!p->reg_entries[i].used) {
            p->reg_entries[i].used = true;
            snprintf(p->reg_entries[i].key, sizeof(p->reg_entries[i].key), "%s", key);
            snprintf(p->reg_entries[i].name, sizeof(p->reg_entries[i].name), "%s", name);
            p->reg_entries[i].type = 4;
            p->reg_entries[i].dword_val = val;
            return;
        }
    }
}

static void reg_set_sz(WWPProcess* p, const char* key, const char* name, const char* val) {
    for (int i = 0; i < WWP_MAX_REG_ENTRIES; i++) {
        if (p->reg_entries[i].used && !strcasecmp(p->reg_entries[i].key, key) && !strcasecmp(p->reg_entries[i].name, name)) {
            p->reg_entries[i].type = 1;
            snprintf((char*)p->reg_entries[i].data, sizeof(p->reg_entries[i].data), "%s", val);
            p->reg_entries[i].data_len = (uint32_t)strlen(val) + 1u;
            return;
        }
    }
    for (int i = 0; i < WWP_MAX_REG_ENTRIES; i++) {
        if (!p->reg_entries[i].used) {
            p->reg_entries[i].used = true;
            snprintf(p->reg_entries[i].key, sizeof(p->reg_entries[i].key), "%s", key);
            snprintf(p->reg_entries[i].name, sizeof(p->reg_entries[i].name), "%s", name);
            p->reg_entries[i].type = 1;
            snprintf((char*)p->reg_entries[i].data, sizeof(p->reg_entries[i].data), "%s", val);
            p->reg_entries[i].data_len = (uint32_t)strlen(val) + 1u;
            return;
        }
    }
}

static WWPRegEntry* reg_find(WWPProcess* p, const char* key, const char* name) {
    for (int i = 0; i < WWP_MAX_REG_ENTRIES; i++) {
        if (p->reg_entries[i].used && !strcasecmp(p->reg_entries[i].key, key) && !strcasecmp(p->reg_entries[i].name, name)) {
            return &p->reg_entries[i];
        }
    }
    return NULL;
}

static void wwp_registry_save(WWPProcess* p) {
    if (!p->save_dir || !p->save_dir[0]) return;
    mkdir_p(p->save_dir);
    char path[1024];
    snprintf(path, sizeof(path), "%s/wwp_registry.ini", p->save_dir);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    for (int i = 0; i < WWP_MAX_REG_ENTRIES; i++) {
        WWPRegEntry* e = &p->reg_entries[i];
        if (!e->used) continue;
        if (e->type == 4u) {
            fprintf(f, "D|%s|%s|%u\n", e->key, e->name, e->dword_val);
        } else if (e->type == 1u) {
            fprintf(f, "S|%s|%s|%s\n", e->key, e->name, (const char*)e->data);
        } else {
            fprintf(f, "B|%s|%s|", e->key, e->name);
            for (uint32_t j = 0; j < e->data_len; j++) fprintf(f, "%02x", e->data[j]);
            fprintf(f, "\n");
        }
    }
    fclose(f);
}

static void wwp_registry_load(WWPProcess* p) {
    if (!p->save_dir || !p->save_dir[0]) return;
    char path[1024];
    snprintf(path, sizeof(path), "%s/wwp_registry.ini", p->save_dir);
    FILE* f = fopen(path, "rb");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        char* p1 = strchr(line, '|'); if (!p1) continue; *p1++ = '\0';
        char* p2 = strchr(p1, '|'); if (!p2) continue; *p2++ = '\0';
        char* p3 = strchr(p2, '|'); if (!p3) continue; *p3++ = '\0';
        if (line[0] == 'D') {
            reg_set_dword(p, p1, p2, (uint32_t)strtoul(p3, NULL, 10));
        } else if (line[0] == 'S') {
            reg_set_sz(p, p1, p2, p3);
        } else if (line[0] == 'B') {
            for (int i = 0; i < WWP_MAX_REG_ENTRIES; i++) {
                if (!p->reg_entries[i].used || (!strcasecmp(p->reg_entries[i].key, p1) && !strcasecmp(p->reg_entries[i].name, p2))) {
                    WWPRegEntry* e = &p->reg_entries[i];
                    e->used = true;
                    snprintf(e->key, sizeof(e->key), "%s", p1);
                    snprintf(e->name, sizeof(e->name), "%s", p2);
                    e->type = 3u;
                    uint32_t blen = (uint32_t)strlen(p3) / 2u;
                    if (blen > sizeof(e->data)) blen = sizeof(e->data);
                    for (uint32_t j = 0; j < blen; j++) {
                        unsigned v = 0; sscanf(p3 + j * 2u, "%2x", &v);
                        e->data[j] = (uint8_t)v;
                    }
                    e->data_len = blen;
                    break;
                }
            }
        }
    }
    fclose(f);
}

static void seed_default_registry(WWPProcess* p) {
    const char* root = "Software\\Team17DigitalLTD\\WormsWorldParty";
    const char* opt = "Software\\Team17DigitalLTD\\WormsWorldParty\\Options";
    wwp_registry_load(p);
    reg_set_sz(p, root, "PATH", "C:\\WWP");
    reg_set_sz(p, root, "CD", "C:\\WWP");
    reg_set_sz(p, "Software\\Team17DigitalLTD", "PATH", "C:\\WWP");
    reg_set_dword(p, opt, "WindowedMode", 0u);
    reg_set_dword(p, opt, "DisplayDepth", 32u);
    reg_set_dword(p, opt, "SkipIntro", 1u);
}

static void patch_pe_iat_thunks(WWPProcess* p) {
    uint8_t* mem = p->cpu.mem;
    uint32_t base = WWP_EXE_IMAGE_BASE;
    if (mem_rd16(mem, base) != 0x5a4du) return; // 'MZ' guard for unit tests without image.bin
    uint32_t pe_off = mem_rd32(mem, base + 0x3cu);
    uint32_t imp_rva = mem_rd32(mem, base + pe_off + 0x80u); // DataDirectory[1] = IMPORT
    if (!imp_rva) return;
    for (uint32_t desc = base + imp_rva;; desc += 20u) {
        uint32_t oft = mem_rd32(mem, desc + 0u);
        uint32_t name_rva = mem_rd32(mem, desc + 12u);
        uint32_t ft = mem_rd32(mem, desc + 16u);
        if (!name_rva && !ft) break;
        const char* dll = (const char*)(mem + base + name_rva);
        uint32_t src_va = base + (oft ? oft : ft);
        uint32_t iat_va = base + ft;
        for (uint32_t i = 0;; i++) {
            uint32_t ent = mem_rd32(mem, src_va + i * 4u);
            if (!ent) break;
            char pname[128];
            if (ent & 0x80000000u) {
                snprintf(pname, sizeof(pname), "ord_%u", ent & 0xffffu);
            } else {
                snprintf(pname, sizeof(pname), "%s", (const char*)(mem + base + ent + 2u));
            }
            uint32_t thunk = wwp_register_thunk(p, dll, pname);
            if (thunk) mem_wr32(mem, iat_va + i * 4u, thunk);
        }
    }
}

// ---------------- Process Init & Teardown ----------------
void wwp_process_init(WWPProcess* p, uint8_t* arena, const char* game_dir, const char* save_dir) {
    memset(p, 0, sizeof(*p));
    p->cpu.mem = arena;
    p->cpu.esp = WWP_STACK_TOP;
    p->cpu.mxcsr = 0x1f80u;
    p->cpu.fpu_cw = 0x037fu;
    p->cpu.fpu_tags = 0xffffu;
    p->cpu.fs0 = UINT32_MAX;
    p->cpu.teb_self = WWP_TEB_VA;
    p->cpu.eflags = 2u;
    p->cpu.module_id = 0u;
    p->game_dir = game_dir;
    p->save_dir = save_dir;
    snprintf(p->cur_dir, sizeof(p->cur_dir), "C:\\WWP");
    p->heap_next = WWP_HEAP_START;
    p->boot_us = monotonic_us();
    p->boot_ms = (uint32_t)(p->boot_us / 1000ull);
    p->next_hwnd = 0x00010000u;
    p->fb_width = 1280u;
    p->fb_height = 720u;
    p->fb_rgba = (uint32_t*)calloc(1280u * 720u, sizeof(uint32_t));
    p->hide_cursor = true;

    // Seed synthetic TEB, command line, and environment block
    mem_wr32(arena, WWP_TEB_VA + 0x00u, UINT32_MAX);
    mem_wr32(arena, WWP_TEB_VA + 0x04u, WWP_STACK_TOP);
    mem_wr32(arena, WWP_TEB_VA + 0x08u, 0x00080000u);
    mem_wr32(arena, WWP_TEB_VA + 0x18u, WWP_TEB_VA);
    mem_wr32(arena, WWP_TEB_VA + 0x20u, 0x1000u); // PID
    mem_wr32(arena, WWP_TEB_VA + 0x24u, 0x1004u); // TID
    strcpy((char*)(arena + WWP_CMDLINE_VA), "\"C:\\WWP\\w2.exe\"");
    const char* env = "PATH=C:\\WWP\0TEMP=C:\\WWP\\User\0TMP=C:\\WWP\\User\0WINDIR=C:\\WINDOWS\0";
    memcpy(arena + WWP_ENV_VA, env, 65);
    arena[WWP_ENV_VA + 65] = 0;

    patch_pe_iat_thunks(p);
    seed_default_registry(p);
    wwp_vfs_seed_defaults(p);
    wwp_gdi_init(p);
    wwp_ui_init(p);
}

void wwp_set_resolution(WWPProcess* p, uint32_t w, uint32_t h) {
    if (!p || w < 640 || h < 480 || w > 2560 || h > 1600) return;
    const char* opt = "Software\\Team17DigitalLTD\\WormsWorldParty\\Options";
    reg_set_dword(p, opt, "DisplayXSize", w);
    reg_set_dword(p, opt, "DisplayYSize", h);
    wwp_registry_save(p);
}

void wwp_process_destroy(WWPProcess* p) {
    wwp_d3d9_destroy(p);
    wwp_gdiplus_destroy(p);
    wwp_galaxy_destroy(p);
    wwp_net_destroy(p);
    wwp_audio_destroy(p);
    wwp_leadtools_destroy();
    wwp_registry_save(p);
    wwp_vfs_destroy(p);
    free(p->landgen_image); p->landgen_image = NULL; p->landgen_image_size = 0;
    for (int i = 0; i < WWP_MAX_FILES; i++) {
        if (p->files[i].fp) { fclose(p->files[i].fp); p->files[i].fp = NULL; }
    }
    for (int i = 0; i < WWP_MAX_FINDS; i++) {
        if (p->finds[i].active) {
            for (uint32_t j = 0; j < p->finds[i].count; j++) free(p->finds[i].entries[j]);
            free(p->finds[i].entries);
            free(p->finds[i].is_dirs);
            free(p->finds[i].sizes);
            p->finds[i].active = false;
        }
    }
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        free(p->windows[i].lb_items);
        p->windows[i].lb_items = NULL;
    }
    for (int i = 0; i < WWP_MAX_GDI_OBJS; i++) {
        free(p->gdi_objs[i].host_pixels);
        p->gdi_objs[i].host_pixels = NULL;
    }
    free(p->fb_rgba); p->fb_rgba = NULL;
}

// ---------------- ADVAPI32.dll ----------------
static const char* reg_root_prefix(uint32_t hkey) {
    if (hkey == 0x80000001u || hkey == 0x80000002u || hkey == 0x80000000u) return "";
    return NULL;
}

static void reg_join(WWPProcess* p, uint32_t hkey, const char* sub, char* out, size_t cap) {
    const char* base = reg_root_prefix(hkey);
    if (!base && hkey >= 0x5000u && hkey < 0x5000u + WWP_MAX_REG_HANDLES && p->reg_handles[hkey - 0x5000u].used) {
        base = p->reg_handles[hkey - 0x5000u].path;
    }
    if (!base) base = "";
    if (base[0] && sub && sub[0]) snprintf(out, cap, "%s\\%s", base, sub);
    else if (sub && sub[0]) snprintf(out, cap, "%s", sub);
    else snprintf(out, cap, "%s", base);
}

static uint32_t reg_alloc_handle(WWPProcess* p, const char* full_path) {
    for (int i = 0; i < WWP_MAX_REG_HANDLES; i++) {
        if (!p->reg_handles[i].used) {
            p->reg_handles[i].used = true;
            snprintf(p->reg_handles[i].path, sizeof(p->reg_handles[i].path), "%s", full_path);
            return 0x5000u + (uint32_t)i;
        }
    }
    return 0;
}

bool wwp_advapi32_call(WWPProcess* p, const char* name) {
    CpuContext* c = &p->cpu;
    if (!strcmp(name, "RegOpenKeyExA") || !strcmp(name, "RegOpenKeyA")) {
        bool ex = !strcmp(name, "RegOpenKeyExA");
        uint32_t hkey = wwp_arg(c, 0), sub_va = wwp_arg(c, 1);
        uint32_t phk = wwp_arg(c, ex ? 4 : 2);
        const char* sub = sub_va ? (const char*)(c->mem + sub_va) : "";
        char full[256];
        reg_join(p, hkey, sub, full, sizeof(full));
        uint32_t h = reg_alloc_handle(p, full);
        if (phk) mem_wr32(c->mem, phk, h);
        wwp_ret(c, ex ? 5 : 3, h ? 0u : 2u);
        return true;
    }
    if (!strcmp(name, "RegCreateKeyExA") || !strcmp(name, "RegCreateKeyA")) {
        bool ex = !strcmp(name, "RegCreateKeyExA");
        uint32_t hkey = wwp_arg(c, 0), sub_va = wwp_arg(c, 1);
        uint32_t phk = wwp_arg(c, ex ? 7 : 2);
        uint32_t disp = ex ? wwp_arg(c, 8) : 0;
        const char* sub = sub_va ? (const char*)(c->mem + sub_va) : "";
        char full[256];
        reg_join(p, hkey, sub, full, sizeof(full));
        uint32_t h = reg_alloc_handle(p, full);
        if (phk) mem_wr32(c->mem, phk, h);
        if (disp) mem_wr32(c->mem, disp, 2u); // REG_OPENED_EXISTING_KEY
        wwp_ret(c, ex ? 9 : 3, h ? 0u : 5u);
        return true;
    }
    if (!strcmp(name, "RegCloseKey")) {
        uint32_t h = wwp_arg(c, 0);
        if (h >= 0x5000u && h < 0x5000u + WWP_MAX_REG_HANDLES) p->reg_handles[h - 0x5000u].used = false;
        wwp_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "RegQueryValueExA")) {
        uint32_t h = wwp_arg(c, 0), vn_va = wwp_arg(c, 1), type_va = wwp_arg(c, 3), data_va = wwp_arg(c, 4), len_va = wwp_arg(c, 5);
        char key[256]; reg_join(p, h, "", key, sizeof(key));
        const char* vn = vn_va ? (const char*)(c->mem + vn_va) : "";
        WWPRegEntry* e = reg_find(p, key, vn);
        if (!e) { wwp_ret(c, 6, 2u); return true; } // ERROR_FILE_NOT_FOUND
        if (type_va) mem_wr32(c->mem, type_va, e->type);
        uint32_t need = (e->type == 4u) ? 4u : e->data_len;
        uint32_t avail = len_va ? mem_rd32(c->mem, len_va) : need;
        if (len_va) mem_wr32(c->mem, len_va, need);
        if (data_va) {
            if (avail < need) { wwp_ret(c, 6, 234u); return true; }
            if (e->type == 4u) mem_wr32(c->mem, data_va, e->dword_val);
            else memcpy(c->mem + data_va, e->data, need);
        }
        wwp_ret(c, 6, 0);
        return true;
    }
    if (!strcmp(name, "RegSetValueExA")) {
        uint32_t h = wwp_arg(c, 0), vn_va = wwp_arg(c, 1), type = wwp_arg(c, 3), data_va = wwp_arg(c, 4), len = wwp_arg(c, 5);
        char key[256]; reg_join(p, h, "", key, sizeof(key));
        const char* vn = vn_va ? (const char*)(c->mem + vn_va) : "";
        if (type == 4u && data_va) {
            reg_set_dword(p, key, vn, mem_rd32(c->mem, data_va));
        } else if (type == 1u && data_va) {
            reg_set_sz(p, key, vn, (const char*)(c->mem + data_va));
        } else if (data_va) {
            reg_set_sz(p, key, vn, "");
            WWPRegEntry* e = reg_find(p, key, vn);
            if (e) {
                e->type = type;
                uint32_t cl = len < sizeof(e->data) ? len : (uint32_t)sizeof(e->data);
                memcpy(e->data, c->mem + data_va, cl);
                e->data_len = cl;
            }
        }
        wwp_registry_save(p);
        wwp_ret(c, 6, 0);
        return true;
    }
    if (!strcmp(name, "RegQueryValueA")) { wwp_ret(c, 4, 2u); return true; }
    if (!strcmp(name, "RegSetValueA")) { wwp_ret(c, 5, 0u); return true; }
    if (!strcmp(name, "RegDeleteValueA") || !strcmp(name, "RegDeleteKeyA")) { wwp_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "RegEnumKeyA")) { wwp_ret(c, 4, 259u); return true; } // ERROR_NO_MORE_ITEMS
    if (!strcmp(name, "RegOpenKeyExW")) {
        uint32_t hkey = wwp_arg(c, 0), sub_va = wwp_arg(c, 1), phk = wwp_arg(c, 4);
        char sub[256] = {0};
        if (sub_va) {
            for (int i = 0; i < 255; i++) {
                uint16_t ch = mem_rd16(c->mem, sub_va + (uint32_t)i * 2u);
                sub[i] = (char)(ch & 0xffu);
                if (!ch) break;
            }
        }
        char full[256];
        reg_join(p, hkey, sub, full, sizeof(full));
        uint32_t h = reg_alloc_handle(p, full);
        if (phk) mem_wr32(c->mem, phk, h);
        wwp_ret(c, 5, h ? 0u : 2u);
        return true;
    }
    if (!strcmp(name, "RegEnumValueA")) { wwp_ret(c, 8, 259u); return true; }
    if (!strcmp(name, "GetFileSecurityA")) { wwp_ret(c, 5, 0u); return true; }
    if (!strcmp(name, "SetFileSecurityA")) { wwp_ret(c, 3, 1u); return true; }
    if (!strcmp(name, "RegEnumKeyExA")) { wwp_ret(c, 8, 259u); return true; }
    if (!strcmp(name, "GetUserNameA")) {
        uint32_t buf = wwp_arg(c, 0), len_va = wwp_arg(c, 1);
        if (buf && len_va) {
            const char* env_name = getenv("WWP_PLAYER_NAME");
            char uname[20];
            if (env_name && env_name[0]) {
                snprintf(uname, sizeof(uname), "%.15s", env_name);
            } else {
                uint32_t ip_net = wwp_net_get_local_ipv4();
                uint8_t b0 = (uint8_t)(ip_net & 0xffu);
                uint8_t b3 = (uint8_t)((ip_net >> 24) & 0xffu);
                if (b0 != 127u && b3 != 0u) {
                    snprintf(uname, sizeof(uname), "Worm%u", (unsigned)b3);
                } else {
                    snprintf(uname, sizeof(uname), "Worm%u", (unsigned)(100u + ((unsigned)getpid() % 900u)));
                }
            }
            uint32_t cap = mem_rd32(c->mem, len_va);
            uint32_t n = (uint32_t)strlen(uname);
            if (cap > 0u) {
                if (n >= cap) n = cap - 1u;
                memcpy(c->mem + buf, uname, n);
                mem_wr8(c->mem, buf + n, 0u);
            }
            mem_wr32(c->mem, len_va, n + 1u);
        }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "CryptAcquireContextA")) {
        uint32_t ph = wwp_arg(c, 0);
        if (ph) mem_wr32(c->mem, ph, 0x66000001u);
        wwp_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "CryptReleaseContext")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "CryptGenRandom")) {
        uint32_t len = wwp_arg(c, 1), buf = wwp_arg(c, 2);
        static uint32_t rng = 0x12345678u;
        for (uint32_t i = 0; i < len; i++) {
            rng = rng * 1664525u + 1013904223u;
            c->mem[buf + i] = (uint8_t)(rng >> 24);
        }
        wwp_ret(c, 3, 1u);
        return true;
    }
    return false;
}

// ---------------- KERNEL32.dll ----------------
static int alloc_file_slot(WWPProcess* p) {
    for (int i = 1; i < WWP_MAX_FILES; i++) {
        if (!p->files[i].fp) return i;
    }
    return -1;
}

FILE* wwp_get_file_fp(WWPProcess* p, uint32_t handle) {
    if (handle >= 0x1001u && handle < 0x1000u + WWP_MAX_FILES) {
        return p->files[handle - 0x1000u].fp;
    }
    return NULL;
}

static void unix_to_filetime(time_t t, uint32_t* lo, uint32_t* hi) {
    uint64_t ft = ((uint64_t)t + 11644473600ull) * 10000000ull;
    if (lo) *lo = (uint32_t)(ft & 0xffffffffu);
    if (hi) *hi = (uint32_t)(ft >> 32);
}

static void realtime_to_filetime(WWPProcess* p, uint32_t* lo, uint32_t* hi) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ft = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull
                + (uint64_t)(ts.tv_nsec / 100L);
    if (p && p->time_offset_ms) {
        ft += p->time_offset_ms * 10000ull;
    }
    if (lo) *lo = (uint32_t)(ft & 0xffffffffu);
    if (hi) *hi = (uint32_t)(ft >> 32);
}

// ---------------- Case-Insensitive Win32 INI Reader / Writer (.wam / .ini) ----------------
static void ini_trim_span(const char* s, size_t len, const char** out_s, size_t* out_len) {
    while (len > 0 && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) { s++; len--; }
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) len--;
    *out_s = s;
    *out_len = len;
}

static bool ini_eq_ci(const char* a, size_t alen, const char* b) {
    size_t blen = strlen(b);
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    }
    return true;
}

static bool wwp_ini_read_value(WWPProcess* p, const char* file, const char* app, const char* key,
                               char* dst, uint32_t dst_cap, uint32_t* out_len) {
    if (out_len) *out_len = 0u;
    if (!file || !file[0]) return false;
    uint8_t* raw = NULL;
    size_t sz = 0;
    if (!wwp_vfs_read_all(p, file, &raw, &sz) || !raw) return false;

    const char* cur = (const char*)raw;
    const char* end = cur + sz;
    char cur_sec[256] = "";
    bool in_sec = false;
    bool found = false;

    if (!app || !key) {
        // Enumeration mode: double-NUL terminated list of sections (app==NULL) or keys (key==NULL)
        uint32_t pos = 0;
        while (cur < end) {
            const char* nl = (const char*)memchr(cur, '\n', (size_t)(end - cur));
            size_t llen = nl ? (size_t)(nl - cur) : (size_t)(end - cur);
            const char* ls = NULL; size_t lt = 0;
            ini_trim_span(cur, llen, &ls, &lt);
            cur = nl ? (nl + 1) : end;
            if (lt == 0 || ls[0] == ';') continue;
            if (ls[0] == '[') {
                const char* rb = (const char*)memchr(ls + 1, ']', lt - 1);
                if (rb) {
                    const char* ss = NULL; size_t sl = 0;
                    ini_trim_span(ls + 1, (size_t)(rb - (ls + 1)), &ss, &sl);
                    if (sl >= sizeof(cur_sec)) sl = sizeof(cur_sec) - 1;
                    memcpy(cur_sec, ss, sl); cur_sec[sl] = '\0';
                    if (!app) {
                        if (dst && dst_cap > 2u && pos + sl + 2u <= dst_cap) {
                            memcpy(dst + pos, ss, sl);
                            pos += (uint32_t)sl;
                            dst[pos++] = '\0';
                        }
                        found = true;
                    } else {
                        in_sec = (strcasecmp(cur_sec, app) == 0);
                    }
                }
            } else if (app && in_sec) {
                const char* eq = (const char*)memchr(ls, '=', lt);
                if (eq) {
                    const char* ks = NULL; size_t kl = 0;
                    ini_trim_span(ls, (size_t)(eq - ls), &ks, &kl);
                    if (kl > 0) {
                        if (dst && dst_cap > 2u && pos + kl + 2u <= dst_cap) {
                            memcpy(dst + pos, ks, kl);
                            pos += (uint32_t)kl;
                            dst[pos++] = '\0';
                        }
                        found = true;
                    }
                }
            }
        }
        if (dst && dst_cap > 0u) {
            if (pos + 1u < dst_cap) dst[pos] = '\0';
            if (pos + 2u <= dst_cap) dst[pos + 1u] = '\0';
            else if (dst_cap >= 2u) { dst[dst_cap - 2u] = '\0'; dst[dst_cap - 1u] = '\0'; }
            else dst[0] = '\0';
        }
        if (out_len) *out_len = pos;
        free(raw);
        return found;
    }

    while (cur < end) {
        const char* nl = (const char*)memchr(cur, '\n', (size_t)(end - cur));
        size_t llen = nl ? (size_t)(nl - cur) : (size_t)(end - cur);
        const char* ls = NULL; size_t lt = 0;
        ini_trim_span(cur, llen, &ls, &lt);
        cur = nl ? (nl + 1) : end;
        if (lt == 0 || ls[0] == ';') continue;
        if (ls[0] == '[') {
            const char* rb = (const char*)memchr(ls + 1, ']', lt - 1);
            if (rb) {
                const char* ss = NULL; size_t sl = 0;
                ini_trim_span(ls + 1, (size_t)(rb - (ls + 1)), &ss, &sl);
                in_sec = ini_eq_ci(ss, sl, app);
            }
        } else if (in_sec) {
            const char* eq = (const char*)memchr(ls, '=', lt);
            if (!eq) continue;
            const char* ks = NULL; size_t kl = 0;
            ini_trim_span(ls, (size_t)(eq - ls), &ks, &kl);
            if (!ini_eq_ci(ks, kl, key)) continue;
            const char* vs = NULL; size_t vl = 0;
            ini_trim_span(eq + 1, (size_t)((ls + lt) - (eq + 1)), &vs, &vl);
            if (vl >= 2 && ((vs[0] == '"' && vs[vl - 1] == '"') || (vs[0] == '\'' && vs[vl - 1] == '\''))) {
                vs++; vl -= 2;
            }
            if (dst && dst_cap > 0u) {
                uint32_t copy = (vl < dst_cap - 1u) ? (uint32_t)vl : (dst_cap - 1u);
                if (copy) memcpy(dst, vs, copy);
                dst[copy] = '\0';
                if (out_len) *out_len = copy;
            } else if (out_len) {
                *out_len = (uint32_t)vl;
            }
            found = true;
            break;
        }
    }
    free(raw);
    return found;
}

static bool wwp_ini_write_value(WWPProcess* p, const char* file, const char* app,
                                const char* key, const char* val) {
    if (!file || !file[0] || !app) return false;
    char host_path[1024];
    if (!wwp_resolve_path(p, file, true, host_path, sizeof(host_path))) return false;

    uint8_t* raw = NULL;
    size_t sz = 0;
    (void)wwp_vfs_read_all(p, file, &raw, &sz);

    size_t out_cap = sz + 1024u;
    char* out = (char*)malloc(out_cap);
    if (!out) { free(raw); return false; }
    size_t out_len = 0;

    bool in_sec = false;
    bool sec_found = false;
    bool key_written = false;

    const char* cur = raw ? (const char*)raw : "";
    const char* end = cur + sz;

    while (cur < end) {
        const char* nl = (const char*)memchr(cur, '\n', (size_t)(end - cur));
        size_t full_len = nl ? (size_t)((nl + 1) - cur) : (size_t)(end - cur);
        size_t llen = nl ? (size_t)(nl - cur) : (size_t)(end - cur);
        const char* ls = NULL; size_t lt = 0;
        ini_trim_span(cur, llen, &ls, &lt);

        bool is_sec_hdr = (lt > 0 && ls[0] == '[' && memchr(ls + 1, ']', lt - 1) != NULL);
        if (is_sec_hdr) {
            if (in_sec && key && val && !key_written) {
                size_t add = strlen(key) + strlen(val) + 4u;
                if (out_len + add + 16u > out_cap) { out_cap = (out_len + add + 1024u) * 2u; out = (char*)realloc(out, out_cap); }
                out_len += (size_t)snprintf(out + out_len, out_cap - out_len, "%s=%s\r\n", key, val);
                key_written = true;
            }
            const char* rb = (const char*)memchr(ls + 1, ']', lt - 1);
            const char* ss = NULL; size_t sl = 0;
            ini_trim_span(ls + 1, (size_t)(rb - (ls + 1)), &ss, &sl);
            in_sec = ini_eq_ci(ss, sl, app);
            if (in_sec) {
                sec_found = true;
                if (!key) { cur += full_len; continue; } // deleting entire section
            }
        } else if (in_sec) {
            if (!key) { cur += full_len; continue; } // deleting entire section
            const char* eq = (lt > 0 && ls[0] != ';') ? (const char*)memchr(ls, '=', lt) : NULL;
            if (eq) {
                const char* ks = NULL; size_t kl = 0;
                ini_trim_span(ls, (size_t)(eq - ls), &ks, &kl);
                if (ini_eq_ci(ks, kl, key)) {
                    if (val) {
                        size_t add = strlen(key) + strlen(val) + 4u;
                        if (out_len + add + 16u > out_cap) { out_cap = (out_len + add + 1024u) * 2u; out = (char*)realloc(out, out_cap); }
                        out_len += (size_t)snprintf(out + out_len, out_cap - out_len, "%s=%s\r\n", key, val);
                    }
                    key_written = true;
                    cur += full_len;
                    continue;
                }
            }
        }

        if (out_len + full_len + 16u > out_cap) { out_cap = (out_len + full_len + 1024u) * 2u; out = (char*)realloc(out, out_cap); }
        memcpy(out + out_len, cur, full_len);
        out_len += full_len;
        cur += full_len;
    }

    if (key && val && !key_written) {
        if (out_len > 0 && out[out_len - 1] != '\n') {
            if (out_len + 4u > out_cap) { out_cap += 64u; out = (char*)realloc(out, out_cap); }
            out[out_len++] = '\r'; out[out_len++] = '\n';
        }
        size_t add = strlen(app) + strlen(key) + strlen(val) + 16u;
        if (out_len + add > out_cap) { out_cap = out_len + add + 64u; out = (char*)realloc(out, out_cap); }
        if (!sec_found) {
            out_len += (size_t)snprintf(out + out_len, out_cap - out_len, "[%s]\r\n", app);
        }
        out_len += (size_t)snprintf(out + out_len, out_cap - out_len, "%s=%s\r\n", key, val);
    }

    FILE* fp = fopen(host_path, "wb");
    bool ok = false;
    if (fp) {
        if (out_len) fwrite(out, 1, out_len, fp);
        fclose(fp);
        ok = true;
    }
    free(out);
    free(raw);
    return ok;
}

static bool win32_wildcard_match(const char* pat, const char* nm) {
    if (!pat || !pat[0] || !strcmp(pat, "*") || !strcmp(pat, "*.*")) return true;
    if (fnmatch(pat, nm, FNM_CASEFOLD) == 0) return true;
    size_t plen = strlen(pat);
    if (plen >= 2 && pat[plen - 2] == '.' && pat[plen - 1] == '*') {
        // Win32 FindFirstFile: "foo.*" also matches "foo" without a dot/extension.
        char trimmed[128];
        size_t copy = plen - 2;
        if (copy >= sizeof(trimmed)) copy = sizeof(trimmed) - 1;
        memcpy(trimmed, pat, copy);
        trimmed[copy] = '\0';
        if (fnmatch(trimmed, nm, FNM_CASEFOLD) == 0) return true;
    } else if (plen >= 1 && pat[plen - 1] == '.' && strchr(nm, '.') == NULL) {
        char trimmed[128];
        size_t copy = plen - 1;
        if (copy >= sizeof(trimmed)) copy = sizeof(trimmed) - 1;
        memcpy(trimmed, pat, copy);
        trimmed[copy] = '\0';
        if (fnmatch(trimmed, nm, FNM_CASEFOLD) == 0) return true;
    }
    return false;
}

static bool fill_find_data(WWPProcess* p, WWPFindSlot* fs, uint32_t data_va) {
    while (fs->index < fs->count) {
        uint32_t idx = fs->index++;
        const char* nm = fs->entries[idx];
        if (!win32_wildcard_match(fs->pattern, nm)) continue;
        memset(p->cpu.mem + data_va, 0, 320);
        uint32_t attrs = (fs->is_dirs && fs->is_dirs[idx]) ? 0x10u : 0x80u;
        mem_wr32(p->cpu.mem, data_va + 0u, attrs);
        uint32_t lo, hi; unix_to_filetime(time(NULL), &lo, &hi);
        mem_wr32(p->cpu.mem, data_va + 4u, lo); mem_wr32(p->cpu.mem, data_va + 8u, hi);
        mem_wr32(p->cpu.mem, data_va + 20u, lo); mem_wr32(p->cpu.mem, data_va + 24u, hi);
        mem_wr32(p->cpu.mem, data_va + 32u, fs->sizes ? fs->sizes[idx] : 0u);
        snprintf((char*)(p->cpu.mem + data_va + 44u), 260, "%s", nm);
        return true;
    }
    return false;
}

bool wwp_kernel32_call(WWPProcess* p, const char* name) {
    CpuContext* c = &p->cpu;

    // Version / System / Process / Module
    if (!strcmp(name, "GetVersion")) { wwp_ret(c, 0, 0x0a280105u); return true; } // WinXP SP2
    if (!strcmp(name, "GetVersionExA")) {
        uint32_t lp = wwp_arg(c, 0);
        if (lp) {
            mem_wr32(c->mem, lp + 4u, 5u);
            mem_wr32(c->mem, lp + 8u, 1u);
            mem_wr32(c->mem, lp + 12u, 2600u);
            mem_wr32(c->mem, lp + 16u, 2u); // VER_PLATFORM_WIN32_NT
            c->mem[lp + 20u] = 0;
        }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetSystemInfo")) {
        uint32_t lp = wwp_arg(c, 0);
        if (lp) {
            memset(c->mem + lp, 0, 36);
            mem_wr32(c->mem, lp + 4u, 4096u);
            mem_wr32(c->mem, lp + 8u, 0x10000u);
            mem_wr32(c->mem, lp + 12u, 0x7ffeffffu);
            mem_wr32(c->mem, lp + 16u, 1u);
            mem_wr32(c->mem, lp + 20u, 1u);
            mem_wr32(c->mem, lp + 24u, 586u);
            mem_wr32(c->mem, lp + 28u, 65536u);
        }
        wwp_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GlobalMemoryStatus")) {
        uint32_t lp = wwp_arg(c, 0);
        if (lp) {
            mem_wr32(c->mem, lp + 0u, 32u);
            mem_wr32(c->mem, lp + 4u, 25u);
            mem_wr32(c->mem, lp + 8u, 512u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 12u, 384u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 16u, 512u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 20u, 384u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 24u, 512u * 1024u * 1024u);
            mem_wr32(c->mem, lp + 28u, 384u * 1024u * 1024u);
        }
        wwp_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GetCommandLineA")) { wwp_ret(c, 0, WWP_CMDLINE_VA); return true; }
    if (!strcmp(name, "GetEnvironmentStrings")) { wwp_ret(c, 0, WWP_ENV_VA); return true; }
    if (!strcmp(name, "GetEnvironmentStringsW")) {
        uint32_t va = wwp_heap_alloc(p, 16, true);
        wwp_ret(c, 0, va);
        return true;
    }
    if (!strcmp(name, "FreeEnvironmentStringsA") || !strcmp(name, "FreeEnvironmentStringsW")) {
        wwp_ret(c, 1, 1u); return true;
    }
    if (!strcmp(name, "GetStartupInfoA")) {
        uint32_t lp = wwp_arg(c, 0);
        if (lp) { memset(c->mem + lp, 0, 68); mem_wr32(c->mem, lp, 68u); }
        wwp_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GetModuleHandleA")) {
        uint32_t mod_va = wwp_arg(c, 0);
        if (!mod_va) { wwp_ret(c, 1, WWP_EXE_IMAGE_BASE); return true; }
        const char* s = (const char*)(c->mem + mod_va);
        if (!strcasecmp(s, "w2.exe") || !strcasecmp(s, "w2")) { wwp_ret(c, 1, WWP_EXE_IMAGE_BASE); return true; }
        // Return a deterministic synthetic handle for known DLLs
        uint32_t h = 0x70000000u + (wwp_register_thunk(p, s, "__mod__") & 0xffffu);
        wwp_ret(c, 1, h);
        return true;
    }
    if (!strcmp(name, "LoadLibraryA")) {
        uint32_t mod_va = wwp_arg(c, 0);
        const char* s = mod_va ? (const char*)(c->mem + mod_va) : "";
        if (!strcasecmp(s, "dbghelp.dll") || !strcasecmp(s, "steam_api.dll") ||
            !strcasecmp(s, "wtsapi32.dll") || !strcasecmp(s, "dwmapi.dll") ||
            !strcasecmp(s, "uxtheme.dll") || !strcasecmp(s, "version.dll")) {
            if (!strcasecmp(s, "version.dll")) {
                uint32_t h = 0x70000000u + (wwp_register_thunk(p, s, "__mod__") & 0xffffu);
                wwp_ret(c, 1, h);
                return true;
            }
            wwp_ret(c, 1, 0u);
            return true;
        }
        uint32_t h = 0x70000000u + (wwp_register_thunk(p, s, "__mod__") & 0xffffu);
        wwp_ret(c, 1, h);
        return true;
    }
    if (!strcmp(name, "FreeLibrary")) { wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "EncodePointer") || !strcmp(name, "DecodePointer")) {
        wwp_ret(c, 1, wwp_arg(c, 0) ^ 0x5a5a5a5au);
        return true;
    }
    if (!strcmp(name, "InitializeCriticalSectionAndSpinCount")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "InitializeCriticalSectionEx")) { wwp_ret(c, 3, 1u); return true; }
    if (!strcmp(name, "IsProcessorFeaturePresent")) {
        uint32_t f = wwp_arg(c, 0);
        wwp_ret(c, 1, (f == 6u || f == 10u) ? 1u : 0u); // SSE/SSE2
        return true;
    }
    if (!strcmp(name, "HeapSetInformation")) { wwp_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "GetModuleHandleExA")) {
        uint32_t out = wwp_arg(c, 2);
        if (out) mem_wr32(c->mem, out, WWP_EXE_IMAGE_BASE);
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "FlsAlloc")) {
        for (uint32_t i = 0; i < 64; i++) {
            if (!(p->tls_used & (1ull << i))) {
                p->tls_used |= (1ull << i);
                p->tls[i] = 0;
                wwp_ret(c, 1, i);
                return true;
            }
        }
        wwp_ret(c, 1, UINT32_MAX);
        return true;
    }
    if (!strcmp(name, "FlsFree")) {
        uint32_t idx = wwp_arg(c, 0);
        if (idx < 64) p->tls_used &= ~(1ull << idx);
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "FlsGetValue")) {
        uint32_t idx = wwp_arg(c, 0);
        wwp_ret(c, 1, idx < 64 ? p->tls[idx] : 0u);
        return true;
    }
    if (!strcmp(name, "FlsSetValue")) {
        uint32_t idx = wwp_arg(c, 0), v = wwp_arg(c, 1);
        if (idx < 64) p->tls[idx] = v;
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "IsDebuggerPresent")) { wwp_ret(c, 0, 0u); return true; }
    if (!strcmp(name, "GetProcessAffinityMask")) {
        uint32_t pm = wwp_arg(c, 1), sm = wwp_arg(c, 2);
        if (pm) mem_wr32(c->mem, pm, 1u);
        if (sm) mem_wr32(c->mem, sm, 1u);
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "SetProcessAffinityMask") || !strcmp(name, "SetThreadAffinityMask")) {
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "SetPriorityClass") || !strcmp(name, "SetThreadPriority")) {
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "CreateActCtxW") || !strcmp(name, "CreateActCtxA")) { wwp_ret(c, 1, 0x63000001u); return true; }
    if (!strcmp(name, "ActivateActCtx")) {
        uint32_t ck = wwp_arg(c, 1);
        if (ck) mem_wr32(c->mem, ck, 1u);
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "DeactivateActCtx")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "ReleaseActCtx")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "IsWow64Process")) {
        uint32_t out = wwp_arg(c, 1);
        if (out) mem_wr32(c->mem, out, 0u);
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "SetDllDirectoryA") || !strcmp(name, "SetDllDirectoryW")) { wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "GetProcAddress")) {
        uint32_t hmod = wwp_arg(c, 0), proc_va = wwp_arg(c, 1);
        const char* dll = "KERNEL32.dll";
        if (hmod >= 0x70000000u && hmod < 0x70010000u) {
            uint32_t idx = (hmod - 0x70000000u) / 4u;
            if (idx < p->thunk_count) dll = p->thunks[idx].dll;
        }
        char pname[96];
        if (proc_va < 0x10000u) snprintf(pname, sizeof(pname), "ord_%u", proc_va);
        else snprintf(pname, sizeof(pname), "%s", (const char*)(c->mem + proc_va));
        // Do not pretend to be Wine or expose optional debug/help probes
        if (!strncasecmp(pname, "wine_", 5) ||
            !strcmp(pname, "HtmlHelpA") ||
            !strcmp(pname, "CorExitProcess") ||
            !strcmp(pname, "MiniDumpWriteDump")) {
            wwp_ret(c, 2, 0u);
            return true;
        }
        uint32_t thunk = wwp_register_thunk(p, dll, pname);
        wwp_ret(c, 2, thunk);
        return true;
    }
    if (!strcmp(name, "GetModuleFileNameA")) {
        uint32_t buf = wwp_arg(c, 1), sz = wwp_arg(c, 2);
        const char* path = "C:\\WWP\\w2.exe";
        if (buf && sz > 0) snprintf((char*)(c->mem + buf), sz, "%s", path);
        wwp_ret(c, 3, (uint32_t)strlen(path));
        return true;
    }
    if (!strcmp(name, "GetModuleFileNameW")) {
        uint32_t buf = wwp_arg(c, 1), sz = wwp_arg(c, 2);
        const char* path = "C:\\WWP\\w2.exe";
        uint32_t len = (uint32_t)strlen(path);
        for (uint32_t i = 0; i <= len && i < sz; i++) mem_wr16(c->mem, buf + i * 2u, (uint16_t)(unsigned char)path[i]);
        wwp_ret(c, 3, len);
        return true;
    }
    if (!strcmp(name, "GetCurrentDirectoryA")) {
        uint32_t sz = wwp_arg(c, 0), buf = wwp_arg(c, 1);
        const char* d = p->cur_dir[0] ? p->cur_dir : "C:\\WWP";
        if (buf && sz > 0) snprintf((char*)(c->mem + buf), sz, "%s", d);
        wwp_ret(c, 2, (uint32_t)strlen(d));
        return true;
    }
    if (!strcmp(name, "SetCurrentDirectoryA")) {
        uint32_t dir_va = wwp_arg(c, 0);
        const char* dir = dir_va ? (const char*)(c->mem + dir_va) : "";
        wwp_ret(c, 1, wwp_set_cur_dir(p, dir) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "GetWindowsDirectoryA")) {
        uint32_t buf = wwp_arg(c, 0), sz = wwp_arg(c, 1);
        if (buf && sz > 0) snprintf((char*)(c->mem + buf), sz, "C:\\WINDOWS");
        wwp_ret(c, 2, 10u);
        return true;
    }
    if (!strcmp(name, "GetComputerNameA")) {
        uint32_t buf = wwp_arg(c, 0), sz_va = wwp_arg(c, 1);
        if (buf) strcpy((char*)(c->mem + buf), "ANDROID");
        if (sz_va) mem_wr32(c->mem, sz_va, 7u);
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetCurrentProcess")) { wwp_ret(c, 0, 0xffffffffu); return true; }
    if (!strcmp(name, "GetCurrentProcessId")) { wwp_ret(c, 0, 0x1000u); return true; }
    if (!strcmp(name, "GetCurrentThread")) { wwp_ret(c, 0, 0xfffffffeu); return true; }
    if (!strcmp(name, "GetCurrentThreadId")) { wwp_ret(c, 0, 0x1004u); return true; }
    if (!strcmp(name, "GetLastError")) { wwp_ret(c, 0, p->last_error); return true; }
    if (!strcmp(name, "SetLastError")) { p->last_error = wwp_arg(c, 0); wwp_ret(c, 1, 0); return true; }
    if (!strcmp(name, "SetErrorMode")) { wwp_ret(c, 1, 0); return true; }
    if (!strcmp(name, "SetHandleCount")) { wwp_ret(c, 1, wwp_arg(c, 0)); return true; }
    if (!strcmp(name, "SetUnhandledExceptionFilter")) { wwp_ret(c, 1, 0); return true; }
    if (!strcmp(name, "UnhandledExceptionFilter")) { wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "ExitProcess") || !strcmp(name, "TerminateProcess")) {
        p->exit_code = wwp_arg(c, !strcmp(name, "ExitProcess") ? 0 : 1);
        p->quit_posted = true;
        if (p->exit_jump) longjmp(*p->exit_jump, 1);
        exit((int)p->exit_code);
    }

    // Memory & Heap
    if (!strcmp(name, "GetProcessHeap")) { wwp_ret(c, 0, 0x40000001u); return true; }
    if (!strcmp(name, "HeapCreate")) { wwp_ret(c, 3, 0x40000002u); return true; }
    if (!strcmp(name, "HeapDestroy")) { wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "HeapAlloc")) {
        uint32_t flags = wwp_arg(c, 1), sz = wwp_arg(c, 2);
        wwp_ret(c, 3, wwp_heap_alloc(p, sz, (flags & 8u) != 0));
        return true;
    }
    if (!strcmp(name, "HeapReAlloc")) {
        uint32_t flags = wwp_arg(c, 1), ptr = wwp_arg(c, 2), sz = wwp_arg(c, 3);
        wwp_ret(c, 4, wwp_heap_realloc(p, ptr, sz, (flags & 8u) != 0));
        return true;
    }
    if (!strcmp(name, "HeapFree")) {
        wwp_ret(c, 3, wwp_heap_free(p, wwp_arg(c, 2)) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "HeapSize")) { wwp_ret(c, 3, wwp_heap_size(p, wwp_arg(c, 2))); return true; }
    if (!strcmp(name, "VirtualAlloc")) {
        uint32_t addr = wwp_arg(c, 0), sz = wwp_arg(c, 1);
        if (addr >= WWP_HEAP_START && addr < WWP_HEAP_LIMIT) {
            wwp_ret(c, 4, addr);
            return true;
        }
        uint32_t aligned = (sz + 4095u) & ~4095u;
        wwp_ret(c, 4, wwp_heap_alloc(p, aligned, true));
        return true;
    }
    if (!strcmp(name, "VirtualFree")) {
        uint32_t addr = wwp_arg(c, 0), ftype = wwp_arg(c, 2);
        if (ftype & 0x8000u) wwp_heap_free(p, addr);
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "VirtualQuery")) {
        uint32_t addr = wwp_arg(c, 0), buf = wwp_arg(c, 1);
        if (buf) {
            memset(c->mem + buf, 0, 28);
            mem_wr32(c->mem, buf + 0u, addr & ~4095u);
            mem_wr32(c->mem, buf + 4u, addr & ~4095u);
            mem_wr32(c->mem, buf + 8u, 0x04u);
            mem_wr32(c->mem, buf + 12u, 0x100000u);
            mem_wr32(c->mem, buf + 16u, 0x1000u); // MEM_COMMIT
            mem_wr32(c->mem, buf + 20u, 0x04u);   // PAGE_READWRITE
            mem_wr32(c->mem, buf + 24u, 0x20000u);
        }
        wwp_ret(c, 3, 28u);
        return true;
    }
    if (!strcmp(name, "GlobalAlloc") || !strcmp(name, "LocalAlloc")) {
        uint32_t flags = wwp_arg(c, 0), sz = wwp_arg(c, 1);
        wwp_ret(c, 2, wwp_heap_alloc(p, sz, (flags & 0x40u) != 0));
        return true;
    }
    if (!strcmp(name, "GlobalReAlloc") || !strcmp(name, "LocalReAlloc")) {
        uint32_t h = wwp_arg(c, 0), sz = wwp_arg(c, 1), flags = wwp_arg(c, 2);
        wwp_ret(c, 3, wwp_heap_realloc(p, h, sz, (flags & 0x40u) != 0));
        return true;
    }
    if (!strcmp(name, "GlobalFree") || !strcmp(name, "LocalFree")) {
        wwp_heap_free(p, wwp_arg(c, 0));
        wwp_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "GlobalLock") || !strcmp(name, "GlobalHandle")) { wwp_ret(c, 1, wwp_arg(c, 0)); return true; }
    if (!strcmp(name, "GlobalUnlock")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "GlobalFlags")) { wwp_ret(c, 1, 0u); return true; }

    // Sync, TLS, Interlocked, Atoms
    if (!strcmp(name, "InitializeCriticalSection") || !strcmp(name, "DeleteCriticalSection") ||
        !strcmp(name, "EnterCriticalSection") || !strcmp(name, "LeaveCriticalSection")) {
        wwp_ret(c, 1, 0); return true;
    }
    if (!strcmp(name, "TlsAlloc")) {
        for (uint32_t i = 0; i < 64; i++) {
            if (!(p->tls_used & (1ull << i))) {
                p->tls_used |= (1ull << i);
                p->tls[i] = 0;
                wwp_ret(c, 0, i);
                return true;
            }
        }
        wwp_ret(c, 0, UINT32_MAX);
        return true;
    }
    if (!strcmp(name, "TlsFree")) {
        uint32_t idx = wwp_arg(c, 0);
        if (idx < 64) p->tls_used &= ~(1ull << idx);
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "TlsGetValue")) {
        uint32_t idx = wwp_arg(c, 0);
        wwp_ret(c, 1, idx < 64 ? p->tls[idx] : 0u);
        return true;
    }
    if (!strcmp(name, "TlsSetValue")) {
        uint32_t idx = wwp_arg(c, 0), v = wwp_arg(c, 1);
        if (idx < 64) p->tls[idx] = v;
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "InterlockedIncrement")) {
        uint32_t va = wwp_arg(c, 0);
        uint32_t v = mem_rd32(c->mem, va) + 1u;
        mem_wr32(c->mem, va, v);
        wwp_ret(c, 1, v);
        return true;
    }
    if (!strcmp(name, "InterlockedDecrement")) {
        uint32_t va = wwp_arg(c, 0);
        uint32_t v = mem_rd32(c->mem, va) - 1u;
        mem_wr32(c->mem, va, v);
        wwp_ret(c, 1, v);
        return true;
    }
    if (!strcmp(name, "InterlockedExchange")) {
        uint32_t va = wwp_arg(c, 0), nv = wwp_arg(c, 1);
        uint32_t old = mem_rd32(c->mem, va);
        mem_wr32(c->mem, va, nv);
        wwp_ret(c, 2, old);
        return true;
    }
    if (!strcmp(name, "GlobalAddAtomA") || !strcmp(name, "GlobalFindAtomA")) {
        bool add = !strcmp(name, "GlobalAddAtomA");
        uint32_t s_va = wwp_arg(c, 0);
        const char* s = s_va ? (const char*)(c->mem + s_va) : "";
        for (int i = 0; i < WWP_MAX_ATOMS; i++) {
            if (p->atoms[i].used && !strcasecmp(p->atoms[i].name, s)) {
                wwp_ret(c, 1, p->atoms[i].id);
                return true;
            }
        }
        if (add) {
            for (int i = 0; i < WWP_MAX_ATOMS; i++) {
                if (!p->atoms[i].used) {
                    p->atoms[i].used = true;
                    p->atoms[i].id = 0xc000u + (uint32_t)i;
                    snprintf(p->atoms[i].name, sizeof(p->atoms[i].name), "%s", s);
                    wwp_ret(c, 1, p->atoms[i].id);
                    return true;
                }
            }
        }
        wwp_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "GlobalGetAtomNameA")) {
        uint32_t id = wwp_arg(c, 0), buf = wwp_arg(c, 1), sz = wwp_arg(c, 2);
        for (int i = 0; i < WWP_MAX_ATOMS; i++) {
            if (p->atoms[i].used && p->atoms[i].id == id) {
                if (buf && sz > 0) snprintf((char*)(c->mem + buf), sz, "%s", p->atoms[i].name);
                wwp_ret(c, 3, (uint32_t)strlen(p->atoms[i].name));
                return true;
            }
        }
        wwp_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "GlobalDeleteAtom")) { wwp_ret(c, 1, 0u); return true; }

    // Time & Sleep
    if (!strcmp(name, "GetTickCount")) { wwp_ret(c, 0, wwp_now_ms(p)); return true; }
    if (!strcmp(name, "Sleep")) {
        uint32_t ms = wwp_arg(c, 0);
#ifndef WWP_ANDROID_APP
        p->time_offset_ms += (ms > 16u ? 16u : ms);
        if (p->on_idle) p->on_idle(p);
#else
        // Skip tiny Sleep(0/1/2) stalls whenever messages are already waiting so
        // incoming LAN packets and touch inputs dispatch immediately.
        if (p->on_idle && !(ms <= 2u && p->msg_count > 0u)) {
            p->sleep_hint_ms = ms;
            p->on_idle(p);
            p->sleep_hint_ms = 0u;
        }
#endif
        wwp_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "QueryPerformanceFrequency")) {
        uint32_t lp = wwp_arg(c, 0);
        if (lp) { mem_wr32(c->mem, lp, 1000000u); mem_wr32(c->mem, lp + 4u, 0u); }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "QueryPerformanceCounter")) {
        uint32_t lp = wwp_arg(c, 0);
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t us = (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000L)
                    + p->time_offset_ms * 1000ull;
        if (lp) { mem_wr32(c->mem, lp, (uint32_t)us); mem_wr32(c->mem, lp + 4u, (uint32_t)(us >> 32)); }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetSystemTimeAsFileTime")) {
        uint32_t lp = wwp_arg(c, 0);
        uint32_t lo, hi; realtime_to_filetime(p, &lo, &hi);
        if (lp) { mem_wr32(c->mem, lp, lo); mem_wr32(c->mem, lp + 4u, hi); }
        wwp_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GetLocalTime")) {
        uint32_t lp = wwp_arg(c, 0);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        time_t now = ts.tv_sec;
        struct tm tm_val; localtime_r(&now, &tm_val);
        if (lp) {
            mem_wr16(c->mem, lp + 0u, (uint16_t)(tm_val.tm_year + 1900));
            mem_wr16(c->mem, lp + 2u, (uint16_t)(tm_val.tm_mon + 1));
            mem_wr16(c->mem, lp + 4u, (uint16_t)tm_val.tm_wday);
            mem_wr16(c->mem, lp + 6u, (uint16_t)tm_val.tm_mday);
            mem_wr16(c->mem, lp + 8u, (uint16_t)tm_val.tm_hour);
            mem_wr16(c->mem, lp + 10u, (uint16_t)tm_val.tm_min);
            mem_wr16(c->mem, lp + 12u, (uint16_t)tm_val.tm_sec);
            mem_wr16(c->mem, lp + 14u, (uint16_t)(ts.tv_nsec / 1000000L));
        }
        wwp_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "GetTimeZoneInformation")) {
        uint32_t lp = wwp_arg(c, 0);
        if (lp) memset(c->mem + lp, 0, 172);
        wwp_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "FileTimeToLocalFileTime")) {
        uint32_t src = wwp_arg(c, 0), dst = wwp_arg(c, 1);
        if (src && dst) memcpy(c->mem + dst, c->mem + src, 8);
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "FileTimeToSystemTime")) {
        uint32_t dst = wwp_arg(c, 1);
        if (dst) { memset(c->mem + dst, 0, 16); mem_wr16(c->mem, dst, 2020u); mem_wr16(c->mem, dst + 2u, 12u); mem_wr16(c->mem, dst + 6u, 24u); }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "FileTimeToDosDateTime")) {
        uint32_t d = wwp_arg(c, 1), t = wwp_arg(c, 2);
        if (d) mem_wr16(c->mem, d, 0x5198u);
        if (t) mem_wr16(c->mem, t, 0x0000u);
        wwp_ret(c, 3, 1u);
        return true;
    }

    // PE Resources
    if (!strcmp(name, "FindResourceA")) {
        uint32_t name_arg = wwp_arg(c, 1), type_arg = wwp_arg(c, 2);
        const char* rn = (name_arg >= 0x10000u) ? (const char*)(c->mem + name_arg) : NULL;
        const char* tn = (type_arg >= 0x10000u) ? (const char*)(c->mem + type_arg) : NULL;
        uint32_t data_va = 0, sz = 0;
        if (wwp_find_resource(p, tn ? 0u : type_arg, tn, rn ? 0u : name_arg, rn, &data_va, &sz)) {
            uint32_t h = wwp_heap_alloc(p, 8, false);
            mem_wr32(c->mem, h + 0u, data_va);
            mem_wr32(c->mem, h + 4u, sz);
            wwp_ret(c, 3, h);
        } else {
            p->last_error = 1813u;
            wwp_ret(c, 3, 0u);
        }
        return true;
    }
    if (!strcmp(name, "LoadResource")) {
        uint32_t h = wwp_arg(c, 1);
        wwp_ret(c, 2, h ? mem_rd32(c->mem, h) : 0u);
        return true;
    }
    if (!strcmp(name, "LockResource")) {
        wwp_ret(c, 1, wwp_arg(c, 0));
        return true;
    }
    if (!strcmp(name, "SizeofResource")) {
        uint32_t h = wwp_arg(c, 1);
        wwp_ret(c, 2, h ? mem_rd32(c->mem, h + 4u) : 0u);
        return true;
    }
    if (!strcmp(name, "FreeResource")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "EnumResourceLanguagesA")) { wwp_ret(c, 5, 1u); return true; }

    // Files & I/O
    if (!strcmp(name, "GetStdHandle")) { wwp_ret(c, 1, 0x00000003u); return true; }
    if (!strcmp(name, "SetStdHandle")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "GetFileType")) { wwp_ret(c, 1, 1u); return true; } // FILE_TYPE_DISK
    if (!strcmp(name, "GetConsoleMode") || !strcmp(name, "AllocConsole") || !strcmp(name, "FreeConsole")) {
        wwp_ret(c, !strcmp(name, "GetConsoleMode") ? 2 : 0, 0u); return true;
    }
    if (!strcmp(name, "GetConsoleCP") || !strcmp(name, "GetConsoleOutputCP") || !strcmp(name, "GetACP") || !strcmp(name, "GetOEMCP")) {
        wwp_ret(c, 0, 1252u); return true;
    }
    if (!strcmp(name, "SetConsoleCP") || !strcmp(name, "SetConsoleOutputCP")) { wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "CreateFileA") || !strcmp(name, "CreateFileW")) {
        bool wide = !strcmp(name, "CreateFileW");
        uint32_t path_va = wwp_arg(c, 0), desired_access = wwp_arg(c, 1), disp = wwp_arg(c, 4);
        char wpath[512];
        if (wide) {
            size_t i = 0;
            while (i + 1 < sizeof(wpath)) {
                uint16_t ch = mem_rd16(c->mem, path_va + (uint32_t)i * 2u);
                if (!ch) break;
                wpath[i++] = (char)(ch & 0xffu);
            }
            wpath[i] = '\0';
        } else {
            snprintf(wpath, sizeof(wpath), "%s", path_va ? (const char*)(c->mem + path_va) : "");
        }
        bool want_write = (desired_access & 0x40000000u) != 0 || disp == 2u || disp == 4u || disp == 5u;
        char host_path[1024] = "";
        FILE* fp = NULL;
        if (!want_write) {
            fp = wwp_vfs_open_read(p, wpath);
            snprintf(host_path, sizeof(host_path), "%s", wpath);
        } else {
            wwp_resolve_path(p, wpath, true, host_path, sizeof(host_path));
            const char* mode = (disp == 2u || disp == 5u) ? "w+b"
                             : ((access(host_path, F_OK) == 0) ? "r+b" : "w+b");
            // Copy-on-write: if opening existing read-only asset for r+b modification, copy it to save_dir first!
            if (disp != 2u && disp != 5u && access(host_path, F_OK) != 0) {
                uint8_t* orig = NULL; size_t orig_sz = 0;
                if (wwp_vfs_read_all(p, wpath, &orig, &orig_sz)) {
                    FILE* cf = fopen(host_path, "wb");
                    if (cf) { if (orig_sz) fwrite(orig, 1, orig_sz, cf); fclose(cf); }
                    free(orig);
                    mode = "r+b";
                }
            }
            fp = fopen(host_path, mode);
        }
        if (!fp) {
            p->last_error = 2u;
            wwp_ret(c, 7, UINT32_MAX);
            return true;
        }
        int slot = alloc_file_slot(p);
        if (slot < 0) { fclose(fp); wwp_ret(c, 7, UINT32_MAX); return true; }
        p->files[slot].fp = fp;
        p->files[slot].is_write = want_write;
        snprintf(p->files[slot].path, sizeof(p->files[slot].path), "%s", host_path);
        wwp_ret(c, 7, 0x1000u + (uint32_t)slot);
        return true;
    }
    if (!strcmp(name, "ReadFile")) {
        uint32_t h = wwp_arg(c, 0), buf = wwp_arg(c, 1), want = wwp_arg(c, 2), got_va = wwp_arg(c, 3);
        uint32_t got = 0;
        if (h >= 0x1001u && h < 0x1000u + WWP_MAX_FILES && p->files[h - 0x1000u].fp) {
            got = (uint32_t)fread(c->mem + buf, 1, want, p->files[h - 0x1000u].fp);
            if (got_va) mem_wr32(c->mem, got_va, got);
            wwp_ret(c, 5, 1u);
            return true;
        }
        if (got_va) mem_wr32(c->mem, got_va, 0u);
        wwp_ret(c, 5, 0u);
        return true;
    }
    if (!strcmp(name, "WriteFile")) {
        uint32_t h = wwp_arg(c, 0), buf = wwp_arg(c, 1), want = wwp_arg(c, 2), got_va = wwp_arg(c, 3);
        if (h <= 0x10u) {
            if (got_va) mem_wr32(c->mem, got_va, want);
            wwp_ret(c, 5, 1u);
            return true;
        }
        if (h >= 0x1001u && h < 0x1000u + WWP_MAX_FILES && p->files[h - 0x1000u].fp) {
            uint32_t got = (uint32_t)fwrite(c->mem + buf, 1, want, p->files[h - 0x1000u].fp);
            if (got_va) mem_wr32(c->mem, got_va, got);
            wwp_ret(c, 5, 1u);
            return true;
        }
        wwp_ret(c, 5, 0u);
        return true;
    }
    if (!strcmp(name, "SetFilePointer")) {
        uint32_t h = wwp_arg(c, 0), hi_va = wwp_arg(c, 2), method = wwp_arg(c, 3);
        int32_t dist = (int32_t)wwp_arg(c, 1);
        if (h >= 0x1001u && h < 0x1000u + WWP_MAX_FILES && p->files[h - 0x1000u].fp) {
            FILE* fp = p->files[h - 0x1000u].fp;
            int whence = (method == 1u) ? SEEK_CUR : (method == 2u ? SEEK_END : SEEK_SET);
            fseek(fp, dist, whence);
            long pos = ftell(fp);
            if (hi_va) mem_wr32(c->mem, hi_va, 0u);
            wwp_ret(c, 4, (uint32_t)pos);
            return true;
        }
        wwp_ret(c, 4, UINT32_MAX);
        return true;
    }
    if (!strcmp(name, "GetFileSize")) {
        uint32_t h = wwp_arg(c, 0), hi_va = wwp_arg(c, 1);
        if (h >= 0x1001u && h < 0x1000u + WWP_MAX_FILES && p->files[h - 0x1000u].fp) {
            FILE* fp = p->files[h - 0x1000u].fp;
            long cur = ftell(fp);
            fseek(fp, 0, SEEK_END);
            long sz = ftell(fp);
            fseek(fp, cur, SEEK_SET);
            if (hi_va) mem_wr32(c->mem, hi_va, 0u);
            wwp_ret(c, 2, (uint32_t)sz);
            return true;
        }
        wwp_ret(c, 2, UINT32_MAX);
        return true;
    }
    if (!strcmp(name, "FlushFileBuffers")) {
        uint32_t h = wwp_arg(c, 0);
        if (h >= 0x1001u && h < 0x1000u + WWP_MAX_FILES && p->files[h - 0x1000u].fp) fflush(p->files[h - 0x1000u].fp);
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "SetEndOfFile")) {
        uint32_t h = wwp_arg(c, 0);
        if (h >= 0x1001u && h < 0x1000u + WWP_MAX_FILES && p->files[h - 0x1000u].fp) {
            FILE* fp = p->files[h - 0x1000u].fp;
            fflush(fp);
            long pos = ftell(fp);
            (void)ftruncate(fileno(fp), pos);
        }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetFileTime")) {
        uint32_t c_va = wwp_arg(c, 1), a_va = wwp_arg(c, 2), w_va = wwp_arg(c, 3);
        uint32_t lo, hi; unix_to_filetime(time(NULL), &lo, &hi);
        if (c_va) { mem_wr32(c->mem, c_va, lo); mem_wr32(c->mem, c_va + 4u, hi); }
        if (a_va) { mem_wr32(c->mem, a_va, lo); mem_wr32(c->mem, a_va + 4u, hi); }
        if (w_va) { mem_wr32(c->mem, w_va, lo); mem_wr32(c->mem, w_va + 4u, hi); }
        wwp_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "SetFileTime")) { wwp_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "LockFile") || !strcmp(name, "UnlockFile")) { wwp_ret(c, 5, 1u); return true; }
    if (!strcmp(name, "CloseHandle")) {
        uint32_t h = wwp_arg(c, 0);
        if (h >= 0x1001u && h < 0x1000u + WWP_MAX_FILES && p->files[h - 0x1000u].fp) {
            fclose(p->files[h - 0x1000u].fp);
            p->files[h - 0x1000u].fp = NULL;
        } else if (h >= 0x3000u && h < 0x3000u + WWP_MAX_MAPPINGS) {
            p->mappings[h - 0x3000u].active = false;
        }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "CreateFileMappingA")) {
        uint32_t fh = wwp_arg(c, 0), sz_lo = wwp_arg(c, 4);
        for (int i = 0; i < WWP_MAX_MAPPINGS; i++) {
            if (!p->mappings[i].active) {
                p->mappings[i].active = true;
                p->mappings[i].file_handle = fh;
                p->mappings[i].size = sz_lo;
                p->mappings[i].view_va = 0;
                wwp_ret(c, 6, 0x3000u + (uint32_t)i);
                return true;
            }
        }
        wwp_ret(c, 6, 0u);
        return true;
    }
    if (!strcmp(name, "MapViewOfFile")) {
        uint32_t mh = wwp_arg(c, 0), off_lo = wwp_arg(c, 3), bytes = wwp_arg(c, 4);
        if (mh >= 0x3000u && mh < 0x3000u + WWP_MAX_MAPPINGS && p->mappings[mh - 0x3000u].active) {
            WWPMapping* m = &p->mappings[mh - 0x3000u];
            uint32_t fh = m->file_handle;
            if (fh >= 0x1001u && fh < 0x1000u + WWP_MAX_FILES && p->files[fh - 0x1000u].fp) {
                FILE* fp = p->files[fh - 0x1000u].fp;
                fseek(fp, 0, SEEK_END);
                long sz = ftell(fp);
                uint32_t map_sz = bytes ? bytes : (uint32_t)(sz > (long)off_lo ? sz - (long)off_lo : 0);
                uint32_t va = wwp_heap_alloc(p, map_sz ? map_sz : 4096u, true);
                fseek(fp, (long)off_lo, SEEK_SET);
                if (map_sz) (void)fread(c->mem + va, 1, map_sz, fp);
                m->view_va = va;
                wwp_ret(c, 5, va);
                return true;
            }
            uint32_t va = wwp_heap_alloc(p, bytes ? bytes : (m->size ? m->size : 4096u), true);
            m->view_va = va;
            wwp_ret(c, 5, va);
            return true;
        }
        wwp_ret(c, 5, 0u);
        return true;
    }
    if (!strcmp(name, "UnmapViewOfFile")) {
        wwp_heap_free(p, wwp_arg(c, 0));
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetFileAttributesA")) {
        uint32_t p_va = wwp_arg(c, 0);
        bool is_dir = false;
        if (!wwp_vfs_stat(p, p_va ? (const char*)(c->mem + p_va) : "", &is_dir, NULL)) {
            p->last_error = 2u;
            wwp_ret(c, 1, UINT32_MAX);
            return true;
        }
        wwp_ret(c, 1, is_dir ? 0x10u : 0x80u);
        return true;
    }
    if (!strcmp(name, "SetFileAttributesA")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "CreateDirectoryA")) {
        uint32_t p_va = wwp_arg(c, 0);
        char hp[1024];
        if (wwp_resolve_path(p, p_va ? (const char*)(c->mem + p_va) : "", true, hp, sizeof(hp))) mkdir_p(hp);
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "DeleteFileA")) {
        uint32_t p_va = wwp_arg(c, 0);
        char hp[1024];
        if (wwp_resolve_path(p, p_va ? (const char*)(c->mem + p_va) : "", true, hp, sizeof(hp))) unlink(hp);
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "CopyFileA")) {
        uint32_t src_va = wwp_arg(c, 0), dst_va = wwp_arg(c, 1), fail_exists = wwp_arg(c, 2);
        const char* src = src_va ? (const char*)(c->mem + src_va) : "";
        const char* dst = dst_va ? (const char*)(c->mem + dst_va) : "";
        char dst_hp[1024];
        if (fail_exists && wwp_vfs_stat(p, dst, NULL, NULL)) {
            p->last_error = 80u;
            wwp_ret(c, 3, 0u);
            return true;
        }
        uint8_t* buf = NULL;
        size_t sz = 0;
        bool ok = false;
        if (wwp_vfs_read_all(p, src, &buf, &sz) && wwp_resolve_path(p, dst, true, dst_hp, sizeof(dst_hp))) {
            FILE* f = fopen(dst_hp, "wb");
            if (f) {
                if (sz) fwrite(buf, 1, sz, f);
                fclose(f);
                ok = true;
            }
        }
        free(buf);
        wwp_ret(c, 3, ok ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "MoveFileA") || !strcmp(name, "MoveFileExA")) {
        bool ex = !strcmp(name, "MoveFileExA");
        uint32_t src_va = wwp_arg(c, 0), dst_va = wwp_arg(c, 1);
        const char* src = src_va ? (const char*)(c->mem + src_va) : "";
        const char* dst = dst_va ? (const char*)(c->mem + dst_va) : "";
        char src_hp[1024], dst_hp[1024];
        bool ok = false;
        if (wwp_resolve_path(p, src, false, src_hp, sizeof(src_hp)) &&
            wwp_resolve_path(p, dst, true, dst_hp, sizeof(dst_hp))) {
            ok = (rename(src_hp, dst_hp) == 0);
        }
        if (!ok) {
            uint8_t* buf = NULL; size_t sz = 0;
            if (wwp_vfs_read_all(p, src, &buf, &sz) && wwp_resolve_path(p, dst, true, dst_hp, sizeof(dst_hp))) {
                FILE* f = fopen(dst_hp, "wb");
                if (f) { if (sz) fwrite(buf, 1, sz, f); fclose(f); ok = true; }
            }
            free(buf);
        }
        wwp_ret(c, ex ? 3 : 2, ok ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "FindFirstFileA")) {
        uint32_t pat_va = wwp_arg(c, 0), data_va = wwp_arg(c, 1);
        const char* raw = pat_va ? (const char*)(c->mem + pat_va) : "*";
        char copy[512]; snprintf(copy, sizeof(copy), "%s", raw);
        for (char* s = copy; *s; s++) if (*s == '\\') *s = '/';
        char* slash = strrchr(copy, '/');
        char dir_part[512] = ".";
        char pat_part[128] = "*";
        if (slash) {
            *slash = '\0';
            snprintf(dir_part, sizeof(dir_part), "%s", copy[0] ? copy : ".");
            snprintf(pat_part, sizeof(pat_part), "%s", slash + 1);
        } else {
            snprintf(pat_part, sizeof(pat_part), "%s", copy);
        }
        char** names = NULL;
        bool* is_dirs = NULL;
        uint32_t* sizes = NULL;
        uint32_t count = 0;
        if (!wwp_vfs_list_dir(p, dir_part, &names, &is_dirs, &sizes, &count)) {
            p->last_error = 2u;
            wwp_ret(c, 2, UINT32_MAX);
            return true;
        }
        int slot = -1;
        for (int i = 0; i < WWP_MAX_FINDS; i++) if (!p->finds[i].active) { slot = i; break; }
        if (slot < 0) {
            for (uint32_t i = 0; i < count; i++) free(names[i]);
            free(names); free(is_dirs); free(sizes);
            wwp_ret(c, 2, UINT32_MAX);
            return true;
        }
        WWPFindSlot* fs = &p->finds[slot];
        memset(fs, 0, sizeof(*fs));
        fs->active = true;
        snprintf(fs->dir, sizeof(fs->dir), "%s", dir_part);
        snprintf(fs->pattern, sizeof(fs->pattern), "%s", pat_part);
        fs->entries = names;
        fs->is_dirs = is_dirs;
        fs->sizes = sizes;
        fs->count = count;
        if (!fill_find_data(p, fs, data_va)) {
            for (uint32_t i = 0; i < fs->count; i++) free(fs->entries[i]);
            free(fs->entries); free(fs->is_dirs); free(fs->sizes);
            fs->entries = NULL; fs->is_dirs = NULL; fs->sizes = NULL; fs->active = false;
            p->last_error = 2u;
            wwp_ret(c, 2, UINT32_MAX);
            return true;
        }
        wwp_ret(c, 2, 0x2000u + (uint32_t)slot);
        return true;
    }
    if (!strcmp(name, "FindNextFileA")) {
        uint32_t h = wwp_arg(c, 0), data_va = wwp_arg(c, 1);
        if (h >= 0x2000u && h < 0x2000u + WWP_MAX_FINDS && p->finds[h - 0x2000u].active) {
            if (fill_find_data(p, &p->finds[h - 0x2000u], data_va)) { wwp_ret(c, 2, 1u); return true; }
        }
        p->last_error = 18u;
        wwp_ret(c, 2, 0u);
        return true;
    }
    if (!strcmp(name, "FindClose")) {
        uint32_t h = wwp_arg(c, 0);
        if (h >= 0x2000u && h < 0x2000u + WWP_MAX_FINDS && p->finds[h - 0x2000u].active) {
            WWPFindSlot* fs = &p->finds[h - 0x2000u];
            for (uint32_t i = 0; i < fs->count; i++) free(fs->entries[i]);
            free(fs->entries); free(fs->is_dirs); free(fs->sizes);
            fs->entries = NULL; fs->is_dirs = NULL; fs->sizes = NULL; fs->active = false;
        }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetFullPathNameA")) {
        uint32_t src = wwp_arg(c, 0), sz = wwp_arg(c, 1), dst = wwp_arg(c, 2), fp_va = wwp_arg(c, 3);
        const char* s = src ? (const char*)(c->mem + src) : "";
        char full[512];
        if (s[0] && s[1] == ':') snprintf(full, sizeof(full), "%s", s);
        else {
            const char* cd = p->cur_dir[0] ? p->cur_dir : "C:\\WWP";
            if (s[0] == '\\' || s[0] == '/') snprintf(full, sizeof(full), "C:%s", s);
            else snprintf(full, sizeof(full), "%s\\%s", cd, s);
        }
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", full);
        if (fp_va && dst) {
            char* sl = strrchr((char*)(c->mem + dst), '\\');
            mem_wr32(c->mem, fp_va, sl ? (uint32_t)((sl + 1) - (char*)(c->mem + dst)) + dst : dst);
        }
        wwp_ret(c, 4, (uint32_t)strlen(full));
        return true;
    }
    if (!strcmp(name, "GetLogicalDrives")) { wwp_ret(c, 0, 0x04u); return true; } // C:
    if (!strcmp(name, "GetDriveTypeA")) { wwp_ret(c, 1, 3u); return true; } // DRIVE_FIXED
    if (!strcmp(name, "GetDiskFreeSpaceExA")) {
        uint32_t avail = wwp_arg(c, 1), total = wwp_arg(c, 2), freeb = wwp_arg(c, 3);
        uint64_t bytes = 1024ull * 1024ull * 1024ull * 4ull; // 4 GB free
        if (avail) { mem_wr32(c->mem, avail, (uint32_t)bytes); mem_wr32(c->mem, avail + 4, (uint32_t)(bytes >> 32)); }
        if (total) { mem_wr32(c->mem, total, (uint32_t)bytes); mem_wr32(c->mem, total + 4, (uint32_t)(bytes >> 32)); }
        if (freeb) { mem_wr32(c->mem, freeb, (uint32_t)bytes); mem_wr32(c->mem, freeb + 4, (uint32_t)(bytes >> 32)); }
        wwp_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "GetDiskFreeSpaceA")) {
        uint32_t a = wwp_arg(c, 1), b = wwp_arg(c, 2), fc = wwp_arg(c, 3), tc = wwp_arg(c, 4);
        if (a) mem_wr32(c->mem, a, 8u);
        if (b) mem_wr32(c->mem, b, 512u);
        if (fc) mem_wr32(c->mem, fc, 262144u);
        if (tc) mem_wr32(c->mem, tc, 524288u);
        wwp_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "GetVolumeInformationA")) {
        uint32_t vol_va = wwp_arg(c, 1), vol_sz = wwp_arg(c, 2);
        uint32_t ser_va = wwp_arg(c, 3), max_va = wwp_arg(c, 4), flags_va = wwp_arg(c, 5);
        uint32_t fs_va = wwp_arg(c, 6), fs_sz = wwp_arg(c, 7);
        if (vol_va && vol_sz > 0) c->mem[vol_va] = '\0';
        if (ser_va) mem_wr32(c->mem, ser_va, 0x12345678u);
        if (max_va) mem_wr32(c->mem, max_va, 255u);
        if (flags_va) mem_wr32(c->mem, flags_va, 0x00000007u); // FS_CASE_SENSITIVE | FS_CASE_IS_PRESERVED | FS_UNICODE_STORED_ON_DISK
        if (fs_va && fs_sz > 0) snprintf((char*)(c->mem + fs_va), fs_sz, "NTFS");
        wwp_ret(c, 8, 1u);
        return true;
    }

    // Strings, Locale & Codepage
    if (!strcmp(name, "lstrlenA")) {
        uint32_t s = wwp_arg(c, 0);
        wwp_ret(c, 1, s ? (uint32_t)strlen((const char*)(c->mem + s)) : 0u);
        return true;
    }
    if (!strcmp(name, "lstrcpyA")) {
        uint32_t d = wwp_arg(c, 0), s = wwp_arg(c, 1);
        if (d && s) strcpy((char*)(c->mem + d), (const char*)(c->mem + s));
        wwp_ret(c, 2, d);
        return true;
    }
    if (!strcmp(name, "lstrcpynA")) {
        uint32_t d = wwp_arg(c, 0), s = wwp_arg(c, 1), n = wwp_arg(c, 2);
        if (d && s && n > 0) snprintf((char*)(c->mem + d), n, "%s", (const char*)(c->mem + s));
        wwp_ret(c, 3, d);
        return true;
    }
    if (!strcmp(name, "lstrcatA")) {
        uint32_t d = wwp_arg(c, 0), s = wwp_arg(c, 1);
        if (d && s) strcat((char*)(c->mem + d), (const char*)(c->mem + s));
        wwp_ret(c, 2, d);
        return true;
    }
    if (!strcmp(name, "lstrcmpA")) {
        uint32_t a = wwp_arg(c, 0), b = wwp_arg(c, 1);
        wwp_ret(c, 2, (uint32_t)strcmp((const char*)(c->mem + a), (const char*)(c->mem + b)));
        return true;
    }
    if (!strcmp(name, "lstrcmpW")) {
        uint32_t a = wwp_arg(c, 0), b = wwp_arg(c, 1);
        int res = 0;
        for (uint32_t i = 0;; i++) {
            uint16_t ca = mem_rd16(c->mem, a + i * 2u), cb = mem_rd16(c->mem, b + i * 2u);
            if (ca != cb) { res = ca < cb ? -1 : 1; break; }
            if (!ca) break;
        }
        wwp_ret(c, 2, (uint32_t)res);
        return true;
    }
    if (!strcmp(name, "MultiByteToWideChar")) {
        uint32_t src = wwp_arg(c, 2), dst = wwp_arg(c, 4);
        int32_t slen = (int32_t)wwp_arg(c, 3), dlen = (int32_t)wwp_arg(c, 5);
        if (slen < 0) slen = (int32_t)strlen((const char*)(c->mem + src)) + 1;
        if (dlen == 0) { wwp_ret(c, 6, (uint32_t)slen); return true; }
        int32_t n = slen < dlen ? slen : dlen;
        for (int32_t i = 0; i < n; i++) mem_wr16(c->mem, dst + (uint32_t)i * 2u, c->mem[src + (uint32_t)i]);
        wwp_ret(c, 6, (uint32_t)n);
        return true;
    }
    if (!strcmp(name, "WideCharToMultiByte")) {
        uint32_t src = wwp_arg(c, 2), dst = wwp_arg(c, 4);
        int32_t slen = (int32_t)wwp_arg(c, 3), dlen = (int32_t)wwp_arg(c, 5);
        if (slen < 0) {
            slen = 0;
            while (mem_rd16(c->mem, src + (uint32_t)slen * 2u)) slen++;
            slen++;
        }
        if (dlen == 0) { wwp_ret(c, 8, (uint32_t)slen); return true; }
        int32_t n = slen < dlen ? slen : dlen;
        for (int32_t i = 0; i < n; i++) c->mem[dst + (uint32_t)i] = (uint8_t)(mem_rd16(c->mem, src + (uint32_t)i * 2u) & 0xffu);
        wwp_ret(c, 8, (uint32_t)n);
        return true;
    }
    if (!strcmp(name, "GetCPInfo")) {
        uint32_t lp = wwp_arg(c, 1);
        if (lp) { memset(c->mem + lp, 0, 20); mem_wr32(c->mem, lp, 1u); c->mem[lp + 4u] = '?'; }
        wwp_ret(c, 2, 1u);
        return true;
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
        return true;
    }
    if (!strcmp(name, "LCMapStringA") || !strcmp(name, "LCMapStringW")) {
        bool w = !strcmp(name, "LCMapStringW");
        uint32_t flags = wwp_arg(c, 1), src = wwp_arg(c, 2), dst = wwp_arg(c, 4);
        int32_t slen = (int32_t)wwp_arg(c, 3), dlen = (int32_t)wwp_arg(c, 5);
        if (slen < 0) slen = w ? 1 : (int32_t)strlen((const char*)(c->mem + src)) + 1;
        if (dlen == 0) { wwp_ret(c, 6, (uint32_t)slen); return true; }
        int32_t n = slen < dlen ? slen : dlen;
        for (int32_t i = 0; i < n; i++) {
            unsigned ch = w ? mem_rd16(c->mem, src + (uint32_t)i * 2u) : c->mem[src + (uint32_t)i];
            if (flags & 0x100u) ch = (unsigned)tolower((int)ch);
            else if (flags & 0x200u) ch = (unsigned)toupper((int)ch);
            if (w) mem_wr16(c->mem, dst + (uint32_t)i * 2u, (uint16_t)ch);
            else c->mem[dst + (uint32_t)i] = (uint8_t)ch;
        }
        wwp_ret(c, 6, (uint32_t)n);
        return true;
    }
    if (!strcmp(name, "CompareStringA") || !strcmp(name, "CompareStringW")) {
        wwp_ret(c, 6, 2u); return true; // CSTR_EQUAL
    }
    if (!strcmp(name, "GetUserDefaultLCID") || !strcmp(name, "GetSystemDefaultLCID") || !strcmp(name, "GetThreadLocale")) {
        wwp_ret(c, 0, 0x0409u); return true;
    }
    if (!strcmp(name, "ConvertDefaultLocale")) { wwp_ret(c, 1, 0x0409u); return true; }
    if (!strcmp(name, "IsValidCodePage") || !strcmp(name, "IsValidLocale")) {
        wwp_ret(c, !strcmp(name, "IsValidCodePage") ? 1 : 2, 1u); return true;
    }
    if (!strcmp(name, "GetLocaleInfoA") || !strcmp(name, "GetLocaleInfoW")) {
        bool w = !strcmp(name, "GetLocaleInfoW");
        uint32_t dst = wwp_arg(c, 2), sz = wwp_arg(c, 3);
        const char* val = "1252";
        uint32_t len = (uint32_t)strlen(val) + 1u;
        if (dst && sz > 0) {
            for (uint32_t i = 0; i < len && i < sz; i++) {
                if (w) mem_wr16(c->mem, dst + i * 2u, (uint16_t)(unsigned char)val[i]);
                else c->mem[dst + i] = (uint8_t)val[i];
            }
        }
        wwp_ret(c, 4, len);
        return true;
    }
    if (!strcmp(name, "EnumSystemLocalesA")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "GetDateFormatA") || !strcmp(name, "GetTimeFormatA")) {
        uint32_t dst = wwp_arg(c, 4), sz = wwp_arg(c, 5);
        const char* val = !strcmp(name, "GetDateFormatA") ? "2026-12-25" : "12:00:00";
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", val);
        wwp_ret(c, 6, (uint32_t)strlen(val) + 1u);
        return true;
    }
    if (!strcmp(name, "MulDiv")) {
        int64_t a = (int32_t)wwp_arg(c, 0), b = (int32_t)wwp_arg(c, 1), d = (int32_t)wwp_arg(c, 2);
        int32_t r = d ? (int32_t)((a * b + (d > 0 ? d / 2 : -d / 2)) / d) : -1;
        wwp_ret(c, 3, (uint32_t)r);
        return true;
    }
    if (!strcmp(name, "OutputDebugStringA")) {
        uint32_t s = wwp_arg(c, 0);
        if (s) fprintf(stderr, "[WWP Debug] %s\n", (const char*)(c->mem + s));
        wwp_ret(c, 1, 0);
        return true;
    }
    if (!strcmp(name, "FormatMessageA")) { wwp_ret(c, 7, 0u); return true; }
    if (!strcmp(name, "GetProfileIntA")) { wwp_ret(c, 3, wwp_arg(c, 2)); return true; }
    if (!strcmp(name, "GetPrivateProfileIntA")) {
        uint32_t app_va = wwp_arg(c, 0), key_va = wwp_arg(c, 1);
        uint32_t def_val = wwp_arg(c, 2), file_va = wwp_arg(c, 3);
        const char* app = app_va ? (const char*)(c->mem + app_va) : NULL;
        const char* key = key_va ? (const char*)(c->mem + key_va) : NULL;
        const char* file = file_va ? (const char*)(c->mem + file_va) : NULL;
        char buf[128] = "";
        uint32_t res = def_val;
        if (app && key && file && wwp_ini_read_value(p, file, app, key, buf, sizeof(buf), NULL) && buf[0]) {
            char* endp = NULL;
            long v = strtol(buf, &endp, 0);
            if (endp != buf) res = (uint32_t)(int32_t)v;
        }
        wwp_ret(c, 4, res);
        return true;
    }
    if (!strcmp(name, "GetProfileStringA") || !strcmp(name, "GetPrivateProfileStringA")) {
        bool priv = !strcmp(name, "GetPrivateProfileStringA");
        uint32_t app_va = wwp_arg(c, 0), key_va = wwp_arg(c, 1);
        uint32_t def_va = wwp_arg(c, 2), dst = wwp_arg(c, 3), sz = wwp_arg(c, 4);
        uint32_t file_va = priv ? wwp_arg(c, 5) : 0u;
        const char* app = app_va ? (const char*)(c->mem + app_va) : NULL;
        const char* key = key_va ? (const char*)(c->mem + key_va) : NULL;
        const char* def = def_va ? (const char*)(c->mem + def_va) : "";
        const char* file = file_va ? (const char*)(c->mem + file_va) : NULL;
        uint32_t out_len = 0;
        if (priv && file && file[0] &&
            wwp_ini_read_value(p, file, app, key, dst ? (char*)(c->mem + dst) : NULL, sz, &out_len)) {
            wwp_ret(c, 6, out_len);
            return true;
        }
        if (dst && sz > 0) {
            if (!app || !key) {
                c->mem[dst] = '\0';
                if (sz > 1u) c->mem[dst + 1u] = '\0';
                out_len = 0u;
            } else {
                const char* ds = NULL; size_t dl = 0;
                // Win32 strips trailing spaces from lpDefault
                size_t raw_dl = strlen(def);
                while (raw_dl > 0 && def[raw_dl - 1] == ' ') raw_dl--;
                ds = def; dl = raw_dl;
                uint32_t copy = (dl < sz - 1u) ? (uint32_t)dl : (sz - 1u);
                if (copy) memcpy(c->mem + dst, ds, copy);
                c->mem[dst + copy] = '\0';
                out_len = copy;
            }
        }
        wwp_ret(c, priv ? 6 : 5, out_len);
        return true;
    }
    if (!strcmp(name, "WriteProfileStringA") || !strcmp(name, "WriteProfileSectionA")) {
        wwp_ret(c, !strcmp(name, "WriteProfileStringA") ? 3 : 2, 1u); return true;
    }
    if (!strcmp(name, "WritePrivateProfileStringA")) {
        uint32_t app_va = wwp_arg(c, 0), key_va = wwp_arg(c, 1);
        uint32_t val_va = wwp_arg(c, 2), file_va = wwp_arg(c, 3);
        const char* app = app_va ? (const char*)(c->mem + app_va) : NULL;
        const char* key = key_va ? (const char*)(c->mem + key_va) : NULL;
        const char* val = val_va ? (const char*)(c->mem + val_va) : NULL;
        const char* file = file_va ? (const char*)(c->mem + file_va) : NULL;
        bool ok = (app && file) ? wwp_ini_write_value(p, file, app, key, val) : true;
        wwp_ret(c, 4, ok ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "SetEnvironmentVariableA")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "WriteConsoleA") || !strcmp(name, "WriteConsoleW")) {
        uint32_t n = wwp_arg(c, 2), w = wwp_arg(c, 3);
        if (w) mem_wr32(c->mem, w, n);
        wwp_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "CreateSemaphoreA")) { wwp_ret(c, 4, 0x61000001u); return true; }
    if (!strcmp(name, "WaitForSingleObject")) { wwp_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "DuplicateHandle")) {
        uint32_t dst = wwp_arg(c, 3);
        if (dst) mem_wr32(c->mem, dst, wwp_arg(c, 1));
        wwp_ret(c, 7, 1u);
        return true;
    }
    if (!strcmp(name, "CreateThread")) {
        uint32_t start_va = wwp_arg(c, 2), param = wwp_arg(c, 3), flags = wwp_arg(c, 4), tid_va = wwp_arg(c, 5);
        if (tid_va) mem_wr32(c->mem, tid_va, 0x1010u);
        fprintf(stderr, "[WWP] CreateThread(start=0x%08x, param=0x%08x, flags=0x%x)\n", start_va, param, flags);
        // One-shot DirectSound music stream initializer (0x48f200): creates the IDirectSoundBuffer
        // at [param+0x1a0], fills initial audio data, sets [param+0x180]=1, and returns immediately.
        if (start_va == 0x0048f200u) {
            uint32_t saved_esp = c->esp;
            push32(c, param);
            push32(c, 0xdeadf010u);
            recomp_dispatch(c, start_va);
            c->esp = saved_esp;
        }
        wwp_ret(c, 6, 0x62000001u);
        return true;
    }
    if (!strcmp(name, "ExitThread")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "SuspendThread") || !strcmp(name, "ResumeThread")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "CreateEventA")) { wwp_ret(c, 4, 0x63000001u); return true; }
    if (!strcmp(name, "SetEvent") || !strcmp(name, "ResetEvent") || !strcmp(name, "PulseEvent")) {
        wwp_ret(c, 1, 1u); return true;
    }
    if (!strcmp(name, "GetExitCodeThread")) {
        uint32_t lp = wwp_arg(c, 1);
        if (lp) mem_wr32(c->mem, lp, 0u);
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "CreateToolhelp32Snapshot")) { wwp_ret(c, 2, UINT32_MAX); return true; }
    if (!strcmp(name, "Process32First") || !strcmp(name, "Process32Next") ||
        !strcmp(name, "Module32First") || !strcmp(name, "Module32Next")) {
        wwp_ret(c, 2, 0u); return true;
    }
    if (!strcmp(name, "CreateProcessA")) {
        uint32_t app_va = wwp_arg(c, 0), cmd_va = wwp_arg(c, 1);
        uint32_t cwd_va = wwp_arg(c, 7), pi_va = wwp_arg(c, 9);
        const char* app = app_va ? (const char*)(c->mem + app_va) : "";
        const char* cmd = cmd_va ? (const char*)(c->mem + cmd_va) : "";
        const char* cwd = cwd_va ? (const char*)(c->mem + cwd_va) : NULL;
        if ((app[0] && strcasestr(app, "landgen")) || (cmd[0] && strcasestr(cmd, "landgen"))) {
            const char* full_cmd = cmd[0] ? cmd : app;
            int rc = wwp_run_landgen(p, full_cmd, cwd);
            if (pi_va) {
                mem_wr32(c->mem, pi_va + 0u, 0x64000001u); // hProcess (signaled immediately)
                mem_wr32(c->mem, pi_va + 4u, 0x64000002u); // hThread
                mem_wr32(c->mem, pi_va + 8u, 0x2001u);     // dwProcessId
                mem_wr32(c->mem, pi_va + 12u, 0x2002u);    // dwThreadId
            }
            wwp_ret(c, 10, rc >= 0 ? 1u : 0u);
            return true;
        }
        fprintf(stderr, "[WWP] CreateProcessA ignored: app='%s' cmd='%s'\n", app, cmd);
        wwp_ret(c, 10, 0u);
        return true;
    }
    if (!strcmp(name, "GetStartupInfoW")) {
        uint32_t lp = wwp_arg(c, 0);
        if (lp) { memset(c->mem + lp, 0, 68); mem_wr32(c->mem, lp, 68u); }
        wwp_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "LoadLibraryExA")) {
        uint32_t nm_va = wwp_arg(c, 0);
        const char* nm = nm_va ? (const char*)(c->mem + nm_va) : "";
        uint32_t h = 0x70000000u + (wwp_register_thunk(p, nm, "__mod__") & 0xffffu);
        wwp_ret(c, 3, h);
        return true;
    }
    if (!strcmp(name, "LoadLibraryW")) {
        uint32_t nm_va = wwp_arg(c, 0);
        char nm[128] = {0};
        if (nm_va) {
            for (int i = 0; i < 127; i++) {
                uint16_t ch = mem_rd16(c->mem, nm_va + (uint32_t)i * 2u);
                nm[i] = (char)(ch & 0xffu);
                if (!ch) break;
            }
        }
        uint32_t h = 0x70000000u + (wwp_register_thunk(p, nm, "__mod__") & 0xffffu);
        wwp_ret(c, 1, h);
        return true;
    }
    if (!strcmp(name, "GetModuleHandleW")) {
        uint32_t nm_va = wwp_arg(c, 0);
        if (!nm_va) { wwp_ret(c, 1, WWP_EXE_IMAGE_BASE); return true; }
        char nm[128] = {0};
        for (int i = 0; i < 127; i++) {
            uint16_t ch = mem_rd16(c->mem, nm_va + (uint32_t)i * 2u);
            nm[i] = (char)(ch & 0xffu);
            if (!ch) break;
        }
        if (!strcasecmp(nm, "w2.exe") || !strcasecmp(nm, "w2")) { wwp_ret(c, 1, WWP_EXE_IMAGE_BASE); return true; }
        uint32_t h = 0x70000000u + (wwp_register_thunk(p, nm, "__mod__") & 0xffffu);
        wwp_ret(c, 1, h);
        return true;
    }
    if (!strcmp(name, "FlsAlloc")) {
        for (uint32_t i = 0; i < 64u; i++) {
            if (!(p->tls_used & (1ull << i))) {
                p->tls_used |= (1ull << i);
                p->tls[i] = 0u;
                wwp_ret(c, 1, i);
                return true;
            }
        }
        wwp_ret(c, 1, UINT32_MAX);
        return true;
    }
    if (!strcmp(name, "FlsGetValue")) {
        uint32_t idx = wwp_arg(c, 0);
        wwp_ret(c, 1, idx < 64u ? p->tls[idx] : 0u);
        return true;
    }
    if (!strcmp(name, "FlsSetValue")) {
        uint32_t idx = wwp_arg(c, 0), val = wwp_arg(c, 1);
        if (idx < 64u) p->tls[idx] = val;
        wwp_ret(c, 2, idx < 64u ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "FlsFree")) {
        uint32_t idx = wwp_arg(c, 0);
        if (idx < 64u) { p->tls_used &= ~(1ull << idx); p->tls[idx] = 0u; }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "InitializeCriticalSectionEx")) { wwp_ret(c, 3, 1u); return true; }
    if (!strcmp(name, "GetTickCount64")) {
        uint64_t ms = wwp_now_ms(p);
        c->edx = (uint32_t)(ms >> 32);
        wwp_ret(c, 0, (uint32_t)ms);
        return true;
    }
    if (!strcmp(name, "GlobalSize")) {
        uint32_t h = wwp_arg(c, 0);
        wwp_ret(c, 1, wwp_heap_size(p, h));
        return true;
    }
    if (!strcmp(name, "LocalLock")) { wwp_ret(c, 1, wwp_arg(c, 0)); return true; }
    if (!strcmp(name, "LocalUnlock")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "lstrlenW")) {
        uint32_t s = wwp_arg(c, 0), n = 0;
        if (s) { while (mem_rd16(c->mem, s + n * 2u)) n++; }
        wwp_ret(c, 1, n);
        return true;
    }
    if (!strcmp(name, "lstrcmpiA")) {
        uint32_t a = wwp_arg(c, 0), b = wwp_arg(c, 1);
        wwp_ret(c, 2, (uint32_t)strcasecmp(a ? (const char*)(c->mem + a) : "", b ? (const char*)(c->mem + b) : ""));
        return true;
    }
    if (!strcmp(name, "FindResourceW") || !strcmp(name, "FindResourceExW")) {
        bool ex = !strcmp(name, "FindResourceExW");
        uint32_t name_va = wwp_arg(c, ex ? 2 : 1);
        uint32_t type_va = wwp_arg(c, ex ? 1 : 2);
        char nbuf[128] = {0}, tbuf[128] = {0};
        const char* rname = NULL;
        const char* tname = NULL;
        if (name_va >= 0x10000u) {
            for (int i = 0; i < 127; i++) {
                uint16_t ch = mem_rd16(c->mem, name_va + (uint32_t)i * 2u);
                nbuf[i] = (char)(ch & 0xffu);
                if (!ch) break;
            }
            rname = nbuf;
        }
        if (type_va >= 0x10000u) {
            for (int i = 0; i < 127; i++) {
                uint16_t ch = mem_rd16(c->mem, type_va + (uint32_t)i * 2u);
                tbuf[i] = (char)(ch & 0xffu);
                if (!ch) break;
            }
            tname = tbuf;
        }
        uint32_t data_va = 0, sz = 0;
        if (wwp_find_resource(p, type_va < 0x10000u ? type_va : 0u, tname,
                              name_va < 0x10000u ? name_va : 0u, rname, &data_va, &sz)) {
            uint32_t h = wwp_heap_alloc(p, 8, false);
            mem_wr32(c->mem, h, data_va);
            mem_wr32(c->mem, h + 4u, sz);
            wwp_ret(c, ex ? 4 : 3, h);
            return true;
        }
        wwp_ret(c, ex ? 4 : 3, 0u);
        return true;
    }
    if (!strcmp(name, "GetCurrentDirectoryW")) {
        uint32_t n = wwp_arg(c, 0), dst = wwp_arg(c, 1);
        const char* s = p->cur_dir[0] ? p->cur_dir : "C:\\WWP";
        uint32_t len = (uint32_t)strlen(s);
        if (dst && n > 0) {
            for (uint32_t i = 0; i <= len && i < n; i++) mem_wr16(c->mem, dst + i * 2u, (uint16_t)(unsigned char)s[i]);
        }
        wwp_ret(c, 2, len);
        return true;
    }
    if (!strcmp(name, "SetCurrentDirectoryW")) {
        uint32_t src = wwp_arg(c, 0);
        bool ok = false;
        if (src) {
            char tmp[512] = {0};
            for (int i = 0; i < 511; i++) {
                uint16_t ch = mem_rd16(c->mem, src + (uint32_t)i * 2u);
                tmp[i] = (char)(ch & 0xffu);
                if (!ch) break;
            }
            ok = wwp_set_cur_dir(p, tmp);
        }
        wwp_ret(c, 1, ok ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "GetSystemDirectoryW")) {
        uint32_t dst = wwp_arg(c, 0), n = wwp_arg(c, 1);
        const char* s = "C:\\WINDOWS\\system32";
        uint32_t len = (uint32_t)strlen(s);
        if (dst && n > 0) {
            for (uint32_t i = 0; i <= len && i < n; i++) mem_wr16(c->mem, dst + i * 2u, (uint16_t)(unsigned char)s[i]);
        }
        wwp_ret(c, 2, len);
        return true;
    }
    if (!strcmp(name, "GetTempPathA")) {
        uint32_t sz = wwp_arg(c, 0), dst = wwp_arg(c, 1);
        const char* s = "C:\\WWP\\User\\";
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", s);
        wwp_ret(c, 2, (uint32_t)strlen(s));
        return true;
    }
    if (!strcmp(name, "GetTempFileNameA")) {
        uint32_t dir_va = wwp_arg(c, 0), pfx_va = wwp_arg(c, 1), uniq = wwp_arg(c, 2), dst = wwp_arg(c, 3);
        static uint32_t s_tmp_seq = 1u;
        uint32_t id = uniq ? uniq : s_tmp_seq++;
        const char* dir = dir_va ? (const char*)(c->mem + dir_va) : "C:\\WWP\\User";
        const char* pfx = pfx_va ? (const char*)(c->mem + pfx_va) : "wwp";
        if (dst) snprintf((char*)(c->mem + dst), 260, "%s\\%s%04x.tmp", dir, pfx, id & 0xffffu);
        wwp_ret(c, 4, id);
        return true;
    }
    if (!strcmp(name, "GetFileSizeEx")) {
        uint32_t h = wwp_arg(c, 0), out_va = wwp_arg(c, 1);
        FILE* fp = wwp_get_file_fp(p, h);
        if (fp && out_va) {
            long cur = ftell(fp);
            fseek(fp, 0, SEEK_END);
            long sz = ftell(fp);
            fseek(fp, cur, SEEK_SET);
            mem_wr64(c->mem, out_va, sz > 0 ? (uint64_t)sz : 0ull);
            wwp_ret(c, 2, 1u);
            return true;
        }
        wwp_ret(c, 2, 0u);
        return true;
    }
    if (!strcmp(name, "GetFileAttributesExA")) {
        uint32_t p_va = wwp_arg(c, 0), out_va = wwp_arg(c, 2);
        bool is_dir = false;
        uint32_t sz = 0;
        if (!wwp_vfs_stat(p, p_va ? (const char*)(c->mem + p_va) : "", &is_dir, &sz)) {
            p->last_error = 2u;
            wwp_ret(c, 3, 0u);
            return true;
        }
        if (out_va) {
            memset(c->mem + out_va, 0, 36);
            mem_wr32(c->mem, out_va + 0u, is_dir ? 0x10u : 0x80u);
            mem_wr32(c->mem, out_va + 32u, sz);
        }
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "FindFirstFileExA")) {
        // Forward (lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags)
        uint32_t pat_va = wwp_arg(c, 0), data_va = wwp_arg(c, 2);
        const char* raw = pat_va ? (const char*)(c->mem + pat_va) : "*";
        char copy[512]; snprintf(copy, sizeof(copy), "%s", raw);
        for (char* s = copy; *s; s++) if (*s == '\\') *s = '/';
        char* slash = strrchr(copy, '/');
        char dir_part[512] = ".", pat_part[128] = "*";
        if (slash) {
            *slash = '\0';
            snprintf(dir_part, sizeof(dir_part), "%s", copy[0] ? copy : ".");
            snprintf(pat_part, sizeof(pat_part), "%s", slash + 1);
        } else {
            snprintf(pat_part, sizeof(pat_part), "%s", copy);
        }
        char** names = NULL; bool* is_dirs = NULL; uint32_t* sizes = NULL; uint32_t count = 0;
        if (!wwp_vfs_list_dir(p, dir_part, &names, &is_dirs, &sizes, &count)) {
            p->last_error = 2u; wwp_ret(c, 6, UINT32_MAX); return true;
        }
        int slot = -1;
        for (int i = 0; i < WWP_MAX_FINDS; i++) if (!p->finds[i].active) { slot = i; break; }
        if (slot < 0) {
            for (uint32_t i = 0; i < count; i++) free(names[i]);
            free(names); free(is_dirs); free(sizes);
            wwp_ret(c, 6, UINT32_MAX); return true;
        }
        WWPFindSlot* fs = &p->finds[slot];
        memset(fs, 0, sizeof(*fs));
        fs->active = true;
        snprintf(fs->dir, sizeof(fs->dir), "%s", dir_part);
        snprintf(fs->pattern, sizeof(fs->pattern), "%s", pat_part);
        fs->entries = names; fs->is_dirs = is_dirs; fs->sizes = sizes; fs->count = count;
        if (!fill_find_data(p, fs, data_va)) {
            for (uint32_t i = 0; i < fs->count; i++) free(fs->entries[i]);
            free(fs->entries); free(fs->is_dirs); free(fs->sizes);
            fs->active = false; p->last_error = 2u; wwp_ret(c, 6, UINT32_MAX); return true;
        }
        wwp_ret(c, 6, 0x2000u + (uint32_t)slot);
        return true;
    }
    if (!strcmp(name, "VirtualProtect")) {
        uint32_t old_va = wwp_arg(c, 3);
        if (old_va) mem_wr32(c->mem, old_va, 0x40u);
        wwp_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "GetUserDefaultUILanguage") || !strcmp(name, "GetSystemDefaultUILanguage")) {
        wwp_ret(c, 0, 0x0409u); return true;
    }
    if (!strcmp(name, "GetDriveTypeW")) { wwp_ret(c, 1, 3u); return true; }
    if (!strcmp(name, "HeapQueryInformation")) { wwp_ret(c, 5, 0u); return true; }
    if (!strcmp(name, "SetConsoleCtrlHandler")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "SystemTimeToFileTime") || !strcmp(name, "LocalFileTimeToFileTime")) {
        uint32_t dst = wwp_arg(c, 1);
        if (dst) { mem_wr32(c->mem, dst, 0x10000000u); mem_wr32(c->mem, dst + 4u, 0x01d00000u); }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetShortPathNameA")) {
        uint32_t src = wwp_arg(c, 0), dst = wwp_arg(c, 1), sz = wwp_arg(c, 2);
        const char* s = src ? (const char*)(c->mem + src) : "";
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", s);
        wwp_ret(c, 3, (uint32_t)strlen(s));
        return true;
    }
    if (!strcmp(name, "GetNumberFormatA")) {
        uint32_t src = wwp_arg(c, 2), dst = wwp_arg(c, 4), sz = wwp_arg(c, 5);
        const char* s = src ? (const char*)(c->mem + src) : "0";
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", s);
        wwp_ret(c, 6, (uint32_t)strlen(s) + 1u);
        return true;
    }
    if (!strcmp(name, "SearchPathA")) { wwp_ret(c, 6, 0u); return true; }
    if (!strcmp(name, "ReplaceFileA")) { wwp_ret(c, 6, 1u); return true; }
    if (!strcmp(name, "FatalAppExitA")) {
        p->exit_code = 1u;
        if (p->exit_jump) longjmp(*p->exit_jump, 1);
        wwp_ret(c, 2, 0u);
        return true;
    }
    if (!strcmp(name, "GetStringTypeExA")) {
        uint32_t src = wwp_arg(c, 2), dst = wwp_arg(c, 4);
        int32_t len = (int32_t)wwp_arg(c, 3);
        if (len < 0) len = (int32_t)strlen((const char*)(c->mem + src)) + 1;
        for (int32_t i = 0; i < len; i++) {
            unsigned ch = c->mem[src + (uint32_t)i];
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
        wwp_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "GetAtomNameA")) {
        uint32_t id = wwp_arg(c, 0), dst = wwp_arg(c, 1), sz = wwp_arg(c, 2);
        for (int i = 0; i < WWP_MAX_ATOMS; i++) {
            if (p->atoms[i].used && p->atoms[i].id == id) {
                if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "%s", p->atoms[i].name);
                wwp_ret(c, 3, (uint32_t)strlen(p->atoms[i].name));
                return true;
            }
        }
        wwp_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "ReadProcessMemory") || !strcmp(name, "WriteProcessMemory")) {
        uint32_t base = wwp_arg(c, 1), buf = wwp_arg(c, 2), sz = wwp_arg(c, 3), out = wwp_arg(c, 4);
        if (!strcmp(name, "ReadProcessMemory")) memcpy(c->mem + buf, c->mem + base, sz);
        else memcpy(c->mem + base, c->mem + buf, sz);
        if (out) mem_wr32(c->mem, out, sz);
        wwp_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "OpenFile")) { wwp_ret(c, 3, UINT32_MAX); return true; }
    if (!strcmp(name, "RaiseException")) {
        uint32_t code = wwp_arg(c, 0), ret = mem_rd32(c->mem, c->esp);
        fprintf(stderr, "[WWP] RaiseException(code=%08x, ret=%08x, ebp=%08x)\n", code, ret, c->ebp);
        for (int i = 0; i < 48; i++) {
            uint32_t v = mem_rd32(c->mem, c->esp + (uint32_t)i * 4u);
            if (v >= 0x00401000u && v < 0x00830000u) {
                fprintf(stderr, "  code_ref[esp+0x%02x]=%08x\n", i * 4, v);
            }
        }
        wwp_ret(c, 4, 0u);
        return true;
    }
    if (!strcmp(name, "RtlUnwind")) { wwp_ret(c, 4, 0u); return true; }
    return false;
}

// ---------------- OLE IStream (CreateStreamOnHGlobal) for GDI+ ----------------
static uint32_t ensure_ole_stream_vtbl(WWPProcess* p) {
    if (p->ole_stream_vtbl_va) return p->ole_stream_vtbl_va;
    uint32_t vt = wwp_heap_alloc(p, 16u * 4u, true);
    for (uint32_t i = 0; i < 16u; i++) {
        mem_wr32(p->cpu.mem, vt + i * 4u, WWP_COM_OLE_BASE + i * 4u);
    }
    p->ole_stream_vtbl_va = vt;
    return vt;
}

static WWPOleStream* find_ole_stream(WWPProcess* p, uint32_t obj_va) {
    for (int i = 0; i < WWP_MAX_STREAMS; i++) {
        if (p->streams[i].used && p->streams[i].obj_va == obj_va) return &p->streams[i];
    }
    return NULL;
}

bool wwp_ole_stream_read_all(WWPProcess* p, uint32_t stream_va, uint8_t** out_buf, size_t* out_size) {
    WWPOleStream* st = find_ole_stream(p, stream_va);
    if (!st || !st->hglobal || st->size == 0) return false;
    uint8_t* buf = (uint8_t*)malloc(st->size);
    if (!buf) return false;
    memcpy(buf, p->cpu.mem + st->hglobal, st->size);
    *out_buf = buf;
    *out_size = st->size;
    return true;
}

bool wwp_ole_com_call(WWPProcess* p, uint32_t va) {
    CpuContext* c = &p->cpu;
    uint32_t idx = (va - WWP_COM_OLE_BASE) / 4u;
    uint32_t self = wwp_arg(c, 0);
    WWPOleStream* st = find_ole_stream(p, self);
    switch (idx) {
    case 0: { // QueryInterface(this, riid, ppv)
        uint32_t ppv = wwp_arg(c, 2);
        if (ppv) mem_wr32(c->mem, ppv, self);
        if (st) st->refcount++;
        wwp_ret(c, 3, 0u);
        return true;
    }
    case 1: // AddRef
        if (st) st->refcount++;
        wwp_ret(c, 1, st ? (uint32_t)st->refcount : 1u);
        return true;
    case 2: // Release
        if (st) {
            st->refcount--;
            if (st->refcount <= 0) {
                if (st->delete_on_release && st->hglobal) wwp_heap_free(p, st->hglobal);
                wwp_heap_free(p, st->obj_va);
                st->used = false;
                wwp_ret(c, 1, 0u);
                return true;
            }
            wwp_ret(c, 1, (uint32_t)st->refcount);
            return true;
        }
        wwp_ret(c, 1, 0u);
        return true;
    case 3: { // Read(this, pv, cb, pcbRead)
        uint32_t pv = wwp_arg(c, 1), cb = wwp_arg(c, 2), pcb = wwp_arg(c, 3);
        uint32_t got = 0;
        if (st && st->hglobal && st->pos < st->size) {
            uint32_t avail = st->size - st->pos;
            got = cb < avail ? cb : avail;
            if (pv && got) memcpy(c->mem + pv, c->mem + st->hglobal + st->pos, got);
            st->pos += got;
        }
        if (pcb) mem_wr32(c->mem, pcb, got);
        wwp_ret(c, 4, got == cb ? 0u : 1u);
        return true;
    }
    case 4: { // Write(this, pv, cb, pcbWritten)
        uint32_t pv = wwp_arg(c, 1), cb = wwp_arg(c, 2), pcb = wwp_arg(c, 3);
        if (st && pv && cb) {
            if (st->pos + cb > st->size) {
                uint32_t nsz = st->pos + cb;
                st->hglobal = wwp_heap_realloc(p, st->hglobal, nsz, true);
                st->size = nsz;
            }
            if (st->hglobal) memcpy(c->mem + st->hglobal + st->pos, c->mem + pv, cb);
            st->pos += cb;
        }
        if (pcb) mem_wr32(c->mem, pcb, cb);
        wwp_ret(c, 4, 0u);
        return true;
    }
    case 5: { // Seek(this, dlibMove_lo, dlibMove_hi, dwOrigin, plibNewPos)
        int64_t move = (int64_t)((uint64_t)wwp_arg(c, 1) | ((uint64_t)wwp_arg(c, 2) << 32));
        uint32_t origin = wwp_arg(c, 3), out_pos = wwp_arg(c, 4);
        if (st) {
            int64_t base = (origin == 1u) ? (int64_t)st->pos : (origin == 2u ? (int64_t)st->size : 0);
            int64_t np = base + move;
            if (np < 0) np = 0;
            if ((uint64_t)np > st->size) np = (int64_t)st->size;
            st->pos = (uint32_t)np;
            if (out_pos) mem_wr64(c->mem, out_pos, (uint64_t)st->pos);
        }
        wwp_ret(c, 5, 0u);
        return true;
    }
    case 12: { // Stat(this, pstatstg, grfStatFlag)
        uint32_t ps = wwp_arg(c, 1);
        if (ps && st) {
            memset(c->mem + ps, 0, 72);
            mem_wr32(c->mem, ps + 4u, 2u); // STGTY_STREAM
            mem_wr64(c->mem, ps + 8u, (uint64_t)st->size);
        }
        wwp_ret(c, 3, 0u);
        return true;
    }
    default:
        wwp_ret(c, 1, 0x80004001u); // E_NOTIMPL
        return true;
    }
}

// ---------------- Misc Delay-Loaded DLLs (SHLWAPI, SHELL32, VERSION, OLE32, etc.) ----------------
bool wwp_shell_misc_call(WWPProcess* p, const char* dll, const char* name) {
    CpuContext* c = &p->cpu;
    if (!strcasecmp(dll, "VERSION.dll")) {
        if (!strcmp(name, "GetFileVersionInfoSizeA")) {
            uint32_t h = wwp_arg(c, 1); if (h) mem_wr32(c->mem, h, 0u);
            wwp_ret(c, 2, 64u); return true;
        }
        if (!strcmp(name, "GetFileVersionInfoA")) { wwp_ret(c, 4, 1u); return true; }
        if (!strcmp(name, "VerQueryValueA")) {
            uint32_t lp = wwp_arg(c, 2), lplen = wwp_arg(c, 3);
            uint32_t fi = wwp_heap_alloc(p, 52, true);
            mem_wr32(c->mem, fi + 0u, 0xfeef04bdu);
            mem_wr32(c->mem, fi + 8u, 0x00010001u);
            mem_wr32(c->mem, fi + 12u, 0x00220000u);
            if (lp) mem_wr32(c->mem, lp, fi);
            if (lplen) mem_wr32(c->mem, lplen, 52u);
            wwp_ret(c, 4, 1u);
            return true;
        }
    }
    if (!strcasecmp(dll, "SHLWAPI.dll")) {
        if (!strcmp(name, "PathFileExistsA")) {
            uint32_t s = wwp_arg(c, 0);
            wwp_ret(c, 1, wwp_vfs_stat(p, s ? (const char*)(c->mem + s) : "", NULL, NULL) ? 1u : 0u);
            return true;
        }
        if (!strcmp(name, "PathFindFileNameA")) {
            uint32_t s = wwp_arg(c, 0);
            const char* str = (const char*)(c->mem + s);
            const char* last = str;
            for (const char* q = str; *q; q++) if (*q == '\\' || *q == '/') last = q + 1;
            wwp_ret(c, 1, s + (uint32_t)(last - str));
            return true;
        }
        if (!strcmp(name, "PathFindExtensionA")) {
            uint32_t s = wwp_arg(c, 0);
            const char* str = (const char*)(c->mem + s);
            const char* dot = strrchr(str, '.');
            wwp_ret(c, 1, s + (uint32_t)((dot ? dot : str + strlen(str)) - str));
            return true;
        }
        if (!strcmp(name, "PathRemoveExtensionA")) {
            uint32_t s = wwp_arg(c, 0);
            if (s) {
                char* str = (char*)(c->mem + s);
                char* dot = strrchr(str, '.');
                if (dot) *dot = '\0';
            }
            wwp_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "PathRemoveFileSpecW")) {
            uint32_t s = wwp_arg(c, 0);
            int last = -1;
            if (s) {
                for (int i = 0;; i++) {
                    uint16_t ch = mem_rd16(c->mem, s + (uint32_t)i * 2u);
                    if (!ch) break;
                    if (ch == '\\' || ch == '/') last = i;
                }
                if (last >= 0) mem_wr16(c->mem, s + (uint32_t)last * 2u, 0u);
            }
            wwp_ret(c, 1, last >= 0 ? 1u : 0u);
            return true;
        }
        if (!strcmp(name, "PathStripToRootA")) {
            uint32_t s = wwp_arg(c, 0);
            uint32_t ok = 0u;
            if (s) {
                char* pstr = (char*)(c->mem + s);
                if (pstr[0] && pstr[1] == ':') {
                    pstr[2] = '\\';
                    pstr[3] = '\0';
                    ok = 1u;
                } else if (pstr[0] == '\\' || pstr[0] == '/') {
                    pstr[1] = '\0';
                    ok = 1u;
                }
            }
            wwp_ret(c, 1, ok);
            return true;
        }
        if (!strcmp(name, "PathIsUNCA")) { wwp_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "PathMatchSpecA")) {
            const char* f = (const char*)(c->mem + wwp_arg(c, 0));
            const char* spec = (const char*)(c->mem + wwp_arg(c, 1));
            wwp_ret(c, 2, fnmatch(spec, f, FNM_CASEFOLD) == 0 ? 1u : 0u);
            return true;
        }
        if (!strcmp(name, "ColorHLSToRGB")) { wwp_ret(c, 3, 0x00808080u); return true; }
        if (!strcmp(name, "ColorRGBToHLS")) { wwp_ret(c, 4, 0u); return true; }
    }
    if (!strcasecmp(dll, "SHELL32.dll")) {
        if (!strcmp(name, "DllGetVersion")) {
            uint32_t dvi = wwp_arg(c, 0);
            if (dvi) { mem_wr32(c->mem, dvi + 4u, 6u); mem_wr32(c->mem, dvi + 8u, 0u); mem_wr32(c->mem, dvi + 16u, 2u); }
            wwp_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "ShellExecuteA")) { wwp_ret(c, 6, 33u); return true; }
        if (!strcmp(name, "ShellExecuteExA")) { wwp_ret(c, 1, 1u); return true; }
        if (!strcmp(name, "SHGetSpecialFolderLocation")) { wwp_ret(c, 3, 0x80004005u); return true; }
        if (!strcmp(name, "SHGetPathFromIDListA")) { wwp_ret(c, 2, 0u); return true; }
        if (!strcmp(name, "SHGetFileInfoA")) { wwp_ret(c, 5, 0u); return true; }
        if (!strcmp(name, "SHAppBarMessage")) { wwp_ret(c, 2, 0u); return true; }
        if (!strcmp(name, "SHAddToRecentDocs") || !strcmp(name, "DragFinish")) { wwp_ret(c, !strcmp(name, "DragFinish") ? 1 : 2, 0u); return true; }
        if (!strcmp(name, "ExtractIconA")) { wwp_ret(c, 3, 0u); return true; }
        if (!strcmp(name, "DragQueryFileA")) { wwp_ret(c, 4, 0u); return true; }
        if (!strcmp(name, "SHFileOperationA") || !strcmp(name, "SHBrowseForFolderA") ||
            !strcmp(name, "SHGetDesktopFolder") || !strcmp(name, "SHGetMalloc")) {
            wwp_ret(c, 1, 0u); return true;
        }
    }
    if (!strcasecmp(dll, "ole32.dll")) {
        if (!strcmp(name, "OleInitialize") || !strcmp(name, "CoInitialize")) { wwp_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "CoInitializeEx")) { wwp_ret(c, 2, 0u); return true; }
        if (!strcmp(name, "OleUninitialize") || !strcmp(name, "CoUninitialize") || !strcmp(name, "CoFreeUnusedLibraries") || !strcmp(name, "OleFlushClipboard")) {
            wwp_ret(c, 0, 0u); return true;
        }
        if (!strcmp(name, "CoTaskMemAlloc")) { wwp_ret(c, 1, wwp_heap_alloc(p, wwp_arg(c, 0), true)); return true; }
        if (!strcmp(name, "CoTaskMemFree")) { wwp_heap_free(p, wwp_arg(c, 0)); wwp_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "CreateStreamOnHGlobal")) {
            uint32_t hg = wwp_arg(c, 0), del = wwp_arg(c, 1), ppstm = wwp_arg(c, 2);
            int slot = -1;
            for (int i = 0; i < WWP_MAX_STREAMS; i++) if (!p->streams[i].used) { slot = i; break; }
            if (slot < 0) { wwp_ret(c, 3, 0x8007000eu); return true; }
            uint32_t obj = wwp_heap_alloc(p, 8, true);
            mem_wr32(c->mem, obj, ensure_ole_stream_vtbl(p));
            mem_wr32(c->mem, obj + 4u, (uint32_t)slot);
            WWPOleStream* st = &p->streams[slot];
            memset(st, 0, sizeof(*st));
            st->used = true;
            st->obj_va = obj;
            st->hglobal = hg ? hg : wwp_heap_alloc(p, 64, true);
            st->size = hg ? wwp_heap_size(p, hg) : 0u;
            st->delete_on_release = (del != 0u);
            st->refcount = 1;
            if (ppstm) mem_wr32(c->mem, ppstm, obj);
            wwp_ret(c, 3, 0u);
            return true;
        }
        if (!strcmp(name, "OleIsCurrentClipboard") || !strcmp(name, "CoRevokeClassObject")) { wwp_ret(c, 1, 1u); return true; }
        if (!strcmp(name, "CoRegisterMessageFilter")) { wwp_ret(c, 2, 0u); return true; }
        if (!strcmp(name, "CoCreateInstance")) { wwp_ret(c, 5, 0x80040154u); return true; }
        if (!strcmp(name, "CoCreateGuid")) {
            uint32_t g = wwp_arg(c, 0);
            if (g) { mem_wr32(c->mem, g, 0x12345678u); mem_wr32(c->mem, g+4, 0x9abcdef0u); mem_wr32(c->mem, g+8, 0x11223344u); mem_wr32(c->mem, g+12, 0x55667788u); }
            wwp_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "RegisterDragDrop")) { wwp_ret(c, 2, 0u); return true; }
        if (!strcmp(name, "RevokeDragDrop")) { wwp_ret(c, 1, 0u); return true; }
    }
    if (!strcasecmp(dll, "OLEAUT32.dll")) {
        if (!strcmp(name, "VariantInit") || !strcmp(name, "VariantClear")) { wwp_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "VariantCopy")) {
            uint32_t dst = wwp_arg(c, 0), src = wwp_arg(c, 1);
            if (dst && src) memcpy(c->mem + dst, c->mem + src, 16);
            wwp_ret(c, 2, 0u); return true;
        }
        if (!strcmp(name, "VariantChangeType")) { wwp_ret(c, 4, 0x80020005u); return true; }
        if (!strcmp(name, "SysAllocString") || !strcmp(name, "SysAllocStringLen")) {
            bool has_len = !strcmp(name, "SysAllocStringLen");
            uint32_t src = wwp_arg(c, 0);
            uint32_t n = has_len ? wwp_arg(c, 1) : 0u;
            if (!has_len && src) { while (mem_rd16(c->mem, src + n * 2u)) n++; }
            uint32_t bytes = n * 2u;
            uint32_t blk = wwp_heap_alloc(p, bytes + 6u, true);
            if (!blk) { wwp_ret(c, has_len ? 2 : 1, 0u); return true; }
            mem_wr32(c->mem, blk, bytes);
            if (src && bytes) memcpy(c->mem + blk + 4u, c->mem + src, bytes);
            wwp_ret(c, has_len ? 2 : 1, blk + 4u);
            return true;
        }
        if (!strcmp(name, "SysAllocStringByteLen")) {
            uint32_t src = wwp_arg(c, 0), bytes = wwp_arg(c, 1);
            uint32_t blk = wwp_heap_alloc(p, bytes + 6u, true);
            if (!blk) { wwp_ret(c, 2, 0u); return true; }
            mem_wr32(c->mem, blk, bytes);
            if (src && bytes) memcpy(c->mem + blk + 4u, c->mem + src, bytes);
            wwp_ret(c, 2, blk + 4u);
            return true;
        }
        if (!strcmp(name, "SysFreeString")) {
            uint32_t bstr = wwp_arg(c, 0);
            if (bstr >= WWP_HEAP_START + 20u) wwp_heap_free(p, bstr - 4u);
            wwp_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "SysStringLen")) {
            uint32_t bstr = wwp_arg(c, 0);
            wwp_ret(c, 1, bstr >= WWP_HEAP_START + 20u ? mem_rd32(c->mem, bstr - 4u) / 2u : 0u);
            return true;
        }
        if (!strcmp(name, "SysStringByteLen")) {
            uint32_t bstr = wwp_arg(c, 0);
            wwp_ret(c, 1, bstr >= WWP_HEAP_START + 20u ? mem_rd32(c->mem, bstr - 4u) : 0u);
            return true;
        }
    }
    if (!strcasecmp(dll, "OLEACC.dll")) {
        if (!strcmp(name, "CreateStdAccessibleObject")) { wwp_ret(c, 4, 0x80004005u); return true; }
        if (!strcmp(name, "AccessibleObjectFromWindow")) { wwp_ret(c, 4, 0x80004005u); return true; }
        if (!strcmp(name, "LresultFromObject")) { wwp_ret(c, 3, 0u); return true; }
    }
    if (!strcasecmp(dll, "IMM32.dll")) {
        if (!strcmp(name, "ImmGetContext")) { wwp_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "ImmReleaseContext")) { wwp_ret(c, 2, 1u); return true; }
        if (!strcmp(name, "ImmGetOpenStatus")) { wwp_ret(c, 1, 0u); return true; }
    }
    if (!strcasecmp(dll, "WTSAPI32.dll")) {
        if (!strcmp(name, "WTSRegisterSessionNotification")) { wwp_ret(c, 2, 1u); return true; }
    }
    if (!strcasecmp(dll, "comdlg32.dll")) {
        if (!strcmp(name, "GetFileTitleA")) { wwp_ret(c, 3, 0u); return true; }
    }
    if (!strcasecmp(dll, "WINSPOOL.DRV")) {
        if (!strcmp(name, "OpenPrinterA")) { wwp_ret(c, 3, 0u); return true; }
        if (!strcmp(name, "ClosePrinter")) { wwp_ret(c, 1, 1u); return true; }
        if (!strcmp(name, "DocumentPropertiesA")) { wwp_ret(c, 6, 0u); return true; }
        if (!strcmp(name, "GetJobA")) { wwp_ret(c, 6, 0u); return true; }
    }
    if (!strcasecmp(dll, "comctl32.dll") || !strcasecmp(dll, "comctl32")) {
        if (!strcmp(name, "DllGetVersion")) {
            uint32_t dvi = wwp_arg(c, 0);
            if (dvi) {
                mem_wr32(c->mem, dvi + 4u, 6u); // dwMajorVersion
                mem_wr32(c->mem, dvi + 8u, 0u); // dwMinorVersion
                mem_wr32(c->mem, dvi + 12u, 0u); // dwBuildNumber
                mem_wr32(c->mem, dvi + 16u, 2u); // DLLVER_PLATFORM_NT
            }
            wwp_ret(c, 1, 0u); // S_OK
            return true;
        }
        if (!strcmp(name, "InitCommonControlsEx")) { wwp_ret(c, 1, 1u); return true; }
        if (!strcmp(name, "InitCommonControls")) { wwp_ret(c, 0, 0u); return true; }
        if (!strcmp(name, "ImageList_Create")) { wwp_ret(c, 5, 0x71000001u); return true; }
        if (!strcmp(name, "ImageList_Destroy")) { wwp_ret(c, 1, 1u); return true; }
        if (!strcmp(name, "ImageList_GetImageCount")) { wwp_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "ImageList_GetIconSize")) {
            uint32_t cx = wwp_arg(c, 1), cy = wwp_arg(c, 2);
            if (cx) mem_wr32(c->mem, cx, 16u);
            if (cy) mem_wr32(c->mem, cy, 16u);
            wwp_ret(c, 3, 1u); return true;
        }
        if (!strcmp(name, "ImageList_ReplaceIcon") || !strcmp(name, "ImageList_AddMasked") || !strcmp(name, "ImageList_GetIcon")) {
            wwp_ret(c, 3, 0u); return true;
        }
        if (!strcmp(name, "ImageList_Remove")) { wwp_ret(c, 2, 1u); return true; }
        if (!strcmp(name, "ImageList_DrawEx")) { wwp_ret(c, 10, 1u); return true; }
    }
    if (!strcasecmp(dll, "oledlg.dll")) { wwp_ret(c, 1, 0u); return true; }
    return false;
}

static bool dll_is(const char* dll, const char* base) {
    size_t blen = strlen(base);
    if (strncasecmp(dll, base, blen) != 0) return false;
    return dll[blen] == '\0' || strcasecmp(dll + blen, ".dll") == 0 || strcasecmp(dll + blen, ".drv") == 0;
}

// ---------------- Top-Level Import & External Thunk Dispatch ----------------
void recomp_import_call(CpuContext* ctx, uint32_t slot, const char* dll, const char* name) {
    if (ctx->module_id == 1u) {
        wwp_landgen_import_call(ctx, slot, dll, name);
        return;
    }
    WWPProcess* p = (WWPProcess*)ctx;
    bool ok = false;
    if (dll_is(dll, "KERNEL32")) ok = wwp_kernel32_call(p, name);
    else if (dll_is(dll, "ADVAPI32")) ok = wwp_advapi32_call(p, name);
    else if (dll_is(dll, "USER32")) ok = wwp_user32_call(p, name);
    else if (dll_is(dll, "GDI32") || dll_is(dll, "MSIMG32")) ok = wwp_gdi32_call(p, name);
    else if (dll_is(dll, "gdiplus")) ok = wwp_gdiplus_call(p, name);
    else if (dll_is(dll, "d3d9") || dll_is(dll, "d3dx9_43")) ok = wwp_d3d9_call(p, dll, name);
    else if (dll_is(dll, "WINMM") || dll_is(dll, "DSOUND")) ok = wwp_audio_call(p, dll, name);
    else if (dll_is(dll, "LTKRN10N") || dll_is(dll, "LTFIL10N")) ok = wwp_leadtools_call(p, dll, name);
    else if (dll_is(dll, "WSOCK32") || dll_is(dll, "WS2_32") || dll_is(dll, "IPHLPAPI")) ok = wwp_net_call(p, dll, name);
    else if (dll_is(dll, "Galaxy")) ok = wwp_galaxy_call(p, name);
    else if (dll_is(dll, "XINPUT1_3")) ok = wwp_xinput_call(p, name);
    else ok = wwp_shell_misc_call(p, dll, name);

    if (!ok) {
        char msg[256];
        snprintf(msg, sizeof(msg), "unhandled import %s!%s (slot 0x%08x)", dll, name, slot);
        recomp_unimplemented(ctx, slot, msg);
    }
}

bool wwp_dispatch_external(WWPProcess* p, uint32_t va) {
    if (va >= WWP_THUNK_BASE && va < WWP_THUNK_LIMIT) {
        uint32_t idx = (va - WWP_THUNK_BASE) / 4u;
        if (idx < p->thunk_count) {
            recomp_import_call(&p->cpu, va, p->thunks[idx].dll, p->thunks[idx].name);
            return true;
        }
    }
    if (va >= WWP_COM_DSOUND_BASE && va < WWP_COM_DSOUND_LIMIT) {
        return wwp_dsound_com_call(p, va);
    }
    if (va >= WWP_COM_D3D9_BASE && va < WWP_COM_D3D9_LIMIT) {
        return wwp_d3d9_com_call(p, va);
    }
    if (va >= WWP_COM_GALAXY_BASE && va < WWP_COM_GALAXY_LIMIT) {
        return wwp_galaxy_com_call(p, va);
    }
    if (va >= WWP_COM_OLE_BASE && va < WWP_COM_OLE_LIMIT) {
        return wwp_ole_com_call(p, va);
    }
    if (va >= WWP_WNDPROC_BASE && va < WWP_WNDPROC_LIMIT) {
        return wwp_ui_dispatch_builtin_wndproc(p, va);
    }
    return false;
}
