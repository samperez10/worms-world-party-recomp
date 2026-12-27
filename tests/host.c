#include "wwp_images.h"
#include "wwp_runtime.h"
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static jmp_buf g_exit_jmp;
static unsigned g_idle_ticks = 0;
static const char* g_dump_ppm = NULL;
static bool g_boot_mode = false;
static bool g_playtest = false;
static bool g_verify_saves = false;
static bool g_test_quit = false;
static bool g_modes_smoke = false;
static bool g_modes_e2e = false;
static bool g_dialog_audit = false;
static bool g_net_loopback = false;
static bool g_test_landgen = false;
static bool g_lan_host = false;
static bool g_lan_client = false;
static bool g_lan_e2e = false;
static const char* g_lan_ready_file = NULL;
static const char* g_lan_done_file = NULL;
static const char* g_out_dir = NULL;
static uint32_t* g_last_frame = NULL;
static uint32_t g_last_w = 0, g_last_h = 0;

// Test assertions / telemetry
static bool g_test_ok = true;
static double g_audio_peak = 0.0;
static bool g_saw_main_menu = false;
static bool g_saw_match = false;
static bool g_saw_wp = false;
static bool g_saw_esc = false;
static bool g_saw_confirm = false;
static bool g_saw_quit_to_menu = false;
static bool g_saw_clean_exit = false;
static bool g_modes_ok = false;
static bool g_modes_e2e_ok = false;
static bool g_dialog_audit_ok = false;
static bool g_lan_ok = false;

static void write_ppm(const char* path, const uint32_t* argb, uint32_t w, uint32_t h) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (uint32_t i = 0; i < w * h; i++) {
        uint32_t px = argb[i];
        fputc((int)((px >> 16) & 0xffu), f);
        fputc((int)((px >> 8) & 0xffu), f);
        fputc((int)(px & 0xffu), f);
    }
    fclose(f);
}

static void save_shot(const char* name) {
    if (!g_out_dir || !g_last_frame || !g_last_w || !g_last_h) return;
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", g_out_dir, name);
    write_ppm(path, g_last_frame, g_last_w, g_last_h);
    printf("[WWP Shot] Saved %s (%ux%u)\n", path, g_last_w, g_last_h);
    fflush(stdout);
}

static bool is_window_really_visible(WWPProcess* p, WWPWindow* w) {
    for (int depth = 0; depth < 8 && w; depth++) {
        if (!w->used || !w->visible) return false;
        if (!w->parent) return true;
        WWPWindow* par = NULL;
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].hwnd == w->parent) { par = &p->windows[i]; break; }
        }
        w = par;
    }
    return true;
}

static WWPWindow* find_visible_button(WWPProcess* p, uint32_t ctrl_id, const char* substr) {
    if (ctrl_id) {
        for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
            WWPWindow* w = &p->windows[i];
            if (w->used && w->enabled && w->ctrl_kind == WWP_CTRL_BUTTON && w->ctrl_id == ctrl_id && is_window_really_visible(p, w))
                return w;
        }
    }
    if (substr) {
        for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
            WWPWindow* w = &p->windows[i];
            if (w->used && w->enabled && w->ctrl_kind == WWP_CTRL_BUTTON && strcasestr(w->text, substr) && is_window_really_visible(p, w))
                return w;
        }
    }
    return NULL;
}

static bool click_window_center(WWPProcess* p, WWPWindow* w, bool down) {
    if (!w) return false;
    extern void wwp_ui_get_window_origin(WWPProcess* p, uint32_t hwnd, int32_t* out_x, int32_t* out_y);
    int32_t ox = 0, oy = 0;
    wwp_ui_get_window_origin(p, w->hwnd, &ox, &oy);
    int32_t cx = ox + w->w / 2;
    int32_t cy = oy + w->h / 2;
    if (down) wwp_inject_mouse_move(p, cx, cy);
    wwp_inject_mouse_button(p, 0, down, cx, cy);
    return true;
}

void recomp_unimplemented(CpuContext* ctx, uint32_t va, const char* message) {
    uint32_t ret = mem_rd32(ctx->mem, ctx->esp);
    fprintf(stderr, "[WWP UNIMPLEMENTED] mod=%u va=0x%08x esp=0x%08x ret=0x%08x eax=0x%08x ecx=0x%08x edx=0x%08x esi=0x%08x edi=0x%08x ebp=0x%08x: %s\n",
            ctx->module_id, va, ctx->esp, ret, ctx->eax, ctx->ecx, ctx->edx, ctx->esi, ctx->edi, ctx->ebp,
            message ? message : "(null)");
    for (int i = 0; i < 32; i++) {
        uint32_t sp = ctx->esp + (uint32_t)i * 4u;
        if (sp >= WWP_STACK_TOP) break;
        uint32_t v = mem_rd32(ctx->mem, sp);
        if (v >= 0x00401000u && v < 0x0082a000u) {
            fprintf(stderr, "  stack[+0x%02x]=0x%08x\n", i * 4, v);
        }
    }
    exit(2);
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

static uint32_t count_nonblack(const uint32_t* argb, uint32_t w, uint32_t h) {
    if (!argb || !w || !h) return 0;
    uint32_t nb = 0;
    for (uint32_t i = 0; i < w * h; i++) {
        if (argb[i] & 0x00fcfcfcu) nb++;
    }
    return nb;
}

static void on_present(WWPProcess* p, const uint32_t* argb, uint32_t w, uint32_t h) {
    uint32_t nonblack = count_nonblack(argb, w, h);
    if (w != g_last_w || h != g_last_h || !g_last_frame) {
        free(g_last_frame);
        g_last_frame = (uint32_t*)malloc((size_t)w * (size_t)h * 4u);
        g_last_w = w; g_last_h = h;
    }
    memcpy(g_last_frame, argb, (size_t)w * (size_t)h * 4u);
    if (p->present_count <= 3 || (p->present_count % 100) == 0) {
        printf("[WWP Present] frame %llu (%ux%u, nonblack=%u, in_match=%d)\n",
               (unsigned long long)p->present_count, w, h, nonblack, (int)wwp_is_in_match(p));
        fflush(stdout);
    }
    if (g_dump_ppm && nonblack > 1000) {
        write_ppm(g_dump_ppm, argb, w, h);
    }
}

static void skip_intro_ticks(WWPProcess* p) {
    if (g_idle_ticks == 50 || g_idle_ticks == 160) {
        wwp_inject_key(p, 0x20u, true);
        wwp_inject_mouse_button(p, 0, true, 320, 240);
    } else if (g_idle_ticks == 52 || g_idle_ticks == 162) {
        wwp_inject_key(p, 0x20u, false);
        wwp_inject_mouse_button(p, 0, false, 320, 240);
    }
}

static bool has_main_menu_logo(WWPProcess* p) {
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        WWPWindow* w = &p->windows[i];
        if (w->used && w->visible && w->ctrl_id == 1753u && w->w >= 200) return true;
    }
    return false;
}

