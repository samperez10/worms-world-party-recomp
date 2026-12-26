#define _GNU_SOURCE
#include "wwp_runtime.h"
#include "stb_image.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Focused 25-function GDI+ (gdiplus.dll) flat API shim for WWP Remastered's HD frontend UI.
// Decodes PNG/BMP/TGA/JPG via stb_image (from files or OLE IStreams) and composites
// straight onto win32_gdi.c HDCs and GDI+ bitmaps.

#define GDIP_MAX_IMAGES   512
#define GDIP_MAX_GRAPHICS 128

// PixelFormat32bppARGB = 0x0026200A
#define GDIP_PF_32BPP_ARGB 0x0026200Au

typedef struct {
    bool used;
    uint32_t handle;
    int32_t width;
    int32_t height;
    uint32_t pixel_format;
    uint8_t* rgba; // host RGBA (width * height * 4)
    uint32_t lock_va; // guest buffer exposed during GdipBitmapLockBits
    int32_t lock_x, lock_y, lock_w, lock_h;
    uint32_t lock_flags;
} GdipImage;

typedef struct {
    bool used;
    uint32_t handle;
    uint32_t hdc;      // non-zero if backed by an HDC
    uint32_t img_hdl;  // non-zero if backed by a GdipImage
    int32_t interp_mode;
} GdipGraphics;

typedef struct {
    GdipImage images[GDIP_MAX_IMAGES];
    GdipGraphics graphics[GDIP_MAX_GRAPHICS];
    uint32_t next_img_id;
    uint32_t next_gfx_id;
} WWPGdiplusState;

static WWPGdiplusState* ensure_gdip(WWPProcess* p) {
    if (p->gdiplus_state) return (WWPGdiplusState*)p->gdiplus_state;
    WWPGdiplusState* st = (WWPGdiplusState*)calloc(1, sizeof(WWPGdiplusState));
    st->next_img_id = 0x88000001u;
    st->next_gfx_id = 0x89000001u;
    p->gdiplus_state = st;
    return st;
}

void wwp_gdiplus_destroy(WWPProcess* p) {
    if (!p || !p->gdiplus_state) return;
    WWPGdiplusState* st = (WWPGdiplusState*)p->gdiplus_state;
    for (int i = 0; i < GDIP_MAX_IMAGES; i++) {
        free(st->images[i].rgba);
    }
    free(st);
    p->gdiplus_state = NULL;
}

static GdipImage* find_img(WWPGdiplusState* st, uint32_t h) {
    if (!h) return NULL;
    for (int i = 0; i < GDIP_MAX_IMAGES; i++) {
        if (st->images[i].used && st->images[i].handle == h) return &st->images[i];
    }
    return NULL;
}

static GdipGraphics* find_gfx(WWPGdiplusState* st, uint32_t h) {
    if (!h) return NULL;
    for (int i = 0; i < GDIP_MAX_GRAPHICS; i++) {
        if (st->graphics[i].used && st->graphics[i].handle == h) return &st->graphics[i];
    }
    return NULL;
}

static GdipImage* alloc_img(WWPGdiplusState* st, int32_t w, int32_t h, uint8_t* rgba_owned) {
    for (int i = 0; i < GDIP_MAX_IMAGES; i++) {
        if (!st->images[i].used) {
            GdipImage* img = &st->images[i];
            memset(img, 0, sizeof(*img));
            img->used = true;
            img->handle = st->next_img_id++;
            img->width = w;
            img->height = h;
            img->pixel_format = GDIP_PF_32BPP_ARGB;
            img->rgba = rgba_owned;
            return img;
        }
    }
    free(rgba_owned);
    return NULL;
}

static void read_utf16_ascii(const uint8_t* mem, uint32_t va, char* out, size_t cap) {
    size_t i = 0;
    if (va) {
        for (; i + 1 < cap; i++) {
            uint16_t ch = mem_rd16(mem, va + (uint32_t)i * 2u);
            if (!ch) break;
            out[i] = (char)(ch & 0xffu);
        }
    }
    out[i] = '\0';
}

