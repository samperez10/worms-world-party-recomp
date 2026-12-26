#define _GNU_SOURCE
#include "wwp_runtime.h"
#include "stb_image.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// Lean Direct3D 9 + D3DX9 (Fade.fx + texture loader) software/GLES2 compositor
// for Worms World Party Remastered's reBackendD3D9 / reBackendD3D9Soft.

#define D3D9_MAX_TEXTURES 256
#define D3D9_MAX_VBS      64
#define D3D9_MAX_SURFACES 128

// Sub-ranges inside WWP_COM_D3D9_BASE..WWP_COM_D3D9_LIMIT (stride 4 bytes per method):
#define D3D9_OFF_D3D      0u    //   0..31   (IDirect3D9)
#define D3D9_OFF_DEV      32u   //  32..159  (IDirect3DDevice9)
#define D3D9_OFF_TEX      160u  // 160..191  (IDirect3DTexture9)
#define D3D9_OFF_SURF     192u  // 192..223  (IDirect3DSurface9)
#define D3D9_OFF_VB       224u  // 224..255  (IDirect3DVertexBuffer9)
#define D3D9_OFF_FX       256u  // 256..383  (ID3DXEffect)

typedef struct {
    bool used;
    uint32_t obj_va;
    uint32_t width;
    uint32_t height;
    uint32_t format;   // D3DFMT_A8R8G8B8=21, X8R8G8B8=22, R5G6B5=23, A1R5G5B5=25
    uint32_t bpp;      // bytes per pixel (2 or 4)
    uint32_t pitch;
    uint32_t bits_va;  // guest heap buffer storing pixels
    uint32_t surf_obj_va;
    int32_t refcount;
    bool is_cursor;
    bool has_alpha;
} WWPD3DTexture;

typedef struct {
    bool used;
    uint32_t obj_va;
    uint32_t size;
    uint32_t fvf;
    uint32_t bits_va;
    int32_t refcount;
} WWPD3DVertexBuffer;

typedef struct {
    uint32_t vtbl_d3d;
    uint32_t vtbl_dev;
    uint32_t vtbl_tex;
    uint32_t vtbl_surf;
    uint32_t vtbl_vb;
    uint32_t vtbl_fx;

    uint32_t d3d_obj_va;
    uint32_t dev_obj_va;
    uint32_t fx_obj_va;

    uint32_t backbuf_w;
    uint32_t backbuf_h;
    uint32_t hwnd;
    bool in_scene;

    // Bound pipeline state
    uint32_t bound_fvf;
    uint32_t bound_vb_va;
    uint32_t bound_vb_offset;
    uint32_t bound_vb_stride;
    uint32_t bound_tex_va[8];
    bool alpha_blend;
    bool alpha_test;
    uint32_t alpha_ref;

    // Fade.fx shader state
    bool fx_in_pass;
    float fade_amount;
    float fade_color[4]; // r, g, b, a
    uint32_t fx_tex_va;

    // Deferred Clear() + Zero-Copy Direct Texture Present state
    bool pending_clear;
    uint32_t pending_clear_color;
    bool direct_active;
    uint32_t direct_tex_va;
    uint32_t direct_w;
    uint32_t direct_h;
    bool direct_do_fade;
    float direct_fade_amount;
    float direct_fade_color[3];

    WWPD3DTexture textures[D3D9_MAX_TEXTURES];
    WWPD3DVertexBuffer vbs[D3D9_MAX_VBS];
} WWPD3D9State;

static WWPD3D9State* ensure_d3d9(WWPProcess* p) {
    if (p->d3d9_state) return (WWPD3D9State*)p->d3d9_state;
    WWPD3D9State* st = (WWPD3D9State*)calloc(1, sizeof(WWPD3D9State));
    st->backbuf_w = p->fb_width ? p->fb_width : 1280u;
    st->backbuf_h = p->fb_height ? p->fb_height : 720u;

    // Allocate vtables in guest memory
    st->vtbl_d3d  = wwp_heap_alloc(p, 32u * 4u, true);
    st->vtbl_dev  = wwp_heap_alloc(p, 128u * 4u, true);
    st->vtbl_tex  = wwp_heap_alloc(p, 32u * 4u, true);
    st->vtbl_surf = wwp_heap_alloc(p, 32u * 4u, true);
    st->vtbl_vb   = wwp_heap_alloc(p, 32u * 4u, true);
    st->vtbl_fx   = wwp_heap_alloc(p, 128u * 4u, true);

    for (uint32_t i = 0; i < 32u; i++)  mem_wr32(p->cpu.mem, st->vtbl_d3d  + i * 4u, WWP_COM_D3D9_BASE + (D3D9_OFF_D3D  + i) * 4u);
    for (uint32_t i = 0; i < 128u; i++) mem_wr32(p->cpu.mem, st->vtbl_dev  + i * 4u, WWP_COM_D3D9_BASE + (D3D9_OFF_DEV  + i) * 4u);
    for (uint32_t i = 0; i < 32u; i++)  mem_wr32(p->cpu.mem, st->vtbl_tex  + i * 4u, WWP_COM_D3D9_BASE + (D3D9_OFF_TEX  + i) * 4u);
    for (uint32_t i = 0; i < 32u; i++)  mem_wr32(p->cpu.mem, st->vtbl_surf + i * 4u, WWP_COM_D3D9_BASE + (D3D9_OFF_SURF + i) * 4u);
    for (uint32_t i = 0; i < 32u; i++)  mem_wr32(p->cpu.mem, st->vtbl_vb   + i * 4u, WWP_COM_D3D9_BASE + (D3D9_OFF_VB   + i) * 4u);
    for (uint32_t i = 0; i < 128u; i++) mem_wr32(p->cpu.mem, st->vtbl_fx   + i * 4u, WWP_COM_D3D9_BASE + (D3D9_OFF_FX   + i) * 4u);

    p->d3d9_state = st;
    return st;
}

void wwp_d3d9_destroy(WWPProcess* p) {
    if (!p || !p->d3d9_state) return;
    free(p->d3d9_state);
    p->d3d9_state = NULL;
}

float wwp_d3d9_get_fade_amount(WWPProcess* p) {
    if (!p || !p->d3d9_state) return 0.0f;
    WWPD3D9State* st = (WWPD3D9State*)p->d3d9_state;
    return st->fade_amount;
}

static void d3d9_resize_fb(WWPProcess* p, uint32_t w, uint32_t h) {
    if (w < 320u || h < 200u || w > 4096u || h > 4096u) return;
    if (p->fb_width == w && p->fb_height == h && p->fb_rgba) return;
    free(p->fb_rgba);
    p->fb_width = w;
    p->fb_height = h;
    p->fb_rgba = (uint32_t*)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
}

static WWPD3DTexture* find_tex(WWPD3D9State* st, uint32_t obj_va) {
    if (!obj_va) return NULL;
    for (int i = 0; i < D3D9_MAX_TEXTURES; i++) {
        if (st->textures[i].used && (st->textures[i].obj_va == obj_va || st->textures[i].surf_obj_va == obj_va)) {
            return &st->textures[i];
        }
    }
    return NULL;
}

static WWPD3DVertexBuffer* find_vb(WWPD3D9State* st, uint32_t obj_va) {
    if (!obj_va) return NULL;
    for (int i = 0; i < D3D9_MAX_VBS; i++) {
        if (st->vbs[i].used && st->vbs[i].obj_va == obj_va) return &st->vbs[i];
    }
    return NULL;
}