static void on_idle(WWPProcess* p) {
    g_idle_ticks++;
    p->time_offset_ms += 20;
    float mix_buf[882 * 2];
    wwp_audio_mix_frames(p, mix_buf, 882);
    for (int i = 0; i < 882 * 2; i++) {
        double a = fabs((double)mix_buf[i]);
        if (a > g_audio_peak) g_audio_peak = a;
    }

    if (g_boot_mode) {
        skip_intro_ticks(p);
        if (g_idle_ticks == 280) {
            wwp_dump_window_tree(p);
            uint32_t nb = count_nonblack(g_last_frame, g_last_w, g_last_h);
            g_saw_main_menu = has_main_menu_logo(p) && (nb > 200000u);
            printf("[WWP Boot] MainMenu logo=%d nonblack=%u -> %s\n",
                   (int)has_main_menu_logo(p), nb, g_saw_main_menu ? "PASS" : "FAIL");
            fflush(stdout);
            save_shot("main_menu.ppm");
            p->quit_posted = true;
            longjmp(g_exit_jmp, 1);
        }
        return;
    }

    if (g_test_quit) {
        skip_intro_ticks(p);
        if (g_idle_ticks == 280) {
            g_saw_main_menu = has_main_menu_logo(p);
            WWPWindow* quit_btn = find_visible_button(p, 1215u, "QUIT");
            if (quit_btn) {
                printf("[WWP Quit] Clicking Quit button id=%u '%s'...\n", quit_btn->ctrl_id, quit_btn->text);
                fflush(stdout);
                click_window_center(p, quit_btn, true);
            } else {
                printf("[WWP Quit] Posting WM_CLOSE to main_hwnd=0x%08x...\n", p->main_hwnd);
                fflush(stdout);
                wwp_post_msg(p, p->main_hwnd, 0x0010u, 0u, 0u);
            }
        } else if (g_idle_ticks == 282) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 340) {
            // Confirm exit dialog if one appeared, or force WM_QUIT
            WWPWindow* yes_btn = find_visible_button(p, 1u, "YES");
            if (!yes_btn) yes_btn = find_visible_button(p, 6u, NULL);
            if (yes_btn) {
                click_window_center(p, yes_btn, true);
            } else {
                wwp_post_msg(p, p->main_hwnd, 0x0010u, 0u, 0u);
            }
        } else if (g_idle_ticks == 342) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks >= 500) {
            fprintf(stderr, "[WWP Quit] Timed out waiting for ExitProcess\n");
            g_test_ok = false;
            longjmp(g_exit_jmp, 1);
        }
        return;
    }

    if (g_modes_e2e) {
        skip_intro_ticks(p);
        enum {
            E2E_CLOUDS = 0,
            E2E_OPEN_OPTIONS,
            E2E_OPEN_TERRAIN,
            E2E_WAIT_TERRAIN,
            E2E_EXIT_TERRAIN,
            E2E_EXIT_OPTIONS,
            E2E_OPEN_SP_FOR_DM,
            E2E_OPEN_DM,
            E2E_DM_PICK_TEAM,
            E2E_DM_START,
            E2E_DM_WAIT_MATCH,
            E2E_DM_DARK_PAN,
            E2E_DM_QUIT_MATCH,
            E2E_DM_WAIT_MENU,
            E2E_DM_BACK_TO_SP,
            E2E_OPEN_TRAINING,
            E2E_TRAIN_PICK,
            E2E_TRAIN_START,
            E2E_TRAIN_WAIT_MATCH,
            E2E_TRAIN_QUIT_MATCH,
            E2E_TRAIN_WAIT_MENU,
            E2E_TRAIN_BACK_TO_SP,
            E2E_OPEN_MISSIONS,
            E2E_MISSION_PICK_TEAM,
            E2E_MISSION_START,
            E2E_MISSION_WAIT_MATCH,
            E2E_MISSION_QUIT_MATCH,
            E2E_MISSION_WAIT_MENU,
            E2E_BACK_TO_MM_FOR_CUSTOM,
            E2E_OPEN_CUSTOM,
            E2E_CUSTOM_TEAM1,
            E2E_CUSTOM_TEAM2,
            E2E_CUSTOM_START,
            E2E_CUSTOM_WAIT_MATCH,
            E2E_CUSTOM_QUIT_MATCH,
            E2E_CUSTOM_WAIT_MENU,
            E2E_DONE
        };
        static int phase = E2E_CLOUDS;
        static unsigned phase_start = 0;
        static int32_t prev_cloud_x = 0;
        static bool have_prev_cloud = false;
        static int cloud_smooth_steps = 0;
        static int32_t cloud_max_step = 0;
        static bool clouds_ok = false, terrain_ok = false, dm_ok = false, dark_hud_ok = false;
        static bool train_ok = false, mission_ok = false, custom_ok = false;
        static uint32_t terrain_lg_base = 0;
        static bool saved_mission_screen = false;
        static unsigned match_lit_tick = 0;

        if (g_idle_ticks > 4200) {
            fprintf(stderr, "[WWP ModesE2E] TIMEOUT in phase=%d (in_match=%d ready=%d lg=%u)\n",
                    phase, (int)wwp_is_in_match(p), (int)wwp_ui_is_match_ready(p), p->landgen_runs);
            save_shot("e2e_timeout.ppm");
            wwp_dump_window_tree(p);
            g_modes_e2e_ok = false;
            p->quit_posted = true;
            longjmp(g_exit_jmp, 1);
        }

        // Release mouse button / Escape key 2 ticks after pressing
        static bool pending_lbutton_up = false;
        static unsigned lbutton_up_tick = 0;
        static bool pending_esc_up = false;
        static unsigned esc_up_tick = 0;
        if (pending_lbutton_up && g_idle_ticks >= lbutton_up_tick) {
            pending_lbutton_up = false;
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
            return;
        }
        if (pending_esc_up && g_idle_ticks >= esc_up_tick) {
            pending_esc_up = false;
            wwp_inject_key(p, 0x1bu, false);
            return;
        }

        if (phase == E2E_CLOUDS) {
            if (g_idle_ticks >= 230 && g_idle_ticks <= 275) {
                int32_t cx = (int32_t)mem_rd32(p->cpu.mem, 0x00a470a8u);
                if (have_prev_cloud) {
                    int32_t d = cx - prev_cloud_x;
                    if (d < 0) d = -d;
                    if (d > 0 && d < 25) {
                        cloud_smooth_steps++;
                        if (d > cloud_max_step) cloud_max_step = d;
                    } else if (d >= 25 && d < 300) {
                        cloud_max_step = d;
                    }
                }
                prev_cloud_x = cx;
                have_prev_cloud = true;
            }
            if (g_idle_ticks == 280) {
                g_saw_main_menu = has_main_menu_logo(p);
                clouds_ok = (cloud_smooth_steps >= 5 && cloud_max_step >= 1 && cloud_max_step < 25);
                printf("[WWP ModesE2E] Clouds smooth_steps=%d max_step=%dpx -> %s\n",
                       cloud_smooth_steps, cloud_max_step, clouds_ok ? "PASS" : "FAIL");
                fflush(stdout);
                phase = E2E_OPEN_OPTIONS;
                phase_start = g_idle_ticks;
            }
            return;
        }

        if (phase == E2E_OPEN_OPTIONS) {
            WWPWindow* opt = find_visible_button(p, 1004u, "Config");
            if (opt) {
                click_window_center(p, opt, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_OPEN_TERRAIN; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_OPEN_TERRAIN && g_idle_ticks >= phase_start + 55) {
            WWPWindow* te = find_visible_button(p, 1057u, "Terrain");
            if (te) {
                terrain_lg_base = p->landgen_runs;
                click_window_center(p, te, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_WAIT_TERRAIN; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_WAIT_TERRAIN && g_idle_ticks >= phase_start + 70) {
            terrain_ok = (p->landgen_runs >= terrain_lg_base + 5u);
            printf("[WWP ModesE2E] Terrain Editor landgen_delta=%u -> %s\n",
                   p->landgen_runs - terrain_lg_base, terrain_ok ? "PASS" : "FAIL");
            fflush(stdout);
            save_shot("e2e_terrain_editor.ppm");
            phase = E2E_EXIT_TERRAIN; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_EXIT_TERRAIN) {
            wwp_inject_key(p, 0x1bu, true);
            pending_esc_up = true; esc_up_tick = g_idle_ticks + 2;
            phase = E2E_EXIT_OPTIONS; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_EXIT_OPTIONS && g_idle_ticks >= phase_start + 45) {
            if (has_main_menu_logo(p)) {
                phase = E2E_OPEN_SP_FOR_DM; phase_start = g_idle_ticks;
            } else {
                WWPWindow* back = find_visible_button(p, 1215u, NULL);
                if (back) {
                    click_window_center(p, back, true);
                    pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                } else {
                    wwp_inject_key(p, 0x1bu, true);
                    pending_esc_up = true; esc_up_tick = g_idle_ticks + 2;
                }
                phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_OPEN_SP_FOR_DM && g_idle_ticks >= phase_start + 15) {
            WWPWindow* sp = find_visible_button(p, 1000u, "SINGLE");
            if (sp) {
                click_window_center(p, sp, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_OPEN_DM; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_OPEN_DM && g_idle_ticks >= phase_start + 50) {
            WWPWindow* dm = find_visible_button(p, 1350u, "DEATHMATCH");
            if (dm) {
                click_window_center(p, dm, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_DM_PICK_TEAM; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_DM_PICK_TEAM && g_idle_ticks >= phase_start + 60) {
            // Pick first team in Barracks listbox
            wwp_inject_mouse_move(p, 400, 255);
            wwp_inject_mouse_button(p, 0, true, 400, 255);
            pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
            phase = E2E_DM_START; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_DM_START && g_idle_ticks >= phase_start + 20) {
            // Single tap on START must work even after Barracks hover-capture!
            WWPWindow* st = find_visible_button(p, 1392u, "START");
            if (st) {
                click_window_center(p, st, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_DM_WAIT_MATCH; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_DM_WAIT_MATCH) {
            uint32_t nb = count_nonblack(g_last_frame, g_last_w, g_last_h);
            if (wwp_ui_is_match_ready(p) && nb > 200000u) {
                if (!match_lit_tick) match_lit_tick = g_idle_ticks;
                if (g_idle_ticks >= match_lit_tick + 30) {
                    match_lit_tick = 0;
                    dm_ok = true;
                    printf("[WWP ModesE2E] Deathmatch live match ready at tick=%u (nb=%u) -> PASS\n", g_idle_ticks, nb);
                    fflush(stdout);
                    save_shot("e2e_deathmatch.ppm");
                    // Pan far into black sky and assert match-ready latch never drops!
                    wwp_ui_pan_camera(p, 0, -2500);
                    phase = E2E_DM_DARK_PAN; phase_start = g_idle_ticks;
                }
            }
            return;
        }
        if (phase == E2E_DM_DARK_PAN && g_idle_ticks >= phase_start + 15) {
            dark_hud_ok = wwp_ui_is_match_ready(p);
            printf("[WWP ModesE2E] Dark-sky camera pan HUD ready=%d -> %s\n",
                   (int)dark_hud_ok, dark_hud_ok ? "PASS" : "FAIL");
            fflush(stdout);
            wwp_ui_quit_match_to_menu(p);
            phase = E2E_DM_WAIT_MENU; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_DM_WAIT_MENU && !wwp_is_in_match(p) && g_idle_ticks >= phase_start + 40) {
            phase = E2E_DM_BACK_TO_SP; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_DM_BACK_TO_SP && g_idle_ticks >= phase_start + 25) {
            if (find_visible_button(p, 1349u, "Target")) {
                phase = E2E_OPEN_TRAINING; phase_start = g_idle_ticks;
            } else {
                WWPWindow* back = find_visible_button(p, 1215u, NULL);
                if (!back) back = find_visible_button(p, 1351u, "BACK");
                if (!back) back = find_visible_button(p, 1u, NULL);
                if (back) {
                    click_window_center(p, back, true);
                    pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                } else {
                    wwp_inject_key(p, 0x1bu, true);
                    pending_esc_up = true; esc_up_tick = g_idle_ticks + 2;
                }
                phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_OPEN_TRAINING) {
            WWPWindow* tr = find_visible_button(p, 1349u, "Target");
            if (tr) {
                click_window_center(p, tr, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_TRAIN_PICK; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_TRAIN_PICK && g_idle_ticks >= phase_start + 55) {
            wwp_inject_mouse_move(p, 100, 220);
            wwp_inject_mouse_button(p, 0, true, 100, 220);
            pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
            phase = E2E_TRAIN_START; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_TRAIN_START && g_idle_ticks >= phase_start + 20) {
            WWPWindow* tb = find_visible_button(p, 1359u, "TRAIN");
            if (tb) {
                click_window_center(p, tb, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_TRAIN_WAIT_MATCH; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_TRAIN_WAIT_MATCH) {
            uint32_t nb = count_nonblack(g_last_frame, g_last_w, g_last_h);
            if (wwp_ui_is_match_ready(p) && nb > 200000u) {
                if (!match_lit_tick) match_lit_tick = g_idle_ticks;
                if (g_idle_ticks >= match_lit_tick + 30) {
                    match_lit_tick = 0;
                    train_ok = true;
                    printf("[WWP ModesE2E] Training live match ready at tick=%u (nb=%u) -> PASS\n", g_idle_ticks, nb);
                    fflush(stdout);
                    save_shot("e2e_training.ppm");
                    wwp_ui_quit_match_to_menu(p);
                    phase = E2E_TRAIN_WAIT_MENU; phase_start = g_idle_ticks;
                }
            }
            return;
        }
        if (phase == E2E_TRAIN_WAIT_MENU && !wwp_is_in_match(p) && g_idle_ticks >= phase_start + 40) {
            phase = E2E_TRAIN_BACK_TO_SP; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_TRAIN_BACK_TO_SP && g_idle_ticks >= phase_start + 25) {
            if (find_visible_button(p, 1348u, "MISSION")) {
                phase = E2E_OPEN_MISSIONS; phase_start = g_idle_ticks;
            } else {
                WWPWindow* back = find_visible_button(p, 1215u, NULL);
                if (!back) back = find_visible_button(p, 1351u, "BACK");
                if (!back) back = find_visible_button(p, 1u, NULL);
                if (back) {
                    click_window_center(p, back, true);
                    pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                } else {
                    wwp_inject_key(p, 0x1bu, true);
                    pending_esc_up = true; esc_up_tick = g_idle_ticks + 2;
                }
                phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_OPEN_MISSIONS) {
            WWPWindow* mb = find_visible_button(p, 1348u, "MISSION");
            if (mb) {
                click_window_center(p, mb, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_MISSION_PICK_TEAM; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_MISSION_PICK_TEAM && g_idle_ticks >= phase_start + 55) {
            // Click first team row ("Brucie's ...") in Missions Barracks box (640x480 logical coords)
            wwp_inject_mouse_move(p, 120, 305);
            wwp_inject_mouse_button(p, 0, true, 120, 305);
            pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
            phase = E2E_MISSION_START; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_MISSION_START && g_idle_ticks >= phase_start + 35) {
            if (!saved_mission_screen) {
                saved_mission_screen = true;
                save_shot("e2e_mission_screen.ppm");
            }
            WWPWindow* st = find_visible_button(p, 1392u, "START");
            if (!st) st = find_visible_button(p, 1359u, NULL);
            if (!st) st = find_visible_button(p, 0u, "START");
            if (!st) {
                for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
                    WWPWindow* w = &p->windows[i];
                    if (w->used && w->visible && w->enabled && w->ctrl_kind == WWP_CTRL_BUTTON && w->x > 520 && w->y > 400) {
                        st = w; break;
                    }
                }
            }
            if (st) {
                click_window_center(p, st, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_MISSION_WAIT_MATCH; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_MISSION_WAIT_MATCH) {
            uint32_t nb = count_nonblack(g_last_frame, g_last_w, g_last_h);
            if (wwp_ui_is_match_ready(p) && nb > 200000u) {
                if (!match_lit_tick) match_lit_tick = g_idle_ticks;
                if (g_idle_ticks >= match_lit_tick + 30) {
                    match_lit_tick = 0;
                    mission_ok = true;
                    printf("[WWP ModesE2E] Mission live match ready at tick=%u (nb=%u) -> PASS\n", g_idle_ticks, nb);
                    fflush(stdout);
                    save_shot("e2e_mission.ppm");
                    wwp_ui_quit_match_to_menu(p);
                    phase = E2E_MISSION_WAIT_MENU; phase_start = g_idle_ticks;
                }
            }
            return;
        }
        if (phase == E2E_MISSION_WAIT_MENU && !wwp_is_in_match(p) && g_idle_ticks >= phase_start + 40) {
            phase = E2E_BACK_TO_MM_FOR_CUSTOM; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_BACK_TO_MM_FOR_CUSTOM && g_idle_ticks >= phase_start + 30) {
            if (has_main_menu_logo(p)) {
                phase = E2E_OPEN_CUSTOM; phase_start = g_idle_ticks;
            } else {
                // Dismiss modal "Mission Failed" [OK] popup first if present!
                WWPWindow* back = find_visible_button(p, 1u, "OK");
                if (!back) back = find_visible_button(p, 0u, "OK");
                if (!back) back = find_visible_button(p, 1351u, "BACK");
                if (!back) back = find_visible_button(p, 1215u, NULL);
                if (!back) back = find_visible_button(p, 2u, NULL);
                if (!back) {
                    // Bottom-left red X back button (e.g. Missions / post-mission dialog)
                    for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
                        WWPWindow* w = &p->windows[i];
                        if (w->used && w->enabled && w->ctrl_kind == WWP_CTRL_BUTTON && w->x < 100 && w->y > 390 && is_window_really_visible(p, w)) {
                            back = w; break;
                        }
                    }
                }
                if (back) {
                    click_window_center(p, back, true);
                    pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                } else {
                    wwp_inject_key(p, 0x1bu, true);
                    pending_esc_up = true; esc_up_tick = g_idle_ticks + 2;
                }
                phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_OPEN_CUSTOM) {
            WWPWindow* mp = find_visible_button(p, 1002u, NULL);
            if (mp) {
                click_window_center(p, mp, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_CUSTOM_TEAM1; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_CUSTOM_TEAM1 && g_idle_ticks >= phase_start + 55) {
            wwp_inject_mouse_move(p, 400, 205);
            wwp_inject_mouse_button(p, 0, true, 400, 205);
            pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
            phase = E2E_CUSTOM_TEAM2; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_CUSTOM_TEAM2 && g_idle_ticks >= phase_start + 15) {
            wwp_inject_mouse_move(p, 400, 223);
            wwp_inject_mouse_button(p, 0, true, 400, 223);
            pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
            phase = E2E_CUSTOM_START; phase_start = g_idle_ticks;
            return;
        }
        if (phase == E2E_CUSTOM_START && g_idle_ticks >= phase_start + 20) {
            WWPWindow* st = find_visible_button(p, 1000u, NULL);
            if (st) {
                click_window_center(p, st, true);
                pending_lbutton_up = true; lbutton_up_tick = g_idle_ticks + 2;
                phase = E2E_CUSTOM_WAIT_MATCH; phase_start = g_idle_ticks;
            }
            return;
        }
        if (phase == E2E_CUSTOM_WAIT_MATCH) {
            uint32_t nb = count_nonblack(g_last_frame, g_last_w, g_last_h);
            if (wwp_ui_is_match_ready(p) && nb > 200000u) {
                if (!match_lit_tick) match_lit_tick = g_idle_ticks;
                if (g_idle_ticks >= match_lit_tick + 30) {
                    match_lit_tick = 0;
                    custom_ok = true;
                    printf("[WWP ModesE2E] Custom/Hotseat live match ready at tick=%u (nb=%u) -> PASS\n", g_idle_ticks, nb);
                    fflush(stdout);
                    save_shot("e2e_custom.ppm");
                    wwp_ui_quit_match_to_menu(p);
                    phase = E2E_CUSTOM_WAIT_MENU; phase_start = g_idle_ticks;
                }
            }
            return;
        }
        if (phase == E2E_CUSTOM_WAIT_MENU && !wwp_is_in_match(p) && g_idle_ticks >= phase_start + 40) {
            bool alive = !p->quit_posted;
            g_modes_e2e_ok = g_saw_main_menu && clouds_ok && terrain_ok && dm_ok &&
                             dark_hud_ok && train_ok && mission_ok && custom_ok && alive;
            printf("[WWP ModesE2E Summary] menu=%d clouds=%d terrain=%d dm=%d dark_hud=%d train=%d mission=%d custom=%d alive=%d -> %s\n",
                   (int)g_saw_main_menu, (int)clouds_ok, (int)terrain_ok, (int)dm_ok, (int)dark_hud_ok,
                   (int)train_ok, (int)mission_ok, (int)custom_ok, (int)alive, g_modes_e2e_ok ? "PASS" : "FAIL");
            fflush(stdout);
            p->quit_posted = true;
            longjmp(g_exit_jmp, 1);
        }
        return;
    }

    if (g_dialog_audit) {
        skip_intro_ticks(p);
        static bool cancel_ok = false, delete_ok = false, soil_ok = false, import_ok = false, netcfg_ok = false;

        if (g_idle_ticks == 250) {
            // 1. Options screen
            click_window_center(p, find_visible_button(p, 1004u, "Config"), true);
        } else if (g_idle_ticks == 252) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 300) {
            // 2. Options -> Edit Team (id=1064)
            click_window_center(p, find_visible_button(p, 1064u, NULL), true);
        } else if (g_idle_ticks == 302) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 340) {
            save_shot("dlg_00_team_editor.ppm");
            // Click Randomize Team Name (?) next to El Capitan (282, 67) so the team is genuinely modified
            wwp_inject_mouse_move(p, 282, 67);
            wwp_inject_mouse_button(p, 0, true, 282, 67);
        } else if (g_idle_ticks == 342) {
            wwp_inject_mouse_button(p, 0, false, 282, 67);
        } else if (g_idle_ticks == 355) {
            // 3. Team Editor -> Cancel X (DLG 305, odd width 279x206)
            wwp_inject_mouse_move(p, 40, 445);
            wwp_inject_mouse_button(p, 0, true, 40, 445);
        } else if (g_idle_ticks == 357) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 395) {
            WWPWindow* yes_b = find_visible_button(p, 1462u, "Yes");
            WWPWindow* no_b = find_visible_button(p, 1568u, "No");
            WWPWindow* dlg = (yes_b && yes_b->parent) ? NULL : NULL;
            for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                if (p->windows[i].used && p->windows[i].visible && p->windows[i].is_dialog &&
                    p->windows[i].w == 279 && p->windows[i].h == 206) { dlg = &p->windows[i]; break; }
            }
            // Verify centered at x=180 (not shifted to 181 by post-OnInitDialog CenterWindow) and non-overlapping Yes/No
            cancel_ok = (dlg != NULL && dlg->x == 180 && dlg->y == 137 &&
                         yes_b != NULL && no_b != NULL && (yes_b->x + yes_b->w <= no_b->x));
            printf("[WWP Dialogs] Team Cancel (DLG 305): dlg=(%d,%d %dx%d) yes_r=%d no_l=%d -> %s\n",
                   dlg ? dlg->x : -1, dlg ? dlg->y : -1, dlg ? dlg->w : 0, dlg ? dlg->h : 0,
                   yes_b ? (yes_b->x + yes_b->w) : -1, no_b ? no_b->x : -1, cancel_ok ? "PASS" : "FAIL");
            fflush(stdout);
            save_shot("dlg_01_team_cancel.ppm");
            if (no_b) click_window_center(p, no_b, true);
        } else if (g_idle_ticks == 397) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 440) {
            // 4. Team Editor -> Delete Team (DLG 129, odd height 314x211)
            wwp_inject_mouse_move(p, 595, 380);
            wwp_inject_mouse_button(p, 0, true, 595, 380);
        } else if (g_idle_ticks == 442) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 485) {
            WWPWindow* yes_b = find_visible_button(p, 1002u, NULL);
            WWPWindow* no_b = find_visible_button(p, 1000u, NULL);
            WWPWindow* dlg = NULL;
            for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                if (p->windows[i].used && p->windows[i].visible && p->windows[i].is_dialog &&
                    p->windows[i].w == 314 && p->windows[i].h == 211) { dlg = &p->windows[i]; break; }
            }
            delete_ok = (dlg != NULL && dlg->x == 163 && dlg->y == 134 &&
                         yes_b != NULL && no_b != NULL && (yes_b->x + yes_b->w <= no_b->x));
            printf("[WWP Dialogs] Team Delete (DLG 129): dlg=(%d,%d %dx%d) -> %s\n",
                   dlg ? dlg->x : -1, dlg ? dlg->y : -1, dlg ? dlg->w : 0, dlg ? dlg->h : 0,
                   delete_ok ? "PASS" : "FAIL");
            fflush(stdout);
            save_shot("dlg_02_team_delete.ppm");
            if (no_b) click_window_center(p, no_b, true);
        } else if (g_idle_ticks == 487) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 530) {
            // Exit Team Editor -> Cancel -> Yes
            wwp_inject_mouse_move(p, 40, 445);
            wwp_inject_mouse_button(p, 0, true, 40, 445);
        } else if (g_idle_ticks == 532) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 570) {
            WWPWindow* yes_b = find_visible_button(p, 1462u, "Yes");
            if (yes_b) click_window_center(p, yes_b, true);
        } else if (g_idle_ticks == 572) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 620) {
            // 5. Options -> Terrain Editor (id=1057)
            click_window_center(p, find_visible_button(p, 1057u, NULL), true);
        } else if (g_idle_ticks == 622) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 680) {
            // 6. Terrain Editor -> Soil Theme Cycle (id=1338; regression for FindFirstFileA("*.*") & 0xC0000417 crash)
            WWPWindow* soil_b = find_visible_button(p, 1338u, NULL);
            if (soil_b) click_window_center(p, soil_b, true);
        } else if (g_idle_ticks == 682) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 730) {
            // Clicking soil button must stay in Terrain Editor and have run landgen cleanly
            WWPWindow* soil_b = find_visible_button(p, 1338u, NULL);
            soil_ok = (soil_b != NULL && p->landgen_runs >= 10u);
            printf("[WWP Dialogs] Terrain Soil (id=1338): still_open=%d landgen_runs=%u -> %s\n",
                   soil_b != NULL, p->landgen_runs, soil_ok ? "PASS" : "FAIL");
            fflush(stdout);
            save_shot("dlg_03_terrain_soil.ppm");
        } else if (g_idle_ticks == 780) {
            // 7. Terrain Editor -> Import (x=105, y=155 -> DLG 287, odd 213x211)
            wwp_inject_mouse_move(p, 105, 155);
            wwp_inject_mouse_button(p, 0, true, 105, 155);
        } else if (g_idle_ticks == 782) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 830) {
            WWPWindow* dlg = NULL;
            for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                if (p->windows[i].used && p->windows[i].visible && p->windows[i].is_dialog &&
                    p->windows[i].w == 213 && p->windows[i].h == 211) { dlg = &p->windows[i]; break; }
            }
            import_ok = (dlg != NULL && dlg->x == 213 && dlg->y == 134);
            printf("[WWP Dialogs] Terrain Import (DLG 287): dlg=(%d,%d %dx%d) -> %s\n",
                   dlg ? dlg->x : -1, dlg ? dlg->y : -1, dlg ? dlg->w : 0, dlg ? dlg->h : 0,
                   import_ok ? "PASS" : "FAIL");
            fflush(stdout);
            save_shot("dlg_04_terrain_import.ppm");
            // Close DLG 287 by clicking Cancel inside the import dialog (not Terrain Editor's Exit!)
            WWPWindow* can_b = NULL;
            if (dlg) {
                for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                    WWPWindow* w = &p->windows[i];
                    if (w->used && w->visible && w->parent == dlg->hwnd && w->ctrl_id == 2u) { can_b = w; break; }
                }
            }
            if (can_b) click_window_center(p, can_b, true);
            else wwp_inject_key(p, 0x1bu, true);
        } else if (g_idle_ticks == 832) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
            wwp_inject_key(p, 0x1bu, false);
        } else if (g_idle_ticks == 880) {
            // Exit Terrain Editor (id=2 or 49000)
            WWPWindow* ex = find_visible_button(p, 2u, NULL);
            if (!ex) ex = find_visible_button(p, 49000u, NULL);
            click_window_center(p, ex, true);
        } else if (g_idle_ticks == 882) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 930) {
            // Back from Options to Main Menu (bottom-left red X)
            WWPWindow* back = find_visible_button(p, 1059u, NULL);
            if (back) click_window_center(p, back, true);
            else { wwp_inject_mouse_move(p, 40, 445); wwp_inject_mouse_button(p, 0, true, 40, 445); }
        } else if (g_idle_ticks == 932) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 980) {
            // 8. Main Menu -> Network -> WormNET Configuration
            click_window_center(p, find_visible_button(p, 1001u, "Network"), true);
        } else if (g_idle_ticks == 982) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 1035) {
            // Click "Configuration" under WORMNET (470, 255)
            wwp_inject_mouse_move(p, 470, 255);
            wwp_inject_mouse_button(p, 0, true, 470, 255);
        } else if (g_idle_ticks == 1037) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 1085) {
            save_shot("dlg_05_net_config.ppm");
            WWPWindow* dlg = NULL;
            for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
                if (p->windows[i].used && p->windows[i].visible && p->windows[i].is_dialog) {
                    dlg = &p->windows[i]; break;
                }
            }
            // Verify Network Config dialog opened (controls >= 10 and visible)
            netcfg_ok = (dlg != NULL && dlg->w == 640 && dlg->h == 480);
            printf("[WWP Dialogs] Network Config: dlg=(%d,%d %dx%d) -> %s\n",
                   dlg ? dlg->x : -1, dlg ? dlg->y : -1, dlg ? dlg->w : 0, dlg ? dlg->h : 0,
                   netcfg_ok ? "PASS" : "FAIL");
            g_dialog_audit_ok = cancel_ok && delete_ok && soil_ok && import_ok && netcfg_ok;
            printf("[WWP Dialogs Summary] cancel=%d delete=%d soil=%d import=%d netcfg=%d -> %s\n",
                   (int)cancel_ok, (int)delete_ok, (int)soil_ok, (int)import_ok, (int)netcfg_ok,
                   g_dialog_audit_ok ? "PASS" : "FAIL");
            fflush(stdout);
            p->quit_posted = true;
            longjmp(g_exit_jmp, 1);
        }
        return;
    }

    if (g_modes_smoke) {
        skip_intro_ticks(p);
        static bool sp_ok = false, mp_ok = false, net_ok = false, opt_ok = false, quit_dlg_ok = false;
        if (g_idle_ticks == 280) {
            g_saw_main_menu = has_main_menu_logo(p);
            WWPWindow* sp = find_visible_button(p, 1000u, "SINGLE");
            click_window_center(p, sp, true);
        } else if (g_idle_ticks == 282) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 330) {
            bool has_quick = find_visible_button(p, 1347u, "Quick") != NULL;
            bool has_tp = find_visible_button(p, 1349u, "Target") != NULL;
            bool has_miss = find_visible_button(p, 1348u, "MISSION") != NULL;
            bool has_dm = find_visible_button(p, 1350u, "DEATHMATCH") != NULL;
            sp_ok = has_quick && has_tp && has_miss && has_dm;
            printf("[WWP Modes] SinglePlayer quick=%d target=%d mission=%d dm=%d -> %s\n",
                   (int)has_quick, (int)has_tp, (int)has_miss, (int)has_dm, sp_ok ? "PASS" : "FAIL");
            fflush(stdout);
            save_shot("modes_sp.ppm");
            WWPWindow* back = find_visible_button(p, 1351u, "BACK");
            click_window_center(p, back, true);
        } else if (g_idle_ticks == 332) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 380) {
            // Click Create single or multiplayer game (ctrl_id 1002)
            WWPWindow* mp = find_visible_button(p, 1002u, NULL);
            if (!mp) mp = find_visible_button(p, 1001u, "Network");
            click_window_center(p, mp, true);
        } else if (g_idle_ticks == 382) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 435) {
            // Verify Multiplayer/Hotseat dialog & assert Terrain rectangle glitch is fixed
            int vis_btns = 0;
            for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                if (p->windows[i].used && p->windows[i].visible && p->windows[i].ctrl_kind == WWP_CTRL_BUTTON)
                    vis_btns++;
            }
            bool no_glitch = true;
            if (g_last_frame && g_last_w >= 800 && g_last_h >= 300) {
                uint32_t sky_px = g_last_frame[43u * g_last_w + 600u] & 0x00ffffffu;
                uint32_t corner_px = g_last_frame[255u * g_last_w + 784u] & 0x00ffffffu;
                if (sky_px == 0x3f3f00u || corner_px == 0x3f3f00u) no_glitch = false;
            }
            mp_ok = (!has_main_menu_logo(p) && vis_btns >= 2 && no_glitch);
            printf("[WWP Modes] Multiplayer screen vis_btns=%d no_glitch=%d -> %s\n",
                   vis_btns, (int)no_glitch, mp_ok ? "PASS" : "FAIL");
            fflush(stdout);
            if (getenv("WWP_DUMP_MP")) wwp_dump_window_tree(p);
            save_shot("modes_mp.ppm");
            WWPWindow* back = find_visible_button(p, 1215u, NULL);
            click_window_center(p, back, true);
        } else if (g_idle_ticks == 437) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 495) {
            // Navigate to Network / LAN screen (ctrl_id 1001)
            WWPWindow* net_btn = find_visible_button(p, 1001u, "Network");
            click_window_center(p, net_btn, true);
        } else if (g_idle_ticks == 497) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 555) {
            int vis_btns = 0;
            for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                if (p->windows[i].used && p->windows[i].visible && p->windows[i].ctrl_kind == WWP_CTRL_BUTTON)
                    vis_btns++;
            }
            net_ok = (!has_main_menu_logo(p) && vis_btns >= 2);
            printf("[WWP Modes] Network screen vis_btns=%d -> %s\n", vis_btns, net_ok ? "PASS" : "FAIL");
            fflush(stdout);
            if (getenv("WWP_DUMP_SWEEP")) wwp_dump_window_tree(p);
            save_shot("modes_network.ppm");
            WWPWindow* back = find_visible_button(p, 1215u, NULL);
            if (!back) back = find_visible_button(p, 1351u, "BACK");
            if (!back) back = find_visible_button(p, 2u, NULL);
            click_window_center(p, back, true);
        } else if (g_idle_ticks == 557) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 615) {
            // Navigate to Options / Config screen (ctrl_id 1004)
            WWPWindow* opt_btn = find_visible_button(p, 1004u, "Config");
            click_window_center(p, opt_btn, true);
        } else if (g_idle_ticks == 617) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 675) {
            int vis_btns = 0;
            for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                if (p->windows[i].used && p->windows[i].visible && p->windows[i].ctrl_kind == WWP_CTRL_BUTTON)
                    vis_btns++;
            }
            opt_ok = (!has_main_menu_logo(p) && vis_btns >= 2);
            printf("[WWP Modes] Options screen vis_btns=%d -> %s\n", vis_btns, opt_ok ? "PASS" : "FAIL");
            fflush(stdout);
            if (getenv("WWP_DUMP_SWEEP")) wwp_dump_window_tree(p);
            save_shot("modes_options.ppm");
            WWPWindow* back = find_visible_button(p, 1215u, NULL);
            if (!back) back = find_visible_button(p, 1351u, "BACK");
            if (!back) back = find_visible_button(p, 2u, NULL);
            click_window_center(p, back, true);
        } else if (g_idle_ticks == 677) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 735) {
            // Open Quit X dialog (ctrl_id 1215) to verify clean rendering & responsiveness
            WWPWindow* qbtn = find_visible_button(p, 1215u, "QUIT");
            click_window_center(p, qbtn, true);
        } else if (g_idle_ticks == 737) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 785) {
            int vis_btns = 0;
            for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                if (p->windows[i].used && p->windows[i].visible && p->windows[i].ctrl_kind == WWP_CTRL_BUTTON)
                    vis_btns++;
            }
            quit_dlg_ok = (vis_btns >= 2);
            printf("[WWP Modes] Quit dialog vis_btns=%d -> %s\n", vis_btns, quit_dlg_ok ? "PASS" : "FAIL");
            fflush(stdout);
            save_shot("modes_quit_dlg.ppm");
            g_modes_ok = g_saw_main_menu && sp_ok && mp_ok && net_ok && opt_ok && quit_dlg_ok;
            p->quit_posted = true;
            longjmp(g_exit_jmp, 1);
        }
        return;
    }

    if (g_playtest) {
        skip_intro_ticks(p);
        static unsigned match_tick = 0;
        static unsigned quit_tick = 0;
        static WWPWeaponPanelInfo wp_info;
        static int32_t esc_x = 0, esc_y = 0, esc_w = 0, esc_h = 0;
        static uint32_t esc_st = 0;

        if (g_idle_ticks == 280) {
            g_saw_main_menu = has_main_menu_logo(p);
            save_shot("main_menu.ppm");
            WWPWindow* sp = find_visible_button(p, 1000u, "SINGLE");
            click_window_center(p, sp, true);
        } else if (g_idle_ticks == 282) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 340) {
            WWPWindow* qg = find_visible_button(p, 1347u, "Quick");
            printf("[WWP Playtest] Clicking Quick Game...\n"); fflush(stdout);
            click_window_center(p, qg, true);
        } else if (g_idle_ticks == 342) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks > 420 && !g_saw_match) {
            uint32_t nb = count_nonblack(g_last_frame, g_last_w, g_last_h);
            if (wwp_is_in_match(p) && nb > 250000u) {
                g_saw_match = true;
                match_tick = g_idle_ticks;
                printf("[WWP Playtest] LIVE MATCH LOADED at tick=%u (nonblack=%u, landgen_runs=%u)!\n",
                       g_idle_ticks, nb, p->landgen_runs);
                fflush(stdout);
            } else if (g_idle_ticks >= 1600) {
                fprintf(stderr, "[WWP Playtest] Timed out waiting for live match\n");
                g_test_ok = false;
                longjmp(g_exit_jmp, 1);
            }
        } else if (g_saw_match && !quit_tick) {
            static unsigned player_turn_tick = 0;
            static bool did_pan = false;
            unsigned dt = g_idle_ticks - match_tick;
            if (dt == 35) {
                save_shot("in_match.ppm");
                // Test 1:1 camera pan + refocus
                wwp_ui_pan_camera(p, -120, -40);
                did_pan = true;
            } else if (dt == 45 && did_pan) {
                wwp_ui_refocus_camera(p);
            }
            // Probe Right-Click periodically until Player One's human turn opens the Weapon Panel
            // (handles both turn orders regardless of whether CPU or Player One goes first!)
            if (!player_turn_tick && dt >= 80 && dt <= 1400) {
                unsigned phase = (dt - 80) % 160;
                if (phase == 0) {
                    wwp_inject_mouse_button(p, 1, true, 640, 360);
                } else if (phase == 4) {
                    wwp_inject_mouse_button(p, 1, false, 640, 360);
                } else if (phase >= 20 && phase <= 50 && wwp_ui_get_weapon_panel_info(p, &wp_info)) {
                    player_turn_tick = g_idle_ticks;
                    g_saw_wp = true;
                    printf("[WWP Playtest] Weapon Panel OPEN at tick=%u (dt=%u) rect=(%d,%d %dx%d) slide=0x%x!\n",
                           g_idle_ticks, dt, wp_info.panel_x, wp_info.panel_y,
                           wp_info.panel_w, wp_info.panel_h, wp_info.slide_t);
                    fflush(stdout);
                    save_shot("weapon_panel.ppm");
                }
            }
            if (player_turn_tick) {
                unsigned pt = g_idle_ticks - player_turn_tick;
                if (pt == 5) {
                    // 1-tap weapon select inside panel
                    wwp_inject_mouse_button(p, 0, true, wp_info.panel_x + 40, wp_info.panel_y + 40);
                } else if (pt == 8) {
                    wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
                } else if (pt == 20) {
                    // Close Weapon Panel if still open
                    if (wwp_ui_get_weapon_panel_info(p, &wp_info)) {
                        wwp_inject_mouse_button(p, 1, true, 640, 360);
                    }
                } else if (pt == 24) {
                    wwp_inject_mouse_button(p, 1, false, 640, 360);
                } else if (pt == 35) {
                    // Move right + jump
                    wwp_inject_key(p, 0x27u, true);
                } else if (pt == 45) {
                    wwp_inject_key(p, 0x27u, false);
                    wwp_inject_key(p, 0x0du, true); // VK_RETURN jump
                } else if (pt == 48) {
                    wwp_inject_key(p, 0x0du, false);
                } else if (pt == 75) {
                    wwp_inject_key(p, 0x1bu, true);
                } else if (pt == 78) {
                    wwp_inject_key(p, 0x1bu, false);
                } else if (pt == 100) {
                    if (wwp_ui_is_esc_menu_open(p) &&
                        wwp_ui_get_esc_menu_rect(p, &esc_x, &esc_y, &esc_w, &esc_h, &esc_st)) {
                        g_saw_esc = true;
                        printf("[WWP Playtest] Esc Pause Menu OPEN state=%u rect=(%d,%d %dx%d)\n",
                               esc_st, esc_x, esc_y, esc_w, esc_h);
                        fflush(stdout);
                    }
                    save_shot("pause_menu.ppm");
                    // Tap "Force Sudden Death" (top half of Esc Pause Menu) and HOLD for 6 ticks (~120ms)
                    // mimicking a real Android finger tap to prove Confirm Popup does NOT auto-dismiss!
                    if (g_saw_esc) {
                        int32_t sd_x = esc_x + esc_w / 2;
                        int32_t sd_y = esc_y + esc_h / 4;
                        wwp_inject_mouse_move(p, sd_x, sd_y);
                        wwp_inject_mouse_button(p, 0, true, sd_x, sd_y);
                    }
                } else if (pt == 106) {
                    wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
                } else if (pt == 140) {
                    int32_t cx = 0, cy = 0, cw = 0, ch = 0;
                    uint32_t cst = 0;
                    if (wwp_ui_get_esc_menu_rect(p, &cx, &cy, &cw, &ch, &cst) && cst == 2u) {
                        g_saw_confirm = true;
                        printf("[WWP Playtest] Confirm Popup STAYED OPEN state=%u rect=(%d,%d %dx%d)!\n",
                               cst, cx, cy, cw, ch);
                        fflush(stdout);
                        save_shot("confirm_popup.ppm");
                        // Tap "Yes" (left half of Confirm Popup)
                        int32_t yes_x = cx + cw / 4;
                        int32_t yes_y = cy + (ch * 3) / 4;
                        wwp_inject_mouse_move(p, yes_x, yes_y);
                        wwp_inject_mouse_button(p, 0, true, yes_x, yes_y);
                    } else {
                        printf("[WWP Playtest] WARNING: Confirm Popup did not stay open (cst=%u)\n", cst);
                        fflush(stdout);
                    }
                } else if (pt == 143) {
                    wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
                } else if (pt == 160) {
                    bool qm = wwp_ui_quit_match_to_menu(p);
                    printf("[WWP Playtest] wwp_ui_quit_match_to_menu() -> %d\n", (int)qm);
                    fflush(stdout);
                    quit_tick = g_idle_ticks;
                }
            } else if (dt == 1450) {
                // Fallback if CPU turn took extra long: still test Esc + Quit-to-Menu
                wwp_inject_key(p, 0x1bu, true);
            } else if (dt == 1452) {
                wwp_inject_key(p, 0x1bu, false);
            } else if (dt == 1475) {
                if (wwp_ui_is_esc_menu_open(p) &&
                    wwp_ui_get_esc_menu_rect(p, &esc_x, &esc_y, &esc_w, &esc_h, &esc_st)) {
                    g_saw_esc = true;
                }
                save_shot("pause_menu.ppm");
                (void)wwp_ui_quit_match_to_menu(p);
                quit_tick = g_idle_ticks;
            }
        } else if (quit_tick) {
            static unsigned returned_tick = 0;
            if (!returned_tick && !wwp_is_in_match(p)) {
                returned_tick = g_idle_ticks;
                g_saw_quit_to_menu = true;
                printf("[WWP Playtest] Cleanly returned to frontend menu after %u ticks! audio_peak=%.4f\n",
                       g_idle_ticks - quit_tick, g_audio_peak);
                fflush(stdout);
            } else if (returned_tick &&
                       ((g_idle_ticks >= returned_tick + 40 && count_nonblack(g_last_frame, g_last_w, g_last_h) > 200000u) ||
                        g_idle_ticks >= returned_tick + 180)) {
                save_shot("after_quit_to_menu.ppm");
                p->quit_posted = true;
                longjmp(g_exit_jmp, 1);
            } else if (!returned_tick && g_idle_ticks > quit_tick + 300) {
                fprintf(stderr, "[WWP Playtest] Timed out returning to frontend menu\n");
                g_test_ok = false;
                longjmp(g_exit_jmp, 1);
            }
        }
        return;
    }

    if (g_lan_host || g_lan_client) {
        skip_intro_ticks(p);
        static bool entered_lan_lobby = false;
        static bool host_started = false;
        static bool client_clicked_game = false;
        static bool saw_connect_dlg = false;
        static unsigned client_join_tick = 0;
        static unsigned done_wait_ticks = 0;

        // Helper: find visible control by id (any kind)
        WWPWindow* ctrl_1080 = NULL; // Nickname EDIT on DLG 140
        WWPWindow* ctrl_1090 = NULL; // Host Game button on DLG 142
        WWPWindow* ctrl_1088 = NULL; // Games ListBox on DLG 142
        WWPWindow* ctrl_1695 = NULL; // Cancel button inside CConnectDlg (DLG 322)
        WWPWindow* ctrl_1114 = NULL; // Refresh Lists button on DLG 142
        WWPWindow* ctrl_1017 = NULL; // Game lobby start/ready/leave controls (DLG 143 / CMultiPlay)
        for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
            WWPWindow* w = &p->windows[i];
            if (!w->used || !w->visible) continue;
            if (w->ctrl_id == 1080u && w->ctrl_kind == WWP_CTRL_EDIT) ctrl_1080 = w;
            else if (w->ctrl_id == 1090u && w->ctrl_kind == WWP_CTRL_BUTTON) ctrl_1090 = w;
            else if (w->ctrl_id == 1088u) ctrl_1088 = w;
            else if (w->ctrl_id == 1695u) ctrl_1695 = w;
            else if (w->ctrl_id == 1114u && w->ctrl_kind == WWP_CTRL_BUTTON) ctrl_1114 = w;
            else if (w->ctrl_id == 1251u || w->ctrl_id == 1254u || w->ctrl_id == 1499u || w->ctrl_id == 1543u) ctrl_1017 = w;
        }
        if (ctrl_1695) saw_connect_dlg = true;

        // 1. Main Menu -> Network (ctrl_id 1001)
        if (g_idle_ticks == 280) {
            WWPWindow* net_btn = find_visible_button(p, 1001u, "Network");
            click_window_center(p, net_btn, true);
        } else if (g_idle_ticks == 282) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks == 340 && ctrl_1080) {
            // Focus nickname EDIT and type Host / Guest
            click_window_center(p, ctrl_1080, true);
        } else if (g_idle_ticks == 342 && ctrl_1080) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
            const char* nick = g_lan_host ? "HostP1" : "GuestP2";
            for (int k = 0; k < 20; k++) wwp_inject_char(p, 8u);
            for (const char* q = nick; *q; q++) wwp_inject_char(p, (uint32_t)(unsigned char)*q);
        } else if (g_idle_ticks == 360) {
            // Click Local Network / Wi-Fi LAN Game (ctrl_id 1050)
            WWPWindow* lan_btn = find_visible_button(p, 1050u, NULL);
            click_window_center(p, lan_btn, true);
        } else if (g_idle_ticks == 362) {
            wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
        } else if (g_idle_ticks >= 410) {
            if (ctrl_1090 && !entered_lan_lobby) {
                entered_lan_lobby = true;
                printf("[WWP LAN %s] Entered LAN Lobby (DLG 142) at tick %u\n",
                       g_lan_host ? "Host" : "Client", g_idle_ticks);
                fflush(stdout);
                if (g_lan_client) save_shot("lan_client_lobby.ppm");
            }
            if (g_lan_host) {
                static bool host_team_picked = false;
                static unsigned host_start_tick = 0;
                static bool host_clicked_start = false;
                static unsigned host_match_ticks = 0;
                if (entered_lan_lobby && !host_started && ctrl_1090) {
                    host_started = true;
                    printf("[WWP LAN Host] Clicking Host Game (id=1090)...\n");
                    fflush(stdout);
                    click_window_center(p, ctrl_1090, true);
                } else if (host_started && g_idle_ticks == 415) {
                    wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
                } else if (host_started && !ctrl_1090 && ctrl_1017 && !host_clicked_start) {
                    // Host has transitioned into the live multiplayer game setup lobby!
                    if (g_lan_ready_file) {
                        struct stat st;
                        if (stat(g_lan_ready_file, &st) != 0) {
                            save_shot("lan_host_lobby.ppm");
                            FILE* rf = fopen(g_lan_ready_file, "wb");
                            if (rf) { fputs("HOST_READY\n", rf); fclose(rf); }
                            printf("[WWP LAN Host] Live Host Lobby ready! Waiting for client...\n");
                            fflush(stdout);
                        }
                    }
                    if (!host_team_picked && g_idle_ticks >= 480) {
                        host_team_picked = true;
                        // Pick first team in Barracks listbox
                        wwp_inject_mouse_move(p, 80, 165);
                        wwp_inject_mouse_button(p, 0, true, 80, 165);
                    } else if (host_team_picked && g_idle_ticks == 482) {
                        wwp_inject_mouse_button(p, 0, false, 80, 165);
                    } else if (host_team_picked && g_idle_ticks == 500) {
                        // Probe clicking START while disabled (before client joins & host is ready):
                        // Win32 WS_DISABLED filtering must block this click so the lobby stays open!
                        wwp_inject_mouse_move(p, 602, 448);
                        wwp_inject_mouse_button(p, 0, true, 602, 448);
                    } else if (host_team_picked && g_idle_ticks == 502) {
                        wwp_inject_mouse_button(p, 0, false, 602, 448);
                    }
                    if (g_lan_done_file) {
                        struct stat st;
                        if (stat(g_lan_done_file, &st) == 0) {
                            ++done_wait_ticks;
                            if (done_wait_ticks == 20) {
                                // Click Ready lightbulb on Host (~548, 448) AFTER client joined & readied up
                                wwp_inject_mouse_move(p, 548, 448);
                                wwp_inject_mouse_button(p, 0, true, 548, 448);
                            } else if (done_wait_ticks == 22) {
                                wwp_inject_mouse_button(p, 0, false, 548, 448);
                            } else if (done_wait_ticks == 45) {
                                save_shot("lan_host_with_client.ppm");
                                // Click now-enabled START checkmark (~602, 448)
                                printf("[WWP LAN Host] Both players ready -> clicking START (602,448)...\n");
                                fflush(stdout);
                                wwp_inject_mouse_move(p, 602, 448);
                                wwp_inject_mouse_button(p, 0, true, 602, 448);
                                host_start_tick = g_idle_ticks;
                            } else if (host_start_tick && g_idle_ticks == host_start_tick + 2) {
                                wwp_inject_mouse_button(p, 0, false, 602, 448);
                                host_clicked_start = true;
                            }
                        }
                    }
                } else if (host_clicked_start) {
                    if (wwp_ui_is_match_ready(p) && count_nonblack(g_last_frame, g_last_w, g_last_h) > 200000u) {
                        if (++host_match_ticks == 25) {
                            printf("[WWP LAN Host] LIVE LAN MATCH STARTED at tick=%u -> PASS!\n", g_idle_ticks);
                            fflush(stdout);
                            save_shot("lan_host_match.ppm");
                            g_lan_ok = true;
                            p->quit_posted = true;
                            longjmp(g_exit_jmp, 1);
                        }
                    }
                }
                // Pace wall-clock slightly so real sockets can talk across processes
                usleep(10000);
                if (g_idle_ticks > 2000) {
                    fprintf(stderr, "[WWP LAN Host] Timed out (clicked_start=%d in_match=%d ready=%d)\n",
                            (int)host_clicked_start, (int)wwp_is_in_match(p), (int)wwp_ui_is_match_ready(p));
                    wwp_dump_window_tree(p);
                    g_test_ok = false;
                    longjmp(g_exit_jmp, 1);
                }
            } else {
                // Client: wait for Host ready file, refresh lists, then double-click game row 0 in ctrl_1088
                bool host_ready = true;
                if (g_lan_ready_file) {
                    struct stat st;
                    host_ready = (stat(g_lan_ready_file, &st) == 0);
                }
                static unsigned ready_tick = 0;
                static bool client_ready_sent = false;
                static unsigned client_match_ticks = 0;
                if (host_ready && entered_lan_lobby && !ready_tick) {
                    ready_tick = g_idle_ticks;
                    if (ctrl_1114) {
                        printf("[WWP LAN Client] Host ready -> clicking Refresh Lists (id=1114)...\n");
                        fflush(stdout);
                        click_window_center(p, ctrl_1114, true);
                    }
                } else if (ready_tick && g_idle_ticks == ready_tick + 2) {
                    wwp_inject_mouse_button(p, 0, false, p->mouse_x, p->mouse_y);
                } else if (ready_tick && !client_clicked_game && ctrl_1088 &&
                           (g_idle_ticks == ready_tick + 50 || g_idle_ticks == ready_tick + 120 ||
                            g_idle_ticks == ready_tick + 200)) {
                    // Double-click first game entry in Games ListBox (ctrl_1088)
                    extern void wwp_ui_get_window_origin(WWPProcess* p, uint32_t hwnd, int32_t* out_x, int32_t* out_y);
                    int32_t ox = 0, oy = 0;
                    wwp_ui_get_window_origin(p, ctrl_1088->hwnd, &ox, &oy);
                    // Below the 17px header control (id=2008) inside ctrl_1088
                    int32_t gx = ox + 60, gy = oy + 26;
                    printf("[WWP LAN Client] Double-clicking discovered LAN game in ctrl_1088 at (%d,%d)...\n", gx, gy);
                    fflush(stdout);
                    save_shot("lan_client_discovered.ppm");
                    wwp_inject_mouse_move(p, gx, gy);
                    wwp_inject_mouse_button(p, 0, true, gx, gy);
                    wwp_inject_mouse_button(p, 0, false, gx, gy);
                    wwp_inject_mouse_dblclk(p, 0, gx, gy);
                    wwp_inject_mouse_button(p, 0, false, gx, gy);
                    client_join_tick = g_idle_ticks;
                }
                if (ctrl_1695) {
                    if (!client_clicked_game) {
                        client_clicked_game = true;
                        printf("[WWP LAN Client] CConnectDlg visible! (no RunModalLoop livelock)\n");
                        fflush(stdout);
                        save_shot("lan_connecting.ppm");
                    }
                }
                if (ready_tick && !ctrl_1090 && !ctrl_1695 && ctrl_1017 && !client_ready_sent && g_idle_ticks > ready_tick + 52) {
                    // Client entered Host's live multiplayer lobby: pick team 2 and click Ready lightbulb!
                    ++done_wait_ticks;
                    if (done_wait_ticks == 30) {
                        wwp_inject_mouse_move(p, 80, 180);
                        wwp_inject_mouse_button(p, 0, true, 80, 180);
                    } else if (done_wait_ticks == 32) {
                        wwp_inject_mouse_button(p, 0, false, 80, 180);
                    } else if (done_wait_ticks == 50) {
                        wwp_inject_mouse_move(p, 608, 448);
                        wwp_inject_mouse_button(p, 0, true, 608, 448);
                    } else if (done_wait_ticks == 52) {
                        wwp_inject_mouse_button(p, 0, false, 608, 448);
                    } else if (done_wait_ticks == 75) {
                        save_shot("lan_client_joined.ppm");
                        if (g_lan_done_file) {
                            FILE* df = fopen(g_lan_done_file, "wb");
                            if (df) { fputs("CLIENT_READY\n", df); fclose(df); }
                        }
                        printf("[WWP LAN Client] Team selected & Ready! Waiting for Host START...\n");
                        fflush(stdout);
                        client_ready_sent = true;
                    }
                } else if (client_ready_sent) {
                    if (wwp_ui_is_match_ready(p) && count_nonblack(g_last_frame, g_last_w, g_last_h) > 200000u) {
                        if (++client_match_ticks == 25) {
                            printf("[WWP LAN Client] LIVE LAN MATCH STARTED at tick=%u -> PASS!\n", g_idle_ticks);
                            fflush(stdout);
                            save_shot("lan_client_match.ppm");
                            g_lan_ok = true;
                            p->quit_posted = true;
                            longjmp(g_exit_jmp, 1);
                        }
                    }
                }
                usleep(10000);
                if (g_idle_ticks > 2000) {
                    fprintf(stderr, "[WWP LAN Client] Timed out (ready_sent=%d in_match=%d ready=%d)\n",
                            (int)client_ready_sent, (int)wwp_is_in_match(p), (int)wwp_ui_is_match_ready(p));
                    wwp_dump_window_tree(p);
                    g_test_ok = false;
                    longjmp(g_exit_jmp, 1);
                }
            }
        }
        return;
    }

    if (g_verify_saves) {
        skip_intro_ticks(p);
        if (g_idle_ticks == 280) {
            g_saw_main_menu = has_main_menu_logo(p);
            p->quit_posted = true;
            longjmp(g_exit_jmp, 1);
        }
        return;
    }

    if (g_idle_ticks >= 120) {
        save_shot("idle_end.ppm");
        p->quit_posted = true;
        longjmp(g_exit_jmp, 1);
    }
}

