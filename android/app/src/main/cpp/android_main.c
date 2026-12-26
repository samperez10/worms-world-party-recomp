#define _GNU_SOURCE
#include "wwp_runtime.h"
#include "wwp_images.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "WWPRecomp", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "WWPRecomp", __VA_ARGS__)

typedef enum {
    EV_MOUSE_MOVE = 1,
    EV_MOUSE_BTN  = 2,
    EV_MOUSE_DBL  = 3,
    EV_MOUSE_WHEEL = 4,
    EV_KEY        = 5,
    EV_CHAR       = 6,
    EV_SET_RES    = 7,
    EV_QUIT       = 8,
    EV_QUIT_MATCH = 9,
    EV_CAMERA_PAN = 10,
    EV_CAMERA_REFOCUS = 11,
} WWPEventKind;

typedef struct {
    WWPEventKind kind;
    int32_t a, b, c;
    bool down;
} WWPInputEvent;

#define WWP_EV_QUEUE_CAP 256

typedef struct {
    bool running;
    bool paused;
    bool quit_requested;
    bool aspect_fill;
    bool linear_filter;
    bool muted;
    bool hide_cursor;
    int32_t pending_res_w;
    int32_t pending_res_h;

    char save_dir[512];
    char last_error[384];
    jobject asset_mgr_global;
    AAssetManager* asset_mgr;
    JavaVM* jvm;
    jobject activity_global;
    jmethodID mid_on_mm_vis;
    JNIEnv* game_env;
    bool last_notified_mm;
    int64_t last_present_ns;
    uint32_t idle_spins;
    int wake_fd;
    volatile bool lan_active;

    uint8_t* arena;
    WWPProcess proc;
    jmp_buf exit_jb;

    // Input event queue (UI thread -> game thread)
    pthread_mutex_t ev_lock;
    WWPInputEvent ev_q[WWP_EV_QUEUE_CAP];
    uint32_t ev_head, ev_tail, ev_count;
    bool presented_since_idle;

    // Zero-copy triple-buffered framebuffer + event-driven condvar (game thread -> render thread)
    pthread_mutex_t fb_lock;
    pthread_cond_t render_cond;
    uint32_t* fb_back;
    uint32_t* fb_front;
    uint32_t* fb_upload;
    size_t fb_back_cap;
    size_t fb_front_cap;
    size_t fb_upload_cap;
    uint32_t fb_w, fb_h;
    uint32_t tex_src_w, tex_src_h;
    float fade_amount, fade_r, fade_g, fade_b;
    uint64_t fb_seq;
    uint64_t gl_uploaded_seq;
    bool render_dirty;
    bool in_match;
    bool match_gameplay_started;
    bool ime_visible;
    bool on_main_menu;
    bool wp_open;
    bool esc_menu_open;
    uint32_t esc_state;
    int32_t esc_x, esc_y, esc_w, esc_h;
    bool can_switch_worm;
    bool targeting_mode;
    int32_t wp_slide_t;
    int32_t wp_src_x, wp_src_y, wp_src_w, wp_src_h;
    int32_t wp_dst_x, wp_dst_y, wp_dst_w, wp_dst_h;
    int32_t wp_vis_src_x, wp_vis_src_y, wp_vis_src_w, wp_vis_src_h;
    bool wp_magnified;
    int32_t logo_x, logo_y, logo_w, logo_h;

    // EGL / GLES2 surface (owned solely by render thread)
    pthread_mutex_t surf_lock;
    ANativeWindow* pending_win;
    bool win_changed;
    bool win_destroyed;
    int32_t surf_w, surf_h;
    int32_t vp_x, vp_y, vp_w, vp_h;

    pthread_t game_thread;
    pthread_t render_thread;
    bool game_thread_started;
    bool render_thread_started;
} WWPAndroidSession;

static WWPAndroidSession* g_sess = NULL;
static pthread_mutex_t g_sess_lock = PTHREAD_MUTEX_INITIALIZER;

static void signal_render(WWPAndroidSession* s, bool mark_dirty) {
    pthread_mutex_lock(&s->fb_lock);
    if (mark_dirty) s->render_dirty = true;
    pthread_cond_signal(&s->render_cond);
    pthread_mutex_unlock(&s->fb_lock);
}

static void wake_game_thread(WWPAndroidSession* s) {
    if (s && s->wake_fd >= 0) {
        uint64_t one = 1ull;
        (void)write(s->wake_fd, &one, sizeof(one));
    }
}

static void drain_wake_fd(WWPAndroidSession* s) {
    if (s && s->wake_fd >= 0) {
        uint64_t val = 0ull;
        while (read(s->wake_fd, &val, sizeof(val)) > 0) {}
    }
}

void recomp_unimplemented(CpuContext* ctx, uint32_t va, const char* message) {
    uint32_t ret = (ctx->esp >= 0x00010000u && ctx->esp <= WWP_ARENA_SIZE - 4u)
                   ? mem_rd32(ctx->mem, ctx->esp) : 0u;
    uint32_t bt[3] = {0u, 0u, 0u};
    uint32_t bp = ctx->ebp;
    for (int i = 0; i < 3; i++) {
        if (bp < 0x00010000u || bp > WWP_ARENA_SIZE - 8u || (bp & 3u) != 0u) break;
        bt[i] = mem_rd32(ctx->mem, bp + 4u);
        uint32_t next_bp = mem_rd32(ctx->mem, bp);
        if (next_bp <= bp) break;
        bp = next_bp;
    }
    LOGE("UNIMPLEMENTED mod=%u va=0x%08x esp=0x%08x ret=0x%08x bt=0x%08x,0x%08x,0x%08x: %s",
         ctx->module_id, va, ctx->esp, ret, bt[0], bt[1], bt[2], message ? message : "(null)");
    if (ctx->module_id == 0u) {
        WWPProcess* p = (WWPProcess*)ctx;
        WWPAndroidSession* s = (WWPAndroidSession*)p->host_userdata;
        if (s) {
            snprintf(s->last_error, sizeof(s->last_error),
                     "Unimplemented at 0x%08x (ret=0x%08x bt=0x%08x,0x%08x,0x%08x): %s",
                     va, ret, bt[0], bt[1], bt[2], message ? message : "unknown");
            s->quit_requested = true;
            signal_render(s, true);
            longjmp(s->exit_jb, 1);
        }
    }
    _exit(2);
}

void recomp_cpuid(CpuContext* ctx) {
    uint32_t leaf = ctx->eax;
    ctx->eax = ctx->ebx = ctx->ecx = ctx->edx = 0;
    if (leaf == 0) {
        ctx->eax = 1;
        ctx->ebx = 0x756e6547;
        ctx->edx = 0x49656e69;
        ctx->ecx = 0x6c65746e;
    } else if (leaf == 1) {
        ctx->eax = 0x000006f6;
        ctx->edx = (1u << 0) | (1u << 15) | (1u << 23) | (1u << 25) | (1u << 26);
    }
}

static void push_event(WWPAndroidSession* s, WWPInputEvent ev) {
    pthread_mutex_lock(&s->ev_lock);
    if (s->ev_count < WWP_EV_QUEUE_CAP) {
        s->ev_q[s->ev_tail] = ev;
        s->ev_tail = (s->ev_tail + 1u) % WWP_EV_QUEUE_CAP;
        s->ev_count++;
    }
    pthread_mutex_unlock(&s->ev_lock);
    wake_game_thread(s);
}

