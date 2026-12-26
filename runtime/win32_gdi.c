#include "wwp_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// GDI32 2D blitter, DIB sections, 8-bit palettes, pens/brushes/fonts, and SwapBuffers.
static uint32_t alloc_gdi_obj(WWPProcess* p, WWPGdiKind kind) {
    for (int i = 16; i < WWP_MAX_GDI_OBJS; i++) {
        if (!p->gdi_objs[i].used) {
            memset(&p->gdi_objs[i], 0, sizeof(WWPGdiObj));
            p->gdi_objs[i].used = true;
            p->gdi_objs[i].kind = kind;
            return 0x80000000u + (uint32_t)i;
        }
    }
    return 0;
}

static WWPGdiObj* get_gdi_obj(WWPProcess* p, uint32_t h) {
    if (h < 0x80000000u) return NULL;
    uint32_t idx = h - 0x80000000u;
    if (idx >= WWP_MAX_GDI_OBJS || !p->gdi_objs[idx].used) return NULL;
    return &p->gdi_objs[idx];
}

static uint32_t alloc_dc(WWPProcess* p, uint32_t hwnd, bool is_screen) {
    for (int i = 1; i < WWP_MAX_DCS; i++) {
        if (!p->dcs[i].used) {
            memset(&p->dcs[i], 0, sizeof(WWPDc));
            p->dcs[i].used = true;
            p->dcs[i].hwnd = hwnd;
            p->dcs[i].is_screen = is_screen;
            p->dcs[i].bk_mode = 2; // OPAQUE
            p->dcs[i].bk_color = 0x00ffffffu;
            p->dcs[i].text_color = 0x00000000u;
            p->dcs[i].sel_brush = 0x80000001u;
            p->dcs[i].sel_pen = 0x80000006u;
            p->dcs[i].sel_font = 0x8000000au;
            p->dcs[i].sel_palette = 0x8000000fu;
            return 0x81000000u + (uint32_t)i;
        }
    }
    return 0;
}

static WWPDc* get_dc(WWPProcess* p, uint32_t hdc) {
    if (hdc < 0x81000000u) return NULL;
    uint32_t idx = hdc - 0x81000000u;
    if (idx >= WWP_MAX_DCS || !p->dcs[idx].used) return NULL;
    return &p->dcs[idx];
}

void wwp_gdi_init(WWPProcess* p) {
    // Stock objects 0..15 mapped to handles 0x80000000..0x8000000f
    const uint32_t brush_colors[6] = {0xffffffu, 0xc0c0c0u, 0x808080u, 0x404040u, 0x000000u, 0u};
    for (int i = 0; i < 6; i++) {
        p->gdi_objs[i].used = true;
        p->gdi_objs[i].kind = WWP_GDI_BRUSH;
        p->gdi_objs[i].color = brush_colors[i];
        p->gdi_objs[i].style = (i == 5) ? 1u : 0u; // NULL_BRUSH
    }
    for (int i = 6; i <= 8; i++) {
        p->gdi_objs[i].used = true;
        p->gdi_objs[i].kind = WWP_GDI_PEN;
        p->gdi_objs[i].color = (i == 6) ? 0xffffffu : 0x000000u;
        p->gdi_objs[i].pen_width = 1;
    }
    for (int i = 9; i <= 14; i++) {
        p->gdi_objs[i].used = true;
        p->gdi_objs[i].kind = WWP_GDI_FONT;
        p->gdi_objs[i].font_height = 14;
        strcpy(p->gdi_objs[i].font_name, "System");
    }
    p->gdi_objs[15].used = true;
    p->gdi_objs[15].kind = WWP_GDI_PALETTE;
    p->gdi_objs[15].palette_count = 256;
    for (int i = 0; i < 256; i++) {
        p->gdi_objs[15].palette_rgba[i] = 0xff000000u | ((uint32_t)i << 16) | ((uint32_t)i << 8) | (uint32_t)i;
    }
}

uint32_t wwp_gdi_get_window_dc(WWPProcess* p, uint32_t hwnd) {
    return alloc_dc(p, hwnd, true);
}

void wwp_gdi_release_dc(WWPProcess* p, uint32_t hdc) {
    WWPDc* dc = get_dc(p, hdc);
    if (dc) dc->used = false;
}

uint32_t wwp_load_bmp_file(WWPProcess* p, const char* win_path) {
    uint8_t* raw = NULL;
    size_t fsz = 0;
    if (!wwp_vfs_read_all(p, win_path, &raw, &fsz) || fsz < 54 || fsz > 64 * 1024 * 1024) {
        free(raw);
        return 0;
    }
    if (raw[0] != 'B' || raw[1] != 'M') { free(raw); return 0; }

    uint32_t bf_off = (uint32_t)raw[10] | ((uint32_t)raw[11] << 8) | ((uint32_t)raw[12] << 16) | ((uint32_t)raw[13] << 24);
    uint32_t hdr_sz = (uint32_t)raw[14] | ((uint32_t)raw[15] << 8) | ((uint32_t)raw[16] << 16) | ((uint32_t)raw[17] << 24);
    int32_t w = (int32_t)((uint32_t)raw[18] | ((uint32_t)raw[19] << 8) | ((uint32_t)raw[20] << 16) | ((uint32_t)raw[21] << 24));
    int32_t h_raw = (int32_t)((uint32_t)raw[22] | ((uint32_t)raw[23] << 8) | ((uint32_t)raw[24] << 16) | ((uint32_t)raw[25] << 24));
    uint16_t bpp = (uint16_t)(raw[28] | (raw[29] << 8));
    uint32_t comp = (uint32_t)raw[30] | ((uint32_t)raw[31] << 8) | ((uint32_t)raw[32] << 16) | ((uint32_t)raw[33] << 24);
    uint32_t clr_used = (uint32_t)raw[46] | ((uint32_t)raw[47] << 8) | ((uint32_t)raw[48] << 16) | ((uint32_t)raw[49] << 24);
    int32_t h = h_raw < 0 ? -h_raw : h_raw;
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || bpp == 0) { free(raw); return 0; }

    uint32_t stride = (((uint32_t)w * bpp + 31u) / 32u) * 4u;
    uint32_t bits_sz = stride * (uint32_t)h;
    uint32_t bits_va = wwp_heap_alloc(p, bits_sz, true);
    if (!bits_va) { free(raw); return 0; }

    if (comp == 1u && bpp == 8) {
        // BI_RLE8 decode into bottom-up DIB buffer
        uint32_t pos = bf_off;
        int32_t rx = 0, ry = 0;
        while (pos + 2 <= (uint32_t)fsz && ry < h) {
            uint8_t cnt = raw[pos++], val = raw[pos++];
            if (cnt > 0) {
                for (uint8_t k = 0; k < cnt && rx < w; k++, rx++) {
                    p->cpu.mem[bits_va + (uint32_t)ry * stride + (uint32_t)rx] = val;
                }
            } else if (val == 0) { rx = 0; ry++; }
            else if (val == 1) { break; }
            else if (val == 2 && pos + 2 <= (uint32_t)fsz) { rx += raw[pos++]; ry += raw[pos++]; }
            else {
                for (uint8_t k = 0; k < val && pos < (uint32_t)fsz && rx < w; k++, rx++) {
                    p->cpu.mem[bits_va + (uint32_t)ry * stride + (uint32_t)rx] = raw[pos++];
                }
                if (val & 1) pos++;
            }
        }
    } else if (bf_off < (uint32_t)fsz) {
        uint32_t avail = (uint32_t)fsz - bf_off;
        uint32_t copy_n = avail < bits_sz ? avail : bits_sz;
        memcpy(p->cpu.mem + bits_va, raw + bf_off, copy_n);
    }

    uint32_t hbm = alloc_gdi_obj(p, WWP_GDI_BITMAP);
    WWPGdiObj* o = get_gdi_obj(p, hbm);
    if (!o) { wwp_heap_free(p, bits_va); free(raw); return 0; }
    o->width = w;
    o->height = h;
    o->bpp = bpp;
    o->pitch = (h_raw > 0) ? -(int32_t)stride : (int32_t)stride;
    o->bits_va = bits_va;
    if (bpp <= 8) {
        uint32_t pal_n = clr_used ? clr_used : (1u << bpp);
        if (pal_n > 256u) pal_n = 256u;
        o->palette_count = pal_n;
        uint32_t pal_off = 14u + hdr_sz;
        for (uint32_t i = 0; i < pal_n && pal_off + i * 4u + 3u < (uint32_t)fsz; i++) {
            uint8_t b = raw[pal_off + i * 4u + 0u];
            uint8_t g = raw[pal_off + i * 4u + 1u];
            uint8_t r = raw[pal_off + i * 4u + 2u];
            o->palette_rgba[i] = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        }
    }
    free(raw);
    return hbm;
}