// ---------------- Self-Test: WSOCK32 + WSAAccept Loopback ----------------
static int run_net_loopback_test(void) {
    uint8_t* arena = (uint8_t*)mmap(NULL, WWP_ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED) return 1;
    WWPProcess* proc = (WWPProcess*)calloc(1, sizeof(WWPProcess));
    wwp_process_init(proc, arena, NULL, NULL);
    CpuContext* c = &proc->cpu;

    uint32_t wsadata = wwp_heap_alloc(proc, 512, true);
    push32(c, wsadata); push32(c, 0x0202u); push32(c, 0xdead0001u);
    wwp_net_call(proc, "WSOCK32.dll", "WSAStartup");
    if (c->eax != 0u) { fprintf(stderr, "[WWP NetTest] WSAStartup failed\n"); return 1; }

    push32(c, 6u); push32(c, 1u); push32(c, 2u); push32(c, 0xdead0002u);
    wwp_net_call(proc, "WSOCK32.dll", "socket");
    uint32_t srv = c->eax;

    uint32_t sa = wwp_heap_alloc(proc, 16, true);
    mem_wr16(arena, sa + 0u, 2u);
    mem_wr16(arena, sa + 2u, 0u);
    mem_wr32(arena, sa + 4u, 0x0100007fu);
    push32(c, 16u); push32(c, sa); push32(c, srv); push32(c, 0xdead0003u);
    wwp_net_call(proc, "WSOCK32.dll", "bind");
    if (c->eax != 0u) { fprintf(stderr, "[WWP NetTest] bind failed\n"); return 1; }

    uint32_t slen = wwp_heap_alloc(proc, 4, true);
    mem_wr32(arena, slen, 16u);
    push32(c, slen); push32(c, sa); push32(c, srv); push32(c, 0xdead0004u);
    wwp_net_call(proc, "WSOCK32.dll", "getsockname");
    uint16_t bound_port = mem_rd16(arena, sa + 2u);

    push32(c, 4u); push32(c, srv); push32(c, 0xdead0005u);
    wwp_net_call(proc, "WSOCK32.dll", "listen");

    push32(c, 6u); push32(c, 1u); push32(c, 2u); push32(c, 0xdead0006u);
    wwp_net_call(proc, "WSOCK32.dll", "socket");
    uint32_t cli = c->eax;

    mem_wr16(arena, sa + 2u, bound_port);
    push32(c, 16u); push32(c, sa); push32(c, cli); push32(c, 0xdead0007u);
    wwp_net_call(proc, "WSOCK32.dll", "connect");

    push32(c, 0u); push32(c, 0u); push32(c, slen); push32(c, sa); push32(c, srv); push32(c, 0xdead0008u);
    wwp_net_call(proc, "WS2_32.dll", "WSAAccept");
    uint32_t acc = c->eax;
    if (acc == 0xffffffffu) { fprintf(stderr, "[WWP NetTest] WSAAccept failed\n"); return 1; }

    uint32_t tx = wwp_heap_alloc(proc, 32, true);
    uint32_t rx = wwp_heap_alloc(proc, 32, true);
    strcpy((char*)(arena + tx), "WWP_PING");
    push32(c, 0u); push32(c, 9u); push32(c, tx); push32(c, cli); push32(c, 0xdead0009u);
    wwp_net_call(proc, "WSOCK32.dll", "send");

    push32(c, 0u); push32(c, 32u); push32(c, rx); push32(c, acc); push32(c, 0xdead000au);
    wwp_net_call(proc, "WSOCK32.dll", "recv");
    bool tcp_ok = (strcmp((const char*)(arena + rx), "WWP_PING") == 0);

    // Verify WSOCK32.dll!shutdown (ordinal 22) cleans up cleanly without ESP corruption
    uint32_t esp_before = c->esp;
    push32(c, 2u); push32(c, cli); push32(c, 0xdead000bu);
    bool sh_handled = wwp_net_call(proc, "WSOCK32.dll", "ord_22");
    bool sh_ok = sh_handled && (c->eax == 0u) && (c->esp == esp_before);

    // Verify IPHLPAPI.DLL!GetIpAddrTable returns valid LAN/loopback IPv4 entry
    uint32_t tbl = wwp_heap_alloc(proc, 64, true);
    uint32_t tlen = wwp_heap_alloc(proc, 4, true);
    mem_wr32(arena, tlen, 64u);
    push32(c, 0u); push32(c, tlen); push32(c, tbl); push32(c, 0xdead000cu);
    bool ip_handled = wwp_net_call(proc, "IPHLPAPI.DLL", "GetIpAddrTable");
    bool ip_ok = ip_handled && (c->eax == 0u) && (mem_rd32(arena, tbl) == 1u) && (mem_rd32(arena, tbl + 4u) != 0u);

    // Verify WSAAsyncSelect non-blocking connect() + edge-triggered FD_ACCEPT / FD_READ / FD_CLOSE!
    // (Regression test for w2.exe RunModalLoop livelock and connect()==0 rejection.)
    push32(c, 6u); push32(c, 1u); push32(c, 2u); push32(c, 0xdead0020u);
    wwp_net_call(proc, "WSOCK32.dll", "socket");
    uint32_t asrv = c->eax;
    mem_wr16(arena, sa + 0u, 2u);
    mem_wr16(arena, sa + 2u, 0u);
    mem_wr32(arena, sa + 4u, 0x0100007fu);
    push32(c, 16u); push32(c, sa); push32(c, asrv); push32(c, 0xdead0021u);
    wwp_net_call(proc, "WSOCK32.dll", "bind");
    mem_wr32(arena, slen, 16u);
    push32(c, slen); push32(c, sa); push32(c, asrv); push32(c, 0xdead0022u);
    wwp_net_call(proc, "WSOCK32.dll", "getsockname");
    uint16_t aport = mem_rd16(arena, sa + 2u);
    push32(c, 4u); push32(c, asrv); push32(c, 0xdead0023u);
    wwp_net_call(proc, "WSOCK32.dll", "listen");
    push32(c, 0x3fu); push32(c, 0x47bu); push32(c, 0x10002u); push32(c, asrv); push32(c, 0xdead0024u);
    wwp_net_call(proc, "WSOCK32.dll", "WSAAsyncSelect");

    push32(c, 6u); push32(c, 1u); push32(c, 2u); push32(c, 0xdead0025u);
    wwp_net_call(proc, "WSOCK32.dll", "socket");
    uint32_t acli = c->eax;
    push32(c, 0x3fu); push32(c, 0x47bu); push32(c, 0x10002u); push32(c, acli); push32(c, 0xdead0026u);
    wwp_net_call(proc, "WSOCK32.dll", "WSAAsyncSelect");

    // Regression check: a freshly bound, unconnected TCP socket MUST NOT fire a bogus FD_CLOSE!
    mem_wr16(arena, sa + 2u, 0u);
    push32(c, 16u); push32(c, sa); push32(c, acli); push32(c, 0xdead0026u);
    wwp_net_call(proc, "WSOCK32.dll", "bind");
    proc->msg_head = proc->msg_tail = proc->msg_count = 0;
    for (int k = 0; k < 5; k++) wwp_net_poll(proc);
    bool no_bogus_close = (proc->msg_count == 0);

    proc->msg_head = proc->msg_tail = proc->msg_count = 0;
    mem_wr16(arena, sa + 2u, aport);
    push32(c, 16u); push32(c, sa); push32(c, acli); push32(c, 0xdead0027u);
    wwp_net_call(proc, "WSOCK32.dll", "connect");
    uint32_t nb_conn_ret = c->eax;
    push32(c, 0xdead0028u);
    wwp_net_call(proc, "WSOCK32.dll", "WSAGetLastError");
    uint32_t nb_conn_err = c->eax;
    bool nb_connect_ok = no_bogus_close && (nb_conn_ret == 0xffffffffu && nb_conn_err == 10035u);

    // Poll 20 times WITHOUT calling accept(): must get at most ONE FD_CONNECT and ONE FD_ACCEPT!
    for (int k = 0; k < 20; k++) { wwp_net_poll(proc); usleep(500); }
    int fd_conn_cnt = 0, fd_acc_cnt = 0;
    for (uint32_t i = 0; i < proc->msg_count; i++) {
        WWPMsg m = proc->msgs[(proc->msg_head + i) % WWP_MAX_MSGS];
        if (m.msg == 0x47bu && m.wparam == acli && (m.lparam & 0xffffu) == 0x10u) fd_conn_cnt++;
        if (m.msg == 0x47bu && m.wparam == asrv && (m.lparam & 0xffffu) == 0x08u) fd_acc_cnt++;
    }
    bool async_connect_ok = nb_connect_ok && (fd_conn_cnt == 1) && (fd_acc_cnt == 1);

    push32(c, 0u); push32(c, 0u); push32(c, slen); push32(c, sa); push32(c, asrv); push32(c, 0xdead0029u);
    wwp_net_call(proc, "WS2_32.dll", "WSAAccept");
    uint32_t aacc = c->eax;
    push32(c, 0x23u); push32(c, 0x47bu); push32(c, 0x10002u); push32(c, aacc); push32(c, 0xdead002au);
    wwp_net_call(proc, "WSOCK32.dll", "WSAAsyncSelect");

    // Send data from client, then poll 20 times WITHOUT recv(): FD_READ must fire ONCE (no RunModalLoop flood!)
    proc->msg_head = proc->msg_tail = proc->msg_count = 0;
    push32(c, 0u); push32(c, 9u); push32(c, tx); push32(c, acli); push32(c, 0xdead002bu);
    wwp_net_call(proc, "WSOCK32.dll", "send");
    for (int k = 0; k < 20; k++) { wwp_net_poll(proc); usleep(500); }
    int fd_read_cnt = 0;
    for (uint32_t i = 0; i < proc->msg_count; i++) {
        WWPMsg m = proc->msgs[(proc->msg_head + i) % WWP_MAX_MSGS];
        if (m.msg == 0x47bu && m.wparam == aacc && (m.lparam & 0xffffu) == 0x01u) fd_read_cnt++;
    }
    // Now peer closes while unread bytes are still sitting in kernel buffer: FD_CLOSE must still arrive once!
    push32(c, 1u); push32(c, acli); push32(c, 0xdead002cu);
    wwp_net_call(proc, "WSOCK32.dll", "shutdown");
    for (int k = 0; k < 10; k++) { wwp_net_poll(proc); usleep(500); }
    int fd_close_cnt = 0;
    for (uint32_t i = 0; i < proc->msg_count; i++) {
        WWPMsg m = proc->msgs[(proc->msg_head + i) % WWP_MAX_MSGS];
        if (m.msg == 0x47bu && m.wparam == aacc && (m.lparam & 0xffffu) == 0x20u) fd_close_cnt++;
    }
    // Verify recv() immediately re-posts FD_READ via FIONREAD when unread bytes remain
    // (and subsequent wwp_net_poll() does not flood duplicates)
    proc->msg_head = proc->msg_tail = proc->msg_count = 0;
    push32(c, 0u); push32(c, 4u); push32(c, rx); push32(c, aacc); push32(c, 0xdead002du);
    wwp_net_call(proc, "WSOCK32.dll", "recv");
    wwp_net_poll(proc);
    int fd_rearm_cnt = 0;
    for (uint32_t i = 0; i < proc->msg_count; i++) {
        WWPMsg m = proc->msgs[(proc->msg_head + i) % WWP_MAX_MSGS];
        if (m.msg == 0x47bu && m.wparam == aacc && (m.lparam & 0xffffu) == 0x01u) fd_rearm_cnt++;
    }
    bool async_edge_ok = (fd_read_cnt == 1) && (fd_close_cnt == 1) && (fd_rearm_cnt == 1);

    // Verify active TCP detection, TCP_INFO RTT query, and sub-millisecond ppoll wakeup
    bool lan_active_ok = wwp_net_has_active_tcp(proc);
    int lan_rtt = wwp_net_get_lan_rtt_ms(proc);
    struct timespec tw0, tw1;
    clock_gettime(CLOCK_MONOTONIC, &tw0);
    bool woke = wwp_net_wait_us(proc, -1, 50000u);
    clock_gettime(CLOCK_MONOTONIC, &tw1);
    double wake_ms = ((double)(tw1.tv_sec - tw0.tv_sec) * 1000.0) +
                     ((double)(tw1.tv_nsec - tw0.tv_nsec) / 1000000.0);
    bool wait_ok = woke && (wake_ms < 5.0);

    // Verify GetUserNameA generates unique Worm* nickname instead of hardcoded "Player"
    uint32_t un_buf = wwp_heap_alloc(proc, 32, true);
    uint32_t un_len = wwp_heap_alloc(proc, 4, true);
    mem_wr32(arena, un_len, 32u);
    push32(c, un_len); push32(c, un_buf); push32(c, 0xdead002fu);
    wwp_advapi32_call(proc, "GetUserNameA");
    const char* uname = (const char*)(arena + un_buf);
    bool uname_ok = (strncmp(uname, "Worm", 4) == 0) && (strcmp(uname, "Player") != 0);

    uint32_t ipstr = wwp_heap_alloc(proc, 32, true);
    strcpy((char*)(arena + ipstr), "  192.168.1.42 \r\n");
    push32(c, ipstr); push32(c, 0xdead002eu);
    wwp_net_call(proc, "WSOCK32.dll", "inet_addr");
    bool trim_ip_ok = (c->eax == 0x2a01a8c0u);

    // Verify UDP LAN discovery socket sendto/recvfrom loopback
    push32(c, 17u); push32(c, 2u); push32(c, 2u); push32(c, 0xdead000du);
    wwp_net_call(proc, "WSOCK32.dll", "socket");
    uint32_t udp_rx = c->eax;
    uint32_t usa = wwp_heap_alloc(proc, 16, true);
    mem_wr16(arena, usa + 0u, 2u);
    mem_wr16(arena, usa + 2u, 0u);
    mem_wr32(arena, usa + 4u, 0x0100007fu);
    push32(c, 16u); push32(c, usa); push32(c, udp_rx); push32(c, 0xdead000eu);
    wwp_net_call(proc, "WSOCK32.dll", "bind");
    mem_wr32(arena, slen, 16u);
    push32(c, slen); push32(c, usa); push32(c, udp_rx); push32(c, 0xdead000fu);
    wwp_net_call(proc, "WSOCK32.dll", "getsockname");

    push32(c, 17u); push32(c, 2u); push32(c, 2u); push32(c, 0xdead0010u);
    wwp_net_call(proc, "WSOCK32.dll", "socket");
    uint32_t udp_tx = c->eax;
    uint32_t utx = wwp_heap_alloc(proc, 32, true);
    uint32_t urx = wwp_heap_alloc(proc, 32, true);
    strcpy((char*)(arena + utx), "WWP_LAN_HELLO");
    push32(c, 16u); push32(c, usa); push32(c, 0u); push32(c, 14u); push32(c, utx); push32(c, udp_tx); push32(c, 0xdead0011u);
    wwp_net_call(proc, "WSOCK32.dll", "sendto");
    mem_wr32(arena, slen, 16u);
    push32(c, slen); push32(c, sa); push32(c, 0u); push32(c, 32u); push32(c, urx); push32(c, udp_rx); push32(c, 0xdead0012u);
    wwp_net_call(proc, "WSOCK32.dll", "recvfrom");
    bool udp_ok = (strcmp((const char*)(arena + urx), "WWP_LAN_HELLO") == 0);

    bool ok = tcp_ok && sh_ok && ip_ok && udp_ok && async_connect_ok && async_edge_ok && trim_ip_ok &&
              lan_active_ok && wait_ok && uname_ok;
    printf("[WWP NetTest] tcp=%d shutdown=%d iphlpapi=%d udp=%d nb_async=%d edge_rearm=%d(r=%d,c=%d,re=%d) "
           "trim_ip=%d lan_active=%d rtt=%dms wake=%.3fms nick='%s' -> %s\n",
           (int)tcp_ok, (int)sh_ok, (int)ip_ok, (int)udp_ok, (int)async_connect_ok,
           (int)async_edge_ok, fd_read_cnt, fd_close_cnt, fd_rearm_cnt, (int)trim_ip_ok,
           (int)lan_active_ok, lan_rtt, wake_ms, uname, ok ? "PASS" : "FAIL");
    wwp_process_destroy(proc);
    free(proc);
    munmap(arena, WWP_ARENA_SIZE);
    return ok ? 0 : 1;
}