static uint32_t drain_events(WWPAndroidSession* s) {
    WWPInputEvent local[64];
    uint32_t n = 0;
    pthread_mutex_lock(&s->ev_lock);
    while (s->ev_count > 0 && n < 64) {
        local[n++] = s->ev_q[s->ev_head];
        s->ev_head = (s->ev_head + 1u) % WWP_EV_QUEUE_CAP;
        s->ev_count--;
    }
    pthread_mutex_unlock(&s->ev_lock);

    for (uint32_t i = 0; i < n; i++) {
        WWPInputEvent* e = &local[i];
        switch (e->kind) {
            case EV_MOUSE_MOVE:
                wwp_inject_mouse_move(&s->proc, e->a, e->b);
                break;
            case EV_MOUSE_BTN:
                wwp_inject_mouse_button(&s->proc, e->c, e->down, e->a, e->b);
                break;
            case EV_MOUSE_DBL:
                wwp_inject_mouse_dblclk(&s->proc, e->c, e->a, e->b);
                break;
            case EV_MOUSE_WHEEL:
                wwp_inject_mouse_wheel(&s->proc, e->c, e->a, e->b);
                break;
            case EV_KEY:
                wwp_inject_key(&s->proc, (uint32_t)e->a, e->down);
                break;
            case EV_CHAR:
                wwp_inject_char(&s->proc, (uint32_t)e->a);
                break;
            case EV_SET_RES:
                wwp_set_resolution(&s->proc, (uint32_t)e->a, (uint32_t)e->b);
                break;
            case EV_QUIT:
                s->proc.quit_posted = true;
                longjmp(s->exit_jb, 1);
                break;
            case EV_QUIT_MATCH:
                wwp_ui_quit_match_to_menu(&s->proc);
                break;
            case EV_CAMERA_PAN:
                wwp_ui_pan_camera(&s->proc, e->a, e->b);
                break;
            case EV_CAMERA_REFOCUS:
                wwp_ui_refocus_camera(&s->proc);
                break;
        }
    }
    return n;
}

static bool detect_in_match(WWPAndroidSession* s, WWPProcess* p,
                            const uint32_t* rgba, uint32_t w, uint32_t h,
                            float fade_amount) {
    if (!wwp_is_in_match(p)) {
        s->match_gameplay_started = false;
        return false;
    }
    // Once live gameplay is visible, stay latched for the whole match session so
    // panning into dark sky, map borders, night themes, or caverns NEVER hides the HUD!
    if (s->match_gameplay_started) return true;
    if (!wwp_ui_is_match_ready(p)) return false;
    // Wait until Fade.fx finishes fading in from black and at least 2% of pixels are lit
    // (a 20% threshold previously blocked dark Space/Night/Cavern & Multiplayer Mission maps).
    if (fade_amount > 0.90f) return false;
    if (rgba && w > 0 && h > 0) {
        uint32_t total = w * h;
        uint32_t step = total > 2048u ? (total / 2048u) : 1u;
        uint32_t sampled = 0, lit = 0;
        for (uint32_t i = 0; i < total; i += step) {
            sampled++;
            if ((rgba[i] & 0x00fcfcfcu) != 0u) lit++;
        }
        if (sampled > 0 && (lit * 100u) < (sampled * 2u)) return false;
    }
    s->match_gameplay_started = true;
    return true;
}

static int64_t now_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static bool detect_main_menu_logo(WWPProcess* p, bool in_match,
                                  int32_t* lx, int32_t* ly, int32_t* lw, int32_t* lh) {
    if (in_match) return false;
    // Hide credits & ANDROID stamp on the exact first frame Fade.fx begins fading out!
    if (wwp_d3d9_get_fade_amount(p) > 0.02f) return false;
    uint32_t mm_parent = 0u;
    int mm_parent_idx = -1;
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        WWPWindow* w = &p->windows[i];
        if (w->used && w->visible && w->ctrl_id == 1753u && w->w >= 200 && w->h >= 70) {
            *lx = w->x; *ly = w->y; *lw = w->w; *lh = w->h;
            mm_parent = w->parent;
            break;
        }
    }
    if (!mm_parent) return false;
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        if (p->windows[i].used && p->windows[i].hwnd == mm_parent) {
            mm_parent_idx = i;
            break;
        }
    }
    // If a popup/sub-dialog (e.g. Quit X confirm dialog) is visible on top of Main Menu, hide immediately
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        WWPWindow* w = &p->windows[i];
        if (w->used && w->visible && w->is_dialog && w->hwnd != mm_parent && i > mm_parent_idx) {
            return false;
        }
    }
    return true;
}

static void on_game_present_ex(WWPProcess* p, const uint32_t* rgba,
                               uint32_t src_w, uint32_t src_h, uint32_t disp_w, uint32_t disp_h,
                               float fade_amount, float fade_r, float fade_g, float fade_b) {
    WWPAndroidSession* s = (WWPAndroidSession*)p->host_userdata;
    if (!s || !rgba || src_w == 0 || src_h == 0) return;

    s->last_present_ns = now_monotonic_ns();
    s->presented_since_idle = true;
    s->idle_spins = 0;

    // Skip framebuffer memcpy & GL upload while minimized (background LAN keep-alive)
    if (s->paused) return;

    size_t bytes = (size_t)src_w * (size_t)src_h * sizeof(uint32_t);
    if (bytes > s->fb_back_cap) {
        free(s->fb_back);
        s->fb_back = (uint32_t*)malloc(bytes);
        s->fb_back_cap = s->fb_back ? bytes : 0;
    }
    if (!s->fb_back) return;
    memcpy(s->fb_back, rgba, bytes);

    bool in_match_now = detect_in_match(s, p, rgba, src_w, src_h, fade_amount);
    int32_t lx = 0, ly = 0, lw = 0, lh = 0;
    bool on_mm = detect_main_menu_logo(p, in_match_now, &lx, &ly, &lw, &lh);
    WWPWeaponPanelInfo wpi;
    bool wp_open_now = in_match_now && wwp_ui_get_weapon_panel_info(p, &wpi);
    int32_t ex = 0, ey = 0, ew = 0, eh = 0;
    uint32_t estate = 0;
    bool esc_open_now = in_match_now && wwp_ui_get_esc_menu_rect(p, &ex, &ey, &ew, &eh, &estate);
    bool can_switch_now = in_match_now && wwp_ui_can_switch_worm(p);
    bool targeting_now = in_match_now && wwp_ui_is_targeting_mode(p);

    pthread_mutex_lock(&s->fb_lock);
    uint32_t* tmp = s->fb_front;
    size_t tmp_cap = s->fb_front_cap;
    s->fb_front = s->fb_back;
    s->fb_front_cap = s->fb_back_cap;
    s->fb_back = tmp;
    s->fb_back_cap = tmp_cap;
    s->fb_w = disp_w ? disp_w : src_w;
    s->fb_h = disp_h ? disp_h : src_h;
    s->tex_src_w = src_w;
    s->tex_src_h = src_h;
    s->fade_amount = fade_amount;
    s->fade_r = fade_r;
    s->fade_g = fade_g;
    s->fade_b = fade_b;
    s->fb_seq++;
    s->render_dirty = true;
    s->in_match = in_match_now;
    s->ime_visible = p->ime_visible;
    s->on_main_menu = on_mm;
    s->wp_open = wp_open_now;
    s->esc_menu_open = esc_open_now;
    s->esc_state = esc_open_now ? estate : 0u;
    s->esc_x = ex; s->esc_y = ey; s->esc_w = ew; s->esc_h = eh;
    s->can_switch_worm = can_switch_now;
    s->targeting_mode = targeting_now;
    if (wp_open_now) {
        s->wp_slide_t = wpi.slide_t;
        s->wp_src_x = wpi.panel_x;
        s->wp_src_y = wpi.panel_y;
        s->wp_src_w = wpi.panel_w;
        s->wp_src_h = wpi.panel_h;
    } else {
        s->wp_slide_t = 0;
        s->wp_src_w = 0;
        s->wp_src_h = 0;
    }
    if (on_mm) {
        s->logo_x = lx; s->logo_y = ly; s->logo_w = lw; s->logo_h = lh;
    }
    pthread_cond_signal(&s->render_cond);
    pthread_mutex_unlock(&s->fb_lock);

    // Push Main Menu visibility transitions directly to MainActivity on the exact frame (zero 60ms poll lag!)
    if (on_mm != s->last_notified_mm) {
        s->last_notified_mm = on_mm;
        if (s->game_env && s->activity_global && s->mid_on_mm_vis) {
            (*s->game_env)->CallVoidMethod(s->game_env, s->activity_global, s->mid_on_mm_vis,
                                           on_mm ? JNI_TRUE : JNI_FALSE);
            if ((*s->game_env)->ExceptionCheck(s->game_env)) {
                (*s->game_env)->ExceptionClear(s->game_env);
            }
        }
    }
}