uint32_t wwp_load_bitmap_resource(WWPProcess* p, uint32_t res_id, const char* res_name) {
    uint32_t data_va = 0, sz = 0;
    if (!wwp_find_resource(p, 2u, NULL, res_id, res_name, &data_va, &sz)) return 0; // RT_BITMAP = 2
    if (sz < 40u) return 0;
    const uint8_t* mem = p->cpu.mem;
    int32_t w = (int32_t)mem_rd32(mem, data_va + 4u);
    int32_t h_raw = (int32_t)mem_rd32(mem, data_va + 8u);
    int32_t h = h_raw < 0 ? -h_raw : h_raw;
    uint16_t bpp = mem_rd16(mem, data_va + 14u);
    uint32_t clr_used = mem_rd32(mem, data_va + 32u);
    uint32_t pal_n = (bpp <= 8) ? (clr_used ? clr_used : (1u << bpp)) : 0u;
    uint32_t hdr_sz = mem_rd32(mem, data_va + 0u);
    uint32_t pal_va = data_va + hdr_sz;
    uint32_t pix_va = pal_va + pal_n * 4u;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return 0;

    uint32_t hbm = alloc_gdi_obj(p, WWP_GDI_BITMAP);
    WWPGdiObj* o = get_gdi_obj(p, hbm);
    if (!o) return 0;
    o->width = w;
    o->height = h;
    o->bpp = 32;
    o->pitch = w * 4;
    o->host_pixels = (uint8_t*)calloc((size_t)w * (size_t)h, 4u);
    uint32_t* dst = (uint32_t*)o->host_pixels;
    uint32_t row_bytes = (((uint32_t)w * bpp + 31u) / 32u) * 4u;
    for (int32_t y = 0; y < h; y++) {
        int32_t src_y = (h_raw > 0) ? (h - 1 - y) : y;
        uint32_t row_va = pix_va + (uint32_t)src_y * row_bytes;
        for (int32_t x = 0; x < w; x++) {
            uint32_t rgba = 0xff000000u;
            if (bpp == 8) {
                uint8_t idx = mem_rd8(mem, row_va + (uint32_t)x);
                uint32_t rgb = mem_rd32(mem, pal_va + (uint32_t)idx * 4u);
                uint8_t b = rgb & 0xffu, g = (rgb >> 8) & 0xffu, r = (rgb >> 16) & 0xffu;
                rgba = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            } else if (bpp == 24) {
                uint8_t b = mem_rd8(mem, row_va + (uint32_t)x * 3u + 0u);
                uint8_t g = mem_rd8(mem, row_va + (uint32_t)x * 3u + 1u);
                uint8_t r = mem_rd8(mem, row_va + (uint32_t)x * 3u + 2u);
                rgba = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            } else if (bpp == 32) {
                rgba = 0xff000000u | (mem_rd32(mem, row_va + (uint32_t)x * 4u) & 0x00ffffffu);
            } else if (bpp == 4) {
                uint8_t byte = mem_rd8(mem, row_va + (uint32_t)(x >> 1));
                uint8_t idx = (x & 1) ? (byte & 0xfu) : (byte >> 4);
                uint32_t rgb = mem_rd32(mem, pal_va + (uint32_t)idx * 4u);
                rgba = 0xff000000u | (rgb & 0x00ffffffu);
            } else if (bpp == 1) {
                uint8_t byte = mem_rd8(mem, row_va + (uint32_t)(x >> 3));
                uint8_t idx = (byte >> (7 - (x & 7))) & 1u;
                uint32_t rgb = mem_rd32(mem, pal_va + (uint32_t)idx * 4u);
                rgba = 0xff000000u | (rgb & 0x00ffffffu);
            }
            dst[(size_t)y * (size_t)w + (size_t)x] = rgba;
        }
    }
    return hbm;
}

// Helper from win32_ui.c to get screen-space origin of an HWND
extern void wwp_ui_get_window_origin(WWPProcess* p, uint32_t hwnd, int32_t* out_x, int32_t* out_y);

static uint32_t colorref_to_argb(uint32_t cr) {
    uint32_t r = cr & 0xffu, g = (cr >> 8) & 0xffu, b = (cr >> 16) & 0xffu;
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

static uint8_t nearest_palette_index(const WWPGdiObj* bm, uint32_t argb) {
    int32_t tr = (int32_t)((argb >> 16) & 0xffu);
    int32_t tg = (int32_t)((argb >> 8) & 0xffu);
    int32_t tb = (int32_t)(argb & 0xffu);
    uint32_t n = bm->palette_count ? bm->palette_count : 256u;
    uint32_t best = 0;
    int32_t best_d = 0x7fffffff;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = bm->palette_rgba[i];
        int32_t dr = tr - (int32_t)((c >> 16) & 0xffu);
        int32_t dg = tg - (int32_t)((c >> 8) & 0xffu);
        int32_t db = tb - (int32_t)(c & 0xffu);
        int32_t d = dr * dr + dg * dg + db * db;
        if (d == 0) return (uint8_t)i;
        if (d < best_d) { best_d = d; best = i; }
    }
    return (uint8_t)best;
}

static uint32_t read_dc_pixel(WWPProcess* p, WWPDc* dc, int32_t x, int32_t y) {
    if (dc->is_screen) {
        int32_t ox = 0, oy = 0;
        if (dc->hwnd) wwp_ui_get_window_origin(p, dc->hwnd, &ox, &oy);
        x += ox + dc->vport_ox;
        y += oy + dc->vport_oy;
        if (x < 0 || y < 0 || (uint32_t)x >= p->fb_width || (uint32_t)y >= p->fb_height) return 0xff000000u;
        return p->fb_rgba[(size_t)y * p->fb_width + (size_t)x];
    }
    x += dc->vport_ox;
    y += dc->vport_oy;
    WWPGdiObj* bm = get_gdi_obj(p, dc->sel_bitmap);
    if (!bm || bm->kind != WWP_GDI_BITMAP || x < 0 || y < 0 || x >= bm->width || y >= bm->height) return 0xff000000u;
    if (bm->host_pixels) return ((const uint32_t*)bm->host_pixels)[(size_t)y * (size_t)bm->width + (size_t)x];
    if (bm->bits_va) {
        int32_t sy = (bm->pitch < 0) ? (bm->height - 1 - y) : y;
        uint32_t stride = (uint32_t)(bm->pitch < 0 ? -bm->pitch : bm->pitch);
        uint32_t row = bm->bits_va + (uint32_t)sy * stride;
        if (bm->bpp == 8) {
            uint8_t idx = mem_rd8(p->cpu.mem, row + (uint32_t)x);
            return bm->palette_rgba[idx];
        } else if (bm->bpp == 1) {
            uint8_t b = mem_rd8(p->cpu.mem, row + (uint32_t)(x >> 3));
            uint8_t idx = (b >> (7 - (x & 7))) & 1u;
            return bm->palette_rgba[idx];
        } else if (bm->bpp == 4) {
            uint8_t b = mem_rd8(p->cpu.mem, row + (uint32_t)(x >> 1));
            uint8_t idx = (x & 1) ? (b & 0xfu) : (b >> 4);
            return bm->palette_rgba[idx];
        } else if (bm->bpp == 16) {
            uint16_t v = mem_rd16(p->cpu.mem, row + (uint32_t)x * 2u);
            uint32_t r = ((v >> 10) & 31u) * 255u / 31u;
            uint32_t g = ((v >> 5) & 31u) * 255u / 31u;
            uint32_t b = (v & 31u) * 255u / 31u;
            return 0xff000000u | (r << 16) | (g << 8) | b;
        } else if (bm->bpp == 24) {
            uint8_t b = mem_rd8(p->cpu.mem, row + (uint32_t)x * 3u + 0u);
            uint8_t g = mem_rd8(p->cpu.mem, row + (uint32_t)x * 3u + 1u);
            uint8_t r = mem_rd8(p->cpu.mem, row + (uint32_t)x * 3u + 2u);
            return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        } else if (bm->bpp == 32) {
            return 0xff000000u | (mem_rd32(p->cpu.mem, row + (uint32_t)x * 4u) & 0x00ffffffu);
        }
    }
    return 0xff000000u;
}

static void write_dc_pixel(WWPProcess* p, WWPDc* dc, int32_t x, int32_t y, uint32_t argb) {
    if (dc->is_screen) {
        int32_t ox = 0, oy = 0;
        if (dc->hwnd) wwp_ui_get_window_origin(p, dc->hwnd, &ox, &oy);
        x += ox + dc->vport_ox;
        y += oy + dc->vport_oy;
        if (x < 0 || y < 0 || (uint32_t)x >= p->fb_width || (uint32_t)y >= p->fb_height) return;
        p->fb_rgba[(size_t)y * p->fb_width + (size_t)x] = 0xff000000u | (argb & 0x00ffffffu);
        p->fb_dirty = true;
        return;
    }
    x += dc->vport_ox;
    y += dc->vport_oy;
    WWPGdiObj* bm = get_gdi_obj(p, dc->sel_bitmap);
    if (!bm || bm->kind != WWP_GDI_BITMAP || x < 0 || y < 0 || x >= bm->width || y >= bm->height) return;
    if (bm->host_pixels) {
        ((uint32_t*)bm->host_pixels)[(size_t)y * (size_t)bm->width + (size_t)x] = 0xff000000u | (argb & 0x00ffffffu);
    } else if (bm->bits_va) {
        int32_t sy = (bm->pitch < 0) ? (bm->height - 1 - y) : y;
        uint32_t stride = (uint32_t)(bm->pitch < 0 ? -bm->pitch : bm->pitch);
        uint32_t row = bm->bits_va + (uint32_t)sy * stride;
        if (bm->bpp == 32) {
            mem_wr32(p->cpu.mem, row + (uint32_t)x * 4u, argb & 0x00ffffffu);
        } else if (bm->bpp == 24) {
            mem_wr8(p->cpu.mem, row + (uint32_t)x * 3u + 0u, (uint8_t)(argb & 0xffu));
            mem_wr8(p->cpu.mem, row + (uint32_t)x * 3u + 1u, (uint8_t)((argb >> 8) & 0xffu));
            mem_wr8(p->cpu.mem, row + (uint32_t)x * 3u + 2u, (uint8_t)((argb >> 16) & 0xffu));
        } else if (bm->bpp == 8) {
            mem_wr8(p->cpu.mem, row + (uint32_t)x, nearest_palette_index(bm, argb));
        }
    }
}