static void gdip_draw_image_rect(WWPProcess* p, WWPGdiplusState* st, GdipGraphics* g, GdipImage* src,
                                 int32_t dx, int32_t dy, int32_t dw, int32_t dh) {
    if (!g || !src || !src->rgba || src->width <= 0 || src->height <= 0 || dw <= 0 || dh <= 0) return;

    uint32_t sx_step = (uint32_t)(((uint64_t)(uint32_t)src->width << 16) / (uint32_t)dw);
    int32_t sw_max = src->width - 1;

    if (g->hdc) {
        uint32_t* dst_argb = NULL;
        int32_t bw = 0, bh = 0, ox = 0, oy = 0;
        bool is_screen = false;
        if (!wwp_gdi_get_dc_target(p, g->hdc, &dst_argb, &bw, &bh, &ox, &oy, &is_screen) || !dst_argb) return;
        int32_t x0 = dx + ox, y0 = dy + oy;
        int32_t xs = x0 < 0 ? -x0 : 0;
        int32_t xe = (x0 + dw > bw) ? (bw - x0) : dw;
        int32_t ys = y0 < 0 ? -y0 : 0;
        int32_t ye = (y0 + dh > bh) ? (bh - y0) : dh;
        if (xs >= xe || ys >= ye) return;
        if (dw == src->width && dh == src->height) {
            int32_t cnt = xe - xs;
            for (int32_t y = ys; y < ye; y++) {
                const uint8_t* sp = src->rgba + ((size_t)y * (size_t)src->width + (size_t)xs) * 4u;
                uint32_t* drow = dst_argb + (size_t)(y0 + y) * (size_t)bw + (x0 + xs);
                for (int32_t i = 0; i < cnt; i++, sp += 4) {
                    uint32_t a = sp[3];
                    if (a == 0u) continue;
                    if (a == 255u) {
                        drow[i] = 0xff000000u | ((uint32_t)sp[0] << 16) | ((uint32_t)sp[1] << 8) | sp[2];
                    } else {
                        uint32_t dp = drow[i];
                        uint32_t a1 = a + (a >> 7);
                        uint32_t ia1 = 256u - a1;
                        uint32_t nr = ((uint32_t)sp[0] * a1 + ((dp >> 16) & 0xffu) * ia1) >> 8;
                        uint32_t ng = ((uint32_t)sp[1] * a1 + ((dp >> 8) & 0xffu) * ia1) >> 8;
                        uint32_t nb = ((uint32_t)sp[2] * a1 + (dp & 0xffu) * ia1) >> 8;
                        drow[i] = 0xff000000u | (nr << 16) | (ng << 8) | nb;
                    }
                }
            }
        } else {
            uint32_t sx_base = (uint32_t)xs * sx_step;
            for (int32_t y = ys; y < ye; y++) {
                int32_t sy = (int32_t)(((int64_t)y * src->height) / dh);
                if (sy >= src->height) sy = src->height - 1;
                const uint8_t* srow = src->rgba + (size_t)sy * (size_t)src->width * 4u;
                uint32_t* drow = dst_argb + (size_t)(y0 + y) * (size_t)bw + x0;
                uint32_t sx_q = sx_base;
                for (int32_t x = xs; x < xe; x++, sx_q += sx_step) {
                    int32_t sx = (int32_t)(sx_q >> 16);
                    if (sx > sw_max) sx = sw_max;
                    const uint8_t* sp = srow + (size_t)sx * 4u;
                    uint32_t a = sp[3];
                    if (a == 0u) continue;
                    if (a == 255u) {
                        drow[x] = 0xff000000u | ((uint32_t)sp[0] << 16) | ((uint32_t)sp[1] << 8) | sp[2];
                    } else {
                        uint32_t dp = drow[x];
                        uint32_t a1 = a + (a >> 7);
                        uint32_t ia1 = 256u - a1;
                        uint32_t nr = ((uint32_t)sp[0] * a1 + ((dp >> 16) & 0xffu) * ia1) >> 8;
                        uint32_t ng = ((uint32_t)sp[1] * a1 + ((dp >> 8) & 0xffu) * ia1) >> 8;
                        uint32_t nb = ((uint32_t)sp[2] * a1 + (dp & 0xffu) * ia1) >> 8;
                        drow[x] = 0xff000000u | (nr << 16) | (ng << 8) | nb;
                    }
                }
            }
        }
        if (is_screen) p->fb_dirty = true;
    } else if (g->img_hdl) {
        GdipImage* dst = find_img(st, g->img_hdl);
        if (!dst || !dst->rgba) return;
        int32_t xs = dx < 0 ? -dx : 0;
        int32_t xe = (dx + dw > dst->width) ? (dst->width - dx) : dw;
        int32_t ys = dy < 0 ? -dy : 0;
        int32_t ye = (dy + dh > dst->height) ? (dst->height - dy) : dh;
        if (xs >= xe || ys >= ye) return;
        if (dw == src->width && dh == src->height) {
            int32_t cnt = xe - xs;
            for (int32_t y = ys; y < ye; y++) {
                const uint8_t* sp = src->rgba + ((size_t)y * (size_t)src->width + (size_t)xs) * 4u;
                uint8_t* dp = dst->rgba + ((size_t)(dy + y) * (size_t)dst->width + (size_t)(dx + xs)) * 4u;
                for (int32_t i = 0; i < cnt; i++, sp += 4, dp += 4) {
                    uint32_t a = sp[3];
                    if (a == 0u) continue;
                    if (a == 255u) {
                        memcpy(dp, sp, 4);
                    } else {
                        uint32_t a1 = a + (a >> 7);
                        uint32_t ia1 = 256u - a1;
                        dp[0] = (uint8_t)((sp[0] * a1 + dp[0] * ia1) >> 8);
                        dp[1] = (uint8_t)((sp[1] * a1 + dp[1] * ia1) >> 8);
                        dp[2] = (uint8_t)((sp[2] * a1 + dp[2] * ia1) >> 8);
                        dp[3] = (uint8_t)(a + ((dp[3] * ia1) >> 8));
                    }
                }
            }
        } else {
            uint32_t sx_base = (uint32_t)xs * sx_step;
            for (int32_t y = ys; y < ye; y++) {
                int32_t sy = (int32_t)(((int64_t)y * src->height) / dh);
                if (sy >= src->height) sy = src->height - 1;
                const uint8_t* srow = src->rgba + (size_t)sy * (size_t)src->width * 4u;
                uint8_t* drow = dst->rgba + (size_t)(dy + y) * (size_t)dst->width * 4u + (size_t)dx * 4u;
                uint32_t sx_q = sx_base;
                for (int32_t x = xs; x < xe; x++, sx_q += sx_step) {
                    int32_t sx = (int32_t)(sx_q >> 16);
                    if (sx > sw_max) sx = sw_max;
                    const uint8_t* sp = srow + (size_t)sx * 4u;
                    uint32_t a = sp[3];
                    if (a == 0u) continue;
                    uint8_t* dp = drow + (size_t)x * 4u;
                    if (a == 255u) {
                        memcpy(dp, sp, 4);
                    } else {
                        uint32_t a1 = a + (a >> 7);
                        uint32_t ia1 = 256u - a1;
                        dp[0] = (uint8_t)((sp[0] * a1 + dp[0] * ia1) >> 8);
                        dp[1] = (uint8_t)((sp[1] * a1 + dp[1] * ia1) >> 8);
                        dp[2] = (uint8_t)((sp[2] * a1 + dp[2] * ia1) >> 8);
                        dp[3] = (uint8_t)(a + ((dp[3] * ia1) >> 8));
                    }
                }
            }
        }
    }
}