static uint32_t d3d9_format_bpp(uint32_t fmt) {
    switch (fmt) {
    case 23u: // D3DFMT_R5G6B5
    case 24u: // D3DFMT_X1R5G5B5
    case 25u: // D3DFMT_A1R5G5B5
    case 26u: // D3DFMT_A4R4G4B4
        return 2u;
    case 50u: // D3DFMT_L8
    case 28u: // D3DFMT_A8
    case 41u: // D3DFMT_P8
        return 1u;
    default:
        return 4u; // A8R8G8B8 / X8R8G8B8 / A8B8G8R8
    }
}

static uint32_t d3d9_create_texture_obj(WWPProcess* p, WWPD3D9State* st, uint32_t w, uint32_t h, uint32_t fmt) {
    if (w == 0) w = 1;
    if (h == 0) h = 1;
    int slot = -1;
    for (int i = 0; i < D3D9_MAX_TEXTURES; i++) {
        if (!st->textures[i].used) { slot = i; break; }
    }
    if (slot < 0) return 0u;

    uint32_t bpp = d3d9_format_bpp(fmt);
    uint32_t pitch = w * bpp;
    uint32_t bits_va = wwp_heap_alloc(p, pitch * h, true);
    if (!bits_va) return 0u;

    uint32_t obj = wwp_heap_alloc(p, 8, true);
    mem_wr32(p->cpu.mem, obj, st->vtbl_tex);
    mem_wr32(p->cpu.mem, obj + 4u, (uint32_t)slot);

    WWPD3DTexture* t = &st->textures[slot];
    memset(t, 0, sizeof(*t));
    t->used = true;
    t->obj_va = obj;
    t->width = w;
    t->height = h;
    t->format = fmt;
    t->bpp = bpp;
    t->pitch = pitch;
    t->bits_va = bits_va;
    t->refcount = 1;
    t->has_alpha = (fmt == 21u || fmt == 25u || fmt == 26u || fmt == 28u);
    return obj;
}