static bool dc_get_fast32(WWPProcess* p, WWPDc* dc, uint32_t** out_base, int32_t* out_w, int32_t* out_h,
                          int32_t* out_stride_px, int32_t* out_ox, int32_t* out_oy,
                          bool* out_bottom_up, bool* out_is_scr) {
    if (!dc) return false;
    if (dc->is_screen) {
        if (!p->fb_rgba || p->fb_width == 0 || p->fb_height == 0) return false;
        int32_t ox = 0, oy = 0;
        if (dc->hwnd) wwp_ui_get_window_origin(p, dc->hwnd, &ox, &oy);
        *out_base = p->fb_rgba;
        *out_w = (int32_t)p->fb_width;
        *out_h = (int32_t)p->fb_height;
        *out_stride_px = (int32_t)p->fb_width;
        *out_ox = ox + dc->vport_ox;
        *out_oy = oy + dc->vport_oy;
        *out_bottom_up = false;
        *out_is_scr = true;
        return true;
    }
    WWPGdiObj* bm = get_gdi_obj(p, dc->sel_bitmap);
    if (!bm || bm->kind != WWP_GDI_BITMAP || bm->width <= 0 || bm->height <= 0) return false;
    if (bm->host_pixels) {
        *out_base = (uint32_t*)bm->host_pixels;
        *out_w = bm->width;
        *out_h = bm->height;
        *out_stride_px = bm->width;
        *out_ox = dc->vport_ox;
        *out_oy = dc->vport_oy;
        *out_bottom_up = false;
        *out_is_scr = false;
        return true;
    }
    if (bm->bits_va && bm->bpp == 32) {
        int32_t ap = bm->pitch < 0 ? -bm->pitch : bm->pitch;
        if ((ap & 3) != 0) return false;
        *out_base = (uint32_t*)(p->cpu.mem + bm->bits_va);
        *out_w = bm->width;
        *out_h = bm->height;
        *out_stride_px = ap / 4;
        *out_ox = dc->vport_ox;
        *out_oy = dc->vport_oy;
        *out_bottom_up = (bm->pitch < 0);
        *out_is_scr = false;
        return true;
    }
    return false;
}

static uint32_t apply_rop(uint32_t rop, uint32_t dst_c, uint32_t src_c, uint32_t pat_c) {
    switch (rop) {
    case 0x00cc0020u: return src_c; // SRCCOPY
    case 0x00000042u: return 0xff000000u; // BLACKNESS
    case 0x00ff0062u: return 0xffffffffu; // WHITENESS
    case 0x00f00021u: return pat_c; // PATCOPY
    case 0x008800c6u: return 0xff000000u | ((dst_c & src_c) & 0x00ffffffu); // SRCAND
    case 0x00ee0086u: return 0xff000000u | ((dst_c | src_c) & 0x00ffffffu); // SRCPAINT
    case 0x00660046u: return 0xff000000u | ((dst_c ^ src_c) & 0x00ffffffu); // SRCINVERT
    case 0x00550009u: return 0xff000000u | ((~dst_c) & 0x00ffffffu); // DSTINVERT
    case 0x00330008u: return 0xff000000u | ((~src_c) & 0x00ffffffu); // NOTSRCCOPY
    default: return src_c;
    }
}

void wwp_present_framebuffer(WWPProcess* p) {
    p->present_count++;
    p->fb_dirty = false;
    if (p->fb_rgba && p->fb_width && p->fb_height) {
        if (p->on_present_ex) {
            p->on_present_ex(p, p->fb_rgba, p->fb_width, p->fb_height, p->fb_width, p->fb_height,
                             0.0f, 0.0f, 0.0f, 0.0f);
        } else if (p->on_present) {
            p->on_present(p, p->fb_rgba, p->fb_width, p->fb_height);
        }
    }
}