// ---------------- Self-Test: In-Process Landgen.exe ----------------
static int run_landgen_test(const char* game_dir) {
    uint8_t* arena = (uint8_t*)mmap(NULL, WWP_ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED) return 1;
    const char* tmp_root = getenv("TMPDIR");
    if (!tmp_root || !tmp_root[0]) tmp_root = "/tmp";
    char save_dir[512];
    snprintf(save_dir, sizeof(save_dir), "%s/wwp_lg_test_XXXXXX", tmp_root);
    if (!mkdtemp(save_dir)) { perror("mkdtemp"); return 1; }

    WWPProcess* proc = (WWPProcess*)calloc(1, sizeof(WWPProcess));
    wwp_process_init(proc, arena, game_dir, save_dir);
    if (!wwp_load_landgen_image(proc, "landgen/image.bin")) {
        fprintf(stderr, "[WWP LandgenTest] Failed to load landgen/image.bin\n");
        return 1;
    }

    int rc1 = wwp_run_landgen(proc, "landgen.exe /preview w2.prv 12345 1 0", NULL);
    char prv_path[512];
    snprintf(prv_path, sizeof(prv_path), "%s/w2.prv", save_dir);
    struct stat st1;
    bool ok1 = (rc1 == 0 && stat(prv_path, &st1) == 0 && st1.st_size > 100);
    printf("[WWP LandgenTest] /preview w2.prv rc=%d size=%ld -> %s\n", rc1, ok1 ? (long)st1.st_size : 0L, ok1 ? "PASS" : "FAIL");

    int rc2 = wwp_run_landgen(proc, "landgen.exe /bridges 1 /water 50 /generate data\\land.dat data\\Level\\Cheese data\\water\\blue 12345 1 0 1 1", NULL);
    char land_path[512];
    snprintf(land_path, sizeof(land_path), "%s/data/land.dat", save_dir);
    struct stat st2;
    bool ok2 = (rc2 == 0 && stat(land_path, &st2) == 0 && st2.st_size > 1000);
    printf("[WWP LandgenTest] /generate data/land.dat rc=%d size=%ld -> %s\n", rc2, ok2 ? (long)st2.st_size : 0L, ok2 ? "PASS" : "FAIL");

    int rc3 = wwp_run_landgen(proc, "landgen.exe /thumbnail w2.thm 12345 1 0", NULL);
    char thm_path[512];
    snprintf(thm_path, sizeof(thm_path), "%s/w2.thm", save_dir);
    struct stat st3;
    bool ok3 = (rc3 == 0 && stat(thm_path, &st3) == 0 && st3.st_size > 100);
    printf("[WWP LandgenTest] /thumbnail w2.thm rc=%d size=%ld -> %s\n", rc3, ok3 ? (long)st3.st_size : 0L, ok3 ? "PASS" : "FAIL");

    wwp_process_destroy(proc);
    free(proc);
    munmap(arena, WWP_ARENA_SIZE);
    return (ok1 && ok2 && ok3) ? 0 : 1;
}

