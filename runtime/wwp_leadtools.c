#include "wwp_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"

extern FILE* wwp_get_file_fp(WWPProcess* p, uint32_t handle);

// Native LeadTools 10 shim (10 functions imported by WA.exe)
// Supports PNG, BMP, TGA, JPEG, GIF, PSD via stb_image + native DIB/palette quantization.

#define LT_MAX_BITMAPS 64
#define LT_MAGIC 0x4C543130u // 'LT10'

typedef struct {
    bool used;
    int width;
    int height;
    int bpp; // 8 or 24
    uint8_t* pixels; // top-down: 8-bit indexed (w*h) or 24-bit RGB (w*h*3)
    uint32_t palette[256]; // 0x00RRGGBB
    int pal_count;
} LTBitmap;

static LTBitmap g_lt_bitmaps[LT_MAX_BITMAPS];

void wwp_leadtools_destroy(void) {
    for (int i = 0; i < LT_MAX_BITMAPS; i++) {
        free(g_lt_bitmaps[i].pixels);
        g_lt_bitmaps[i].pixels = NULL;
        g_lt_bitmaps[i].used = false;
    }
}

static int lt_alloc_slot(void) {
    for (int i = 0; i < LT_MAX_BITMAPS; i++) {
        if (!g_lt_bitmaps[i].used) {
            memset(&g_lt_bitmaps[i], 0, sizeof(LTBitmap));
            g_lt_bitmaps[i].used = true;
            return i;
        }
    }
    return -1;
}

static LTBitmap* lt_get_bitmap(uint8_t* mem, uint32_t bmp_va) {
    if (!bmp_va) return NULL;
    if (mem_rd32(mem, bmp_va + 0x50u) != LT_MAGIC) return NULL;
    uint32_t slot = mem_rd32(mem, bmp_va + 0x54u);
    if (slot >= LT_MAX_BITMAPS || !g_lt_bitmaps[slot].used) return NULL;
    return &g_lt_bitmaps[slot];
}

static void lt_bind_bitmap(uint8_t* mem, uint32_t bmp_va, int slot) {
    if (!bmp_va || slot < 0) return;
    LTBitmap* b = &g_lt_bitmaps[slot];
    memset(mem + bmp_va, 0, 0x60u);
    uint32_t bpl = (uint32_t)((b->width * b->bpp + 31) / 32) * 4u;
    mem_wr32(mem, bmp_va + 0x04u, 1u); // Flags.Allocated
    mem_wr32(mem, bmp_va + 0x08u, (uint32_t)b->width);
    mem_wr32(mem, bmp_va + 0x0cu, (uint32_t)b->height);
    mem_wr32(mem, bmp_va + 0x10u, (uint32_t)b->bpp);
    mem_wr32(mem, bmp_va + 0x14u, bpl);
    mem_wr32(mem, bmp_va + 0x18u, (uint32_t)b->height * bpl);
    mem_wr32(mem, bmp_va + 0x20u, 1u); // ORDER_BGR
    mem_wr32(mem, bmp_va + 0x24u, 1u); // TOP_LEFT
    mem_wr32(mem, bmp_va + 0x50u, LT_MAGIC);
    mem_wr32(mem, bmp_va + 0x54u, (uint32_t)slot);
}

static void lt_free_slot(uint8_t* mem, uint32_t bmp_va) {
    LTBitmap* b = lt_get_bitmap(mem, bmp_va);
    if (!b) return;
    free(b->pixels);
    b->pixels = NULL;
    b->used = false;
    mem_wr32(mem, bmp_va + 0x50u, 0u);
}