bool wwp_gdi32_call(WWPProcess* p, const char* name) {
    CpuContext* c = &p->cpu;

    if (!strcmp(name, "CreateCompatibleDC")) { wwp_ret(c, 1, alloc_dc(p, 0, false)); return true; }
    if (!strcmp(name, "DeleteDC")) { wwp_gdi_release_dc(p, wwp_arg(c, 0)); wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "GetStockObject")) {
        uint32_t idx = wwp_arg(c, 0);
        if (idx > 15u) idx = 0u;
        wwp_ret(c, 1, 0x80000000u + idx);
        return true;
    }
    if (!strcmp(name, "SelectObject")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        uint32_t hobj = wwp_arg(c, 1);
        WWPGdiObj* o = get_gdi_obj(p, hobj);
        uint32_t prev = 0;
        if (dc && o) {
            switch (o->kind) {
            case WWP_GDI_BITMAP: prev = dc->sel_bitmap; dc->sel_bitmap = hobj; break;
            case WWP_GDI_BRUSH:  prev = dc->sel_brush;  dc->sel_brush = hobj; break;
            case WWP_GDI_PEN:    prev = dc->sel_pen;    dc->sel_pen = hobj; break;
            case WWP_GDI_FONT:   prev = dc->sel_font;   dc->sel_font = hobj; break;
            default: break;
            }
        }
        wwp_ret(c, 2, prev);
        return true;
    }
    if (!strcmp(name, "DeleteObject")) {
        uint32_t h = wwp_arg(c, 0);
        if (h >= 0x80000010u) {
            WWPGdiObj* o = get_gdi_obj(p, h);
            if (o) {
                free(o->host_pixels); o->host_pixels = NULL;
                if (o->bits_va) wwp_heap_free(p, o->bits_va);
                o->used = false;
            }
        }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "CreateSolidBrush")) {
        uint32_t h = alloc_gdi_obj(p, WWP_GDI_BRUSH);
        WWPGdiObj* o = get_gdi_obj(p, h);
        if (o) o->color = wwp_arg(c, 0);
        wwp_ret(c, 1, h);
        return true;
    }
    if (!strcmp(name, "CreatePen")) {
        uint32_t h = alloc_gdi_obj(p, WWP_GDI_PEN);
        WWPGdiObj* o = get_gdi_obj(p, h);
        if (o) { o->style = wwp_arg(c, 0); o->pen_width = (int32_t)wwp_arg(c, 1); o->color = wwp_arg(c, 2); }
        wwp_ret(c, 3, h);
        return true;
    }
    if (!strcmp(name, "CreateBitmap")) {
        int32_t w = (int32_t)wwp_arg(c, 0), h = (int32_t)wwp_arg(c, 1);
        if (w <= 0) w = 1;
        if (h <= 0) h = 1;
        uint32_t hb = alloc_gdi_obj(p, WWP_GDI_BITMAP);
        WWPGdiObj* o = get_gdi_obj(p, hb);
        if (o) {
            o->width = w; o->height = h; o->bpp = 32; o->pitch = w * 4;
            o->host_pixels = (uint8_t*)calloc((size_t)w * (size_t)h, 4u);
        }
        wwp_ret(c, 5, hb);
        return true;
    }
    if (!strcmp(name, "CreateDIBSection")) {
        uint32_t bmi_va = wwp_arg(c, 1), ppv_va = wwp_arg(c, 3);
        int32_t w = (int32_t)mem_rd32(c->mem, bmi_va + 4u);
        int32_t h_raw = (int32_t)mem_rd32(c->mem, bmi_va + 8u);
        int32_t h = h_raw < 0 ? -h_raw : h_raw;
        uint16_t bpp = mem_rd16(c->mem, bmi_va + 14u);
        if (w <= 0) w = 1;
        if (h <= 0) h = 1;
        if (bpp == 0) bpp = 32;
        uint32_t stride = (((uint32_t)w * bpp + 31u) / 32u) * 4u;
        uint32_t bits_va = wwp_heap_alloc(p, stride * (uint32_t)h, true);
        uint32_t hb = alloc_gdi_obj(p, WWP_GDI_BITMAP);
        WWPGdiObj* o = get_gdi_obj(p, hb);
        if (o) {
            o->width = w; o->height = h; o->bpp = bpp;
            o->pitch = (h_raw > 0) ? -(int32_t)stride : (int32_t)stride;
            o->bits_va = bits_va;
            if (bpp <= 8) {
                uint32_t hdr_sz = mem_rd32(c->mem, bmi_va);
                uint32_t n = 1u << bpp;
                o->palette_count = n;
                for (uint32_t i = 0; i < n && i < 256u; i++) {
                    uint32_t rgb = mem_rd32(c->mem, bmi_va + hdr_sz + i * 4u);
                    o->palette_rgba[i] = 0xff000000u | (rgb & 0x00ffffffu);
                }
            }
        }
        if (ppv_va) mem_wr32(c->mem, ppv_va, bits_va);
        wwp_ret(c, 6, hb);
        return true;
    }
    if (!strcmp(name, "SetDIBColorTable")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        uint32_t start = wwp_arg(c, 1), cnt = wwp_arg(c, 2), src = wwp_arg(c, 3);
        WWPGdiObj* bm = dc ? get_gdi_obj(p, dc->sel_bitmap) : NULL;
        if (bm && bm->kind == WWP_GDI_BITMAP && src) {
            for (uint32_t i = 0; i < cnt && start + i < 256u; i++) {
                bm->palette_rgba[start + i] = 0xff000000u | (mem_rd32(c->mem, src + i * 4u) & 0x00ffffffu);
            }
        }
        wwp_ret(c, 4, cnt);
        return true;
    }
    if (!strcmp(name, "GetDIBColorTable")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        uint32_t start = wwp_arg(c, 1), cnt = wwp_arg(c, 2), dst = wwp_arg(c, 3);
        WWPGdiObj* bm = dc ? get_gdi_obj(p, dc->sel_bitmap) : NULL;
        if (bm && bm->kind == WWP_GDI_BITMAP && dst) {
            for (uint32_t i = 0; i < cnt && start + i < 256u; i++) {
                mem_wr32(c->mem, dst + i * 4u, bm->palette_rgba[start + i] & 0x00ffffffu);
            }
        }
        wwp_ret(c, 4, cnt);
        return true;
    }
    if (!strcmp(name, "CreatePalette")) {
        uint32_t lp = wwp_arg(c, 0);
        uint32_t hp = alloc_gdi_obj(p, WWP_GDI_PALETTE);
        WWPGdiObj* o = get_gdi_obj(p, hp);
        if (o && lp) {
            uint16_t cnt = mem_rd16(c->mem, lp + 2u);
            o->palette_count = cnt > 256 ? 256 : cnt;
            for (uint32_t i = 0; i < o->palette_count; i++) {
                uint8_t r = mem_rd8(c->mem, lp + 4u + i * 4u + 0u);
                uint8_t g = mem_rd8(c->mem, lp + 4u + i * 4u + 1u);
                uint8_t b = mem_rd8(c->mem, lp + 4u + i * 4u + 2u);
                o->palette_rgba[i] = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            }
        }
        wwp_ret(c, 1, hp);
        return true;
    }
    if (!strcmp(name, "SelectPalette")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        uint32_t hp = wwp_arg(c, 1), prev = dc ? dc->sel_palette : 0u;
        if (dc) dc->sel_palette = hp;
        wwp_ret(c, 3, prev);
        return true;
    }
    if (!strcmp(name, "RealizePalette")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "SetSystemPaletteUse")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "SetPaletteEntries") || !strcmp(name, "GetPaletteEntries")) {
        wwp_ret(c, 4, wwp_arg(c, 2)); return true;
    }
    if (!strcmp(name, "GetObjectA")) {
        WWPGdiObj* o = get_gdi_obj(p, wwp_arg(c, 0));
        uint32_t cb = wwp_arg(c, 1), dst = wwp_arg(c, 2);
        if (o && o->kind == WWP_GDI_BITMAP) {
            uint32_t abs_pitch = (uint32_t)(o->pitch < 0 ? -o->pitch : o->pitch);
            if (dst && cb >= 24u) {
                memset(c->mem + dst, 0, cb);
                mem_wr32(c->mem, dst + 4u, (uint32_t)o->width);
                mem_wr32(c->mem, dst + 8u, (uint32_t)o->height);
                mem_wr32(c->mem, dst + 12u, abs_pitch);
                mem_wr16(c->mem, dst + 16u, 1u);
                mem_wr16(c->mem, dst + 18u, (uint16_t)o->bpp);
                mem_wr32(c->mem, dst + 20u, o->bits_va);
                if (cb >= 64u) {
                    // BITMAPINFOHEADER inside DIBSECTION at offset 24
                    mem_wr32(c->mem, dst + 24u, 40u);
                    mem_wr32(c->mem, dst + 28u, (uint32_t)o->width);
                    mem_wr32(c->mem, dst + 32u, (uint32_t)(o->pitch < 0 ? o->height : -o->height));
                    mem_wr16(c->mem, dst + 36u, 1u);
                    mem_wr16(c->mem, dst + 38u, (uint16_t)o->bpp);
                    mem_wr32(c->mem, dst + 40u, 0u); // BI_RGB
                    mem_wr32(c->mem, dst + 44u, abs_pitch * (uint32_t)o->height);
                    mem_wr32(c->mem, dst + 56u, o->palette_count);
                    mem_wr32(c->mem, dst + 60u, o->palette_count);
                }
            }
            wwp_ret(c, 3, cb >= 84u ? 84u : 24u);
            return true;
        }
        wwp_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "BitBlt") || !strcmp(name, "StretchBlt")) {
        bool stretch = !strcmp(name, "StretchBlt");
        WWPDc* dst = get_dc(p, wwp_arg(c, 0));
        int32_t dx = (int32_t)wwp_arg(c, 1), dy = (int32_t)wwp_arg(c, 2);
        int32_t dw = (int32_t)wwp_arg(c, 3), dh = (int32_t)wwp_arg(c, 4);
        WWPDc* src = get_dc(p, wwp_arg(c, 5));
        int32_t sx = (int32_t)wwp_arg(c, 6), sy = (int32_t)wwp_arg(c, 7);
        int32_t sw = stretch ? (int32_t)wwp_arg(c, 8) : dw;
        int32_t sh = stretch ? (int32_t)wwp_arg(c, 9) : dh;
        uint32_t rop = wwp_arg(c, stretch ? 10 : 8);
        WWPGdiObj* br = dst ? get_gdi_obj(p, dst->sel_brush) : NULL;
        uint32_t pat_c = br ? colorref_to_argb(br->color) : 0xff000000u;
        bool need_src = (rop != 0x00000042u && rop != 0x00ff0062u && rop != 0x00f00021u && rop != 0x00550009u);
        bool need_dst = (rop != 0x00cc0020u && rop != 0x00000042u && rop != 0x00ff0062u && rop != 0x00f00021u && rop != 0x00330008u);
        if (dst && (!need_src || src) && dw > 0 && dh > 0 && (!need_src || (sw > 0 && sh > 0))) {
            // Fast path: 8-bit DIB -> 8-bit DIB SRCCOPY preserves exact palette indices
            WWPGdiObj* dbm = (!dst->is_screen) ? get_gdi_obj(p, dst->sel_bitmap) : NULL;
            WWPGdiObj* sbm = (src && !src->is_screen) ? get_gdi_obj(p, src->sel_bitmap) : NULL;
            if (!stretch && rop == 0x00cc0020u && dbm && sbm && dbm->bpp == 8 && sbm->bpp == 8 && dbm->bits_va && sbm->bits_va) {
                uint32_t dstride = (uint32_t)(dbm->pitch < 0 ? -dbm->pitch : dbm->pitch);
                uint32_t sstride = (uint32_t)(sbm->pitch < 0 ? -sbm->pitch : sbm->pitch);
                for (int32_t y = 0; y < dh; y++) {
                    int32_t ty = dy + y + dst->vport_oy, fy = sy + y + src->vport_oy;
                    if (ty < 0 || ty >= dbm->height || fy < 0 || fy >= sbm->height) continue;
                    int32_t drow_y = (dbm->pitch < 0) ? (dbm->height - 1 - ty) : ty;
                    int32_t srow_y = (sbm->pitch < 0) ? (sbm->height - 1 - fy) : fy;
                    for (int32_t x = 0; x < dw; x++) {
                        int32_t tx = dx + x + dst->vport_ox, fx = sx + x + src->vport_ox;
                        if (tx < 0 || tx >= dbm->width || fx < 0 || fx >= sbm->width) continue;
                        uint8_t idx = mem_rd8(p->cpu.mem, sbm->bits_va + (uint32_t)srow_y * sstride + (uint32_t)fx);
                        mem_wr8(p->cpu.mem, dbm->bits_va + (uint32_t)drow_y * dstride + (uint32_t)tx, idx);
                    }
                }
            } else {
                uint32_t *db = NULL, *sb = NULL;
                int32_t dbw = 0, dbh = 0, dstr = 0, dox = 0, doy = 0;
                int32_t sbw = 0, sbh = 0, sstr = 0, sox = 0, soy = 0;
                bool dbu = false, dscr = false, sbu = false, sscr = false;
                if (rop == 0x00cc0020u &&
                    dc_get_fast32(p, dst, &db, &dbw, &dbh, &dstr, &dox, &doy, &dbu, &dscr) &&
                    dc_get_fast32(p, src, &sb, &sbw, &sbh, &sstr, &sox, &soy, &sbu, &sscr)) {
                    int32_t x0 = dx + dox, y0 = dy + doy;
                    int32_t xs = x0 < 0 ? -x0 : 0;
                    int32_t xe = (x0 + dw > dbw) ? (dbw - x0) : dw;
                    int32_t ys = y0 < 0 ? -y0 : 0;
                    int32_t ye = (y0 + dh > dbh) ? (dbh - y0) : dh;
                    if (!stretch) {
                        int32_t sx0 = sx + sox, sy0 = sy + soy;
                        if (sx0 + xs < 0) xs = -sx0;
                        if (sx0 + xe > sbw) xe = sbw - sx0;
                        if (sy0 + ys < 0) ys = -sy0;
                        if (sy0 + ye > sbh) ye = sbh - sy0;
                        int32_t cnt = xe - xs;
                        if (cnt > 0 && ys < ye) {
                            for (int32_t y = ys; y < ye; y++) {
                                int32_t ty = y0 + y, fy = sy0 + y;
                                int32_t dry = dbu ? (dbh - 1 - ty) : ty;
                                int32_t sry = sbu ? (sbh - 1 - fy) : fy;
                                uint32_t* drow = db + (size_t)dry * (size_t)dstr + (x0 + xs);
                                const uint32_t* srow = sb + (size_t)sry * (size_t)sstr + (sx0 + xs);
                                memcpy(drow, srow, (size_t)cnt * 4u);
                            }
                            if (dscr) p->fb_dirty = true;
                        }
                    } else if (xs < xe && ys < ye) {
                        uint32_t sx_step = (uint32_t)(((uint64_t)(uint32_t)sw << 16) / (uint32_t)dw);
                        uint32_t sx_base = (uint32_t)xs * sx_step;
                        for (int32_t y = ys; y < ye; y++) {
                            int32_t fy = sy + (int32_t)(((int64_t)y * sh) / dh) + soy;
                            if (fy < 0 || fy >= sbh) continue;
                            int32_t ty = y0 + y;
                            int32_t dry = dbu ? (dbh - 1 - ty) : ty;
                            int32_t sry = sbu ? (sbh - 1 - fy) : fy;
                            uint32_t* drow = db + (size_t)dry * (size_t)dstr + x0;
                            const uint32_t* srow = sb + (size_t)sry * (size_t)sstr;
                            uint32_t sx_q = sx_base;
                            for (int32_t x = xs; x < xe; x++, sx_q += sx_step) {
                                int32_t fx = sx + (int32_t)(sx_q >> 16) + sox;
                                if ((uint32_t)fx >= (uint32_t)sbw) continue;
                                drow[x] = srow[fx] | 0xff000000u;
                            }
                        }
                        if (dscr) p->fb_dirty = true;
                    }
                } else {
                    for (int32_t y = 0; y < dh; y++) {
                        int32_t py = need_src ? (sy + (y * sh) / dh) : 0;
                        for (int32_t x = 0; x < dw; x++) {
                            int32_t px = need_src ? (sx + (x * sw) / dw) : 0;
                            uint32_t sc = need_src ? read_dc_pixel(p, src, px, py) : 0xff000000u;
                            uint32_t dc_px = need_dst ? read_dc_pixel(p, dst, dx + x, dy + y) : 0xff000000u;
                            write_dc_pixel(p, dst, dx + x, dy + y, apply_rop(rop, dc_px, sc, pat_c));
                        }
                    }
                }
            }
        }
        wwp_ret(c, stretch ? 11 : 9, 1u);
        return true;
    }
    if (!strcmp(name, "GetDeviceCaps")) {
        uint32_t idx = wwp_arg(c, 1);
        uint32_t v = 0;
        if (idx == 8u) v = p->fb_width;
        else if (idx == 10u) v = p->fb_height;
        else if (idx == 12u) v = 32u; // BITSPIXEL
        else if (idx == 14u) v = 1u;  // PLANES
        else if (idx == 88u || idx == 90u) v = 96u; // LOGPIXELSX/Y
        else if (idx == 116u) v = 60u; // VREFRESH
        wwp_ret(c, 2, v);
        return true;
    }
    if (!strcmp(name, "SetBkMode")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        uint32_t prev = dc ? (uint32_t)dc->bk_mode : 2u;
        if (dc) dc->bk_mode = (int32_t)wwp_arg(c, 1);
        wwp_ret(c, 2, prev);
        return true;
    }
    if (!strcmp(name, "SetBkColor")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        uint32_t prev = dc ? dc->bk_color : 0u;
        if (dc) dc->bk_color = wwp_arg(c, 1);
        wwp_ret(c, 2, prev);
        return true;
    }
    if (!strcmp(name, "SetTextColor")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        uint32_t prev = dc ? dc->text_color : 0u;
        if (dc) dc->text_color = wwp_arg(c, 1);
        wwp_ret(c, 2, prev);
        return true;
    }
    if (!strcmp(name, "GetTextMetricsA")) {
        uint32_t lp = wwp_arg(c, 1);
        if (lp) {
            memset(c->mem + lp, 0, 56);
            mem_wr32(c->mem, lp + 0u, 14u); // tmHeight
            mem_wr32(c->mem, lp + 4u, 11u); // tmAscent
            mem_wr32(c->mem, lp + 8u, 3u);  // tmDescent
            mem_wr32(c->mem, lp + 20u, 7u); // tmAveCharWidth
            mem_wr32(c->mem, lp + 24u, 12u); // tmMaxCharWidth
        }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetClipBox")) {
        uint32_t r = wwp_arg(c, 1);
        if (r) { mem_wr32(c->mem, r, 0); mem_wr32(c->mem, r + 4, 0); mem_wr32(c->mem, r + 8, p->fb_width); mem_wr32(c->mem, r + 12, p->fb_height); }
        wwp_ret(c, 2, 2u); // SIMPLEREGION
        return true;
    }
    if (!strcmp(name, "SaveDC")) { wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "RestoreDC") || !strcmp(name, "SetStretchBltMode") || !strcmp(name, "SetMapMode")) {
        wwp_ret(c, 2, 1u); return true;
    }
    if (!strcmp(name, "MoveToEx")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        if (dc) { dc->cur_x = (int32_t)wwp_arg(c, 1); dc->cur_y = (int32_t)wwp_arg(c, 2); }
        wwp_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "LineTo")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        if (dc) { dc->cur_x = (int32_t)wwp_arg(c, 1); dc->cur_y = (int32_t)wwp_arg(c, 2); }
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "GetPixel")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        uint32_t argb = dc ? read_dc_pixel(p, dc, (int32_t)wwp_arg(c, 1), (int32_t)wwp_arg(c, 2)) : 0u;
        uint32_t r = (argb >> 16) & 0xffu, g = (argb >> 8) & 0xffu, b = argb & 0xffu;
        wwp_ret(c, 3, (b << 16) | (g << 8) | r);
        return true;
    }
    if (!strcmp(name, "Ellipse") || !strcmp(name, "ExtFloodFill")) { wwp_ret(c, 5, 1u); return true; }
    if (!strcmp(name, "TextOutA")) { wwp_ret(c, 5, 1u); return true; }
    if (!strcmp(name, "ExtTextOutA")) { wwp_ret(c, 8, 1u); return true; }
    if (!strcmp(name, "PtVisible")) { wwp_ret(c, 3, 1u); return true; }
    if (!strcmp(name, "RectVisible")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "OffsetViewportOrgEx") || !strcmp(name, "SetViewportOrgEx") ||
        !strcmp(name, "SetViewportExtEx") || !strcmp(name, "SetWindowExtEx")) {
        wwp_ret(c, 4, 1u); return true;
    }
    if (!strcmp(name, "ScaleViewportExtEx") || !strcmp(name, "ScaleWindowExtEx")) { wwp_ret(c, 6, 1u); return true; }
    if (!strcmp(name, "Escape")) { wwp_ret(c, 5, 0u); return true; }
    if (!strcmp(name, "ChoosePixelFormat")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "SetPixelFormat")) { wwp_ret(c, 3, 1u); return true; }
    if (!strcmp(name, "SwapBuffers")) {
        wwp_present_framebuffer(p);
        wwp_ret(c, 1, 1u);
        return true;
    }
    // ---------------- MSIMG32.dll (TransparentBlt / AlphaBlend) ----------------
    if (!strcmp(name, "TransparentBlt")) {
        WWPDc* dst = get_dc(p, wwp_arg(c, 0));
        int32_t dx = (int32_t)wwp_arg(c, 1), dy = (int32_t)wwp_arg(c, 2), dw = (int32_t)wwp_arg(c, 3), dh = (int32_t)wwp_arg(c, 4);
        WWPDc* src = get_dc(p, wwp_arg(c, 5));
        int32_t sx = (int32_t)wwp_arg(c, 6), sy = (int32_t)wwp_arg(c, 7), sw = (int32_t)wwp_arg(c, 8), sh = (int32_t)wwp_arg(c, 9);
        uint32_t key_ref = wwp_arg(c, 10);
        uint32_t key_rgb = ((key_ref & 0xffu) << 16) | (key_ref & 0x00ff00u) | ((key_ref >> 16) & 0xffu);
        if (dst && src && dw > 0 && dh > 0 && sw > 0 && sh > 0) {
            uint32_t *db = NULL, *sb = NULL;
            int32_t dbw = 0, dbh = 0, dstr = 0, dox = 0, doy = 0;
            int32_t sbw = 0, sbh = 0, sstr = 0, sox = 0, soy = 0;
            bool dbu = false, dscr = false, sbu = false, sscr = false;
            if (dc_get_fast32(p, dst, &db, &dbw, &dbh, &dstr, &dox, &doy, &dbu, &dscr) &&
                dc_get_fast32(p, src, &sb, &sbw, &sbh, &sstr, &sox, &soy, &sbu, &sscr)) {
                int32_t x0 = dx + dox, y0 = dy + doy;
                int32_t xs = x0 < 0 ? -x0 : 0;
                int32_t xe = (x0 + dw > dbw) ? (dbw - x0) : dw;
                int32_t ys = y0 < 0 ? -y0 : 0;
                int32_t ye = (y0 + dh > dbh) ? (dbh - y0) : dh;
                if (dw == sw && dh == sh) {
                    int32_t sx0 = sx + sox, sy0 = sy + soy;
                    if (sx0 + xs < 0) xs = -sx0;
                    if (sx0 + xe > sbw) xe = sbw - sx0;
                    if (sy0 + ys < 0) ys = -sy0;
                    if (sy0 + ye > sbh) ye = sbh - sy0;
                    int32_t cnt = xe - xs;
                    if (cnt > 0 && ys < ye) {
                        for (int32_t y = ys; y < ye; y++) {
                            int32_t ty = y0 + y, fy = sy0 + y;
                            int32_t dry = dbu ? (dbh - 1 - ty) : ty;
                            int32_t sry = sbu ? (sbh - 1 - fy) : fy;
                            uint32_t* drow = db + (size_t)dry * (size_t)dstr + (x0 + xs);
                            const uint32_t* srow = sb + (size_t)sry * (size_t)sstr + (sx0 + xs);
                            for (int32_t i = 0; i < cnt; i++) {
                                uint32_t sc = srow[i];
                                if ((sc & 0x00ffffffu) != key_rgb) drow[i] = sc | 0xff000000u;
                            }
                        }
                    }
                } else {
                    uint32_t sx_step = (uint32_t)(((uint64_t)(uint32_t)sw << 16) / (uint32_t)dw);
                    uint32_t sx_base = (uint32_t)xs * sx_step;
                    for (int32_t y = ys; y < ye; y++) {
                        int32_t fy = sy + (int32_t)(((int64_t)y * sh) / dh) + soy;
                        if (fy < 0 || fy >= sbh) continue;
                        int32_t ty = y0 + y;
                        int32_t dry = dbu ? (dbh - 1 - ty) : ty;
                        int32_t sry = sbu ? (sbh - 1 - fy) : fy;
                        uint32_t* drow = db + (size_t)dry * (size_t)dstr + x0;
                        const uint32_t* srow = sb + (size_t)sry * (size_t)sstr;
                        uint32_t sx_q = sx_base;
                        for (int32_t x = xs; x < xe; x++, sx_q += sx_step) {
                            int32_t fx = sx + (int32_t)(sx_q >> 16) + sox;
                            if ((uint32_t)fx >= (uint32_t)sbw) continue;
                            uint32_t sc = srow[fx];
                            if ((sc & 0x00ffffffu) == key_rgb) continue;
                            drow[x] = sc | 0xff000000u;
                        }
                    }
                }
                if (dscr) p->fb_dirty = true;
            } else {
                for (int32_t y = 0; y < dh; y++) {
                    int32_t py = sy + (y * sh) / dh;
                    for (int32_t x = 0; x < dw; x++) {
                        int32_t px = sx + (x * sw) / dw;
                        uint32_t sc = read_dc_pixel(p, src, px, py);
                        if ((sc & 0x00ffffffu) == key_rgb) continue;
                        write_dc_pixel(p, dst, dx + x, dy + y, sc);
                    }
                }
            }
        }
        wwp_ret(c, 11, 1u);
        return true;
    }
    if (!strcmp(name, "AlphaBlend")) {
        WWPDc* dst = get_dc(p, wwp_arg(c, 0));
        int32_t dx = (int32_t)wwp_arg(c, 1), dy = (int32_t)wwp_arg(c, 2), dw = (int32_t)wwp_arg(c, 3), dh = (int32_t)wwp_arg(c, 4);
        WWPDc* src = get_dc(p, wwp_arg(c, 5));
        int32_t sx = (int32_t)wwp_arg(c, 6), sy = (int32_t)wwp_arg(c, 7), sw = (int32_t)wwp_arg(c, 8), sh = (int32_t)wwp_arg(c, 9);
        uint32_t bf = wwp_arg(c, 10);
        uint32_t const_a = (bf >> 16) & 0xffu;
        bool use_src_a = ((bf >> 24) & 1u) != 0;
        if (dst && src && dw > 0 && dh > 0 && sw > 0 && sh > 0) {
            uint32_t *db = NULL, *sb = NULL;
            int32_t dbw = 0, dbh = 0, dstr = 0, dox = 0, doy = 0;
            int32_t sbw = 0, sbh = 0, sstr = 0, sox = 0, soy = 0;
            bool dbu = false, dscr = false, sbu = false, sscr = false;
            if (dc_get_fast32(p, dst, &db, &dbw, &dbh, &dstr, &dox, &doy, &dbu, &dscr) &&
                dc_get_fast32(p, src, &sb, &sbw, &sbh, &sstr, &sox, &soy, &sbu, &sscr)) {
                int32_t x0 = dx + dox, y0 = dy + doy;
                int32_t xs = x0 < 0 ? -x0 : 0;
                int32_t xe = (x0 + dw > dbw) ? (dbw - x0) : dw;
                int32_t ys = y0 < 0 ? -y0 : 0;
                int32_t ye = (y0 + dh > dbh) ? (dbh - y0) : dh;
                if (dw == sw && dh == sh) {
                    int32_t sx0 = sx + sox, sy0 = sy + soy;
                    if (sx0 + xs < 0) xs = -sx0;
                    if (sx0 + xe > sbw) xe = sbw - sx0;
                    if (sy0 + ys < 0) ys = -sy0;
                    if (sy0 + ye > sbh) ye = sbh - sy0;
                    int32_t cnt = xe - xs;
                    if (cnt > 0 && ys < ye) {
                        for (int32_t y = ys; y < ye; y++) {
                            int32_t ty = y0 + y, fy = sy0 + y;
                            int32_t dry = dbu ? (dbh - 1 - ty) : ty;
                            int32_t sry = sbu ? (sbh - 1 - fy) : fy;
                            uint32_t* drow = db + (size_t)dry * (size_t)dstr + (x0 + xs);
                            const uint32_t* srow = sb + (size_t)sry * (size_t)sstr + (sx0 + xs);
                            for (int32_t i = 0; i < cnt; i++) {
                                uint32_t sc = srow[i];
                                uint32_t sa = use_src_a ? (((sc >> 24) * const_a + 127u) >> 8) : const_a;
                                if (sa == 0u) continue;
                                if (sa >= 255u) {
                                    drow[i] = sc | 0xff000000u;
                                } else {
                                    uint32_t dp = drow[i];
                                    uint32_t a1 = sa + (sa >> 7);
                                    uint32_t ia1 = 256u - a1;
                                    uint32_t r = (((sc >> 16) & 0xffu) * a1 + ((dp >> 16) & 0xffu) * ia1) >> 8;
                                    uint32_t g = (((sc >> 8) & 0xffu) * a1 + ((dp >> 8) & 0xffu) * ia1) >> 8;
                                    uint32_t b = ((sc & 0xffu) * a1 + (dp & 0xffu) * ia1) >> 8;
                                    drow[i] = 0xff000000u | (r << 16) | (g << 8) | b;
                                }
                            }
                        }
                    }
                } else {
                    uint32_t sx_step = (uint32_t)(((uint64_t)(uint32_t)sw << 16) / (uint32_t)dw);
                    uint32_t sx_base = (uint32_t)xs * sx_step;
                    for (int32_t y = ys; y < ye; y++) {
                        int32_t fy = sy + (int32_t)(((int64_t)y * sh) / dh) + soy;
                        if (fy < 0 || fy >= sbh) continue;
                        int32_t ty = y0 + y;
                        int32_t dry = dbu ? (dbh - 1 - ty) : ty;
                        int32_t sry = sbu ? (sbh - 1 - fy) : fy;
                        uint32_t* drow = db + (size_t)dry * (size_t)dstr + x0;
                        const uint32_t* srow = sb + (size_t)sry * (size_t)sstr;
                        uint32_t sx_q = sx_base;
                        for (int32_t x = xs; x < xe; x++, sx_q += sx_step) {
                            int32_t fx = sx + (int32_t)(sx_q >> 16) + sox;
                            if ((uint32_t)fx >= (uint32_t)sbw) continue;
                            uint32_t sc = srow[fx];
                            uint32_t sa = use_src_a ? (((sc >> 24) * const_a + 127u) >> 8) : const_a;
                            if (sa == 0u) continue;
                            if (sa >= 255u) {
                                drow[x] = sc | 0xff000000u;
                            } else {
                                uint32_t dp = drow[x];
                                uint32_t a1 = sa + (sa >> 7);
                                uint32_t ia1 = 256u - a1;
                                uint32_t r = (((sc >> 16) & 0xffu) * a1 + ((dp >> 16) & 0xffu) * ia1) >> 8;
                                uint32_t g = (((sc >> 8) & 0xffu) * a1 + ((dp >> 8) & 0xffu) * ia1) >> 8;
                                uint32_t b = ((sc & 0xffu) * a1 + (dp & 0xffu) * ia1) >> 8;
                                drow[x] = 0xff000000u | (r << 16) | (g << 8) | b;
                            }
                        }
                    }
                }
                if (dscr) p->fb_dirty = true;
            } else {
                for (int32_t y = 0; y < dh; y++) {
                    int32_t py = sy + (y * sh) / dh;
                    for (int32_t x = 0; x < dw; x++) {
                        int32_t px = sx + (x * sw) / dw;
                        uint32_t sc = read_dc_pixel(p, src, px, py);
                        uint32_t sa = use_src_a ? (((sc >> 24) & 0xffu) * const_a / 255u) : const_a;
                        if (sa == 0u) continue;
                        if (sa >= 255u) {
                            write_dc_pixel(p, dst, dx + x, dy + y, sc);
                        } else {
                            uint32_t dc_px = read_dc_pixel(p, dst, dx + x, dy + y);
                            uint32_t ia = 255u - sa;
                            uint32_t r = (((sc >> 16) & 0xffu) * sa + ((dc_px >> 16) & 0xffu) * ia) / 255u;
                            uint32_t g = (((sc >> 8) & 0xffu) * sa + ((dc_px >> 8) & 0xffu) * ia) / 255u;
                            uint32_t b = ((sc & 0xffu) * sa + (dc_px & 0xffu) * ia) / 255u;
                            write_dc_pixel(p, dst, dx + x, dy + y, 0xff000000u | (r << 16) | (g << 8) | b);
                        }
                    }
                }
            }
        }
        wwp_ret(c, 11, 1u);
        return true;
    }
    // ---------------- Extra GDI32 imports used by WWP / MFC ----------------
    if (!strcmp(name, "CreateCompatibleBitmap")) {
        int32_t w = (int32_t)wwp_arg(c, 1), h = (int32_t)wwp_arg(c, 2);
        if (w <= 0) w = 1;
        if (h <= 0) h = 1;
        uint32_t hbm = alloc_gdi_obj(p, WWP_GDI_BITMAP);
        WWPGdiObj* o = get_gdi_obj(p, hbm);
        if (o) {
            o->width = w; o->height = h; o->bpp = 32; o->pitch = w * 4;
            o->host_pixels = (uint8_t*)calloc((size_t)w * (size_t)h, 4u);
        }
        wwp_ret(c, 3, hbm);
        return true;
    }
    if (!strcmp(name, "CreateFontA")) {
        uint32_t hf = alloc_gdi_obj(p, WWP_GDI_FONT);
        WWPGdiObj* o = get_gdi_obj(p, hf);
        if (o) { o->font_height = (int32_t)wwp_arg(c, 0); o->font_weight = (int32_t)wwp_arg(c, 4); }
        wwp_ret(c, 14, hf);
        return true;
    }
    if (!strcmp(name, "CreateFontIndirectA")) {
        uint32_t lf = wwp_arg(c, 0);
        uint32_t hf = alloc_gdi_obj(p, WWP_GDI_FONT);
        WWPGdiObj* o = get_gdi_obj(p, hf);
        if (o && lf) { o->font_height = (int32_t)mem_rd32(c->mem, lf); o->font_weight = (int32_t)mem_rd32(c->mem, lf + 16u); }
        wwp_ret(c, 1, hf);
        return true;
    }
    if (!strcmp(name, "GetTextExtentPoint32A") || !strcmp(name, "GetTextExtentPointA") || !strcmp(name, "GetTextExtentPoint32W")) {
        int32_t len = (int32_t)wwp_arg(c, 2);
        uint32_t sz_va = wwp_arg(c, 3);
        if (sz_va) {
            mem_wr32(c->mem, sz_va + 0u, (uint32_t)(len > 0 ? len * 8 : 0));
            mem_wr32(c->mem, sz_va + 4u, 14u);
        }
        wwp_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "SetPixel") || !strcmp(name, "SetPixelV")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        int32_t x = (int32_t)wwp_arg(c, 1), y = (int32_t)wwp_arg(c, 2);
        uint32_t cref = wwp_arg(c, 3);
        uint32_t argb = 0xff000000u | ((cref & 0xffu) << 16) | (cref & 0x00ff00u) | ((cref >> 16) & 0xffu);
        if (dc) write_dc_pixel(p, dc, x, y, argb);
        wwp_ret(c, 4, !strcmp(name, "SetPixelV") ? 1u : cref);
        return true;
    }
    if (!strcmp(name, "Rectangle") || !strcmp(name, "RoundRect")) {
        bool rr = !strcmp(name, "RoundRect");
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        int32_t l = (int32_t)wwp_arg(c, 1), t = (int32_t)wwp_arg(c, 2), r = (int32_t)wwp_arg(c, 3), b = (int32_t)wwp_arg(c, 4);
        if (dc) {
            WWPGdiObj* br = get_gdi_obj(p, dc->sel_brush);
            if (br && br->style != 1u) {
                uint32_t col = 0xff000000u | ((br->color & 0xffu) << 16) | (br->color & 0x00ff00u) | ((br->color >> 16) & 0xffu);
                for (int32_t y = t; y < b; y++) for (int32_t x = l; x < r; x++) write_dc_pixel(p, dc, x, y, col);
            }
        }
        wwp_ret(c, rr ? 7 : 5, 1u);
        return true;
    }
    if (!strcmp(name, "PatBlt")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        int32_t x = (int32_t)wwp_arg(c, 1), y = (int32_t)wwp_arg(c, 2), w = (int32_t)wwp_arg(c, 3), h = (int32_t)wwp_arg(c, 4);
        uint32_t rop = wwp_arg(c, 5);
        if (dc && w > 0 && h > 0) {
            WWPGdiObj* br = get_gdi_obj(p, dc->sel_brush);
            uint32_t pat_c = 0xff000000u;
            if (br) pat_c |= ((br->color & 0xffu) << 16) | (br->color & 0x00ff00u) | ((br->color >> 16) & 0xffu);
            for (int32_t py = 0; py < h; py++) {
                for (int32_t px = 0; px < w; px++) {
                    uint32_t dpx = read_dc_pixel(p, dc, x + px, y + py);
                    write_dc_pixel(p, dc, x + px, y + py, apply_rop(rop, dpx, 0xff000000u, pat_c));
                }
            }
        }
        wwp_ret(c, 6, 1u);
        return true;
    }
    if (!strcmp(name, "StretchDIBits")) {
        WWPDc* dst = get_dc(p, wwp_arg(c, 0));
        int32_t dx = (int32_t)wwp_arg(c, 1), dy = (int32_t)wwp_arg(c, 2), dw = (int32_t)wwp_arg(c, 3), dh = (int32_t)wwp_arg(c, 4);
        int32_t sx = (int32_t)wwp_arg(c, 5), sy = (int32_t)wwp_arg(c, 6), sw = (int32_t)wwp_arg(c, 7), sh = (int32_t)wwp_arg(c, 8);
        uint32_t bits_va = wwp_arg(c, 9), bmi_va = wwp_arg(c, 10);
        if (dst && bits_va && bmi_va && dw > 0 && dh > 0 && sw > 0 && sh > 0) {
            int32_t bw = (int32_t)mem_rd32(c->mem, bmi_va + 4u);
            int32_t bh_raw = (int32_t)mem_rd32(c->mem, bmi_va + 8u);
            int32_t bh = bh_raw < 0 ? -bh_raw : bh_raw;
            uint16_t bpp = mem_rd16(c->mem, bmi_va + 14u);
            uint32_t stride = (((uint32_t)bw * bpp + 31u) / 32u) * 4u;
            for (int32_t y = 0; y < dh; y++) {
                int32_t py = sy + (y * sh) / dh;
                if (py < 0 || py >= bh) continue;
                int32_t row_y = (bh_raw > 0) ? (bh - 1 - py) : py;
                uint32_t row_va = bits_va + (uint32_t)row_y * stride;
                for (int32_t x = 0; x < dw; x++) {
                    int32_t px = sx + (x * sw) / dw;
                    if (px < 0 || px >= bw) continue;
                    uint32_t argb = 0xff000000u;
                    if (bpp == 32u) argb |= mem_rd32(c->mem, row_va + (uint32_t)px * 4u) & 0x00ffffffu;
                    else if (bpp == 24u) {
                        uint32_t a = row_va + (uint32_t)px * 3u;
                        argb |= ((uint32_t)c->mem[a + 2] << 16) | ((uint32_t)c->mem[a + 1] << 8) | c->mem[a];
                    } else if (bpp == 8u) {
                        uint8_t idx = c->mem[row_va + (uint32_t)px];
                        uint32_t q = mem_rd32(c->mem, bmi_va + 40u + (uint32_t)idx * 4u);
                        argb |= q & 0x00ffffffu;
                    }
                    write_dc_pixel(p, dst, dx + x, dy + y, argb);
                }
            }
            wwp_ret(c, 13, (uint32_t)dh);
            return true;
        }
        wwp_ret(c, 13, 0u);
        return true;
    }
    if (!strcmp(name, "GetDIBits")) {
        uint32_t hbm = wwp_arg(c, 1), lines = wwp_arg(c, 3), bits_va = wwp_arg(c, 4), bmi_va = wwp_arg(c, 5);
        WWPGdiObj* bm = get_gdi_obj(p, hbm);
        if (!bm || bm->kind != WWP_GDI_BITMAP || !bmi_va) { wwp_ret(c, 7, 0u); return true; }
        if (!bits_va) {
            mem_wr32(c->mem, bmi_va + 4u, (uint32_t)bm->width);
            mem_wr32(c->mem, bmi_va + 8u, (uint32_t)bm->height);
            mem_wr16(c->mem, bmi_va + 12u, 1u);
            mem_wr16(c->mem, bmi_va + 14u, 32u);
            mem_wr32(c->mem, bmi_va + 16u, 0u);
            mem_wr32(c->mem, bmi_va + 20u, (uint32_t)(bm->width * bm->height * 4));
            wwp_ret(c, 7, 1u);
            return true;
        }
        uint32_t start = wwp_arg(c, 2);
        int32_t bh_raw = (int32_t)mem_rd32(c->mem, bmi_va + 8u);
        uint32_t got = 0;
        for (uint32_t i = 0; i < lines && (int32_t)(start + i) < bm->height; i++) {
            int32_t sy = (bh_raw > 0) ? (bm->height - 1 - (int32_t)(start + i)) : (int32_t)(start + i);
            for (int32_t x = 0; x < bm->width; x++) {
                uint32_t argb = 0xff000000u;
                if (bm->host_pixels) argb = ((uint32_t*)bm->host_pixels)[(size_t)sy * (size_t)bm->width + (size_t)x];
                else if (bm->bits_va) {
                    int32_t ry = (bm->pitch < 0) ? (bm->height - 1 - sy) : sy;
                    uint32_t st = (uint32_t)(bm->pitch < 0 ? -bm->pitch : bm->pitch);
                    if (bm->bpp == 32) argb = mem_rd32(c->mem, bm->bits_va + (uint32_t)ry * st + (uint32_t)x * 4u) | 0xff000000u;
                    else if (bm->bpp == 24) {
                        uint32_t a = bm->bits_va + (uint32_t)ry * st + (uint32_t)x * 3u;
                        argb = 0xff000000u | ((uint32_t)c->mem[a+2] << 16) | ((uint32_t)c->mem[a+1] << 8) | c->mem[a];
                    } else if (bm->bpp == 8) {
                        argb = bm->palette_rgba[c->mem[bm->bits_va + (uint32_t)ry * st + (uint32_t)x]];
                    }
                }
                mem_wr32(c->mem, bits_va + i * (uint32_t)bm->width * 4u + (uint32_t)x * 4u, argb);
            }
            got++;
        }
        wwp_ret(c, 7, got);
        return true;
    }
    if (!strcmp(name, "CreateRectRgn") || !strcmp(name, "CreateEllipticRgn")) { wwp_ret(c, 4, alloc_gdi_obj(p, WWP_GDI_REGION)); return true; }
    if (!strcmp(name, "CreateRectRgnIndirect")) { wwp_ret(c, 1, alloc_gdi_obj(p, WWP_GDI_REGION)); return true; }
    if (!strcmp(name, "CreateRoundRectRgn")) { wwp_ret(c, 6, alloc_gdi_obj(p, WWP_GDI_REGION)); return true; }
    if (!strcmp(name, "CreatePolygonRgn")) { wwp_ret(c, 3, alloc_gdi_obj(p, WWP_GDI_REGION)); return true; }
    if (!strcmp(name, "SetRectRgn") || !strcmp(name, "ExcludeClipRect") || !strcmp(name, "IntersectClipRect")) { wwp_ret(c, 5, 2u); return true; }
    if (!strcmp(name, "CombineRgn")) { wwp_ret(c, 4, 2u); return true; }
    if (!strcmp(name, "SelectClipRgn") || !strcmp(name, "GetClipRgn")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "ExtSelectClipRgn") || !strcmp(name, "OffsetClipRgn") || !strcmp(name, "OffsetRgn")) { wwp_ret(c, 3, 2u); return true; }
    if (!strcmp(name, "GetRgnBox")) {
        uint32_t r = wwp_arg(c, 1);
        if (r) { mem_wr32(c->mem, r, 0); mem_wr32(c->mem, r+4, 0); mem_wr32(c->mem, r+8, p->fb_width); mem_wr32(c->mem, r+12, p->fb_height); }
        wwp_ret(c, 2, 2u); return true;
    }
    if (!strcmp(name, "GetBkMode")) { WWPDc* dc = get_dc(p, wwp_arg(c, 0)); wwp_ret(c, 1, dc ? (uint32_t)dc->bk_mode : 2u); return true; }
    if (!strcmp(name, "GetBkColor")) { WWPDc* dc = get_dc(p, wwp_arg(c, 0)); wwp_ret(c, 1, dc ? dc->bk_color : 0u); return true; }
    if (!strcmp(name, "GetTextColor")) { WWPDc* dc = get_dc(p, wwp_arg(c, 0)); wwp_ret(c, 1, dc ? dc->text_color : 0u); return true; }
    if (!strcmp(name, "GetCurrentObject")) {
        WWPDc* dc = get_dc(p, wwp_arg(c, 0));
        uint32_t t = wwp_arg(c, 1), h = 0;
        if (dc) {
            if (t == 1u) h = dc->sel_pen;
            else if (t == 2u) h = dc->sel_brush;
            else if (t == 5u) h = dc->sel_palette;
            else if (t == 6u) h = dc->sel_font;
            else if (t == 7u) h = dc->sel_bitmap;
        }
        wwp_ret(c, 2, h);
        return true;
    }
    if (!strcmp(name, "GetObjectType")) {
        WWPGdiObj* o = get_gdi_obj(p, wwp_arg(c, 0));
        uint32_t res = 0u;
        if (o) {
            if (o->kind == WWP_GDI_PEN) res = 1u;
            else if (o->kind == WWP_GDI_BRUSH) res = 2u;
            else if (o->kind == WWP_GDI_PALETTE) res = 5u;
            else if (o->kind == WWP_GDI_FONT) res = 6u;
            else if (o->kind == WWP_GDI_BITMAP) res = 7u;
            else if (o->kind == WWP_GDI_REGION) res = 8u;
        } else if (get_dc(p, wwp_arg(c, 0))) res = 3u;
        wwp_ret(c, 1, res);
        return true;
    }
    if (!strcmp(name, "SetTextAlign") || !strcmp(name, "SetROP2") || !strcmp(name, "SetPolyFillMode") ||
        !strcmp(name, "SetGraphicsMode") || !strcmp(name, "SetLayout") || !strcmp(name, "SetArcDirection") ||
        !strcmp(name, "SetTextCharacterExtra") || !strcmp(name, "SetMapperFlags")) {
        wwp_ret(c, 2, 1u); return true;
    }
    if (!strcmp(name, "GetTextAlign") || !strcmp(name, "GetROP2") || !strcmp(name, "GetPolyFillMode") ||
        !strcmp(name, "GetStretchBltMode") || !strcmp(name, "GetMapMode") || !strcmp(name, "GetLayout")) {
        wwp_ret(c, 1, 1u); return true;
    }
    if (!strcmp(name, "GetTextFaceA")) {
        uint32_t sz = wwp_arg(c, 1), dst = wwp_arg(c, 2);
        if (dst && sz > 0) snprintf((char*)(c->mem + dst), sz, "Arial");
        wwp_ret(c, 3, 5u); return true;
    }
    if (!strcmp(name, "GetWindowOrgEx") || !strcmp(name, "GetViewportOrgEx") || !strcmp(name, "GetWindowExtEx") ||
        !strcmp(name, "GetViewportExtEx") || !strcmp(name, "GetCurrentPositionEx")) {
        uint32_t pt = wwp_arg(c, 1);
        if (pt) { mem_wr32(c->mem, pt, 0u); mem_wr32(c->mem, pt + 4u, 0u); }
        wwp_ret(c, 2, 1u); return true;
    }
    if (!strcmp(name, "SetWindowOrgEx") || !strcmp(name, "OffsetWindowOrgEx")) { wwp_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "LPtoDP") || !strcmp(name, "DPtoLP") || !strcmp(name, "Polyline") || !strcmp(name, "Polygon") || !strcmp(name, "PolylineTo")) {
        wwp_ret(c, 3, 1u); return true;
    }
    if (!strcmp(name, "GetNearestColor")) { wwp_ret(c, 2, wwp_arg(c, 1)); return true; }
    if (!strcmp(name, "GetNearestPaletteIndex")) { wwp_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "GetSystemPaletteEntries")) { wwp_ret(c, 4, 0u); return true; }
    if (!strcmp(name, "CreatePatternBrush")) { wwp_ret(c, 1, alloc_gdi_obj(p, WWP_GDI_BRUSH)); return true; }
    if (!strcmp(name, "CreateHatchBrush") || !strcmp(name, "CreateDIBPatternBrushPt")) { wwp_ret(c, 2, alloc_gdi_obj(p, WWP_GDI_BRUSH)); return true; }
    if (!strcmp(name, "ExtCreatePen")) { wwp_ret(c, 5, alloc_gdi_obj(p, WWP_GDI_PEN)); return true; }
    if (!strcmp(name, "CreateDCA")) { wwp_ret(c, 4, alloc_dc(p, 0, false)); return true; }
    if (!strcmp(name, "EnumFontFamiliesA")) { wwp_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "EnumFontFamiliesExA")) { wwp_ret(c, 5, 1u); return true; }
    if (!strcmp(name, "GetCharWidthA")) {
        uint32_t a = wwp_arg(c, 1), b = wwp_arg(c, 2), out = wwp_arg(c, 3);
        if (out && b >= a) for (uint32_t i = 0; i <= b - a; i++) mem_wr32(c->mem, out + i * 4u, 8u);
        wwp_ret(c, 4, 1u); return true;
    }
    if (!strcmp(name, "GetTextCharsetInfo")) { wwp_ret(c, 3, 0u); return true; }
    if (!strcmp(name, "CreateDIBitmap")) { wwp_ret(c, 6, alloc_gdi_obj(p, WWP_GDI_BITMAP)); return true; }
    return false;
}