static void on_game_present(WWPProcess* p, const uint32_t* rgba, uint32_t w, uint32_t h) {
    on_game_present_ex(p, rgba, w, h, w, h, 0.0f, 0.0f, 0.0f, 0.0f);
}

static void on_game_ime(WWPProcess* p, bool show, const char* text) {
    (void)text;
    WWPAndroidSession* s = (WWPAndroidSession*)p->host_userdata;
    if (!s) return;
    pthread_mutex_lock(&s->fb_lock);
    s->ime_visible = show;
    pthread_mutex_unlock(&s->fb_lock);
}

static void on_game_idle(WWPProcess* p) {
    WWPAndroidSession* s = (WWPAndroidSession*)p->host_userdata;
    if (!s) return;
    p->audio_muted = s->muted;
    p->hide_cursor = s->hide_cursor;
    bool lan_active = wwp_net_has_active_tcp(p);
    s->lan_active = lan_active;
    p->audio_paused = s->paused;
    uint32_t handled = drain_events(s);
    if (s->quit_requested) {
        p->quit_posted = true;
        longjmp(s->exit_jb, 1);
    }

    if (s->paused && !s->quit_requested) {
        p->audio_paused = true;
        if (lan_active) {
            // Active Wi-Fi LAN session minimized: keep w2.exe's message loop and TCP
            // keepalives/lockstep running smoothly (audio muted, GL copy skipped).
            wwp_net_wait_us(p, s->wake_fd, 4000u);
            drain_wake_fd(s);
            drain_events(s);
            return;
        }
        int64_t t0 = now_monotonic_ns();
        while (s->paused && !s->quit_requested) {
            wwp_net_wait_us(p, s->wake_fd, 50000u);
            drain_wake_fd(s);
            drain_events(s);
            if (wwp_net_has_active_tcp(p)) break;
        }
        int64_t t1 = now_monotonic_ns();
        if (t1 > t0) p->paused_us += (uint64_t)((t1 - t0) / 1000LL);
    }
    p->audio_paused = s->paused;

    if (handled == 0) {
        uint32_t max_wait = lan_active ? 1500u : 6000u;
        uint32_t wait_us = 0u;
        if (p->sleep_hint_ms > 0u) {
            uint32_t hint_us = p->sleep_hint_ms * 1000u;
            wait_us = hint_us < max_wait ? hint_us : max_wait;
        } else if (s->presented_since_idle) {
            s->presented_since_idle = false;
            s->idle_spins = 0;
            // Presentation-paced 60 FPS frame deadline woken instantly by ppoll(sockets + eventfd)
            int64_t elapsed_us = (now_monotonic_ns() - s->last_present_ns) / 1000LL;
            int64_t budget_us = s->in_match ? 12000LL : 14500LL;
            if (elapsed_us < budget_us) {
                int64_t rem = budget_us - elapsed_us;
                if (rem > (int64_t)max_wait) rem = (int64_t)max_wait;
                if (rem >= 200LL) wait_us = (uint32_t)rem;
            }
        } else {
            // Never stall while dialogs / frontend pages are loading (zero X Quit / navigation lag!)
            s->idle_spins++;
            if (s->idle_spins > 64u) {
                wait_us = lan_active ? 1000u : (s->in_match ? 1000u : 2000u);
            } else if (s->idle_spins > 16u) {
                wait_us = 400u;
            }
        }
        if (wait_us > 0u) {
            if (wwp_net_wait_us(p, s->wake_fd, wait_us)) {
                drain_wake_fd(s);
                drain_events(s);
            }
        }
    } else {
        s->idle_spins = 0;
    }
}