// Check if a raw memory buffer is an 8-bit indexed BMP so we preserve its EXACT palette indices!
static bool try_load_indexed8_bmp(const uint8_t* data, size_t sz, LTBitmap* out) {
    if (sz < 54 || data[0] != 'B' || data[1] != 'M') return false;
    uint32_t bits_off = data[10] | ((uint32_t)data[11] << 8) | ((uint32_t)data[12] << 16) | ((uint32_t)data[13] << 24);
    uint32_t hdr_sz = data[14] | ((uint32_t)data[15] << 8) | ((uint32_t)data[16] << 16) | ((uint32_t)data[17] << 24);
    int32_t w = (int32_t)(data[18] | ((uint32_t)data[19] << 8) | ((uint32_t)data[20] << 16) | ((uint32_t)data[21] << 24));
    int32_t h_raw = (int32_t)(data[22] | ((uint32_t)data[23] << 8) | ((uint32_t)data[24] << 16) | ((uint32_t)data[25] << 24));
    uint16_t bpp = (uint16_t)(data[28] | (data[29] << 8));
    uint32_t comp = data[30] | ((uint32_t)data[31] << 8) | ((uint32_t)data[32] << 16) | ((uint32_t)data[33] << 24);
    if (bpp != 8 || comp != 0 || w <= 0 || h_raw == 0 || w > 8192) return false;
    int32_t h = h_raw < 0 ? -h_raw : h_raw;
    if (h > 8192) return false;
    uint32_t pal_off = 14u + hdr_sz;
    uint32_t clr_used = data[46] | ((uint32_t)data[47] << 8) | ((uint32_t)data[48] << 16) | ((uint32_t)data[49] << 24);
    if (clr_used == 0 || clr_used > 256) clr_used = 256;
    if (pal_off + clr_used * 4u > sz) return false;
    uint32_t stride = ((uint32_t)w + 3u) & ~3u;
    if (bits_off + stride * (uint32_t)h > sz) return false;

    out->width = w; out->height = h; out->bpp = 8; out->pal_count = (int)clr_used;
    for (uint32_t i = 0; i < clr_used; i++) {
        uint8_t b = data[pal_off + i * 4u + 0u];
        uint8_t g = data[pal_off + i * 4u + 1u];
        uint8_t r = data[pal_off + i * 4u + 2u];
        out->palette[i] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }
    out->pixels = (uint8_t*)malloc((size_t)w * (size_t)h);
    if (!out->pixels) return false;
    bool bottom_up = (h_raw > 0);
    for (int y = 0; y < h; y++) {
        int sy = bottom_up ? (h - 1 - y) : y;
        memcpy(out->pixels + (size_t)y * (size_t)w, data + bits_off + (size_t)sy * stride, (size_t)w);
    }
    return true;
}

static bool lt_decode_buffer(const uint8_t* buf, size_t sz, int target_bpp, LTBitmap* out) {
    if (target_bpp == 0 || target_bpp == 8) {
        if (try_load_indexed8_bmp(buf, sz, out)) return true;
    }
    int w = 0, h = 0, ch = 0;
    unsigned char* rgb = stbi_load_from_memory(buf, (int)sz, &w, &h, &ch, 3);
    if (!rgb) return false;
    out->width = w;
    out->height = h;
    out->bpp = 24;
    out->pixels = (uint8_t*)malloc((size_t)w * (size_t)h * 3u);
    if (!out->pixels) { stbi_image_free(rgb); return false; }
    memcpy(out->pixels, rgb, (size_t)w * (size_t)h * 3u);
    stbi_image_free(rgb);
    return true;
}

static uint8_t nearest_rgb_in_pal(const uint32_t* pal, int count, uint8_t r, uint8_t g, uint8_t b) {
    int best = 0, best_d = 0x7fffffff;
    for (int i = 0; i < count; i++) {
        int pr = (int)((pal[i] >> 16) & 0xffu);
        int pg = (int)((pal[i] >> 8) & 0xffu);
        int pb = (int)(pal[i] & 0xffu);
        int dr = r - pr, dg = g - pg, db = b - pb;
        int d = dr * dr + dg * dg + db * db;
        if (d == 0) return (uint8_t)i;
        if (d < best_d) { best_d = d; best = i; }
    }
    return (uint8_t)best;
}