// ---------------- GDI+ Interop Helpers ----------------
bool wwp_gdi_get_dc_target(WWPProcess* p, uint32_t hdc, uint32_t** out_argb, int32_t* out_w, int32_t* out_h,
                           int32_t* out_ox, int32_t* out_oy, bool* out_is_screen) {
    WWPDc* dc = get_dc(p, hdc);
    if (!dc) return false;
    if (dc->is_screen) {
        int32_t ox = 0, oy = 0;
        wwp_ui_get_window_origin(p, dc->hwnd, &ox, &oy);
        *out_argb = p->fb_rgba;
        *out_w = (int32_t)p->fb_width;
        *out_h = (int32_t)p->fb_height;
        *out_ox = ox + dc->vport_ox;
        *out_oy = oy + dc->vport_oy;
        *out_is_screen = true;
        return p->fb_rgba != NULL;
    }
    WWPGdiObj* bm = get_gdi_obj(p, dc->sel_bitmap);
    if (!bm || bm->kind != WWP_GDI_BITMAP || bm->width <= 0 || bm->height <= 0) return false;
    if (!bm->host_pixels) {
        bm->host_pixels = (uint8_t*)calloc((size_t)bm->width * (size_t)bm->height, 4u);
    }
    *out_argb = (uint32_t*)bm->host_pixels;
    *out_w = bm->width;
    *out_h = bm->height;
    *out_ox = dc->vport_ox;
    *out_oy = dc->vport_oy;
    *out_is_screen = false;
    return bm->host_pixels != NULL;
}