static bool load_asset_into(AAssetManager* mgr, const char* path, uint8_t* dst, size_t max_bytes, size_t* out_read) {
    AAsset* a = AAssetManager_open(mgr, path, AASSET_MODE_STREAMING);
    if (!a) return false;
    size_t got = 0;
    while (got < max_bytes) {
        int r = AAsset_read(a, dst + got, max_bytes - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    AAsset_close(a);
    if (out_read) *out_read = got;
    return got > 0;
}

static void* game_thread_fn(void* arg) {
    WWPAndroidSession* s = (WWPAndroidSession*)arg;
    (void)setpriority(PRIO_PROCESS, 0, -4);
    LOGI("Game thread starting (save_dir=%s)", s->save_dir);
    bool attached_jni = false;
    if (s->jvm && (*s->jvm)->AttachCurrentThread(s->jvm, &s->game_env, NULL) == JNI_OK) {
        attached_jni = true;
    }

    s->arena = (uint8_t*)mmap(NULL, WWP_ARENA_SIZE, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (s->arena == MAP_FAILED) {
        s->arena = NULL;
        snprintf(s->last_error, sizeof(s->last_error), "Failed to allocate guest memory arena");
        s->quit_requested = true;
        signal_render(s, true);
        return NULL;
    }

    size_t got = 0;
    if (!load_asset_into(s->asset_mgr, "wwp/exe/image.bin",
                         s->arena + WWP_EXE_IMAGE_BASE, WWP_EXE_IMAGE_SIZE, &got) ||
        got != WWP_EXE_IMAGE_SIZE) {
        snprintf(s->last_error, sizeof(s->last_error),
                 "Missing or truncated wwp/exe/image.bin (%zu/%u)", got, (unsigned)WWP_EXE_IMAGE_SIZE);
        s->quit_requested = true;
        signal_render(s, true);
        return NULL;
    }

    wwp_process_init(&s->proc, s->arena, NULL, s->save_dir);
    wwp_vfs_set_android_assets(&s->proc, s->asset_mgr, "wwp");
    wwp_vfs_seed_defaults(&s->proc);

    // Load lifted Landgen.exe image for in-process map/preview/thumbnail generation
    uint8_t* lg_buf = (uint8_t*)calloc(1, WWP_LANDGEN_IMAGE_SIZE);
    size_t lg_got = 0;
    if (lg_buf && load_asset_into(s->asset_mgr, "wwp/landgen/image.bin",
                                  lg_buf, WWP_LANDGEN_IMAGE_SIZE, &lg_got)) {
        wwp_set_landgen_image(&s->proc, lg_buf, (uint32_t)lg_got);
        LOGI("Loaded Landgen.exe image (%zu bytes)", lg_got);
    } else {
        LOGE("WARNING: Missing wwp/landgen/image.bin!");
    }
    free(lg_buf);

    s->proc.audio_muted = s->muted;
    s->proc.hide_cursor = s->hide_cursor;
    s->proc.host_userdata = s;
    s->proc.on_present = on_game_present;
    s->proc.on_present_ex = on_game_present_ex;
    s->proc.on_idle = on_game_idle;
    s->proc.on_ime_request = on_game_ime;
    s->proc.exit_jump = &s->exit_jb;

    if (setjmp(s->exit_jb) == 0) {
        push32(&s->proc.cpu, 0u);
        recomp_dispatch(&s->proc.cpu, WWP_EXE_ENTRY);
    }

    LOGI("Game thread exiting cleanly (presents=%llu, landgen_runs=%u)",
         (unsigned long long)s->proc.present_count, s->proc.landgen_runs);
    wwp_process_destroy(&s->proc);
    munmap(s->arena, WWP_ARENA_SIZE);
    s->arena = NULL;
    s->quit_requested = true;
    if (attached_jni && s->jvm) {
        s->game_env = NULL;
        (*s->jvm)->DetachCurrentThread(s->jvm);
    }
    signal_render(s, true);
    return NULL;
}

// ---------------- Event-Driven Zero-Copy GLES2 Presenter Thread ----------------
static const char* kVertSrc =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char* kFragSrc =
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_fade_amount;\n"
    "uniform vec3 u_fade_color;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  vec4 c = texture2D(u_tex, v_uv);\n"
    "  vec3 rgb = mix(vec3(c.b, c.g, c.r), u_fade_color, u_fade_amount);\n"
    "  gl_FragColor = vec4(rgb, 1.0);\n"
    "}\n";

// Edge-directed pixel-art upscaler (Scale2x/EPX-style diagonal smoothing + razor-sharp grid & fonts)
static const char* kSharpFragSrc =
    "precision highp float;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec2 u_tex_size;\n"
    "uniform vec2 u_scale;\n"
    "uniform vec4 u_uv_bounds;\n"
    "varying vec2 v_uv;\n"
    "vec3 sample_px(vec2 p) {\n"
    "  vec2 uv = clamp((p + 0.5) / u_tex_size, u_uv_bounds.xy, u_uv_bounds.zw);\n"
    "  vec4 c = texture2D(u_tex, uv);\n"
    "  return vec3(c.b, c.g, c.r);\n"
    "}\n"
    "bool col_eq(vec3 a, vec3 b) {\n"
    "  vec3 d = abs(a - b);\n"
    "  return (d.r + d.g + d.b) < 0.085;\n"
    "}\n"
    "void main() {\n"
    "  vec2 tc = v_uv * u_tex_size;\n"
    "  vec2 p = floor(tc);\n"
    "  vec2 f = tc - p;\n"
    "  vec3 C = sample_px(p);\n"
    "  vec3 N = sample_px(p + vec2( 0.0, -1.0));\n"
    "  vec3 S = sample_px(p + vec2( 0.0,  1.0));\n"
    "  vec3 W = sample_px(p + vec2(-1.0,  0.0));\n"
    "  vec3 E = sample_px(p + vec2( 1.0,  0.0));\n"
    "  vec3 out_c = C;\n"
    "  if (!col_eq(N, S) && !col_eq(W, E)) {\n"
    "    float aa = clamp(0.65 / max(u_scale.x, 1.0), 0.06, 0.22);\n"
    "    if (f.x < 0.5 && f.y < 0.5 && col_eq(N, W)) {\n"
    "      float d = f.x + f.y;\n"
    "      float w = smoothstep(0.5 + aa, 0.5 - aa, d);\n"
    "      out_c = mix(C, 0.5 * (N + W), w);\n"
    "    } else if (f.x >= 0.5 && f.y < 0.5 && col_eq(N, E)) {\n"
    "      float d = (1.0 - f.x) + f.y;\n"
    "      float w = smoothstep(0.5 + aa, 0.5 - aa, d);\n"
    "      out_c = mix(C, 0.5 * (N + E), w);\n"
    "    } else if (f.x < 0.5 && f.y >= 0.5 && col_eq(S, W)) {\n"
    "      float d = f.x + (1.0 - f.y);\n"
    "      float w = smoothstep(0.5 + aa, 0.5 - aa, d);\n"
    "      out_c = mix(C, 0.5 * (S + W), w);\n"
    "    } else if (f.x >= 0.5 && f.y >= 0.5 && col_eq(S, E)) {\n"
    "      float d = (1.0 - f.x) + (1.0 - f.y);\n"
    "      float w = smoothstep(0.5 + aa, 0.5 - aa, d);\n"
    "      out_c = mix(C, 0.5 * (S + E), w);\n"
    "    }\n"
    "  }\n"
    "  gl_FragColor = vec4(out_c, 1.0);\n"
    "}\n";

static const char* kSolidFragSrc =
    "precision mediump float;\n"
    "uniform vec4 u_color;\n"
    "void main() {\n"
    "  gl_FragColor = u_color;\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    return sh;
}

static void* render_thread_fn(void* arg) {
    WWPAndroidSession* s = (WWPAndroidSession*)arg;
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLConfig cfg = NULL;
    GLuint prog = 0, wp_prog = 0, solid_prog = 0, tex = 0;
    GLint loc_fade_amount = -1, loc_fade_color = -1;
    GLint loc_wp_tex_size = -1, loc_wp_scale = -1, loc_wp_bounds = -1, loc_solid_color = -1;
    uint32_t tex_w = 0, tex_h = 0;

    while (!s->quit_requested) {
        ANativeWindow* new_win = NULL;
        bool need_rebind = false;
        bool need_destroy = false;

        pthread_mutex_lock(&s->surf_lock);
        if (s->win_destroyed) {
            need_destroy = true;
            s->win_destroyed = false;
        }
        if (s->win_changed) {
            new_win = s->pending_win;
            s->pending_win = NULL;
            s->win_changed = false;
            need_rebind = true;
        }
        int32_t sw = s->surf_w, sh = s->surf_h;
        pthread_mutex_unlock(&s->surf_lock);

        if (need_destroy || need_rebind) {
            if (dpy != EGL_NO_DISPLAY) {
                eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                if (surf != EGL_NO_SURFACE) { eglDestroySurface(dpy, surf); surf = EGL_NO_SURFACE; }
            }
        }
        if (need_rebind && new_win) {
            if (dpy == EGL_NO_DISPLAY) {
                dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
                eglInitialize(dpy, NULL, NULL);
                const EGLint attribs[] = {
                    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                    EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                    EGL_NONE
                };
                EGLint ncfg = 0;
                eglChooseConfig(dpy, attribs, &cfg, 1, &ncfg);
                const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
                ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
            }
            surf = eglCreateWindowSurface(dpy, cfg, new_win, NULL);
            ANativeWindow_release(new_win);
            if (surf != EGL_NO_SURFACE && eglMakeCurrent(dpy, surf, surf, ctx)) {
                if (!prog) {
                    GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertSrc);
                    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragSrc);
                    prog = glCreateProgram();
                    glAttachShader(prog, vs);
                    glAttachShader(prog, fs);
                    glBindAttribLocation(prog, 0, "a_pos");
                    glBindAttribLocation(prog, 1, "a_uv");
                    glLinkProgram(prog);
                    glDeleteShader(fs);
                    loc_fade_amount = glGetUniformLocation(prog, "u_fade_amount");
                    loc_fade_color = glGetUniformLocation(prog, "u_fade_color");

                    GLuint sfs = compile_shader(GL_FRAGMENT_SHADER, kSharpFragSrc);
                    wp_prog = glCreateProgram();
                    glAttachShader(wp_prog, vs);
                    glAttachShader(wp_prog, sfs);
                    glBindAttribLocation(wp_prog, 0, "a_pos");
                    glBindAttribLocation(wp_prog, 1, "a_uv");
                    glLinkProgram(wp_prog);
                    glDeleteShader(sfs);
                    loc_wp_tex_size = glGetUniformLocation(wp_prog, "u_tex_size");
                    loc_wp_scale = glGetUniformLocation(wp_prog, "u_scale");
                    loc_wp_bounds = glGetUniformLocation(wp_prog, "u_uv_bounds");

                    GLuint cfs = compile_shader(GL_FRAGMENT_SHADER, kSolidFragSrc);
                    solid_prog = glCreateProgram();
                    glAttachShader(solid_prog, vs);
                    glAttachShader(solid_prog, cfs);
                    glBindAttribLocation(solid_prog, 0, "a_pos");
                    glBindAttribLocation(solid_prog, 1, "a_uv");
                    glLinkProgram(solid_prog);
                    glDeleteShader(cfs);
                    loc_solid_color = glGetUniformLocation(solid_prog, "u_color");

                    glDeleteShader(vs);
                }
                if (!tex) {
                    glGenTextures(1, &tex);
                    glBindTexture(GL_TEXTURE_2D, tex);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                }
                tex_w = tex_h = 0;
                pthread_mutex_lock(&s->fb_lock);
                s->gl_uploaded_seq = 0;
                s->render_dirty = true;
                pthread_mutex_unlock(&s->fb_lock);
            }
        } else if (new_win) {
            ANativeWindow_release(new_win);
        }

        pthread_mutex_lock(&s->fb_lock);
        while (!s->quit_requested && !s->render_dirty && !s->win_changed && !s->win_destroyed) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 80000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&s->render_cond, &s->fb_lock, &ts);
            break;
        }
        if (s->quit_requested) {
            pthread_mutex_unlock(&s->fb_lock);
            break;
        }
        bool has_new_frame = (s->fb_seq != s->gl_uploaded_seq) && (s->fb_front != NULL);
        bool need_reupload = (tex_w == 0 && s->fb_upload != NULL);
        if (surf == EGL_NO_SURFACE || s->paused || !s->render_dirty ||
            s->fb_w == 0 || s->fb_h == 0 || (!has_new_frame && !need_reupload && tex_w == 0)) {
            pthread_mutex_unlock(&s->fb_lock);
            continue;
        }

        uint32_t fw = s->fb_w, fh = s->fb_h;
        uint32_t tw = s->tex_src_w ? s->tex_src_w : fw;
        uint32_t th = s->tex_src_h ? s->tex_src_h : fh;
        float fade_amt = s->fade_amount;
        float fade_r = s->fade_r, fade_g = s->fade_g, fade_b = s->fade_b;
        bool wp_open = s->wp_open;
        int32_t wp_slide_t = s->wp_slide_t;
        int32_t wp_sx = s->wp_src_x, wp_sy = s->wp_src_y;
        int32_t wp_sw = s->wp_src_w, wp_sh = s->wp_src_h;
        uint32_t* upload_buf = NULL;
        if (has_new_frame) {
            uint32_t* tmp = s->fb_upload;
            size_t tmp_cap = s->fb_upload_cap;
            s->fb_upload = s->fb_front;
            s->fb_upload_cap = s->fb_front_cap;
            s->fb_front = tmp;
            s->fb_front_cap = tmp_cap;
            upload_buf = s->fb_upload;
            s->gl_uploaded_seq = s->fb_seq;
        } else if (need_reupload) {
            upload_buf = s->fb_upload;
        }
        s->render_dirty = false;
        pthread_mutex_unlock(&s->fb_lock);

        if (upload_buf) {
            glBindTexture(GL_TEXTURE_2D, tex);
            if (tex_w != tw || tex_h != th) {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)tw, (GLsizei)th, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, upload_buf);
                tex_w = tw;
                tex_h = th;
            } else {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)tw, (GLsizei)th,
                                GL_RGBA, GL_UNSIGNED_BYTE, upload_buf);
            }
        }

        EGLint actual_w = sw, actual_h = sh;
        eglQuerySurface(dpy, surf, EGL_WIDTH, &actual_w);
        eglQuerySurface(dpy, surf, EGL_HEIGHT, &actual_h);
        if (actual_w > 0 && actual_h > 0) { sw = actual_w; sh = actual_h; }
        if (sw <= 0 || sh <= 0) continue;

        glBindTexture(GL_TEXTURE_2D, tex);
        GLint filt = s->linear_filter ? GL_LINEAR : GL_LINEAR; // Native 1280x720 HD looks crispest with linear filtering
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);

        int32_t vx = 0, vy = 0, vw = sw, vh = sh;
        if (!s->aspect_fill) {
            float src_ar = (float)fw / (float)fh;
            float dst_ar = (float)sw / (float)sh;
            if (dst_ar > src_ar) {
                vh = sh;
                vw = (int32_t)((float)sh * src_ar + 0.5f);
                vx = (sw - vw) / 2;
                vy = 0;
            } else {
                vw = sw;
                vh = (int32_t)((float)sw / src_ar + 0.5f);
                vx = 0;
                vy = (sh - vh) / 2;
            }
        }
        pthread_mutex_lock(&s->surf_lock);
        s->vp_x = vx; s->vp_y = vy; s->vp_w = vw; s->vp_h = vh;
        s->surf_w = sw; s->surf_h = sh;
        pthread_mutex_unlock(&s->surf_lock);

        glViewport(0, 0, sw, sh);
        glClearColor(0.04f, 0.05f, 0.08f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glViewport(vx, vy, vw, vh);

        static const GLfloat kPos[] = { -1.f, -1.f,  1.f, -1.f,  -1.f, 1.f,  1.f, 1.f };
        static const GLfloat kUv[]  = {  0.f,  1.f,  1.f,  1.f,   0.f, 0.f,  1.f, 0.f };
        glUseProgram(prog);
        if (loc_fade_amount >= 0) glUniform1f(loc_fade_amount, fade_amt);
        if (loc_fade_color >= 0) glUniform3f(loc_fade_color, fade_r, fade_g, fade_b);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kPos);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, kUv);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        // GPU-Magnified Weapon Panel overlay (scales cleanly for easy 1-tap thumb selection)
        bool drew_wp = false;
        int32_t dst_x = 0, dst_y = 0, dst_w = 0, dst_h = 0;
        int32_t vsx = 0, vsy = 0, vsw = 0, vsh = 0;
        if (wp_open && wp_sw >= 64 && wp_sh >= 64 && wp_slide_t > 0 && wp_prog && solid_prog) {
            int32_t x0 = wp_sx < 0 ? 0 : wp_sx;
            int32_t y0 = wp_sy < 0 ? 0 : wp_sy;
            int32_t x1 = (wp_sx + wp_sw > (int32_t)fw) ? (int32_t)fw : (wp_sx + wp_sw);
            int32_t y1 = (wp_sy + wp_sh > (int32_t)fh) ? (int32_t)fh : (wp_sy + wp_sh);
            vsw = x1 - x0;
            vsh = y1 - y0;
            vsx = x0;
            vsy = y0;
            if (vsw >= 16 && vsh >= 16) {
                float avail_h = (float)sh * 0.86f;
                float avail_w = (float)sw * 0.48f;
                float scale = fminf(avail_h / (float)wp_sh, avail_w / (float)wp_sw);
                if (scale < 1.0f) scale = 1.0f;
                if (scale > 3.2f) scale = 3.2f;

                int32_t full_dw = (int32_t)((float)wp_sw * scale + 0.5f);
                int32_t full_dh = (int32_t)((float)wp_sh * scale + 0.5f);
                int32_t right_margin = sw / 72;
                if (right_margin < 12) right_margin = 12;
                if (right_margin > 32) right_margin = 32;

                float slide_frac = (float)wp_slide_t / 65536.0f;
                if (slide_frac < 0.0f) slide_frac = 0.0f;
                if (slide_frac > 1.0f) slide_frac = 1.0f;

                dst_w = (int32_t)((float)vsw * scale + 0.5f);
                dst_h = (int32_t)((float)vsh * scale + 0.5f);
                if (dst_w > full_dw) dst_w = full_dw;
                if (dst_h > full_dh) dst_h = full_dh;

                int32_t margin_now = (int32_t)((float)right_margin * slide_frac + 0.5f);
                int32_t anchor_right = vx + vw;
                if (anchor_right > sw - margin_now) anchor_right = sw - margin_now;
                dst_x = anchor_right - dst_w;
                // Anchor so the magnified Weapon Panel cleanly covers the original bottom-right
                // game panel (zero peeking duplicate "Bazooka" footer underneath!)
                int32_t orig_x = vx + (int32_t)((float)vsx * (float)vw / (float)fw);
                int32_t orig_y = vy + (int32_t)((float)vsy * (float)vh / (float)fh);
                int32_t orig_w = (int32_t)((float)vsw * (float)vw / (float)fw + 1.0f);
                int32_t orig_h = (int32_t)((float)vsh * (float)vh / (float)fh + 1.0f);
                dst_y = (sh - full_dh) / 2;
                int32_t orig_bottom = orig_y + orig_h;
                if (dst_y + full_dh < orig_bottom) {
                    dst_y = orig_bottom - full_dh;
                }
                if (dst_x < 8) dst_x = 8;
                if (dst_y < 8) dst_y = 8;
                if (dst_y + full_dh > sh - 6) dst_y = sh - full_dh - 6;

                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glViewport(0, 0, sw, sh);
                glUseProgram(solid_prog);
                glUniform4f(loc_solid_color, 0.03f, 0.05f, 0.08f, 0.50f * slide_frac);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kPos);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, kUv);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

                // Cleanly mask any sliver of the un-magnified original Weapon Panel behind the scrim
                if (orig_w > 0 && orig_h > 0) {
                    int32_t gl_oy = sh - (orig_y + orig_h + 2);
                    glViewport(orig_x - 2, gl_oy, orig_w + 4, orig_h + 4);
                    glUniform4f(loc_solid_color, 0.04f, 0.06f, 0.10f, 0.94f * slide_frac);
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                }

                int32_t bdr = (int32_t)(scale * 1.4f + 0.5f);
                if (bdr < 2) bdr = 2;
                if (bdr > 5) bdr = 5;
                int32_t gl_by = sh - (dst_y + dst_h + bdr);
                glViewport(dst_x - bdr, gl_by, dst_w + bdr * 2, dst_h + bdr * 2);
                glUniform4f(loc_solid_color, 0.98f, 0.84f, 0.16f, 0.90f * slide_frac);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                glDisable(GL_BLEND);

                float u0 = (float)vsx / (float)fw;
                float v0 = (float)vsy / (float)fh;
                float u1 = (float)(vsx + vsw) / (float)fw;
                float v1 = (float)(vsy + vsh) / (float)fh;
                GLfloat wpUv[] = { u0, v1,  u1, v1,  u0, v0,  u1, v0 };
                int32_t gl_vy = sh - (dst_y + dst_h);
                glViewport(dst_x, gl_vy, dst_w, dst_h);
                glBindTexture(GL_TEXTURE_2D, tex);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glUseProgram(wp_prog);
                glUniform2f(loc_wp_tex_size, (float)tw, (float)th);
                glUniform2f(loc_wp_scale, scale, scale);
                glUniform4f(loc_wp_bounds,
                            ((float)vsx * ((float)tw / (float)fw) + 0.5f) / (float)tw,
                            ((float)vsy * ((float)th / (float)fh) + 0.5f) / (float)th,
                            ((float)(vsx + vsw) * ((float)tw / (float)fw) - 0.5f) / (float)tw,
                            ((float)(vsy + vsh) * ((float)th / (float)fh) - 0.5f) / (float)th);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kPos);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, wpUv);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                drew_wp = true;
            }
        }

        pthread_mutex_lock(&s->surf_lock);
        s->wp_magnified = drew_wp;
        s->wp_dst_x = dst_x; s->wp_dst_y = dst_y; s->wp_dst_w = dst_w; s->wp_dst_h = dst_h;
        s->wp_vis_src_x = vsx; s->wp_vis_src_y = vsy; s->wp_vis_src_w = vsw; s->wp_vis_src_h = vsh;
        pthread_mutex_unlock(&s->surf_lock);

        eglSwapBuffers(dpy, surf);
    }

    if (dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (tex) glDeleteTextures(1, &tex);
        if (prog) glDeleteProgram(prog);
        if (wp_prog) glDeleteProgram(wp_prog);
        if (solid_prog) glDeleteProgram(solid_prog);
        if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
    }
    return NULL;
}