static void lt_build_default_palette(uint32_t* pal, int n) {
    if (n > 256) n = 256;
    pal[0] = 0x00000000u; // Index 0 = black (transparent sky in WA maps)
    int idx = 1;
    // 6x6x6 RGB color cube (216 colors) + grayscale ramp
    for (int r = 0; r < 6 && idx < n; r++) {
        for (int g = 0; g < 6 && idx < n; g++) {
            for (int b = 0; b < 6 && idx < n; b++) {
                if (r == 0 && g == 0 && b == 0) continue;
                pal[idx++] = ((uint32_t)(r * 51) << 16) | ((uint32_t)(g * 51) << 8) | (uint32_t)(b * 51);
            }
        }
    }
    while (idx < n) {
        uint32_t v = (uint32_t)((idx - 216) * 255 / (n > 216 ? (n - 216) : 1));
        pal[idx++] = (v << 16) | (v << 8) | v;
    }
}

bool wwp_leadtools_call(WWPProcess* p, const char* dll, const char* name) {
    CpuContext* c = &p->cpu;

    if (!strcasecmp(dll, "LTKRN10N.dll")) {
        if (!strcmp(name, "ord_134") || !strcmp(name, "L_InitBitmap")) {
            // L_InitBitmap(pBitmap, nWidth, nHeight, nBitsPerPixel) -> 4 args
            uint32_t bmp_va = wwp_arg(c, 0);
            int w = (int)wwp_arg(c, 1), h = (int)wwp_arg(c, 2), bpp = (int)wwp_arg(c, 3);
            int slot = lt_alloc_slot();
            if (slot >= 0) {
                LTBitmap* b = &g_lt_bitmaps[slot];
                b->width = w > 0 ? w : 1;
                b->height = h > 0 ? h : 1;
                b->bpp = (bpp == 8) ? 8 : 24;
                b->pixels = (uint8_t*)calloc((size_t)b->width * (size_t)b->height, b->bpp == 8 ? 1u : 3u);
                if (b->bpp == 8) { b->pal_count = 256; lt_build_default_palette(b->palette, 256); }
                lt_bind_bitmap(c->mem, bmp_va, slot);
            }
            wwp_ret(c, 4, 1u);
            return true;
        }
        if (!strcmp(name, "ord_125") || !strcmp(name, "L_FreeBitmap")) {
            lt_free_slot(c->mem, wwp_arg(c, 0));
            wwp_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "ord_110") || !strcmp(name, "L_ConvertFromDIB")) {
            // L_ConvertFromDIB(pBitmap, pInfo, pBits) -> 3 args
            uint32_t bmp_va = wwp_arg(c, 0), info_va = wwp_arg(c, 1), bits_va = wwp_arg(c, 2);
            if (!bmp_va || !info_va || !bits_va) { wwp_ret(c, 3, (uint32_t)-1); return true; }
            int32_t w = (int32_t)mem_rd32(c->mem, info_va + 4u);
            int32_t h_raw = (int32_t)mem_rd32(c->mem, info_va + 8u);
            int32_t h = h_raw < 0 ? -h_raw : h_raw;
            uint16_t bpp = mem_rd16(c->mem, info_va + 14u);
            uint32_t hdr_sz = mem_rd32(c->mem, info_va);
            int slot = lt_alloc_slot();
            if (slot < 0 || w <= 0 || h <= 0) { wwp_ret(c, 3, (uint32_t)-1); return true; }
            LTBitmap* b = &g_lt_bitmaps[slot];
            b->width = w; b->height = h;
            uint32_t stride = (((uint32_t)w * bpp + 31u) / 32u) * 4u;
            bool bottom_up = (h_raw > 0);
            if (bpp == 8) {
                b->bpp = 8; b->pal_count = 256;
                for (int i = 0; i < 256; i++) {
                    uint32_t q = mem_rd32(c->mem, info_va + hdr_sz + (uint32_t)i * 4u);
                    b->palette[i] = q & 0x00ffffffu;
                }
                b->pixels = (uint8_t*)malloc((size_t)w * (size_t)h);
                for (int y = 0; y < h; y++) {
                    int sy = bottom_up ? (h - 1 - y) : y;
                    memcpy(b->pixels + (size_t)y * (size_t)w, c->mem + bits_va + (size_t)sy * stride, (size_t)w);
                }
            } else {
                b->bpp = 24;
                b->pixels = (uint8_t*)malloc((size_t)w * (size_t)h * 3u);
                for (int y = 0; y < h; y++) {
                    int sy = bottom_up ? (h - 1 - y) : y;
                    const uint8_t* src = c->mem + bits_va + (size_t)sy * stride;
                    uint8_t* dst = b->pixels + (size_t)y * (size_t)w * 3u;
                    for (int x = 0; x < w; x++) {
                        if (bpp == 24) {
                            dst[x * 3 + 0] = src[x * 3 + 2];
                            dst[x * 3 + 1] = src[x * 3 + 1];
                            dst[x * 3 + 2] = src[x * 3 + 0];
                        } else if (bpp == 32) {
                            dst[x * 3 + 0] = src[x * 4 + 2];
                            dst[x * 3 + 1] = src[x * 4 + 1];
                            dst[x * 3 + 2] = src[x * 4 + 0];
                        }
                    }
                }
            }
            lt_bind_bitmap(c->mem, bmp_va, slot);
            wwp_ret(c, 3, 1u);
            return true;
        }
        if (!strcmp(name, "ord_111") || !strcmp(name, "L_ConvertToDIB")) {
            // L_ConvertToDIB(pBitmap) -> returns HGLOBAL (BITMAPINFOHEADER + palette + bottom-up pixels)
            LTBitmap* b = lt_get_bitmap(c->mem, wwp_arg(c, 0));
            if (!b || !b->pixels) { wwp_ret(c, 1, 0u); return true; }
            uint32_t pal_entries = (b->bpp == 8) ? (uint32_t)(b->pal_count ? b->pal_count : 256) : 0u;
            uint32_t stride = (((uint32_t)b->width * (uint32_t)b->bpp + 31u) / 32u) * 4u;
            uint32_t total = 40u + pal_entries * 4u + stride * (uint32_t)b->height;
            uint32_t h = wwp_heap_alloc(p, total, true);
            if (!h) { wwp_ret(c, 1, 0u); return true; }
            mem_wr32(c->mem, h + 0u, 40u);
            mem_wr32(c->mem, h + 4u, (uint32_t)b->width);
            mem_wr32(c->mem, h + 8u, (uint32_t)b->height); // bottom-up DIB
            mem_wr16(c->mem, h + 12u, 1u);
            mem_wr16(c->mem, h + 14u, (uint16_t)b->bpp);
            mem_wr32(c->mem, h + 16u, 0u); // BI_RGB
            mem_wr32(c->mem, h + 20u, stride * (uint32_t)b->height);
            mem_wr32(c->mem, h + 32u, pal_entries);
            mem_wr32(c->mem, h + 36u, pal_entries);
            for (uint32_t i = 0; i < pal_entries; i++) {
                mem_wr32(c->mem, h + 40u + i * 4u, b->palette[i] & 0x00ffffffu);
            }
            uint32_t bits = h + 40u + pal_entries * 4u;
            for (int y = 0; y < b->height; y++) {
                int dy = b->height - 1 - y;
                uint8_t* dst = c->mem + bits + (size_t)dy * stride;
                if (b->bpp == 8) {
                    memcpy(dst, b->pixels + (size_t)y * (size_t)b->width, (size_t)b->width);
                } else {
                    const uint8_t* src = b->pixels + (size_t)y * (size_t)b->width * 3u;
                    for (int x = 0; x < b->width; x++) {
                        dst[x * 3 + 0] = src[x * 3 + 2];
                        dst[x * 3 + 1] = src[x * 3 + 1];
                        dst[x * 3 + 2] = src[x * 3 + 0];
                    }
                }
            }
            wwp_ret(c, 1, h);
            return true;
        }
        if (!strcmp(name, "ord_108") || !strcmp(name, "L_ColorResBitmap")) {
            // L_ColorResBitmap(pSrc, pDst, nBpp, uFlags, pPalette, uColors, pfnCb, pUser) -> 8 args
            uint32_t src_va = wwp_arg(c, 0), dst_va = wwp_arg(c, 1);
            int target_bpp = (int)wwp_arg(c, 2);
            uint32_t pal_va = wwp_arg(c, 4), ucolors = wwp_arg(c, 5);
            LTBitmap* sb = lt_get_bitmap(c->mem, src_va);
            if (!sb || !sb->pixels) { wwp_ret(c, 8, (uint32_t)-1); return true; }
            int slot = lt_alloc_slot();
            if (slot < 0) { wwp_ret(c, 8, (uint32_t)-1); return true; }
            LTBitmap* db = &g_lt_bitmaps[slot];
            db->width = sb->width; db->height = sb->height;
            if (target_bpp == 8) {
                db->bpp = 8;
                int nclr = (ucolors > 0 && ucolors <= 256) ? (int)ucolors : 256;
                db->pal_count = nclr;
                if (pal_va) {
                    for (int i = 0; i < nclr; i++) {
                        // RGBQUAD in memory: B, G, R, 0
                        uint8_t b = mem_rd8(c->mem, pal_va + (uint32_t)i * 4u + 0u);
                        uint8_t g = mem_rd8(c->mem, pal_va + (uint32_t)i * 4u + 1u);
                        uint8_t r = mem_rd8(c->mem, pal_va + (uint32_t)i * 4u + 2u);
                        db->palette[i] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
                    }
                } else if (sb->bpp == 8 && sb->pal_count > 0) {
                    db->pal_count = sb->pal_count;
                    memcpy(db->palette, sb->palette, sizeof(db->palette));
                } else {
                    lt_build_default_palette(db->palette, nclr);
                }
                db->pixels = (uint8_t*)malloc((size_t)db->width * (size_t)db->height);
                size_t total = (size_t)db->width * (size_t)db->height;
                if (sb->bpp == 8 && !pal_va) {
                    memcpy(db->pixels, sb->pixels, total);
                } else if (sb->bpp == 8) {
                    uint8_t remap[256];
                    for (int i = 0; i < 256; i++) {
                        uint32_t rgb = sb->palette[i];
                        remap[i] = nearest_rgb_in_pal(db->palette, db->pal_count,
                                                      (uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb);
                    }
                    for (size_t i = 0; i < total; i++) db->pixels[i] = remap[sb->pixels[i]];
                } else {
                    for (size_t i = 0; i < total; i++) {
                        uint8_t r = sb->pixels[i * 3 + 0], g = sb->pixels[i * 3 + 1], b = sb->pixels[i * 3 + 2];
                        db->pixels[i] = nearest_rgb_in_pal(db->palette, db->pal_count, r, g, b);
                    }
                }
            } else {
                db->bpp = 24;
                size_t total = (size_t)db->width * (size_t)db->height;
                db->pixels = (uint8_t*)malloc(total * 3u);
                if (sb->bpp == 24) {
                    memcpy(db->pixels, sb->pixels, total * 3u);
                } else {
                    for (size_t i = 0; i < total; i++) {
                        uint32_t rgb = sb->palette[sb->pixels[i]];
                        db->pixels[i * 3 + 0] = (uint8_t)(rgb >> 16);
                        db->pixels[i * 3 + 1] = (uint8_t)(rgb >> 8);
                        db->pixels[i * 3 + 2] = (uint8_t)rgb;
                    }
                }
            }
            if (src_va == dst_va) lt_free_slot(c->mem, src_va);
            lt_bind_bitmap(c->mem, dst_va, slot);
            wwp_ret(c, 8, 1u);
            return true;
        }
        if (!strcmp(name, "ord_198") || !strcmp(name, "L_ResampleBitmap")) {
            // L_ResampleBitmap(pBitmap, nWidth, nHeight) -> 3 args
            uint32_t bmp_va = wwp_arg(c, 0);
            int nw = (int)wwp_arg(c, 1), nh = (int)wwp_arg(c, 2);
            LTBitmap* b = lt_get_bitmap(c->mem, bmp_va);
            if (!b || !b->pixels || nw <= 0 || nh <= 0) { wwp_ret(c, 3, (uint32_t)-1); return true; }
            int bpp_bytes = (b->bpp == 8) ? 1 : 3;
            uint8_t* np = (uint8_t*)malloc((size_t)nw * (size_t)nh * (size_t)bpp_bytes);
            if (!np) { wwp_ret(c, 3, (uint32_t)-1); return true; }
            for (int y = 0; y < nh; y++) {
                int sy = (int)((int64_t)y * b->height / nh);
                for (int x = 0; x < nw; x++) {
                    int sx = (int)((int64_t)x * b->width / nw);
                    memcpy(np + ((size_t)y * (size_t)nw + (size_t)x) * (size_t)bpp_bytes,
                           b->pixels + ((size_t)sy * (size_t)b->width + (size_t)sx) * (size_t)bpp_bytes,
                           (size_t)bpp_bytes);
                }
            }
            free(b->pixels);
            b->pixels = np; b->width = nw; b->height = nh;
            int slot = (int)(b - g_lt_bitmaps);
            lt_bind_bitmap(c->mem, bmp_va, slot);
            wwp_ret(c, 3, 1u);
            return true;
        }
    }

    if (!strcasecmp(dll, "LTFIL10N.DLL")) {
        if (!strcmp(name, "ord_100") || !strcmp(name, "L_FileInfo")) {
            // L_FileInfo(pszFile, pFileInfo, uFlags) -> 3 args
            uint32_t fn_va = wwp_arg(c, 0), info_va = wwp_arg(c, 1);
            const char* fn = fn_va ? (const char*)(c->mem + fn_va) : "";
            uint8_t* raw = NULL; size_t rsz = 0;
            if (!wwp_vfs_read_all(p, fn, &raw, &rsz)) { wwp_ret(c, 3, (uint32_t)-10); return true; }
            int w = 0, h = 0, ch = 0;
            int ok = stbi_info_from_memory(raw, (int)rsz, &w, &h, &ch);
            free(raw);
            if (!ok) { wwp_ret(c, 3, (uint32_t)-9); return true; }
            if (info_va) {
                memset(c->mem + info_va, 0, 128);
                mem_wr32(c->mem, info_va + 0x00u, 6u); // FILE_BMP / valid format
                mem_wr32(c->mem, info_va + 0x14u, (uint32_t)w);
                mem_wr32(c->mem, info_va + 0x18u, (uint32_t)h);
                mem_wr32(c->mem, info_va + 0x1cu, (ch == 1) ? 8u : 24u);
            }
            wwp_ret(c, 3, 1u);
            return true;
        }
        if (!strcmp(name, "ord_102") || !strcmp(name, "L_LoadFile")) {
            // L_LoadFile(pszFile, pBitmap, nBpp, nOrder, uFlags, pfnCb, pUser) -> 7 args
            uint32_t fn_va = wwp_arg(c, 0), bmp_va = wwp_arg(c, 1);
            int target_bpp = (int)wwp_arg(c, 2);
            const char* fn = fn_va ? (const char*)(c->mem + fn_va) : "";
            uint8_t* buf = NULL; size_t got = 0;
            if (!wwp_vfs_read_all(p, fn, &buf, &got) || got == 0 || got > 32 * 1024 * 1024) {
                free(buf);
                wwp_ret(c, 7, (uint32_t)-10);
                return true;
            }
            int slot = lt_alloc_slot();
            bool ok = (slot >= 0) && lt_decode_buffer(buf, got, target_bpp, &g_lt_bitmaps[slot]);
            free(buf);
            if (!ok) {
                if (slot >= 0) g_lt_bitmaps[slot].used = false;
                wwp_ret(c, 7, (uint32_t)-9);
                return true;
            }
            lt_bind_bitmap(c->mem, bmp_va, slot);
            wwp_ret(c, 7, 1u);
            return true;
        }
        if (!strcmp(name, "ord_113") || !strcmp(name, "L_LoadFileOffset")) {
            // L_LoadFileOffset(fd, nOffsetBegin, nBytesToLoad, pBitmap, nBpp, nOrder, uFlags, pfnCb, pUser) -> 9 args
            uint32_t fd = wwp_arg(c, 0), off = wwp_arg(c, 1), nbytes = wwp_arg(c, 2), bmp_va = wwp_arg(c, 3);
            int target_bpp = (int)wwp_arg(c, 4);
            FILE* f = wwp_get_file_fp(p, fd);
            if (!f || nbytes == 0 || nbytes > 32 * 1024 * 1024) { wwp_ret(c, 9, (uint32_t)-10); return true; }
            long saved = ftell(f);
            fseek(f, (long)off, SEEK_SET);
            uint8_t* buf = (uint8_t*)malloc(nbytes);
            size_t got = fread(buf, 1, nbytes, f);
            fseek(f, saved, SEEK_SET);
            int slot = lt_alloc_slot();
            bool ok = (slot >= 0) && lt_decode_buffer(buf, got, target_bpp, &g_lt_bitmaps[slot]);
            free(buf);
            if (!ok) {
                if (slot >= 0) g_lt_bitmaps[slot].used = false;
                wwp_ret(c, 9, (uint32_t)-9);
                return true;
            }
            lt_bind_bitmap(c->mem, bmp_va, slot);
            wwp_ret(c, 9, 1u);
            return true;
        }
        if (!strcmp(name, "ord_112") || !strcmp(name, "L_SaveFileOffset")) {
            // L_SaveFileOffset(fd, nOffsetBegin, pSizeWritten, pBitmap, nFormat, nBpp, nQFactor, uFlags, pfnCb, pUser) -> 10 args
            uint32_t fd = wwp_arg(c, 0), off = wwp_arg(c, 1), sz_out = wwp_arg(c, 2), bmp_va = wwp_arg(c, 3);
            FILE* f = wwp_get_file_fp(p, fd);
            LTBitmap* b = lt_get_bitmap(c->mem, bmp_va);
            if (!f || !b || !b->pixels) { wwp_ret(c, 10, (uint32_t)-1); return true; }
            // Write uncompressed 24-bit TGA (LeadTools format 0x1a = FILE_TGA, directly readable by stb_image!)
            fseek(f, (long)off, SEEK_SET);
            uint8_t hdr[18] = {0};
            hdr[2] = 2; // uncompressed true-color TGA
            hdr[12] = (uint8_t)(b->width & 0xff); hdr[13] = (uint8_t)((b->width >> 8) & 0xff);
            hdr[14] = (uint8_t)(b->height & 0xff); hdr[15] = (uint8_t)((b->height >> 8) & 0xff);
            hdr[16] = 24;
            hdr[17] = 0x20; // top-left origin
            fwrite(hdr, 1, 18, f);
            for (int y = 0; y < b->height; y++) {
                for (int x = 0; x < b->width; x++) {
                    uint8_t r, g, bl;
                    if (b->bpp == 8) {
                        uint32_t rgb = b->palette[b->pixels[(size_t)y * (size_t)b->width + (size_t)x]];
                        r = (uint8_t)(rgb >> 16); g = (uint8_t)(rgb >> 8); bl = (uint8_t)rgb;
                    } else {
                        const uint8_t* px = b->pixels + ((size_t)y * (size_t)b->width + (size_t)x) * 3u;
                        r = px[0]; g = px[1]; bl = px[2];
                    }
                    uint8_t bgr[3] = {bl, g, r};
                    fwrite(bgr, 1, 3, f);
                }
            }
            uint32_t written = 18u + (uint32_t)b->width * (uint32_t)b->height * 3u;
            if (sz_out) mem_wr32(c->mem, sz_out, written);
            wwp_ret(c, 10, 1u);
            return true;
        }
    }
    fprintf(stderr, "[WWP LeadTools] unhandled %s!%s\n", dll, name);
    return false;
}