bool wwp_gdiplus_call(WWPProcess* p, const char* name) {
    CpuContext* c = &p->cpu;
    WWPGdiplusState* st = ensure_gdip(p);

    if (!strcmp(name, "GdiplusStartup")) {
        uint32_t tok_va = wwp_arg(c, 0);
        if (tok_va) mem_wr32(c->mem, tok_va, 0x47444950u);
        wwp_ret(c, 3, 0u); // Ok
        return true;
    }
    if (!strcmp(name, "GdiplusShutdown")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "GdipAlloc")) { wwp_ret(c, 1, wwp_heap_alloc(p, wwp_arg(c, 0), true)); return true; }
    if (!strcmp(name, "GdipFree")) { wwp_heap_free(p, wwp_arg(c, 0)); wwp_ret(c, 1, 0u); return true; }

    if (!strcmp(name, "GdipCreateBitmapFromFile") || !strcmp(name, "GdipCreateBitmapFromFileICM")) {
        uint32_t fn_va = wwp_arg(c, 0), out_va = wwp_arg(c, 1);
        char path[512];
        read_utf16_ascii(c->mem, fn_va, path, sizeof(path));
        uint8_t* raw = NULL;
        size_t sz = 0;
        if (!wwp_vfs_read_all(p, path, &raw, &sz)) {
            if (out_va) mem_wr32(c->mem, out_va, 0u);
            wwp_ret(c, 2, 2u); // InvalidParameter / FileNotFound
            return true;
        }
        int w = 0, h = 0, comp = 0;
        stbi_uc* px = stbi_load_from_memory(raw, (int)sz, &w, &h, &comp, 4);
        free(raw);
        if (!px || w <= 0 || h <= 0) {
            if (px) stbi_image_free(px);
            if (out_va) mem_wr32(c->mem, out_va, 0u);
            wwp_ret(c, 2, 1u);
            return true;
        }
        uint8_t* copy = (uint8_t*)malloc((size_t)w * (size_t)h * 4u);
        memcpy(copy, px, (size_t)w * (size_t)h * 4u);
        stbi_image_free(px);
        GdipImage* img = alloc_img(st, w, h, copy);
        if (out_va) mem_wr32(c->mem, out_va, img ? img->handle : 0u);
        wwp_ret(c, 2, img ? 0u : 3u);
        return true;
    }
    if (!strcmp(name, "GdipCreateBitmapFromStream") || !strcmp(name, "GdipCreateBitmapFromStreamICM")) {
        uint32_t stm_va = wwp_arg(c, 0), out_va = wwp_arg(c, 1);
        uint8_t* raw = NULL;
        size_t sz = 0;
        if (!wwp_ole_stream_read_all(p, stm_va, &raw, &sz)) {
            if (out_va) mem_wr32(c->mem, out_va, 0u);
            wwp_ret(c, 2, 2u);
            return true;
        }
        int w = 0, h = 0, comp = 0;
        stbi_uc* px = stbi_load_from_memory(raw, (int)sz, &w, &h, &comp, 4);
        free(raw);
        if (!px || w <= 0 || h <= 0) {
            if (px) stbi_image_free(px);
            if (out_va) mem_wr32(c->mem, out_va, 0u);
            wwp_ret(c, 2, 1u);
            return true;
        }
        uint8_t* copy = (uint8_t*)malloc((size_t)w * (size_t)h * 4u);
        memcpy(copy, px, (size_t)w * (size_t)h * 4u);
        stbi_image_free(px);
        GdipImage* img = alloc_img(st, w, h, copy);
        if (out_va) mem_wr32(c->mem, out_va, img ? img->handle : 0u);
        wwp_ret(c, 2, img ? 0u : 3u);
        return true;
    }
    if (!strcmp(name, "GdipCreateBitmapFromScan0")) {
        int32_t w = (int32_t)wwp_arg(c, 0), h = (int32_t)wwp_arg(c, 1), stride = (int32_t)wwp_arg(c, 2);
        uint32_t fmt = wwp_arg(c, 3), scan0 = wwp_arg(c, 4), out_va = wwp_arg(c, 5);
        if (w <= 0 || h <= 0 || w > 8192 || h > 8192) { wwp_ret(c, 6, 2u); return true; }
        uint8_t* rgba = (uint8_t*)calloc((size_t)w * (size_t)h, 4u);
        if (scan0 && stride != 0) {
            int32_t abs_s = stride < 0 ? -stride : stride;
            for (int32_t y = 0; y < h; y++) {
                uint32_t row_va = stride > 0 ? (scan0 + (uint32_t)y * (uint32_t)abs_s) : (scan0 - (uint32_t)y * (uint32_t)abs_s);
                for (int32_t x = 0; x < w; x++) {
                    uint32_t bgra = mem_rd32(c->mem, row_va + (uint32_t)x * 4u);
                    rgba[((size_t)y * (size_t)w + (size_t)x) * 4u + 0u] = (uint8_t)((bgra >> 16) & 0xffu);
                    rgba[((size_t)y * (size_t)w + (size_t)x) * 4u + 1u] = (uint8_t)((bgra >> 8) & 0xffu);
                    rgba[((size_t)y * (size_t)w + (size_t)x) * 4u + 2u] = (uint8_t)(bgra & 0xffu);
                    rgba[((size_t)y * (size_t)w + (size_t)x) * 4u + 3u] = (uint8_t)((bgra >> 24) & 0xffu);
                }
            }
        }
        GdipImage* img = alloc_img(st, w, h, rgba);
        if (img && fmt) img->pixel_format = fmt;
        if (out_va) mem_wr32(c->mem, out_va, img ? img->handle : 0u);
        wwp_ret(c, 6, img ? 0u : 3u);
        return true;
    }
    if (!strcmp(name, "GdipCreateBitmapFromHBITMAP")) {
        uint32_t hbm = wwp_arg(c, 0), out_va = wwp_arg(c, 2);
        uint8_t* rgba = NULL;
        int32_t w = 0, h = 0;
        if (!wwp_gdi_get_bitmap_rgba(p, hbm, &rgba, &w, &h)) {
            if (out_va) mem_wr32(c->mem, out_va, 0u);
            wwp_ret(c, 3, 2u);
            return true;
        }
        GdipImage* img = alloc_img(st, w, h, rgba);
        if (out_va) mem_wr32(c->mem, out_va, img ? img->handle : 0u);
        wwp_ret(c, 3, img ? 0u : 3u);
        return true;
    }
    if (!strcmp(name, "GdipCloneImage")) {
        GdipImage* src = find_img(st, wwp_arg(c, 0));
        uint32_t out_va = wwp_arg(c, 1);
        if (!src || !src->rgba) { if (out_va) mem_wr32(c->mem, out_va, 0u); wwp_ret(c, 2, 2u); return true; }
        size_t sz = (size_t)src->width * (size_t)src->height * 4u;
        uint8_t* copy = (uint8_t*)malloc(sz);
        memcpy(copy, src->rgba, sz);
        GdipImage* dst = alloc_img(st, src->width, src->height, copy);
        if (dst) dst->pixel_format = src->pixel_format;
        if (out_va) mem_wr32(c->mem, out_va, dst ? dst->handle : 0u);
        wwp_ret(c, 2, dst ? 0u : 3u);
        return true;
    }
    if (!strcmp(name, "GdipDisposeImage")) {
        GdipImage* img = find_img(st, wwp_arg(c, 0));
        if (img) {
            free(img->rgba);
            if (img->lock_va) wwp_heap_free(p, img->lock_va);
            memset(img, 0, sizeof(*img));
        }
        wwp_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "GdipGetImageWidth")) {
        GdipImage* img = find_img(st, wwp_arg(c, 0));
        uint32_t out = wwp_arg(c, 1);
        if (out) mem_wr32(c->mem, out, img ? (uint32_t)img->width : 0u);
        wwp_ret(c, 2, img ? 0u : 2u);
        return true;
    }
    if (!strcmp(name, "GdipGetImageHeight")) {
        GdipImage* img = find_img(st, wwp_arg(c, 0));
        uint32_t out = wwp_arg(c, 1);
        if (out) mem_wr32(c->mem, out, img ? (uint32_t)img->height : 0u);
        wwp_ret(c, 2, img ? 0u : 2u);
        return true;
    }
    if (!strcmp(name, "GdipGetImagePixelFormat")) {
        GdipImage* img = find_img(st, wwp_arg(c, 0));
        uint32_t out = wwp_arg(c, 1);
        if (out) mem_wr32(c->mem, out, img ? img->pixel_format : GDIP_PF_32BPP_ARGB);
        wwp_ret(c, 2, img ? 0u : 2u);
        return true;
    }
    if (!strcmp(name, "GdipGetImagePaletteSize")) {
        uint32_t out = wwp_arg(c, 1);
        if (out) mem_wr32(c->mem, out, 8u); // ColorPalette header with 0 entries
        wwp_ret(c, 2, 0u);
        return true;
    }
    if (!strcmp(name, "GdipGetImagePalette")) {
        uint32_t pal = wwp_arg(c, 1);
        if (pal) { mem_wr32(c->mem, pal, 0u); mem_wr32(c->mem, pal + 4u, 0u); }
        wwp_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "GdipBitmapLockBits")) {
        GdipImage* img = find_img(st, wwp_arg(c, 0));
        uint32_t rect_va = wwp_arg(c, 1), flags = wwp_arg(c, 2), fmt = wwp_arg(c, 3), bdata_va = wwp_arg(c, 4);
        if (!img || !img->rgba || !bdata_va) { wwp_ret(c, 5, 2u); return true; }
        int32_t rx = 0, ry = 0, rw = img->width, rh = img->height;
        if (rect_va) {
            rx = (int32_t)mem_rd32(c->mem, rect_va + 0u);
            ry = (int32_t)mem_rd32(c->mem, rect_va + 4u);
            rw = (int32_t)mem_rd32(c->mem, rect_va + 8u);
            rh = (int32_t)mem_rd32(c->mem, rect_va + 12u);
        }
        if (rx < 0) rx = 0;
        if (ry < 0) ry = 0;
        if (rx + rw > img->width) rw = img->width - rx;
        if (ry + rh > img->height) rh = img->height - ry;
        if (rw <= 0 || rh <= 0) { wwp_ret(c, 5, 2u); return true; }

        bool user_buf = (flags & 4u) != 0 && mem_rd32(c->mem, bdata_va + 16u) != 0u;
        uint32_t stride = (uint32_t)rw * 4u;
        uint32_t scan0 = user_buf ? mem_rd32(c->mem, bdata_va + 16u) : wwp_heap_alloc(p, stride * (uint32_t)rh, false);
        if (!user_buf) img->lock_va = scan0;
        img->lock_x = rx; img->lock_y = ry; img->lock_w = rw; img->lock_h = rh; img->lock_flags = flags;
        for (int32_t y = 0; y < rh; y++) {
            const uint8_t* srow = img->rgba + ((size_t)(ry + y) * (size_t)img->width + (size_t)rx) * 4u;
            for (int32_t x = 0; x < rw; x++) {
                uint32_t argb = ((uint32_t)srow[x * 4 + 3] << 24) | ((uint32_t)srow[x * 4 + 0] << 16) |
                                ((uint32_t)srow[x * 4 + 1] << 8)  | (uint32_t)srow[x * 4 + 2];
                mem_wr32(c->mem, scan0 + (uint32_t)y * stride + (uint32_t)x * 4u, argb);
            }
        }
        mem_wr32(c->mem, bdata_va + 0u, (uint32_t)rw);
        mem_wr32(c->mem, bdata_va + 4u, (uint32_t)rh);
        mem_wr32(c->mem, bdata_va + 8u, stride);
        mem_wr32(c->mem, bdata_va + 12u, fmt ? fmt : GDIP_PF_32BPP_ARGB);
        mem_wr32(c->mem, bdata_va + 16u, scan0);
        mem_wr32(c->mem, bdata_va + 20u, 0u);
        wwp_ret(c, 5, 0u);
        return true;
    }
    if (!strcmp(name, "GdipBitmapUnlockBits")) {
        GdipImage* img = find_img(st, wwp_arg(c, 0));
        uint32_t bdata_va = wwp_arg(c, 1);
        if (img && img->rgba && bdata_va && (img->lock_flags & 2u)) { // ImageLockModeWrite
            uint32_t scan0 = mem_rd32(c->mem, bdata_va + 16u);
            uint32_t stride = mem_rd32(c->mem, bdata_va + 8u);
            if (scan0) {
                for (int32_t y = 0; y < img->lock_h; y++) {
                    uint8_t* drow = img->rgba + ((size_t)(img->lock_y + y) * (size_t)img->width + (size_t)img->lock_x) * 4u;
                    for (int32_t x = 0; x < img->lock_w; x++) {
                        uint32_t argb = mem_rd32(c->mem, scan0 + (uint32_t)y * stride + (uint32_t)x * 4u);
                        drow[x * 4 + 0] = (uint8_t)((argb >> 16) & 0xffu);
                        drow[x * 4 + 1] = (uint8_t)((argb >> 8) & 0xffu);
                        drow[x * 4 + 2] = (uint8_t)(argb & 0xffu);
                        drow[x * 4 + 3] = (uint8_t)((argb >> 24) & 0xffu);
                    }
                }
            }
        }
        if (img && img->lock_va) {
            wwp_heap_free(p, img->lock_va);
            img->lock_va = 0u;
        }
        wwp_ret(c, 2, 0u);
        return true;
    }
    if (!strcmp(name, "GdipCreateFromHDC") || !strcmp(name, "GdipGetImageGraphicsContext")) {
        bool from_hdc = !strcmp(name, "GdipCreateFromHDC");
        uint32_t target = wwp_arg(c, 0), out_va = wwp_arg(c, 1);
        GdipGraphics* g = NULL;
        for (int i = 0; i < GDIP_MAX_GRAPHICS; i++) {
            if (!st->graphics[i].used) {
                g = &st->graphics[i];
                memset(g, 0, sizeof(*g));
                g->used = true;
                g->handle = st->next_gfx_id++;
                if (from_hdc) g->hdc = target;
                else g->img_hdl = target;
                break;
            }
        }
        if (out_va) mem_wr32(c->mem, out_va, g ? g->handle : 0u);
        wwp_ret(c, 2, g ? 0u : 3u);
        return true;
    }
    if (!strcmp(name, "GdipDeleteGraphics")) {
        GdipGraphics* g = find_gfx(st, wwp_arg(c, 0));
        if (g) memset(g, 0, sizeof(*g));
        wwp_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "GdipSetInterpolationMode")) {
        GdipGraphics* g = find_gfx(st, wwp_arg(c, 0));
        if (g) g->interp_mode = (int32_t)wwp_arg(c, 1);
        wwp_ret(c, 2, 0u);
        return true;
    }
    if (!strcmp(name, "GdipDrawImageI")) {
        GdipGraphics* g = find_gfx(st, wwp_arg(c, 0));
        GdipImage* img = find_img(st, wwp_arg(c, 1));
        int32_t x = (int32_t)wwp_arg(c, 2), y = (int32_t)wwp_arg(c, 3);
        if (g && img) gdip_draw_image_rect(p, st, g, img, x, y, img->width, img->height);
        wwp_ret(c, 4, 0u);
        return true;
    }
    if (!strcmp(name, "GdipDrawImageRectI")) {
        GdipGraphics* g = find_gfx(st, wwp_arg(c, 0));
        GdipImage* img = find_img(st, wwp_arg(c, 1));
        int32_t x = (int32_t)wwp_arg(c, 2), y = (int32_t)wwp_arg(c, 3);
        int32_t w = (int32_t)wwp_arg(c, 4), h = (int32_t)wwp_arg(c, 5);
        if (g && img) gdip_draw_image_rect(p, st, g, img, x, y, w, h);
        wwp_ret(c, 6, 0u);
        return true;
    }
    return false;
}