static void destroy_session_locked(JNIEnv* env) {
    WWPAndroidSession* s = g_sess;
    if (!s) return;
    g_sess = NULL;

    s->quit_requested = true;
    s->paused = false;
    WWPInputEvent ev = { .kind = EV_QUIT };
    push_event(s, ev);
    signal_render(s, true);

    if (s->game_thread_started) {
        pthread_join(s->game_thread, NULL);
        s->game_thread_started = false;
    }
    if (s->render_thread_started) {
        pthread_join(s->render_thread, NULL);
        s->render_thread_started = false;
    }
    if (s->pending_win) {
        ANativeWindow_release(s->pending_win);
        s->pending_win = NULL;
    }
    if (s->asset_mgr_global && env) {
        (*env)->DeleteGlobalRef(env, s->asset_mgr_global);
        s->asset_mgr_global = NULL;
    }
    if (s->activity_global && env) {
        (*env)->DeleteGlobalRef(env, s->activity_global);
        s->activity_global = NULL;
    }
    if (s->wake_fd >= 0) {
        close(s->wake_fd);
        s->wake_fd = -1;
    }
    free(s->fb_back);
    free(s->fb_front);
    free(s->fb_upload);
    pthread_cond_destroy(&s->render_cond);
    pthread_mutex_destroy(&s->ev_lock);
    pthread_mutex_destroy(&s->fb_lock);
    pthread_mutex_destroy(&s->surf_lock);
    free(s);
}