bool wwp_gdi_get_bitmap_rgba(WWPProcess* p, uint32_t hbm, uint8_t** out_rgba, int32_t* out_w, int32_t* out_h) {
    WWPGdiObj* bm = get_gdi_obj(p, hbm);
    if (!bm || bm->kind != WWP_GDI_BITMAP || bm->width <= 0 || bm->height <= 0) return false;
    uint8_t* rgba = (uint8_t*)malloc((size_t)bm->width * (size_t)bm->height * 4u);
    if (!rgba) return false;
    for (int32_t y = 0; y < bm->height; y++) {
        for (int32_t x = 0; x < bm->width; x++) {
            uint32_t argb = 0xff000000u;
            if (bm->host_pixels) {
                argb = ((uint32_t*)bm->host_pixels)[(size_t)y * (size_t)bm->width + (size_t)x];
            } else if (bm->bits_va) {
                int32_t ry = (bm->pitch < 0) ? (bm->height - 1 - y) : y;
                uint32_t st = (uint32_t)(bm->pitch < 0 ? -bm->pitch : bm->pitch);
                if (bm->bpp == 32) argb = mem_rd32(p->cpu.mem, bm->bits_va + (uint32_t)ry * st + (uint32_t)x * 4u);
                else if (bm->bpp == 24) {
                    uint32_t a = bm->bits_va + (uint32_t)ry * st + (uint32_t)x * 3u;
                    argb = 0xff000000u | ((uint32_t)p->cpu.mem[a+2] << 16) | ((uint32_t)p->cpu.mem[a+1] << 8) | p->cpu.mem[a];
                } else if (bm->bpp == 8) {
                    argb = bm->palette_rgba[p->cpu.mem[bm->bits_va + (uint32_t)ry * st + (uint32_t)x]];
                }
            }
            size_t off = ((size_t)y * (size_t)bm->width + (size_t)x) * 4u;
            rgba[off + 0] = (uint8_t)((argb >> 16) & 0xffu);
            rgba[off + 1] = (uint8_t)((argb >> 8) & 0xffu);
            rgba[off + 2] = (uint8_t)(argb & 0xffu);
            rgba[off + 3] = (uint8_t)((argb >> 24) & 0xffu);
        }
    }
    *out_rgba = rgba;
    *out_w = bm->width;
    *out_h = bm->height;
    return true;
}