static int run_session(const char* game_dir, const char* save_dir) {
    uint8_t* arena = (uint8_t*)mmap(NULL, WWP_ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED) { perror("mmap"); return 1; }

    FILE* img = fopen("exe/image.bin", "rb");
    if (!img) { perror("exe/image.bin"); munmap(arena, WWP_ARENA_SIZE); return 1; }
    size_t got = fread(arena + WWP_EXE_IMAGE_BASE, 1, WWP_EXE_IMAGE_SIZE, img);
    fclose(img);
    if (got == 0) { fprintf(stderr, "Failed to read exe/image.bin\n"); munmap(arena, WWP_ARENA_SIZE); return 1; }

    g_idle_ticks = 0;
    WWPProcess* proc = (WWPProcess*)calloc(1, sizeof(WWPProcess));
    wwp_process_init(proc, arena, game_dir, save_dir);
    wwp_load_landgen_image(proc, "landgen/image.bin");
    proc->exit_jump = &g_exit_jmp;
    proc->on_present = on_present;
    proc->on_idle = on_idle;

    printf("[WWP Host] Booting w2.exe OEP=0x%08x (save_dir=%s)...\n", WWP_EXE_ENTRY, save_dir);
    fflush(stdout);

    if (setjmp(g_exit_jmp) == 0) {
        push32(&proc->cpu, 0xdeadbeefu);
        recomp_dispatch(&proc->cpu, WWP_EXE_ENTRY);
    }

    if (g_test_quit && proc->quit_posted && g_test_ok) {
        g_saw_clean_exit = true;
    }
    printf("[WWP Host] Finished (frames=%llu, landgen_runs=%u, quit_posted=%d, exit=%u)\n",
           (unsigned long long)proc->present_count, proc->landgen_runs, (int)proc->quit_posted, proc->exit_code);
    uint32_t lg_runs = proc->landgen_runs;
    wwp_process_destroy(proc);
    free(proc);
    free(g_last_frame);
    g_last_frame = NULL;
    g_last_w = g_last_h = 0;
    munmap(arena, WWP_ARENA_SIZE);

    if (!g_test_ok) return 1;
    if (g_boot_mode) return g_saw_main_menu ? 0 : 1;
    if (g_test_quit) return (g_saw_main_menu && g_saw_clean_exit) ? 0 : 1;
    if (g_modes_smoke) return g_modes_ok ? 0 : 1;
    if (g_modes_e2e) return g_modes_e2e_ok ? 0 : 1;
    if (g_dialog_audit) return g_dialog_audit_ok ? 0 : 1;
    if (g_lan_host || g_lan_client) return g_lan_ok ? 0 : 1;
    if (g_playtest) {
        bool ok = g_saw_main_menu && g_saw_match && lg_runs >= 1u && g_saw_esc && g_saw_confirm && g_saw_quit_to_menu;
        printf("[WWP Playtest Summary] menu=%d match=%d landgen=%u wp=%d esc=%d confirm=%d quit_to_menu=%d audio_peak=%.4f -> %s\n",
               (int)g_saw_main_menu, (int)g_saw_match, lg_runs, (int)g_saw_wp, (int)g_saw_esc, (int)g_saw_confirm,
               (int)g_saw_quit_to_menu, g_audio_peak, ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
    return 0;
}

static int run_lan_e2e_test(const char* self_exe, const char* game_dir) {
    const char* tmp_root = getenv("TMPDIR");
    if (!tmp_root || !tmp_root[0]) tmp_root = "/tmp";
    char sync_dir[512];
    snprintf(sync_dir, sizeof(sync_dir), "%s/wwp_lan_e2e_XXXXXX", tmp_root);
    if (!mkdtemp(sync_dir)) { perror("mkdtemp"); return 1; }
    char ready_file[640], done_file[640];
    snprintf(ready_file, sizeof(ready_file), "%s/host_ready", sync_dir);
    snprintf(done_file, sizeof(done_file), "%s/client_joined", sync_dir);

    pid_t host_pid = fork();
    if (host_pid == 0) {
        setenv("WWP_BIND_IP", "127.0.0.1", 1);
        setenv("WWP_BCAST_IP", "127.0.0.2", 1);
        if (g_out_dir) {
            execl(self_exe, self_exe, "--lan-host", game_dir, "--lan-ready", ready_file,
                  "--lan-done", done_file, "--out-dir", g_out_dir, (char*)NULL);
        } else {
            execl(self_exe, self_exe, "--lan-host", game_dir, "--lan-ready", ready_file,
                  "--lan-done", done_file, (char*)NULL);
        }
        _exit(127);
    }

    pid_t cli_pid = fork();
    if (cli_pid == 0) {
        setenv("WWP_BIND_IP", "127.0.0.2", 1);
        setenv("WWP_BCAST_IP", "127.0.0.1", 1);
        if (g_out_dir) {
            execl(self_exe, self_exe, "--lan-client", game_dir, "--lan-ready", ready_file,
                  "--lan-done", done_file, "--out-dir", g_out_dir, (char*)NULL);
        } else {
            execl(self_exe, self_exe, "--lan-client", game_dir, "--lan-ready", ready_file,
                  "--lan-done", done_file, (char*)NULL);
        }
        _exit(127);
    }

    int host_st = 0, cli_st = 0;
    waitpid(cli_pid, &cli_st, 0);
    if (!WIFEXITED(cli_st) || WEXITSTATUS(cli_st) != 0) {
        kill(host_pid, SIGTERM);
    }
    waitpid(host_pid, &host_st, 0);
    bool host_ok = WIFEXITED(host_st) && WEXITSTATUS(host_st) == 0;
    bool cli_ok = WIFEXITED(cli_st) && WEXITSTATUS(cli_st) == 0;
    printf("[WWP LAN E2E] host=%d client=%d -> %s\n", (int)host_ok, (int)cli_ok, (host_ok && cli_ok) ? "PASS" : "FAIL");
    return (host_ok && cli_ok) ? 0 : 1;
}

int main(int argc, char** argv) {
    const char* game_dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--net-loopback")) { g_net_loopback = true; }
        else if (!strcmp(argv[i], "--test-landgen") && i + 1 < argc) { g_test_landgen = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--boot") && i + 1 < argc) { g_boot_mode = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--playtest") && i + 1 < argc) { g_playtest = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--verify-saves") && i + 1 < argc) { g_verify_saves = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--quit") && i + 1 < argc) { g_test_quit = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--modes-smoke") && i + 1 < argc) { g_modes_smoke = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--modes-e2e") && i + 1 < argc) { g_modes_e2e = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--dialog-audit") && i + 1 < argc) { g_dialog_audit = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--lan-host") && i + 1 < argc) { g_lan_host = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--lan-client") && i + 1 < argc) { g_lan_client = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--lan-e2e") && i + 1 < argc) { g_lan_e2e = true; game_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--lan-ready") && i + 1 < argc) { g_lan_ready_file = argv[++i]; }
        else if (!strcmp(argv[i], "--lan-done") && i + 1 < argc) { g_lan_done_file = argv[++i]; }
        else if (!strcmp(argv[i], "--dump-ppm") && i + 1 < argc) { g_dump_ppm = argv[++i]; }
        else if (!strcmp(argv[i], "--out-dir") && i + 1 < argc) { g_out_dir = argv[++i]; }
        else if (!game_dir) { game_dir = argv[i]; }
    }

    if (g_net_loopback) return run_net_loopback_test();
    if (g_test_landgen) return run_landgen_test(game_dir);
    if (g_lan_e2e) return run_lan_e2e_test(argv[0], game_dir);
    if (!game_dir) {
        fprintf(stderr, "Usage: wwp_host [--boot|--playtest|--verify-saves|--quit|--modes-smoke|--test-landgen|--net-loopback] <wwp_dir>\n");
        return 1;
    }

    const char* tmp_root = getenv("TMPDIR");
    if (!tmp_root || !tmp_root[0]) tmp_root = "/tmp";
    char save_dir[512];
    snprintf(save_dir, sizeof(save_dir), "%s/wwp_save_XXXXXX", tmp_root);
    if (!mkdtemp(save_dir)) { perror("mkdtemp"); return 1; }

    if (g_verify_saves) {
        // Boot #1: seeds defaultSave/ (WG.WWP + User/) and reaches Main Menu
        int rc1 = run_session(game_dir, save_dir);
        char wg_path[640], marker_path[640];
        snprintf(wg_path, sizeof(wg_path), "%s/save/WG.WWP", save_dir);
        struct stat st;
        bool seeded = (stat(wg_path, &st) == 0 && st.st_size > 100);
        // Write a custom save marker to verify persistence across restarts
        snprintf(marker_path, sizeof(marker_path), "%s/User/persist_check.txt", save_dir);
        FILE* mf = fopen(marker_path, "wb");
        if (mf) { fputs("WWP_PERSIST_OK", mf); fclose(mf); }

        // Boot #2: verify WG.WWP wasn't clobbered and marker persists
        g_saw_main_menu = false;
        int rc2 = run_session(game_dir, save_dir);
        char buf[32] = {0};
        FILE* rf = fopen(marker_path, "rb");
        if (rf) { (void)fread(buf, 1, sizeof(buf) - 1, rf); fclose(rf); }
        bool persisted = (strcmp(buf, "WWP_PERSIST_OK") == 0);
        bool ok = (rc1 == 0 && rc2 == 0 && seeded && persisted);
        printf("[WWP SaveTest] seeded=%d (size=%ld) persisted=%d -> %s\n",
               (int)seeded, seeded ? (long)st.st_size : 0L, (int)persisted, ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }

    return run_session(game_dir, save_dir);
}