// ---------------- JNI Exports ----------------
JNIEXPORT jlong JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeStartGame(
    JNIEnv* env, jobject thiz, jobject jAssetMgr, jstring jSaveDir,
    jobject jSurface, jint surfW, jint surfH,
    jint resW, jint resH, jboolean aspectFill, jboolean linearFilter, jboolean muted, jboolean hideCursor) {
    (void)thiz;
    pthread_mutex_lock(&g_sess_lock);
    if (g_sess && g_sess->quit_requested) {
        destroy_session_locked(env);
    }
    if (g_sess) {
        WWPAndroidSession* s = g_sess;
        if (s->activity_global) (*env)->DeleteGlobalRef(env, s->activity_global);
        s->activity_global = (*env)->NewGlobalRef(env, thiz);
        jclass cls = (*env)->GetObjectClass(env, thiz);
        if (cls) {
            s->mid_on_mm_vis = (*env)->GetMethodID(env, cls, "onMainMenuVisibilityChanged", "(Z)V");
            (*env)->DeleteLocalRef(env, cls);
        }
        s->aspect_fill = aspectFill != JNI_FALSE;
        s->linear_filter = linearFilter != JNI_FALSE;
        s->muted = muted != JNI_FALSE;
        s->hide_cursor = hideCursor != JNI_FALSE;
        s->proc.hide_cursor = s->hide_cursor;
        s->paused = false;
        pthread_mutex_lock(&s->surf_lock);
        if (s->pending_win) ANativeWindow_release(s->pending_win);
        s->pending_win = jSurface ? ANativeWindow_fromSurface(env, jSurface) : NULL;
        s->win_changed = true;
        s->surf_w = surfW; s->surf_h = surfH;
        pthread_mutex_unlock(&s->surf_lock);
        signal_render(s, true);
        pthread_mutex_unlock(&g_sess_lock);
        return (jlong)(intptr_t)s;
    }

    WWPAndroidSession* s = (WWPAndroidSession*)calloc(1, sizeof(WWPAndroidSession));
    s->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pthread_mutex_init(&s->ev_lock, NULL);
    pthread_mutex_init(&s->fb_lock, NULL);
    pthread_mutex_init(&s->surf_lock, NULL);
    pthread_cond_init(&s->render_cond, NULL);

    const char* sd = (*env)->GetStringUTFChars(env, jSaveDir, NULL);
    snprintf(s->save_dir, sizeof(s->save_dir), "%s", sd ? sd : "");
    if (sd) (*env)->ReleaseStringUTFChars(env, jSaveDir, sd);

    s->asset_mgr_global = (*env)->NewGlobalRef(env, jAssetMgr);
    s->asset_mgr = AAssetManager_fromJava(env, s->asset_mgr_global);
    (*env)->GetJavaVM(env, &s->jvm);
    s->activity_global = (*env)->NewGlobalRef(env, thiz);
    {
        jclass cls = (*env)->GetObjectClass(env, thiz);
        if (cls) {
            s->mid_on_mm_vis = (*env)->GetMethodID(env, cls, "onMainMenuVisibilityChanged", "(Z)V");
            (*env)->DeleteLocalRef(env, cls);
        }
    }
    s->pending_res_w = resW;
    s->pending_res_h = resH;
    s->aspect_fill = aspectFill != JNI_FALSE;
    s->linear_filter = linearFilter != JNI_FALSE;
    s->muted = muted != JNI_FALSE;
    s->hide_cursor = hideCursor != JNI_FALSE;
    s->surf_w = surfW;
    s->surf_h = surfH;
    s->vp_w = surfW;
    s->vp_h = surfH;
    if (jSurface) {
        s->pending_win = ANativeWindow_fromSurface(env, jSurface);
        s->win_changed = true;
    }
    s->running = true;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
    if (pthread_create(&s->game_thread, &attr, game_thread_fn, s) == 0) {
        s->game_thread_started = true;
    }
    pthread_attr_destroy(&attr);

    if (pthread_create(&s->render_thread, NULL, render_thread_fn, s) == 0) {
        s->render_thread_started = true;
    }
    g_sess = s;
    pthread_mutex_unlock(&g_sess_lock);
    return (jlong)(intptr_t)s;
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSurfaceCreated(
    JNIEnv* env, jobject thiz, jlong sid, jobject jSurface, jint w, jint h) {
    (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    pthread_mutex_lock(&s->surf_lock);
    if (s->pending_win) ANativeWindow_release(s->pending_win);
    s->pending_win = jSurface ? ANativeWindow_fromSurface(env, jSurface) : NULL;
    s->win_changed = true;
    s->surf_w = w; s->surf_h = h;
    pthread_mutex_unlock(&s->surf_lock);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSurfaceChanged(
    JNIEnv* env, jobject thiz, jlong sid, jint w, jint h) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    pthread_mutex_lock(&s->surf_lock);
    s->surf_w = w; s->surf_h = h;
    pthread_mutex_unlock(&s->surf_lock);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSurfaceDestroyed(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    pthread_mutex_lock(&s->surf_lock);
    if (s->pending_win) { ANativeWindow_release(s->pending_win); s->pending_win = NULL; }
    s->win_destroyed = true;
    pthread_mutex_unlock(&s->surf_lock);
    signal_render(s, false);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSetPaused(
    JNIEnv* env, jobject thiz, jlong sid, jboolean paused) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    s->paused = (paused != JNI_FALSE);
    wake_game_thread(s);
    if (!s->paused) signal_render(s, true);
}

JNIEXPORT jboolean JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeIsLanActive(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s || !s->running || s->quit_requested) return JNI_FALSE;
    return (s->lan_active || wwp_net_has_active_tcp(&s->proc)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeGetLanRttMs(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s || !s->running || s->quit_requested) return -1;
    return (jint)wwp_net_get_lan_rtt_ms(&s->proc);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSetDisplayOptions(
    JNIEnv* env, jobject thiz, jlong sid, jboolean aspectFill, jboolean linearFilter,
    jboolean muted, jboolean hideCursor) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    s->aspect_fill = (aspectFill != JNI_FALSE);
    s->linear_filter = (linearFilter != JNI_FALSE);
    s->muted = (muted != JNI_FALSE);
    s->hide_cursor = (hideCursor != JNI_FALSE);
    s->proc.audio_muted = s->muted;
    s->proc.hide_cursor = s->hide_cursor;
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSetResolution(
    JNIEnv* env, jobject thiz, jlong sid, jint w, jint h) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WWPInputEvent ev = { .kind = EV_SET_RES, .a = w, .b = h };
    push_event(s, ev);
}

JNIEXPORT jint JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeGetFramebufferSize(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return (1280 << 16) | 720;
    pthread_mutex_lock(&s->fb_lock);
    uint32_t fw = s->fb_w ? s->fb_w : 1280u;
    uint32_t fh = s->fb_h ? s->fb_h : 720u;
    pthread_mutex_unlock(&s->fb_lock);
    return (jint)(((fw & 0xffffu) << 16) | (fh & 0xffffu));
}

JNIEXPORT jint JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeMapTouch(
    JNIEnv* env, jobject thiz, jlong sid, jfloat sx, jfloat sy) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return 0;
    pthread_mutex_lock(&s->surf_lock);
    int32_t vx = s->vp_x, vy = s->vp_y, vw = s->vp_w, vh = s->vp_h;
    int32_t sh = s->surf_h;
    pthread_mutex_unlock(&s->surf_lock);

    pthread_mutex_lock(&s->fb_lock);
    bool in_m = s->in_match;
    // WWP Remastered: frontend #32770 Win32 dialogs use 640x480 logical coords
    // while live matches (Worms2 window) use full 1280x720 D3D9 framebuffer coords!
    uint32_t fw = in_m ? (s->fb_w ? s->fb_w : 1280u) : 640u;
    uint32_t fh = in_m ? (s->fb_h ? s->fb_h : 720u)  : 480u;
    pthread_mutex_unlock(&s->fb_lock);

    if (vw <= 0 || vh <= 0) return 0;
    float top_y = (float)(sh - (vy + vh));
    float nx = (sx - (float)vx) / (float)vw;
    float ny = (sy - top_y) / (float)vh;
    if (nx < 0.f) nx = 0.f; if (nx > 1.f) nx = 1.f;
    if (ny < 0.f) ny = 0.f; if (ny > 1.f) ny = 1.f;
    int32_t gx = (int32_t)(nx * (float)(fw - 1u) + 0.5f);
    int32_t gy = (int32_t)(ny * (float)(fh - 1u) + 0.5f);
    return ((gx & 0xffff) << 16) | (gy & 0xffff);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSendMouseMove(
    JNIEnv* env, jobject thiz, jlong sid, jint gx, jint gy) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WWPInputEvent ev = { .kind = EV_MOUSE_MOVE, .a = gx, .b = gy };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSendMouseButton(
    JNIEnv* env, jobject thiz, jlong sid, jint btn, jboolean down, jint gx, jint gy) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WWPInputEvent ev = { .kind = EV_MOUSE_BTN, .a = gx, .b = gy, .c = btn, .down = (down != JNI_FALSE) };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSendMouseDblClk(
    JNIEnv* env, jobject thiz, jlong sid, jint btn, jint gx, jint gy) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WWPInputEvent ev = { .kind = EV_MOUSE_DBL, .a = gx, .b = gy, .c = btn };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSendKey(
    JNIEnv* env, jobject thiz, jlong sid, jint vk, jboolean down) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WWPInputEvent ev = { .kind = EV_KEY, .a = vk, .down = (down != JNI_FALSE) };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSendChar(
    JNIEnv* env, jobject thiz, jlong sid, jint ch) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WWPInputEvent ev = { .kind = EV_CHAR, .a = ch };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeSetXInputState(
    JNIEnv* env, jobject thiz, jlong sid, jboolean connected, jint buttons,
    jint lt, jint rt, jint lx, jint ly, jint rx, jint ry) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s || !s->running || s->quit_requested) return;
    wwp_xinput_set_state(&s->proc, connected != JNI_FALSE, (uint16_t)buttons,
                         (uint8_t)lt, (uint8_t)rt,
                         (int16_t)lx, (int16_t)ly, (int16_t)rx, (int16_t)ry);
}

JNIEXPORT jint JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeGetUiState(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return 0;
    pthread_mutex_lock(&s->fb_lock);
    jint mask = 0;
    if (s->in_match) mask |= 1;
    if (s->ime_visible) mask |= 2;
    if (s->quit_requested) mask |= 4;
    if (s->on_main_menu) mask |= 8;
    if (s->wp_open) mask |= 16;
    if (s->esc_menu_open) mask |= 32;
    if (s->can_switch_worm) mask |= 64;
    if (s->targeting_mode) mask |= 128;
    pthread_mutex_unlock(&s->fb_lock);
    return mask;
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativePanCamera(
    JNIEnv* env, jobject thiz, jlong sid, jfloat dxSurfPx, jfloat dySurfPx) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    pthread_mutex_lock(&s->surf_lock);
    int32_t vw = s->vp_w;
    int32_t vh = s->vp_h;
    pthread_mutex_unlock(&s->surf_lock);
    pthread_mutex_lock(&s->fb_lock);
    uint32_t fw = s->fb_w ? s->fb_w : 1280u;
    uint32_t fh = s->fb_h ? s->fb_h : 720u;
    pthread_mutex_unlock(&s->fb_lock);
    if (vw <= 0 || vh <= 0) return;
    int32_t gdx = (int32_t)lroundf(dxSurfPx * ((float)fw / (float)vw));
    int32_t gdy = (int32_t)lroundf(dySurfPx * ((float)fh / (float)vh));
    if (gdx == 0 && gdy == 0) return;
    WWPInputEvent ev = { .kind = EV_CAMERA_PAN, .a = gdx, .b = gdy };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeRefocusCamera(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WWPInputEvent ev = { .kind = EV_CAMERA_REFOCUS };
    push_event(s, ev);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeQuitMatchToMenu(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    WWPInputEvent ev = { .kind = EV_QUIT_MATCH };
    push_event(s, ev);
}

JNIEXPORT jboolean JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeGetEscMenuRect(
    JNIEnv* env, jobject thiz, jlong sid, jfloatArray outRect) {
    (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s || !outRect) return JNI_FALSE;

    pthread_mutex_lock(&s->surf_lock);
    int32_t vx = s->vp_x, vy = s->vp_y, vw = s->vp_w, vh = s->vp_h;
    int32_t sh = s->surf_h;
    pthread_mutex_unlock(&s->surf_lock);

    pthread_mutex_lock(&s->fb_lock);
    bool open = s->esc_menu_open;
    uint32_t estate = s->esc_state;
    uint32_t fw = s->fb_w ? s->fb_w : 1280u;
    uint32_t fh = s->fb_h ? s->fb_h : 720u;
    int32_t ex = s->esc_x, ey = s->esc_y, ew = s->esc_w, eh = s->esc_h;
    pthread_mutex_unlock(&s->fb_lock);

    if (!open || vw <= 0 || vh <= 0 || ew <= 0 || eh <= 0) return JNI_FALSE;
    float top_y = (float)(sh - (vy + vh));
    float sx = (float)vw / (float)fw;
    float sy = (float)vh / (float)fh;
    jfloat rect[5] = {
        (float)vx + (float)ex * sx,
        top_y + (float)ey * sy,
        (float)vx + (float)(ex + ew) * sx,
        top_y + (float)(ey + eh) * sy,
        (float)estate
    };
    (*env)->SetFloatArrayRegion(env, outRect, 0, 5, rect);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeGetWeaponPanelRect(
    JNIEnv* env, jobject thiz, jlong sid, jfloatArray outRect) {
    (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s || !outRect) return JNI_FALSE;

    pthread_mutex_lock(&s->surf_lock);
    bool mag = s->wp_magnified;
    int32_t dx = s->wp_dst_x, dy = s->wp_dst_y, dw = s->wp_dst_w, dh = s->wp_dst_h;
    int32_t sx = s->wp_vis_src_x, sy = s->wp_vis_src_y, sw = s->wp_vis_src_w, sh = s->wp_vis_src_h;
    pthread_mutex_unlock(&s->surf_lock);

    if (!mag || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return JNI_FALSE;
    jfloat rect[8] = {
        (float)dx, (float)dy, (float)(dx + dw), (float)(dy + dh),
        (float)sx, (float)sy, (float)(sx + sw), (float)(sy + sh)
    };
    (*env)->SetFloatArrayRegion(env, outRect, 0, 8, rect);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeGetLogoRect(
    JNIEnv* env, jobject thiz, jlong sid, jfloatArray outRect) {
    (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s || !outRect) return JNI_FALSE;

    pthread_mutex_lock(&s->surf_lock);
    int32_t vx = s->vp_x, vy = s->vp_y, vw = s->vp_w, vh = s->vp_h;
    int32_t sh = s->surf_h;
    pthread_mutex_unlock(&s->surf_lock);

    pthread_mutex_lock(&s->fb_lock);
    bool on_mm = s->on_main_menu;
    int32_t lx = s->logo_x, ly = s->logo_y, lw = s->logo_w, lh = s->logo_h;
    pthread_mutex_unlock(&s->fb_lock);

    if (!on_mm || vw <= 0 || vh <= 0 || lw <= 0 || lh <= 0) return JNI_FALSE;
    // Main Menu dialog coords are 640x480 logical mapped across the full 1280x720 viewport
    float top_y = (float)(sh - (vy + vh));
    float sx = (float)vw / 640.0f;
    float sy = (float)vh / 480.0f;
    jfloat rect[4] = {
        (float)vx + (float)lx * sx,
        top_y + (float)ly * sy,
        (float)vx + (float)(lx + lw) * sx,
        top_y + (float)(ly + lh) * sy
    };
    (*env)->SetFloatArrayRegion(env, outRect, 0, 4, rect);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeGetViewportRect(
    JNIEnv* env, jobject thiz, jlong sid, jfloatArray outRect) {
    (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s || !outRect) return JNI_FALSE;

    pthread_mutex_lock(&s->surf_lock);
    int32_t vx = s->vp_x, vy = s->vp_y, vw = s->vp_w, vh = s->vp_h;
    int32_t sh = s->surf_h;
    pthread_mutex_unlock(&s->surf_lock);

    if (vw <= 0 || vh <= 0 || sh <= 0) return JNI_FALSE;
    float top_y = (float)(sh - (vy + vh));
    jfloat rect[4] = {
        (float)vx,
        top_y,
        (float)(vx + vw),
        top_y + (float)vh
    };
    (*env)->SetFloatArrayRegion(env, outRect, 0, 4, rect);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeIsPointInEditField(
    JNIEnv* env, jobject thiz, jlong sid, jint gx, jint gy) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s || !s->running || s->quit_requested) return JNI_FALSE;
    return wwp_ui_is_point_in_edit(&s->proc, (int32_t)gx, (int32_t)gy) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeGetLastError(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s || !s->last_error[0]) return NULL;
    return (*env)->NewStringUTF(env, s->last_error);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeRequestQuit(
    JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    WWPAndroidSession* s = (WWPAndroidSession*)(intptr_t)sid;
    if (!s) return;
    s->quit_requested = true;
    WWPInputEvent ev = { .kind = EV_QUIT };
    push_event(s, ev);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_wormsworldparty_recomp_MainActivity_nativeShutdown(
    JNIEnv* env, jobject thiz) {
    (void)thiz;
    pthread_mutex_lock(&g_sess_lock);
    destroy_session_locked(env);
    pthread_mutex_unlock(&g_sess_lock);
}