static inline uint32_t sample_tex_argb(const uint8_t* mem, const WWPD3DTexture* t, int32_t tx, int32_t ty) {
    if (tx < 0) tx = 0;
    if (ty < 0) ty = 0;
    if ((uint32_t)tx >= t->width) tx = (int32_t)t->width - 1;
    if ((uint32_t)ty >= t->height) ty = (int32_t)t->height - 1;
    uint32_t addr = t->bits_va + (uint32_t)ty * t->pitch + (uint32_t)tx * t->bpp;
    if (t->bpp == 4u) {
        uint32_t px = mem_rd32(mem, addr);
        if (!t->has_alpha) px |= 0xff000000u;
        return px;
    } else if (t->bpp == 2u) {
        uint16_t v = mem_rd16(mem, addr);
        if (t->format == 23u) { // R5G6B5
            uint32_t r = ((v >> 11) & 0x1fu) * 255u / 31u;
            uint32_t g = ((v >> 5) & 0x3fu) * 255u / 63u;
            uint32_t b = (v & 0x1fu) * 255u / 31u;
            return 0xff000000u | (r << 16) | (g << 8) | b;
        } else if (t->format == 25u || t->format == 24u) { // A1R5G5B5 / X1R5G5B5
            uint32_t a = (t->format == 25u) ? ((v & 0x8000u) ? 255u : 0u) : 255u;
            uint32_t r = ((v >> 10) & 0x1fu) * 255u / 31u;
            uint32_t g = ((v >> 5) & 0x1fu) * 255u / 31u;
            uint32_t b = (v & 0x1fu) * 255u / 31u;
            return (a << 24) | (r << 16) | (g << 8) | b;
        } else { // A4R4G4B4
            uint32_t a = ((v >> 12) & 0xfu) * 17u;
            uint32_t r = ((v >> 8) & 0xfu) * 17u;
            uint32_t g = ((v >> 4) & 0xfu) * 17u;
            uint32_t b = (v & 0xfu) * 17u;
            return (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    uint8_t l = mem_rd8(mem, addr);
    return 0xff000000u | ((uint32_t)l << 16) | ((uint32_t)l << 8) | l;
}

static void d3d9_flush_clear(WWPProcess* p, WWPD3D9State* st) {
    if (!st->pending_clear) return;
    st->pending_clear = false;
    if (!p->fb_rgba || p->fb_width == 0 || p->fb_height == 0) return;
    uint32_t color = st->pending_clear_color;
    uint32_t n = p->fb_width * p->fb_height;
    uint32_t* dst = p->fb_rgba;
    for (uint32_t i = 0; i < n; i++) dst[i] = color;
    p->fb_dirty = true;
}

static void d3d9_materialize_direct(WWPProcess* p, WWPD3D9State* st) {
    if (!st->direct_active) return;
    st->direct_active = false;
    if (!p->fb_rgba || p->fb_width == 0 || p->fb_height == 0) return;
    if (!st->direct_tex_va || st->direct_w == 0 || st->direct_h == 0) return;

    const uint32_t* src_base = (const uint32_t*)(p->cpu.mem + st->direct_tex_va);
    uint32_t sw = st->direct_w, sh = st->direct_h;
    uint32_t dw = p->fb_width, dh = p->fb_height;
    bool do_fade = st->direct_do_fade && st->direct_fade_amount > 0.001f;

    if (!do_fade && sw == dw && sh == dh) {
        size_t n = (size_t)dw * (size_t)dh;
        uint32_t* dst = p->fb_rgba;
        for (size_t i = 0; i < n; i++) dst[i] = src_base[i] | 0xff000000u;
        p->fb_dirty = true;
        return;
    }

    uint32_t u_step = (uint32_t)(((uint64_t)sw << 16) / dw);
    uint32_t v_step = (uint32_t)(((uint64_t)sh << 16) / dh);
    uint32_t fa_i = do_fade ? (uint32_t)(st->direct_fade_amount * 256.0f + 0.5f) : 0u;
    if (fa_i > 256u) fa_i = 256u;
    uint32_t inv_fa_i = 256u - fa_i;
    uint32_t fr_i = do_fade ? (uint32_t)(st->direct_fade_color[0] * 255.0f * (float)fa_i + 0.5f) : 0u;
    uint32_t fg_i = do_fade ? (uint32_t)(st->direct_fade_color[1] * 255.0f * (float)fa_i + 0.5f) : 0u;
    uint32_t fb_i = do_fade ? (uint32_t)(st->direct_fade_color[2] * 255.0f * (float)fa_i + 0.5f) : 0u;

    uint32_t v_cur = v_step >> 1;
    for (uint32_t y = 0; y < dh; y++, v_cur += v_step) {
        uint32_t ty = v_cur >> 16;
        if (ty >= sh) ty = sh - 1u;
        const uint32_t* srow = src_base + (size_t)ty * sw;
        uint32_t* drow = p->fb_rgba + (size_t)y * dw;
        if (!do_fade) {
            if (sw == dw) {
                for (uint32_t x = 0; x < dw; x++) drow[x] = srow[x] | 0xff000000u;
            } else {
                uint32_t u_cur = u_step >> 1;
                for (uint32_t x = 0; x < dw; x++, u_cur += u_step) {
                    uint32_t tx = u_cur >> 16;
                    if (tx >= sw) tx = sw - 1u;
                    drow[x] = srow[tx] | 0xff000000u;
                }
            }
        } else {
            uint32_t u_cur = u_step >> 1;
            for (uint32_t x = 0; x < dw; x++, u_cur += u_step) {
                uint32_t tx = (sw == dw) ? x : (u_cur >> 16);
                if (tx >= sw) tx = sw - 1u;
                uint32_t px = srow[tx];
                uint32_t r = (((px >> 16) & 0xffu) * inv_fa_i + fr_i) >> 8;
                uint32_t g = (((px >> 8) & 0xffu) * inv_fa_i + fg_i) >> 8;
                uint32_t b = ((px & 0xffu) * inv_fa_i + fb_i) >> 8;
                if (r > 255u) r = 255u;
                if (g > 255u) g = 255u;
                if (b > 255u) b = 255u;
                drow[x] = 0xff000000u | (r << 16) | (g << 8) | b;
            }
        }
    }
    p->fb_dirty = true;
}

static void d3d9_draw_quad(WWPProcess* p, WWPD3D9State* st, uint32_t prim_type, uint32_t start_vtx, uint32_t prim_count) {
    if (!p->fb_rgba || p->fb_width == 0 || p->fb_height == 0) return;
    WWPD3DVertexBuffer* vb = find_vb(st, st->bound_vb_va);
    if (!vb || !vb->bits_va) return;

    uint32_t tex_va = (st->fx_in_pass && st->fx_tex_va) ? st->fx_tex_va : st->bound_tex_va[0];
    WWPD3DTexture* tex = find_tex(st, tex_va);
    if (!tex || !tex->bits_va) return;

    // Respect Android Hide Cursor toggle for dxCursorTest.png hardware cursor quad
    if (tex->is_cursor && p->hide_cursor) return;

    uint32_t stride = st->bound_vb_stride ? st->bound_vb_stride : 24u;
    uint32_t vtx_count = 4u;
    if (prim_type == 4u) vtx_count = prim_count * 3u;       // TRIANGLELIST
    else if (prim_type == 5u || prim_type == 6u) vtx_count = prim_count + 2u; // STRIP / FAN
    if (vtx_count < 3u) return;

    uint32_t base_off = st->bound_vb_offset + start_vtx * stride;
    if (base_off + vtx_count * stride > vb->size) return;

    // Compute screen-space bounding box & UV bounds for 2D axis-aligned quad
    float min_x = 1e9f, max_x = -1e9f, min_y = 1e9f, max_y = -1e9f;
    float min_u = 1e9f, max_u = -1e9f, min_v = 1e9f, max_v = -1e9f;
    uint32_t uv_off = (stride >= 24u) ? 16u : 12u; // XYZRHW+TEX1 = 24 bytes (x,y,z,rhw,u,v)
    for (uint32_t i = 0; i < vtx_count; i++) {
        uint32_t va = vb->bits_va + base_off + i * stride;
        float vx = mem_rd_f32(p->cpu.mem, va + 0u);
        float vy = mem_rd_f32(p->cpu.mem, va + 4u);
        float vu = mem_rd_f32(p->cpu.mem, va + uv_off + 0u);
        float vv = mem_rd_f32(p->cpu.mem, va + uv_off + 4u);
        if (vx < min_x) min_x = vx;
        if (vx > max_x) max_x = vx;
        if (vy < min_y) min_y = vy;
        if (vy > max_y) max_y = vy;
        if (vu < min_u) min_u = vu;
        if (vu > max_u) max_u = vu;
        if (vv < min_v) min_v = vv;
        if (vv > max_v) max_v = vv;
    }

    int32_t x0 = (int32_t)floorf(min_x + 0.5f);
    int32_t x1 = (int32_t)floorf(max_x + 0.5f);
    int32_t y0 = (int32_t)floorf(min_y + 0.5f);
    int32_t y1 = (int32_t)floorf(max_y + 0.5f);
    if (x1 <= x0 || y1 <= y0) return;

    int32_t cx0 = x0 < 0 ? 0 : x0;
    int32_t cy0 = y0 < 0 ? 0 : y0;
    int32_t cx1 = x1 > (int32_t)p->fb_width ? (int32_t)p->fb_width : x1;
    int32_t cy1 = y1 > (int32_t)p->fb_height ? (int32_t)p->fb_height : y1;
    if (cx1 <= cx0 || cy1 <= cy0) return;

    float inv_w = 1.0f / (float)(x1 - x0);
    float inv_h = 1.0f / (float)(y1 - y0);
    float du = max_u - min_u;
    float dv = max_v - min_v;

    bool do_fade = st->fx_in_pass && st->fade_amount > 0.001f;
    float fa = st->fade_amount;
    if (fa > 1.0f) fa = 1.0f;
    if (fa < 0.0f) fa = 0.0f;
    float inv_fa = 1.0f - fa;
    float fr = st->fade_color[0] * 255.0f * fa;
    float fg = st->fade_color[1] * 255.0f * fa;
    float fb_c = st->fade_color[2] * 255.0f * fa;
    bool blend = st->alpha_blend && tex->has_alpha;

    // Zero-Copy Direct Texture Present fast path:
    // A fullscreen opaque 32-bit quad overwrites the entire backbuffer, so discard any deferred
    // Clear() and hand the guest texture buffer directly to the GLES2 GPU (hardware scaling + GPU Fade.fx).
    if (!blend && !st->alpha_test && tex->bpp == 4u && tex->pitch == tex->width * 4u &&
        cx0 == 0 && cy0 == 0 && cx1 == (int32_t)p->fb_width && cy1 == (int32_t)p->fb_height &&
        x0 <= 1 && y0 <= 1 && x1 >= (int32_t)p->fb_width - 1 && y1 >= (int32_t)p->fb_height - 1 &&
        fabsf(min_u) < 0.01f && fabsf(max_u - 1.0f) < 0.01f &&
        fabsf(min_v) < 0.01f && fabsf(max_v - 1.0f) < 0.01f) {
        st->pending_clear = false;
        st->direct_active = true;
        st->direct_tex_va = tex->bits_va;
        st->direct_w = tex->width;
        st->direct_h = tex->height;
        st->direct_do_fade = do_fade;
        st->direct_fade_amount = do_fade ? fa : 0.0f;
        st->direct_fade_color[0] = st->fade_color[0];
        st->direct_fade_color[1] = st->fade_color[1];
        st->direct_fade_color[2] = st->fade_color[2];
        p->fb_dirty = true;
        return;
    }

    // Materialize any prior fullscreen direct quad or deferred Clear() before compositing overlays
    if (st->direct_active) {
        d3d9_materialize_direct(p, st);
    } else if (st->pending_clear) {
        d3d9_flush_clear(p, st);
    }

    // Fast path: 1:1 unscaled opaque A8R8G8B8/X8R8G8B8 blit with no fade
    if (!do_fade && !blend && !st->alpha_test && tex->bpp == 4u &&
        (uint32_t)(x1 - x0) == tex->width && (uint32_t)(y1 - y0) == tex->height &&
        fabsf(min_u) < 0.01f && fabsf(max_u - 1.0f) < 0.01f &&
        fabsf(min_v) < 0.01f && fabsf(max_v - 1.0f) < 0.01f) {
        for (int32_t y = cy0; y < cy1; y++) {
            uint32_t ty = (uint32_t)(y - y0);
            uint32_t src_va = tex->bits_va + ty * tex->pitch + (uint32_t)(cx0 - x0) * 4u;
            uint32_t* dst = p->fb_rgba + (size_t)y * p->fb_width + cx0;
            int32_t count = cx1 - cx0;
            const uint32_t* src = (const uint32_t*)(p->cpu.mem + src_va);
            for (int32_t i = 0; i < count; i++) dst[i] = src[i] | 0xff000000u;
        }
        p->fb_dirty = true;
        return;
    }

    // Fast path for 32-bit textures (all HD frontend pages, moving clouds, Fade.fx, & cursor):
    // Fixed-point 16.16 UV stepping, direct scanline pointers, and integer shift blending.
    if (tex->bpp == 4u) {
        int32_t tw_max = (int32_t)tex->width - 1;
        int32_t th_max = (int32_t)tex->height - 1;
        double u_per_px = (double)du * (double)tex->width * (double)inv_w;
        double v_per_px = (double)dv * (double)tex->height * (double)inv_h;
        int64_t u_step = (int64_t)(u_per_px * 65536.0);
        int64_t u_row_start = (int64_t)((((double)min_u + ((double)(cx0 - x0) + 0.5) * (double)inv_w * (double)du) * (double)tex->width) * 65536.0);
        int64_t v_cur = (int64_t)((((double)min_v + ((double)(cy0 - y0) + 0.5) * (double)inv_h * (double)dv) * (double)tex->height) * 65536.0);
        int64_t v_step = (int64_t)(v_per_px * 65536.0);

        uint32_t fa_i = do_fade ? (uint32_t)(fa * 256.0f + 0.5f) : 0u;
        if (fa_i > 256u) fa_i = 256u;
        uint32_t inv_fa_i = 256u - fa_i;
        uint32_t fr_i = do_fade ? (uint32_t)(st->fade_color[0] * 255.0f * (float)fa_i + 0.5f) : 0u;
        uint32_t fg_i = do_fade ? (uint32_t)(st->fade_color[1] * 255.0f * (float)fa_i + 0.5f) : 0u;
        uint32_t fb_i = do_fade ? (uint32_t)(st->fade_color[2] * 255.0f * (float)fa_i + 0.5f) : 0u;
        bool has_a = tex->has_alpha;
        bool atest = st->alpha_test;
        uint32_t aref = st->alpha_ref;
        const uint8_t* tex_base = p->cpu.mem + tex->bits_va;

        if (!blend && !atest && !do_fade) {
            for (int32_t y = cy0; y < cy1; y++, v_cur += v_step) {
                int32_t ty = (int32_t)(v_cur >> 16);
                if (ty < 0) ty = 0; else if (ty > th_max) ty = th_max;
                const uint32_t* srow = (const uint32_t*)(tex_base + (size_t)ty * tex->pitch);
                uint32_t* drow = p->fb_rgba + (size_t)y * p->fb_width;
                int64_t u_cur = u_row_start;
                for (int32_t x = cx0; x < cx1; x++, u_cur += u_step) {
                    int32_t tx = (int32_t)(u_cur >> 16);
                    if (tx < 0) tx = 0; else if (tx > tw_max) tx = tw_max;
                    drow[x] = srow[tx] | 0xff000000u;
                }
            }
        } else if (!blend && !atest && do_fade) {
            for (int32_t y = cy0; y < cy1; y++, v_cur += v_step) {
                int32_t ty = (int32_t)(v_cur >> 16);
                if (ty < 0) ty = 0; else if (ty > th_max) ty = th_max;
                const uint32_t* srow = (const uint32_t*)(tex_base + (size_t)ty * tex->pitch);
                uint32_t* drow = p->fb_rgba + (size_t)y * p->fb_width;
                int64_t u_cur = u_row_start;
                for (int32_t x = cx0; x < cx1; x++, u_cur += u_step) {
                    int32_t tx = (int32_t)(u_cur >> 16);
                    if (tx < 0) tx = 0; else if (tx > tw_max) tx = tw_max;
                    uint32_t px = srow[tx];
                    uint32_t r = (((px >> 16) & 0xffu) * inv_fa_i + fr_i) >> 8;
                    uint32_t g = (((px >> 8) & 0xffu) * inv_fa_i + fg_i) >> 8;
                    uint32_t b = ((px & 0xffu) * inv_fa_i + fb_i) >> 8;
                    if (r > 255u) r = 255u;
                    if (g > 255u) g = 255u;
                    if (b > 255u) b = 255u;
                    drow[x] = 0xff000000u | (r << 16) | (g << 8) | b;
                }
            }
        } else {
            for (int32_t y = cy0; y < cy1; y++, v_cur += v_step) {
                int32_t ty = (int32_t)(v_cur >> 16);
                if (ty < 0) ty = 0; else if (ty > th_max) ty = th_max;
                const uint32_t* srow = (const uint32_t*)(tex_base + (size_t)ty * tex->pitch);
                uint32_t* drow = p->fb_rgba + (size_t)y * p->fb_width;
                int64_t u_cur = u_row_start;
                for (int32_t x = cx0; x < cx1; x++, u_cur += u_step) {
                    int32_t tx = (int32_t)(u_cur >> 16);
                    if (tx < 0) tx = 0; else if (tx > tw_max) tx = tw_max;
                    uint32_t px = srow[tx];
                    uint32_t a = has_a ? (px >> 24) : 255u;
                    if (a == 0u && (blend || atest)) continue;
                    if (atest && a <= aref) continue;
                    if (a == 255u && !do_fade) {
                        drow[x] = px | 0xff000000u;
                        continue;
                    }
                    uint32_t r = (px >> 16) & 0xffu;
                    uint32_t g = (px >> 8) & 0xffu;
                    uint32_t b = px & 0xffu;
                    if (do_fade) {
                        r = (r * inv_fa_i + fr_i) >> 8;
                        g = (g * inv_fa_i + fg_i) >> 8;
                        b = (b * inv_fa_i + fb_i) >> 8;
                        if (r > 255u) r = 255u;
                        if (g > 255u) g = 255u;
                        if (b > 255u) b = 255u;
                    }
                    if (blend && a < 255u) {
                        uint32_t dp = drow[x];
                        uint32_t ia = 255u - a;
                        uint32_t a1 = a + (a >> 7);
                        uint32_t ia1 = 256u - a1;
                        r = (r * a1 + ((dp >> 16) & 0xffu) * ia1) >> 8;
                        g = (g * a1 + ((dp >> 8) & 0xffu) * ia1) >> 8;
                        b = (b * a1 + (dp & 0xffu) * ia1) >> 8;
                        (void)ia;
                    }
                    drow[x] = 0xff000000u | (r << 16) | (g << 8) | b;
                }
            }
        }
        p->fb_dirty = true;
        return;
    }

    for (int32_t y = cy0; y < cy1; y++) {
        float v = min_v + (((float)(y - y0) + 0.5f) * inv_h) * dv;
        int32_t ty = (int32_t)(v * (float)tex->height);
        uint32_t* dst_row = p->fb_rgba + (size_t)y * p->fb_width;
        for (int32_t x = cx0; x < cx1; x++) {
            float u = min_u + (((float)(x - x0) + 0.5f) * inv_w) * du;
            int32_t tx = (int32_t)(u * (float)tex->width);
            uint32_t px = sample_tex_argb(p->cpu.mem, tex, tx, ty);
            uint32_t a = (px >> 24) & 0xffu;
            if (st->alpha_test && a <= st->alpha_ref) continue;
            uint32_t r = (px >> 16) & 0xffu;
            uint32_t g = (px >> 8) & 0xffu;
            uint32_t b = px & 0xffu;
            if (do_fade) {
                r = (uint32_t)((float)r * inv_fa + fr);
                g = (uint32_t)((float)g * inv_fa + fg);
                b = (uint32_t)((float)b * inv_fa + fb_c);
                if (r > 255u) r = 255u;
                if (g > 255u) g = 255u;
                if (b > 255u) b = 255u;
            }
            if (blend && a < 255u) {
                if (a == 0u) continue;
                uint32_t dp = dst_row[x];
                uint32_t dr = (dp >> 16) & 0xffu;
                uint32_t dg = (dp >> 8) & 0xffu;
                uint32_t db = dp & 0xffu;
                uint32_t ia = 255u - a;
                r = (r * a + dr * ia) / 255u;
                g = (g * a + dg * ia) / 255u;
                b = (b * a + db * ia) / 255u;
            }
            dst_row[x] = 0xff000000u | (r << 16) | (g << 8) | b;
        }
    }
    p->fb_dirty = true;
}

// ---------------- D3D9 / D3DX9 Top-Level Exports ----------------
bool wwp_d3d9_call(WWPProcess* p, const char* dll, const char* name) {
    CpuContext* c = &p->cpu;
    (void)dll;
    WWPD3D9State* st = ensure_d3d9(p);

    if (!strcmp(name, "Direct3DCreate9")) {
        if (!st->d3d_obj_va) {
            st->d3d_obj_va = wwp_heap_alloc(p, 8, true);
            mem_wr32(c->mem, st->d3d_obj_va, st->vtbl_d3d);
        }
        wwp_ret(c, 1, st->d3d_obj_va);
        return true;
    }
    if (!strcmp(name, "D3DXCreateEffectFromFileA")) {
        // (pDevice, pSrcFile, pDefines, pInclude, Flags, pPool, ppEffect, ppCompilationErrors) -> 8 args
        uint32_t pp_fx = wwp_arg(c, 6);
        uint32_t pp_err = wwp_arg(c, 7);
        if (!st->fx_obj_va) {
            st->fx_obj_va = wwp_heap_alloc(p, 8, true);
            mem_wr32(c->mem, st->fx_obj_va, st->vtbl_fx);
        }
        if (pp_fx) mem_wr32(c->mem, pp_fx, st->fx_obj_va);
        if (pp_err) mem_wr32(c->mem, pp_err, 0u);
        wwp_ret(c, 8, 0u); // D3D_OK
        return true;
    }
    if (!strcmp(name, "D3DXCreateTextureFromFileA")) {
        // (pDevice, pSrcFile, ppTexture) -> 3 args
        uint32_t file_va = wwp_arg(c, 1), pp_tex = wwp_arg(c, 2);
        const char* path = file_va ? (const char*)(c->mem + file_va) : "";
        uint8_t* raw = NULL;
        size_t raw_sz = 0;
        if (!wwp_vfs_read_all(p, path, &raw, &raw_sz)) {
            fprintf(stderr, "[WWP D3D9] Texture missing: %s (creating 1x1 fallback)\n", path);
            uint32_t obj = d3d9_create_texture_obj(p, st, 1u, 1u, 21u);
            if (pp_tex) mem_wr32(c->mem, pp_tex, obj);
            wwp_ret(c, 3, obj ? 0u : 0x8007000eu);
            return true;
        }
        int w = 0, h = 0, comp = 0;
        stbi_uc* rgba = stbi_load_from_memory(raw, (int)raw_sz, &w, &h, &comp, 4);
        free(raw);
        if (!rgba || w <= 0 || h <= 0) {
            if (rgba) stbi_image_free(rgba);
            uint32_t obj = d3d9_create_texture_obj(p, st, 1u, 1u, 21u);
            if (pp_tex) mem_wr32(c->mem, pp_tex, obj);
            wwp_ret(c, 3, obj ? 0u : 0x8007000eu);
            return true;
        }
        uint32_t obj = d3d9_create_texture_obj(p, st, (uint32_t)w, (uint32_t)h, 21u);
        WWPD3DTexture* t = find_tex(st, obj);
        if (t && t->bits_va) {
            t->is_cursor = (strcasestr(path, "dxcursortest") != NULL);
            t->has_alpha = (comp == 4) || (strcasestr(path, ".png") != NULL) || (strcasestr(path, ".tga") != NULL);
            uint32_t* dst = (uint32_t*)(c->mem + t->bits_va);
            for (int i = 0; i < w * h; i++) {
                uint32_t r = rgba[i * 4 + 0];
                uint32_t g = rgba[i * 4 + 1];
                uint32_t b = rgba[i * 4 + 2];
                uint32_t a = t->has_alpha ? rgba[i * 4 + 3] : 255u;
                dst[i] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
        stbi_image_free(rgba);
        if (pp_tex) mem_wr32(c->mem, pp_tex, obj);
        wwp_ret(c, 3, obj ? 0u : 0x8007000eu);
        return true;
    }
    return false;
}

// Standard display modes reported to WWP (16:9 HD + classic 4:3)
static const struct { uint32_t w, h; } k_d3d9_modes[] = {
    { 1920u, 1080u },
    { 1280u, 720u },
    { 1024u, 768u },
    { 800u, 600u },
    { 640u, 480u },
};

// ---------------- D3D9 COM Vtable Dispatch ----------------
bool wwp_d3d9_com_call(WWPProcess* p, uint32_t va) {
    CpuContext* c = &p->cpu;
    WWPD3D9State* st = ensure_d3d9(p);
    uint32_t idx = (va - WWP_COM_D3D9_BASE) / 4u;

    // 1. IDirect3D9 (0..31)
    if (idx < D3D9_OFF_DEV) {
        switch (idx) {
        case 0: { uint32_t ppv = wwp_arg(c, 2); if (ppv) mem_wr32(c->mem, ppv, wwp_arg(c, 0)); wwp_ret(c, 3, 0u); return true; }
        case 1: wwp_ret(c, 1, 2u); return true; // AddRef
        case 2: wwp_ret(c, 1, 1u); return true; // Release
        case 4: wwp_ret(c, 1, 1u); return true; // GetAdapterCount
        case 5: { // GetAdapterIdentifier(this, Adapter, Flags, pIdentifier)
            uint32_t pid = wwp_arg(c, 3);
            if (pid) {
                memset(c->mem + pid, 0, 1096);
                snprintf((char*)(c->mem + pid), 512, "wwp_d3d9.dll");
                snprintf((char*)(c->mem + pid + 512), 512, "WWP Android ARM64 D3D9 Renderer");
            }
            wwp_ret(c, 4, 0u);
            return true;
        }
        case 6: // GetAdapterModeCount(this, Adapter, Format)
            wwp_ret(c, 3, (uint32_t)(sizeof(k_d3d9_modes) / sizeof(k_d3d9_modes[0])));
            return true;
        case 7: { // EnumAdapterModes(this, Adapter, Format, Mode, pMode)
            uint32_t fmt = wwp_arg(c, 2), mode = wwp_arg(c, 3), pmode = wwp_arg(c, 4);
            uint32_t n = (uint32_t)(sizeof(k_d3d9_modes) / sizeof(k_d3d9_modes[0]));
            if (mode >= n || !pmode) { wwp_ret(c, 5, 0x8876086cu); return true; }
            mem_wr32(c->mem, pmode + 0u, k_d3d9_modes[mode].w);
            mem_wr32(c->mem, pmode + 4u, k_d3d9_modes[mode].h);
            mem_wr32(c->mem, pmode + 8u, 60u);
            mem_wr32(c->mem, pmode + 12u, fmt ? fmt : 22u);
            wwp_ret(c, 5, 0u);
            return true;
        }
        case 8: { // GetAdapterDisplayMode(this, Adapter, pMode)
            uint32_t pmode = wwp_arg(c, 2);
            if (pmode) {
                mem_wr32(c->mem, pmode + 0u, st->backbuf_w ? st->backbuf_w : 1280u);
                mem_wr32(c->mem, pmode + 4u, st->backbuf_h ? st->backbuf_h : 720u);
                mem_wr32(c->mem, pmode + 8u, 60u);
                mem_wr32(c->mem, pmode + 12u, 22u); // D3DFMT_X8R8G8B8
            }
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 9:  wwp_ret(c, 6, 0u); return true; // CheckDeviceType
        case 10: wwp_ret(c, 6, 0u); return true; // CheckDeviceFormat
        case 11: wwp_ret(c, 6, 0u); return true; // CheckDeviceMultiSampleType
        case 12: wwp_ret(c, 5, 0u); return true; // CheckDepthStencilMatch
        case 13: wwp_ret(c, 5, 0u); return true; // CheckDeviceFormatConversion
        case 14: { // GetDeviceCaps(this, Adapter, DeviceType, pCaps)
            uint32_t pcaps = wwp_arg(c, 3);
            if (pcaps) {
                memset(c->mem + pcaps, 0, 304);
                mem_wr32(c->mem, pcaps + 0u, 1u);     // D3DDEVTYPE_HAL
                mem_wr32(c->mem, pcaps + 108u, 4096u);// MaxTextureWidth
                mem_wr32(c->mem, pcaps + 112u, 4096u);// MaxTextureHeight
                mem_wr32(c->mem, pcaps + 184u, 0xfffe0200u); // VertexShaderVersion 2.0
                mem_wr32(c->mem, pcaps + 192u, 0xffff0200u); // PixelShaderVersion 2.0
            }
            wwp_ret(c, 4, 0u);
            return true;
        }
        case 15: wwp_ret(c, 2, 0x10001u); return true; // GetAdapterMonitor
        case 16: { // CreateDevice(this, Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentParams, ppDev)
            uint32_t hwnd = wwp_arg(c, 3), pp = wwp_arg(c, 5), ppdev = wwp_arg(c, 6);
            st->hwnd = hwnd;
            if (pp) {
                uint32_t bw = mem_rd32(c->mem, pp + 0u);
                uint32_t bh = mem_rd32(c->mem, pp + 4u);
                if (bw >= 320u && bh >= 200u) {
                    st->backbuf_w = bw;
                    st->backbuf_h = bh;
                    d3d9_resize_fb(p, bw, bh);
                }
            }
            if (!st->dev_obj_va) {
                st->dev_obj_va = wwp_heap_alloc(p, 8, true);
                mem_wr32(c->mem, st->dev_obj_va, st->vtbl_dev);
            }
            p->in_game_d3d9 = true;
            if (ppdev) mem_wr32(c->mem, ppdev, st->dev_obj_va);
            fprintf(stderr, "[WWP D3D9] CreateDevice(%ux%u, hwnd=0x%08x)\n", st->backbuf_w, st->backbuf_h, hwnd);
            wwp_ret(c, 7, 0u);
            return true;
        }
        default:
            fprintf(stderr, "[WWP D3D9] Unhandled IDirect3D9::vt[%u]\n", idx);
            wwp_ret(c, 1, 0u);
            return true;
        }
    }

    // 2. IDirect3DDevice9 (32..159)
    if (idx >= D3D9_OFF_DEV && idx < D3D9_OFF_TEX) {
        uint32_t m = idx - D3D9_OFF_DEV;
        switch (m) {
        case 0: { uint32_t ppv = wwp_arg(c, 2); if (ppv) mem_wr32(c->mem, ppv, wwp_arg(c, 0)); wwp_ret(c, 3, 0u); return true; }
        case 1: wwp_ret(c, 1, 2u); return true; // AddRef
        case 2: wwp_ret(c, 1, 0u); return true; // Release
        case 3: wwp_ret(c, 1, 0u); return true; // TestCooperativeLevel -> D3D_OK
        case 4: wwp_ret(c, 1, 256u * 1024u * 1024u); return true; // GetAvailableTextureMem
        case 5: wwp_ret(c, 1, 0u); return true; // EvictManagedResources
        case 6: { uint32_t out = wwp_arg(c, 1); if (out) mem_wr32(c->mem, out, st->d3d_obj_va); wwp_ret(c, 2, 0u); return true; }
        case 7: { uint32_t pc = wwp_arg(c, 1); if (pc) memset(c->mem + pc, 0, 304); wwp_ret(c, 2, 0u); return true; }
        case 8: { // GetDisplayMode
            uint32_t pmode = wwp_arg(c, 2);
            if (pmode) {
                mem_wr32(c->mem, pmode + 0u, st->backbuf_w);
                mem_wr32(c->mem, pmode + 4u, st->backbuf_h);
                mem_wr32(c->mem, pmode + 8u, 60u);
                mem_wr32(c->mem, pmode + 12u, 22u);
            }
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 11: wwp_ret(c, 4, 0u); return true; // SetCursorProperties
        case 12: wwp_ret(c, 4, 0u); return true; // SetCursorPosition
        case 13: wwp_ret(c, 2, 1u); return true; // ShowCursor
        case 16: { // Reset(this, pPresentParams)
            uint32_t pp = wwp_arg(c, 1);
            if (pp) {
                uint32_t bw = mem_rd32(c->mem, pp + 0u);
                uint32_t bh = mem_rd32(c->mem, pp + 4u);
                if (bw >= 320u && bh >= 200u) {
                    st->backbuf_w = bw;
                    st->backbuf_h = bh;
                    d3d9_resize_fb(p, bw, bh);
                }
            }
            wwp_ret(c, 2, 0u);
            return true;
        }
        case 17: // Present(this, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion)
            p->in_game_d3d9 = true;
            if (st->direct_active) {
                if (p->on_present_ex) {
                    p->present_count++;
                    p->fb_dirty = false;
                    p->on_present_ex(p, (const uint32_t*)(c->mem + st->direct_tex_va),
                                     st->direct_w, st->direct_h,
                                     p->fb_width, p->fb_height,
                                     st->direct_do_fade ? st->direct_fade_amount : 0.0f,
                                     st->direct_fade_color[0], st->direct_fade_color[1], st->direct_fade_color[2]);
                    st->direct_active = false;
                } else {
                    d3d9_materialize_direct(p, st);
                    wwp_present_framebuffer(p);
                }
            } else {
                if (st->pending_clear) d3d9_flush_clear(p, st);
                p->fb_dirty = true;
                wwp_present_framebuffer(p);
            }
            wwp_ret(c, 5, 0u);
            return true;
        case 18: { // GetBackBuffer(this, iSwapChain, iBackBuffer, Type, ppBackBuffer)
            uint32_t pp = wwp_arg(c, 4);
            if (pp) mem_wr32(c->mem, pp, 0u);
            wwp_ret(c, 5, 0u);
            return true;
        }
        case 23: { // CreateTexture(this, W, H, Levels, Usage, Format, Pool, ppTexture, pSharedHandle) -> 9 args
            uint32_t w = wwp_arg(c, 1), h = wwp_arg(c, 2), fmt = wwp_arg(c, 5), pptex = wwp_arg(c, 7);
            uint32_t obj = d3d9_create_texture_obj(p, st, w, h, fmt);
            if (pptex) mem_wr32(c->mem, pptex, obj);
            wwp_ret(c, 9, obj ? 0u : 0x8007000eu);
            return true;
        }
        case 26: { // CreateVertexBuffer(this, Length, Usage, FVF, Pool, ppVB, pSharedHandle) -> 7 args
            uint32_t len = wwp_arg(c, 1), fvf = wwp_arg(c, 3), ppvb = wwp_arg(c, 5);
            int slot = -1;
            for (int i = 0; i < D3D9_MAX_VBS; i++) if (!st->vbs[i].used) { slot = i; break; }
            if (slot < 0) { wwp_ret(c, 7, 0x8007000eu); return true; }
            uint32_t bits = wwp_heap_alloc(p, len ? len : 256u, true);
            uint32_t obj = wwp_heap_alloc(p, 8, true);
            mem_wr32(c->mem, obj, st->vtbl_vb);
            mem_wr32(c->mem, obj + 4u, (uint32_t)slot);
            WWPD3DVertexBuffer* vb = &st->vbs[slot];
            memset(vb, 0, sizeof(*vb));
            vb->used = true;
            vb->obj_va = obj;
            vb->size = len ? len : 256u;
            vb->fvf = fvf;
            vb->bits_va = bits;
            vb->refcount = 1;
            if (ppvb) mem_wr32(c->mem, ppvb, obj);
            wwp_ret(c, 7, 0u);
            return true;
        }
        case 31: { // UpdateTexture(this, pSrcTex, pDstTex)
            WWPD3DTexture* src = find_tex(st, wwp_arg(c, 1));
            WWPD3DTexture* dst = find_tex(st, wwp_arg(c, 2));
            if (src && dst && src->bits_va && dst->bits_va) {
                uint32_t sz = src->pitch * src->height;
                uint32_t dsz = dst->pitch * dst->height;
                if (sz > dsz) sz = dsz;
                memcpy(c->mem + dst->bits_va, c->mem + src->bits_va, sz);
            }
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 36: { // CreateOffscreenPlainSurface(this, W, H, Format, Pool, ppSurf, pShared) -> 7 args
            uint32_t w = wwp_arg(c, 1), h = wwp_arg(c, 2), fmt = wwp_arg(c, 3), pps = wwp_arg(c, 5);
            uint32_t obj = d3d9_create_texture_obj(p, st, w, h, fmt);
            WWPD3DTexture* t = find_tex(st, obj);
            if (t) {
                mem_wr32(c->mem, obj, st->vtbl_surf);
                t->surf_obj_va = obj;
            }
            if (pps) mem_wr32(c->mem, pps, obj);
            wwp_ret(c, 7, obj ? 0u : 0x8007000eu);
            return true;
        }
        case 41: st->in_scene = true; wwp_ret(c, 1, 0u); return true; // BeginScene
        case 42: st->in_scene = false; wwp_ret(c, 1, 0u); return true; // EndScene
        case 43: { // Clear(this, Count, pRects, Flags, Color, Z, Stencil) -> 7 args
            uint32_t color = wwp_arg(c, 4) | 0xff000000u;
            st->pending_clear = true;
            st->pending_clear_color = color;
            st->direct_active = false;
            wwp_ret(c, 7, 0u);
            return true;
        }
        case 44: wwp_ret(c, 3, 0u); return true; // SetTransform
        case 47: wwp_ret(c, 2, 0u); return true; // SetViewport
        case 48: { // GetViewport
            uint32_t vp = wwp_arg(c, 1);
            if (vp) {
                mem_wr32(c->mem, vp + 0u, 0u);
                mem_wr32(c->mem, vp + 4u, 0u);
                mem_wr32(c->mem, vp + 8u, st->backbuf_w);
                mem_wr32(c->mem, vp + 12u, st->backbuf_h);
                mem_wr_f32(c->mem, vp + 16u, 0.0f);
                mem_wr_f32(c->mem, vp + 20u, 1.0f);
            }
            wwp_ret(c, 2, 0u);
            return true;
        }
        case 57: { // SetRenderState(this, State, Value) -> 3 args
            uint32_t rs = wwp_arg(c, 1), val = wwp_arg(c, 2);
            if (rs == 15u) st->alpha_test = (val != 0u);   // D3DRS_ALPHATESTENABLE
            if (rs == 24u) st->alpha_ref = val & 0xffu;    // D3DRS_ALPHAREF
            if (rs == 27u) st->alpha_blend = (val != 0u);  // D3DRS_ALPHABLENDENABLE
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 65: { // SetTexture(this, Stage, pTexture) -> 3 args
            uint32_t stage = wwp_arg(c, 1), ptex = wwp_arg(c, 2);
            if (stage < 8u) st->bound_tex_va[stage] = ptex;
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 67: wwp_ret(c, 4, 0u); return true; // SetTextureStageState(this, Stage, Type, Value)
        case 69: wwp_ret(c, 4, 0u); return true; // SetSamplerState(this, Sampler, Type, Value)
        case 81: { // DrawPrimitive(this, PrimType, StartVertex, PrimCount) -> 4 args
            d3d9_draw_quad(p, st, wwp_arg(c, 1), wwp_arg(c, 2), wwp_arg(c, 3));
            wwp_ret(c, 4, 0u);
            return true;
        }
        case 83: { // DrawPrimitiveUP(this, PrimType, PrimCount, pVertexData, Stride) -> 5 args
            wwp_ret(c, 5, 0u);
            return true;
        }
        case 89: st->bound_fvf = wwp_arg(c, 1); wwp_ret(c, 2, 0u); return true; // SetFVF
        case 92: wwp_ret(c, 2, 0u); return true; // SetVertexShader
        case 100: { // SetStreamSource(this, StreamNumber, pStreamData, OffsetInBytes, Stride) -> 5 args
            uint32_t stream = wwp_arg(c, 1);
            if (stream == 0u) {
                st->bound_vb_va = wwp_arg(c, 2);
                st->bound_vb_offset = wwp_arg(c, 3);
                st->bound_vb_stride = wwp_arg(c, 4);
            }
            wwp_ret(c, 5, 0u);
            return true;
        }
        case 107: wwp_ret(c, 2, 0u); return true; // SetPixelShader
        default:
            fprintf(stderr, "[WWP D3D9] Unhandled IDirect3DDevice9::vt[%u]\n", m);
            wwp_ret(c, 1, 0u);
            return true;
        }
    }

    // 3. IDirect3DTexture9 (160..191)
    if (idx >= D3D9_OFF_TEX && idx < D3D9_OFF_SURF) {
        uint32_t m = idx - D3D9_OFF_TEX;
        uint32_t self = wwp_arg(c, 0);
        WWPD3DTexture* t = find_tex(st, self);
        switch (m) {
        case 0: { uint32_t ppv = wwp_arg(c, 2); if (ppv) mem_wr32(c->mem, ppv, self); wwp_ret(c, 3, 0u); return true; }
        case 1: if (t) t->refcount++; wwp_ret(c, 1, t ? (uint32_t)t->refcount : 1u); return true;
        case 2: // Release
            if (t) {
                t->refcount--;
                if (t->refcount <= 0) {
                    if (st->direct_active && st->direct_tex_va == t->bits_va) {
                        st->direct_active = false;
                    }
                    if (t->bits_va) wwp_heap_free(p, t->bits_va);
                    if (t->surf_obj_va && t->surf_obj_va != t->obj_va) wwp_heap_free(p, t->surf_obj_va);
                    wwp_heap_free(p, t->obj_va);
                    t->used = false;
                    wwp_ret(c, 1, 0u);
                    return true;
                }
                wwp_ret(c, 1, (uint32_t)t->refcount);
                return true;
            }
            wwp_ret(c, 1, 0u);
            return true;
        case 17: { // GetLevelDesc(this, Level, pDesc) -> 3 args
            uint32_t pd = wwp_arg(c, 2);
            if (pd && t) {
                memset(c->mem + pd, 0, 32);
                mem_wr32(c->mem, pd + 0u, t->format);
                mem_wr32(c->mem, pd + 4u, 1u); // D3DRTYPE_SURFACE
                mem_wr32(c->mem, pd + 24u, t->width);
                mem_wr32(c->mem, pd + 28u, t->height);
            }
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 18: { // GetSurfaceLevel(this, Level, ppSurfaceLevel) -> 3 args
            uint32_t pps = wwp_arg(c, 2);
            if (t) {
                if (!t->surf_obj_va) {
                    t->surf_obj_va = wwp_heap_alloc(p, 8, true);
                    mem_wr32(c->mem, t->surf_obj_va, st->vtbl_surf);
                    mem_wr32(c->mem, t->surf_obj_va + 4u, (uint32_t)(t - st->textures));
                }
                t->refcount++;
                if (pps) mem_wr32(c->mem, pps, t->surf_obj_va);
            }
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 19: { // LockRect(this, Level, pLockedRect, pRect, Flags) -> 5 args
            uint32_t plr = wwp_arg(c, 2), prect = wwp_arg(c, 3);
            if (plr && t) {
                uint32_t off = 0u;
                if (prect) {
                    int32_t left = (int32_t)mem_rd32(c->mem, prect + 0u);
                    int32_t top  = (int32_t)mem_rd32(c->mem, prect + 4u);
                    if (left > 0 && top >= 0) off = (uint32_t)top * t->pitch + (uint32_t)left * t->bpp;
                }
                mem_wr32(c->mem, plr + 0u, t->pitch);
                mem_wr32(c->mem, plr + 4u, t->bits_va + off);
            }
            wwp_ret(c, 5, 0u);
            return true;
        }
        case 20: // UnlockRect(this, Level) -> 2 args
            wwp_ret(c, 2, 0u);
            return true;
        default:
            wwp_ret(c, 1, 0u);
            return true;
        }
    }

    // 4. IDirect3DSurface9 (192..223)
    if (idx >= D3D9_OFF_SURF && idx < D3D9_OFF_VB) {
        uint32_t m = idx - D3D9_OFF_SURF;
        uint32_t self = wwp_arg(c, 0);
        WWPD3DTexture* t = find_tex(st, self);
        switch (m) {
        case 1: if (t) t->refcount++; wwp_ret(c, 1, t ? (uint32_t)t->refcount : 1u); return true;
        case 2: // Release
            if (t) {
                t->refcount--;
                if (t->refcount <= 0) {
                    if (st->direct_active && st->direct_tex_va == t->bits_va) {
                        st->direct_active = false;
                    }
                    if (t->bits_va) wwp_heap_free(p, t->bits_va);
                    if (t->surf_obj_va && t->surf_obj_va != t->obj_va) wwp_heap_free(p, t->surf_obj_va);
                    wwp_heap_free(p, t->obj_va);
                    t->used = false;
                }
            }
            wwp_ret(c, 1, 0u);
            return true;
        case 12: { // GetDesc(this, pDesc) -> 2 args
            uint32_t pd = wwp_arg(c, 1);
            if (pd && t) {
                memset(c->mem + pd, 0, 32);
                mem_wr32(c->mem, pd + 0u, t->format);
                mem_wr32(c->mem, pd + 4u, 1u);
                mem_wr32(c->mem, pd + 24u, t->width);
                mem_wr32(c->mem, pd + 28u, t->height);
            }
            wwp_ret(c, 2, 0u);
            return true;
        }
        case 13: { // LockRect(this, pLockedRect, pRect, Flags) -> 4 args
            uint32_t plr = wwp_arg(c, 1), prect = wwp_arg(c, 2);
            if (plr && t) {
                uint32_t off = 0u;
                if (prect) {
                    int32_t left = (int32_t)mem_rd32(c->mem, prect + 0u);
                    int32_t top  = (int32_t)mem_rd32(c->mem, prect + 4u);
                    if (left >= 0 && top >= 0) off = (uint32_t)top * t->pitch + (uint32_t)left * t->bpp;
                }
                mem_wr32(c->mem, plr + 0u, t->pitch);
                mem_wr32(c->mem, plr + 4u, t->bits_va + off);
            }
            wwp_ret(c, 4, 0u);
            return true;
        }
        case 14: wwp_ret(c, 1, 0u); return true; // UnlockRect(this)
        default: wwp_ret(c, 1, 0u); return true;
        }
    }

    // 5. IDirect3DVertexBuffer9 (224..255)
    if (idx >= D3D9_OFF_VB && idx < D3D9_OFF_FX) {
        uint32_t m = idx - D3D9_OFF_VB;
        uint32_t self = wwp_arg(c, 0);
        WWPD3DVertexBuffer* vb = find_vb(st, self);
        switch (m) {
        case 1: if (vb) vb->refcount++; wwp_ret(c, 1, vb ? (uint32_t)vb->refcount : 1u); return true;
        case 2: // Release
            if (vb) {
                vb->refcount--;
                if (vb->refcount <= 0) {
                    if (vb->bits_va) wwp_heap_free(p, vb->bits_va);
                    wwp_heap_free(p, vb->obj_va);
                    vb->used = false;
                }
            }
            wwp_ret(c, 1, 0u);
            return true;
        case 11: { // Lock(this, OffsetToLock, SizeToLock, ppbData, Flags) -> 5 args
            uint32_t off = wwp_arg(c, 1), ppb = wwp_arg(c, 3);
            if (ppb && vb) mem_wr32(c->mem, ppb, vb->bits_va + off);
            wwp_ret(c, 5, 0u);
            return true;
        }
        case 12: wwp_ret(c, 1, 0u); return true; // Unlock(this)
        default: wwp_ret(c, 1, 0u); return true;
        }
    }

    // 6. ID3DXEffect (256..383) — Fade.fx
    if (idx >= D3D9_OFF_FX) {
        uint32_t m = idx - D3D9_OFF_FX;
        switch (m) {
        case 0: { uint32_t ppv = wwp_arg(c, 2); if (ppv) mem_wr32(c->mem, ppv, wwp_arg(c, 0)); wwp_ret(c, 3, 0u); return true; }
        case 1: wwp_ret(c, 1, 2u); return true; // AddRef
        case 2: wwp_ret(c, 1, 1u); return true; // Release
        case 9: { // GetParameterByName(this, hParent, pName) -> 3 args
            uint32_t nva = wwp_arg(c, 2);
            const char* nm = nva ? (const char*)(c->mem + nva) : "";
            uint32_t h = 1u;
            if (!strcasecmp(nm, "FadeColor")) h = 1u;
            else if (!strcasecmp(nm, "FadeAmount")) h = 2u;
            else if (!strcasecmp(nm, "GameTexture")) h = 3u;
            wwp_ret(c, 3, h);
            return true;
        }
        case 30: { // SetFloat(this, hParameter, f) -> 3 args
            uint32_t h = wwp_arg(c, 1);
            float f = 0.0f;
            uint32_t bits = wwp_arg(c, 2);
            memcpy(&f, &bits, 4);
            if (h == 2u) st->fade_amount = f;
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 32: { // SetFloatArray(this, hParameter, pf, Count) -> 4 args
            uint32_t h = wwp_arg(c, 1), pf = wwp_arg(c, 2), cnt = wwp_arg(c, 3);
            if (h == 1u && pf) {
                for (uint32_t i = 0; i < cnt && i < 4u; i++) {
                    st->fade_color[i] = mem_rd_f32(c->mem, pf + i * 4u);
                }
            }
            wwp_ret(c, 4, 0u);
            return true;
        }
        case 34: { // SetVector(this, hParameter, pVector) -> 3 args
            uint32_t h = wwp_arg(c, 1), pv = wwp_arg(c, 2);
            if (h == 1u && pv) {
                for (uint32_t i = 0; i < 4u; i++) st->fade_color[i] = mem_rd_f32(c->mem, pv + i * 4u);
            }
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 52: { // SetTexture(this, hParameter, pTexture) -> 3 args
            st->fx_tex_va = wwp_arg(c, 2);
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 58: wwp_ret(c, 2, 0u); return true; // SetTechnique(this, hTech)
        case 63: { // Begin(this, pPasses, Flags) -> 3 args
            uint32_t pp = wwp_arg(c, 1);
            if (pp) mem_wr32(c->mem, pp, 1u);
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 64: st->fx_in_pass = true; wwp_ret(c, 2, 0u); return true;  // BeginPass(this, Pass)
        case 65: wwp_ret(c, 1, 0u); return true;                         // CommitChanges(this)
        case 66: st->fx_in_pass = false; wwp_ret(c, 1, 0u); return true; // EndPass(this)
        case 67: st->fx_in_pass = false; wwp_ret(c, 1, 0u); return true; // End(this)
        case 68: wwp_ret(c, 1, 0u); return true;                         // OnLostDevice(this)
        case 69: wwp_ret(c, 1, 0u); return true;                         // OnResetDevice(this)
        default:
            fprintf(stderr, "[WWP D3D9] Unhandled ID3DXEffect::vt[%u]\n", m);
            wwp_ret(c, 1, 0u);
            return true;
        }
    }
    return false;
}
