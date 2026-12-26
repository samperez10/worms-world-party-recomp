#include "wwp_runtime.h"
#include <stdio.h>
#include <string.h>

// WWP Remastered (GOG v1.1.34) gameplay hooks & touch-UX state queries.
//
// Verified memory layout from w2.exe (SHA-256 af346853...):
//   [0x00a46130]              -> Worms2Application* app
//     [app + 0x40 / 0x44]     -> mouse anchor X / Y (SetCursorPos center)
//     [app + 0x58 / 0x5c]     -> accumulated relative mouse dx / dy
//     [app + 0x60]            -> mouse button bitmask (1=L, 2=R, 4=M)
//     [app + 0x68]            -> DD_Game* session
//       [session + 0x1c]      -> Esc Pause Menu UI box ([box+0x14/0x18] = cursor x/y)
//       [session + 0x24]      -> Confirm Popup UI box  ([box+0x14/0x18] = cursor x/y)
//       [session + 0xcc]      -> game_env*
//         [game_env + 0x1c]   -> network_session* (0 = offline/hotseat)
//         [game_env + 0x24]   -> game_config* ([cfg+0x11c94] = local machine id)
//         [game_env + 0x5358] -> targeting cursor world X (16.16)
//         [game_env + 0x535c] -> targeting cursor world Y (16.16)
//         [game_env + 0x579c] -> screen_w (1280)
//         [game_env + 0x57a0] -> screen_h (720)
//         [game_env + 0x57bc] -> hud_margin_x
//         [game_env + 0x57c0] -> hud_margin_y
//         [game_env + 0x8b30] -> hovered weapon ID
//         [game_env + 0x9318] -> GameSceneCamera (+0x04=cam_x, +0x08=cam_y in 16.16)
//       [session + 0x2b8]     -> Esc Pause Menu slide (0..0x10000)
//       [session + 0x2c0]     -> Confirm Popup slide (0..0x10000)
//       [session + 0x2c8]     -> Esc state (0=closed, 1=Pause Menu, 2=Confirm Popup)
//       [session + 0x2d4/2d8] -> Esc Pause Menu W / H
//       [session + 0x2dc/2e0] -> Confirm Popup W / H
//       [session + 0x304]     -> match-end / quit state
//
//   active_cam_mgr (sub_454f10 this):
//     [cm + 0x30]             -> game_env*
//     [cm + 0x90]             -> manual-pan hold timer (0 = follow active worm)
//
//   active_turn_mgr (sub_4582c0 this):
//     [tm + 0x30]             -> game_env*
//     [tm + 0x34]             -> active team index
//     [tm + 0x38]             -> turn active flag
//     [tm + 0x3c]             -> team machine id
//     [tm + 0xa8]             -> local targeting crosshair active flag
//     [tm + 0xbc / 0xc0]      -> Weapon Panel W / H
//     [tm + 0xd0 / 0xd4]      -> Weapon Panel slide (0..0x10000) / target slide
//     [tm + 0xe0]             -> Weapon Panel open flag
//     [tm + 0x110]            -> WeaponPanelIcons*
//       [wpi + 0x10..0x1c]    -> cursor delta / snap velocity
//       [wpi + 0x30 / 0x34]   -> cursor X / Y (16.16 panel-local)
//       [wpi + 0x3c / 0x40]   -> icon grid origin X / Y
//       [wpi + 0x4c + ...]    -> 5-column weapon ID table (29px cell pitch)
//       [wpi + 0x184 / 0x188] -> cols / rows
//     [tm + 0x114]            -> hovered weapon ID

static inline bool wwp_ptr_ok(uint32_t va, uint32_t size) {
    return va >= 0x00010000u && size <= WWP_ARENA_SIZE && va <= WWP_ARENA_SIZE - size;
}

static uint32_t get_in_match_session(WWPProcess* p, uint32_t* out_app, uint32_t* out_env) {
    if (out_app) *out_app = 0;
    if (out_env) *out_env = 0;
    if (!p || !p->cpu.mem || !wwp_is_in_match(p)) return 0;
    uint8_t* mem = p->cpu.mem;
    uint32_t app = mem_rd32(mem, 0x00a46130u);
    if (!wwp_ptr_ok(app, 0xc8u)) return 0;
    uint32_t session = mem_rd32(mem, app + 0x68u);
    if (!wwp_ptr_ok(session, 0x340u)) return 0;
    uint32_t env = mem_rd32(mem, session + 0xccu);
    if (!wwp_ptr_ok(env, 0x9400u)) return 0;
    if (out_app) *out_app = app;
    if (out_env) *out_env = env;
    return session;
}

static uint32_t get_active_cam_mgr(WWPProcess* p, uint32_t env) {
    if (!p || !wwp_ptr_ok(p->active_cam_mgr, 0xa0u)) return 0;
    if (mem_rd32(p->cpu.mem, p->active_cam_mgr + 0x30u) != env) return 0;
    return p->active_cam_mgr;
}

static uint32_t get_active_turn_mgr(WWPProcess* p, uint32_t env) {
    if (!p || !wwp_ptr_ok(p->active_turn_mgr, 0x120u)) return 0;
    if (mem_rd32(p->cpu.mem, p->active_turn_mgr + 0x30u) != env) return 0;
    return p->active_turn_mgr;
}

static void zero_mouse_deltas(uint8_t* mem, uint32_t app, int32_t anchor_x, int32_t anchor_y) {
    if (!wwp_ptr_ok(app, 0x68u)) return;
    mem_wr32(mem, app + 0x58u, 0u);
    mem_wr32(mem, app + 0x5cu, 0u);
    if (anchor_x >= 0 && anchor_y >= 0) {
        mem_wr32(mem, app + 0x40u, (uint32_t)anchor_x);
        mem_wr32(mem, app + 0x44u, (uint32_t)anchor_y);
    }
}

static inline bool wwp_net_sock_valid(const uint8_t* mem, uint32_t sock_va) {
    if (!wwp_ptr_ok(sock_va, 0x120u)) return false;
    uint32_t vtbl = mem_rd32(mem, sock_va);
    return wwp_ptr_ok(vtbl, 0x40u);
}

static void wwp_sanitize_net_peers(uint8_t* mem, uint32_t ns) {
    if (!wwp_ptr_ok(ns, 0x24b8u)) return;
    uint32_t my_id = mem_rd32(mem, ns + 0x08u);
    int32_t num_players = (int32_t)mem_rd32(mem, ns + 0x04u);
    if (num_players < 0) num_players = 0;
    if (num_players > 13) num_players = 13;
    if (my_id == 0u) {
        for (int32_t i = 1; i < num_players; i++) {
            int32_t st = (int32_t)mem_rd32(mem, ns + 0x1ba8u + (uint32_t)i * 4u);
            if (st > 0) {
                uint32_t sock = mem_rd32(mem, ns + 0x1bdcu + (uint32_t)(i - 1) * 4u);
                if (!wwp_net_sock_valid(mem, sock)) {
                    mem_wr32(mem, ns + 0x1ba8u + (uint32_t)i * 4u, 0xfffffffeu);
                }
            }
        }
    } else {
        int32_t st0 = (int32_t)mem_rd32(mem, ns + 0x1ba8u);
        if (st0 > 0) {
            uint32_t sock = mem_rd32(mem, ns + 0x1bdcu);
            if (!wwp_net_sock_valid(mem, sock)) {
                mem_wr32(mem, ns + 0x1ba8u, 0xfffffffeu);
            }
        }
    }
}

bool recomp_cheat_hook(CpuContext* ctx, uint32_t va, void (*orig)(CpuContext*)) {
    WWPProcess* p = (WWPProcess*)ctx;
    if (!p || ctx->module_id != 0u) return false;

    // -1. Real-time Wi-Fi LAN packet flushing (sub_438a40 = CGameNet::Tick in gamenet.cpp):
    //     w2.exe's 1999 dial-up batching holds queued move/aim/attack commands in RAM until
    //     flush_countdown ([ecx + 0x14]) ticks down 50-100 frames (1,000-2,000 ms!) or 75%
    //     of a 4 KB FIFO fills. Clamping flush_countdown to 0 flushes every queued input on
    //     the very same 20 ms tick while remaining 100% wire-compatible with PC WWP v1.1.34.
    if (va == 0x00438a40u) {
        uint32_t gnet = ctx->ecx;
        if (wwp_ptr_ok(gnet, 0x20u)) {
            if ((int32_t)mem_rd32(ctx->mem, gnet + 0x14u) > 0) {
                mem_wr32(ctx->mem, gnet + 0x14u, 0u);
            }
            orig(ctx);
            mem_wr32(ctx->mem, gnet + 0x14u, 0u);
            return true;
        }
        return false;
    }

    // -2. Defensive Host/Client NetworkSession NULL peer_sockets[] guards:
    //     Prevents Unimplemented at 0x00000000 if a peer drops or desyncs right at match start.
    if (va == 0x004a3980u) {
        uint32_t ns = ctx->ecx;
        orig(ctx);
        wwp_sanitize_net_peers(ctx->mem, ns);
        return true;
    }
    if (va == 0x004a4860u || va == 0x004a4670u) {
        wwp_sanitize_net_peers(ctx->mem, ctx->ecx);
        return false;
    }
    if (va == 0x004a3c10u) { // NetworkSession::ClosePeerSocket(player_id, reason) -> ret 8
        uint32_t ns = ctx->ecx;
        if (wwp_ptr_ok(ns, 0x24b8u)) {
            uint32_t my_id = mem_rd32(ctx->mem, ns + 0x08u);
            uint32_t pid = wwp_arg(ctx, 0);
            int32_t idx = (my_id == 0u) ? ((int32_t)pid - 1) : 0;
            bool touches_sock = (my_id == 0u) ? (idx >= 0 && idx < 12) : (pid == 0u);
            if (touches_sock) {
                uint32_t sock = mem_rd32(ctx->mem, ns + 0x1bdcu + (uint32_t)idx * 4u);
                if (!wwp_net_sock_valid(ctx->mem, sock)) {
                    if (pid < 13u) mem_wr32(ctx->mem, ns + 0x1ba8u + pid * 4u, 0xfffffffeu);
                    if (my_id != 0u && pid == 0u) {
                        int32_t n = (int32_t)mem_rd32(ctx->mem, ns + 0x04u);
                        if (n > 13) n = 13;
                        for (int32_t i = 1; i < n; i++) {
                            mem_wr32(ctx->mem, ns + 0x1ba8u + (uint32_t)i * 4u, 0xfffffffeu);
                        }
                    }
                    wwp_ret(ctx, 2, 0u);
                    return true;
                }
            }
        }
        return false;
    }
    if (va == 0x004a3ca0u) { // NetworkSession::GetPeerQueueUsage(player_id) -> ret 4
        uint32_t ns = ctx->ecx;
        if (wwp_ptr_ok(ns, 0x24b8u)) {
            uint32_t my_id = mem_rd32(ctx->mem, ns + 0x08u);
            uint32_t pid = wwp_arg(ctx, 0);
            if (pid != my_id) {
                int32_t idx = (my_id == 0u) ? ((int32_t)pid - 1) : 0;
                if (idx < 0 || idx >= 12 ||
                    !wwp_net_sock_valid(ctx->mem, mem_rd32(ctx->mem, ns + 0x1bdcu + (uint32_t)idx * 4u))) {
                    wwp_ret(ctx, 1, 0u);
                    return true;
                }
            }
        }
        return false;
    }
    if (va == 0x004a3d20u) { // NetworkSession::SendBlock(buf, len) -> ret 8
        uint32_t ns = ctx->ecx;
        if (wwp_ptr_ok(ns, 0x24b8u)) {
            wwp_sanitize_net_peers(ctx->mem, ns);
            uint32_t my_id = mem_rd32(ctx->mem, ns + 0x08u);
            if (my_id != 0u && !wwp_net_sock_valid(ctx->mem, mem_rd32(ctx->mem, ns + 0x1bdcu))) {
                wwp_ret(ctx, 2, 0u);
                return true;
            }
        }
        return false;
    }
    if (va == 0x004d7910u) {
        if (mem_rd32(ctx->mem, 0x00a49dd4u) == 0u) {
            mem_wr32(ctx->mem, 0x00a49dd4u, 0x004d7eb0u);
        }
        return false;
    }

    // -3. CLandGen::PlaceBridges (0x00493f10, ret 4) & PlotBridge (0x00493ab0, ret 0xc):
    //     When sub_494950 is invoked with *p_places == 0, w2.exe skips loading
    //     bridge-l.img/bridge.img/bridge-r.img (leaving [ecx+0x38..0x40] == NULL)
    //     yet sub_494340 still calls PlaceBridges -> PlotBridge -> call [NULL->vtbl+0x1c].
    //     Skip bridge placement cleanly if any bridge sprite pointer/vtable is NULL.
    if (va == 0x00493f10u || va == 0x00493ab0u) {
        uint32_t lg = ctx->ecx;
        bool ok = wwp_ptr_ok(lg, 0x44u);
        if (ok) {
            uint32_t bl = mem_rd32(ctx->mem, lg + 0x38u);
            uint32_t bm = mem_rd32(ctx->mem, lg + 0x3cu);
            uint32_t br = mem_rd32(ctx->mem, lg + 0x40u);
            ok = wwp_ptr_ok(bl, 4u) && wwp_ptr_ok(mem_rd32(ctx->mem, bl), 0x20u) &&
                 wwp_ptr_ok(bm, 4u) && wwp_ptr_ok(mem_rd32(ctx->mem, bm), 0x20u) &&
                 wwp_ptr_ok(br, 4u) && wwp_ptr_ok(mem_rd32(ctx->mem, br), 0x20u);
        }
        if (!ok) {
            wwp_ret(ctx, (va == 0x00493f10u) ? 1u : 3u, 0u);
            return true;
        }
        return false;
    }

    // 0. CPalette::Load(path, start, end) (sub_5d8e60, __thiscall, ret 0xc):
    //    Wraps CFile::CFile(path, 0x8000) in MSVC try/catch(CFileException*) { return false; }.
    //    Terrain Editor probes optional palettes like graphics\water\blue.pal that do not
    //    exist in retail assets; return false cleanly here instead of hitting RaiseException->int3.
    if (va == 0x005d8e60u) {
        uint32_t path_va = mem_rd32(ctx->mem, ctx->esp + 4u);
        const char* path = (path_va >= 0x00010000u && path_va < WWP_ARENA_SIZE - 1u)
                               ? (const char*)(ctx->mem + path_va)
                               : NULL;
        bool is_dir = false;
        if (!path || !path[0] || !wwp_vfs_stat(p, path, &is_dir, NULL) || is_dir) {
            ctx->eax = 0u;
            (void)pop32(ctx);
            ctx->esp += 12u;
            return true;
        }
        return false;
    }

    // 1. Capture active camera manager on every tick (sub_454f10)
    if (va == 0x00454f10u) {
        if (wwp_ptr_ok(ctx->ecx, 0xa0u)) {
            p->active_cam_mgr = ctx->ecx;
        }
        return false;
    }

    // 2. Capture active turn / weapon-panel manager on every tick (sub_4582c0).
    //    WWP creates one TurnMgr per team and ticks all of them every frame;
    //    keep the currently active/open/targeting team's TurnMgr instead of
    //    letting an idle/CPU team overwrite it!
    if (va == 0x004582c0u) {
        if (wwp_ptr_ok(ctx->ecx, 0x120u)) {
            uint32_t tm = ctx->ecx;
            uint8_t* mem = ctx->mem;
            uint32_t tm_env = mem_rd32(mem, tm + 0x30u);
            uint32_t prev = p->active_turn_mgr;
            bool prev_valid = wwp_ptr_ok(prev, 0x120u) && (mem_rd32(mem, prev + 0x30u) == tm_env);
            bool tm_open = (mem_rd32(mem, tm + 0xe0u) != 0u) || ((int32_t)mem_rd32(mem, tm + 0xd0u) > 0);
            bool tm_target = (mem_rd32(mem, tm + 0xa8u) != 0u);
            bool tm_turn = (mem_rd32(mem, tm + 0x38u) != 0u);
            if (!prev_valid || prev == tm) {
                p->active_turn_mgr = tm;
            } else if (tm_open || tm_target) {
                p->active_turn_mgr = tm;
            } else if (tm_turn) {
                bool prev_open = (mem_rd32(mem, prev + 0xe0u) != 0u) || ((int32_t)mem_rd32(mem, prev + 0xd0u) > 0);
                if (!prev_open) p->active_turn_mgr = tm;
            }
        }
        return false;
    }

    // 3. Esc Pause Menu & Confirm Popup (sub_4310b0):
    //    (a) Clear level-triggered BTN_LEFT on any state transition (0->1, 1->2, 2->1)
    //        and while Confirm Popup is sliding in (c_slide < 0xC000) so tapping
    //        "Force Sudden Death" or "Quit The Game" never triggers default "No".
    //    (b) Hide desktop red pointer arrow while keeping menu box, text, and hover highlights intact.
    if (va == 0x004310b0u) {
        if (wwp_ptr_ok(ctx->ecx, 0x300u)) {
            uint32_t session = ctx->ecx;
            uint8_t* mem = ctx->mem;
            uint32_t saved_state = mem_rd32(mem, session + 0x2c8u);
            uint32_t app = mem_rd32(mem, 0x00a46130u);
            int32_t c_slide = (int32_t)mem_rd32(mem, session + 0x2c0u);
            bool state_changed = (saved_state != p->last_esc_state);
            if (state_changed) {
                p->last_esc_state = saved_state;
            }
            if (state_changed || (saved_state == 2u && c_slide < 0x0000c000)) {
                p->mouse_buttons &= ~1u;
                p->key_state[1] = 0u;
                if (wwp_ptr_ok(app, 0x68u)) {
                    uint32_t mb = mem_rd32(mem, app + 0x60u);
                    mem_wr32(mem, app + 0x60u, mb & ~1u);
                }
            }
            if (p->hide_cursor && (saved_state == 1u || saved_state == 2u)) {
                mem_wr32(mem, session + 0x2c8u, 0u);
                orig(ctx);
                mem_wr32(mem, session + 0x2c8u, saved_state);
                return true;
            }
        }
        return false;
    }

    // 4. Hide desktop red pointer arrow in Weapon Panel (sub_446f30)
    //    while keeping battlefield targeting crosshairs (Homing/Airstrike/Teleport/Girder) visible.
    if (va == 0x00446f30u) {
        if (p->hide_cursor) {
            uint32_t a0 = wwp_arg(ctx, 0);
            uint32_t a4 = wwp_arg(ctx, 4);
            if (a0 == 0x0000fc00u && a4 == 0x0000a000u) {
                wwp_ret(ctx, 5, 0u);
                return true;
            }
        }
        return false;
    }

    return false;
}

bool wwp_ui_is_match_ready(WWPProcess* p) {
    uint32_t env = 0;
    if (!get_in_match_session(p, NULL, &env)) return false;
    if (get_active_cam_mgr(p, env) != 0u) return true;
    uint32_t cam = mem_rd32(p->cpu.mem, env + 0x9318u);
    return wwp_ptr_ok(cam, 0x10u);
}

bool wwp_ui_get_weapon_panel_info(WWPProcess* p, WWPWeaponPanelInfo* out) {
    if (out) memset(out, 0, sizeof(*out));
    uint32_t env = 0;
    uint32_t session = get_in_match_session(p, NULL, &env);
    if (!session || !env) return false;
    uint32_t tm = get_active_turn_mgr(p, env);
    if (!tm) return false;
    uint8_t* mem = p->cpu.mem;

    uint32_t is_open = mem_rd32(mem, tm + 0xe0u);
    int32_t slide = (int32_t)mem_rd32(mem, tm + 0xd0u);
    if (!is_open && slide <= 0) return false;

    int32_t sw = (int32_t)mem_rd32(mem, env + 0x579cu);
    int32_t sh = (int32_t)mem_rd32(mem, env + 0x57a0u);
    int32_t mx = (int32_t)mem_rd32(mem, env + 0x57bcu);
    int32_t my = (int32_t)mem_rd32(mem, env + 0x57c0u);
    int32_t pw = (int32_t)mem_rd32(mem, tm + 0xbcu);
    int32_t ph = (int32_t)mem_rd32(mem, tm + 0xc0u);
    if (sw <= 0) sw = (int32_t)(p->fb_width ? p->fb_width : 1280u);
    if (sh <= 0) sh = (int32_t)(p->fb_height ? p->fb_height : 720u);
    if (pw <= 0 || ph <= 0) return false;

    // Exact screen-space rect from sub_457fb0 (0x4580ad..0x458119)
    int32_t px = sw - (int32_t)(((int64_t)(mx + pw) * (int64_t)slide) >> 16);
    int32_t py = sh - my - ph - 21;
    if (out) {
        out->open = (is_open != 0u);
        out->slide_t = slide;
        out->panel_x = px;
        out->panel_y = py;
        out->panel_w = pw;
        out->panel_h = ph;
    }
    return (is_open != 0u) && (slide > 0x1000);
}

bool wwp_ui_is_esc_menu_open(WWPProcess* p) {
    uint32_t env = 0;
    uint32_t session = get_in_match_session(p, NULL, &env);
    if (!session) return false;
    uint32_t st = mem_rd32(p->cpu.mem, session + 0x2c8u);
    return (st == 1u || st == 2u);
}

bool wwp_ui_get_esc_menu_rect(WWPProcess* p, int32_t* out_x, int32_t* out_y,
                              int32_t* out_w, int32_t* out_h, uint32_t* out_state) {
    if (out_x) *out_x = 0;
    if (out_y) *out_y = 0;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_state) *out_state = 0;

    uint32_t env = 0;
    uint32_t session = get_in_match_session(p, NULL, &env);
    if (!session || !env) return false;
    uint8_t* mem = p->cpu.mem;
    uint32_t st = mem_rd32(mem, session + 0x2c8u);
    if (st != 1u && st != 2u) return false;

    int32_t sw = (int32_t)mem_rd32(mem, env + 0x579cu);
    int32_t sh = (int32_t)mem_rd32(mem, env + 0x57a0u);
    int32_t mx = (int32_t)mem_rd32(mem, env + 0x57bcu);
    if (sw <= 0) sw = (int32_t)(p->fb_width ? p->fb_width : 1280u);
    if (sh <= 0) sh = (int32_t)(p->fb_height ? p->fb_height : 720u);

    int32_t main_w = (int32_t)mem_rd32(mem, session + 0x2d4u);
    int32_t main_h = (int32_t)mem_rd32(mem, session + 0x2d8u);
    int32_t main_slide = (int32_t)mem_rd32(mem, session + 0x2b8u);
    // Exact formula from sub_4310b0 (0x4310c0..0x431158):
    //   cx_q16 = ((2*mx - sw + main_w) << 15) - (2*mx + main_w) * (0x10000 - main_slide)
    //   screen_x = sw/2 + (cx_q16 >> 16) - box_w/2
    int64_t cx_q16 = (((int64_t)(2 * mx - sw + main_w) * 65536LL) / 2LL) -
                     (int64_t)(2 * mx + main_w) * (int64_t)(0x10000 - main_slide);
    int32_t cx_px = (sw / 2) + (int32_t)(cx_q16 >> 16);

    int32_t bx = 0, by = 0, bw = 0, bh = 0;
    if (st == 1u) {
        bw = main_w;
        bh = main_h;
        bx = cx_px - bw / 2;
        by = (sh / 2) - 64 - bh / 2;
    } else {
        bw = (int32_t)mem_rd32(mem, session + 0x2dcu);
        bh = (int32_t)mem_rd32(mem, session + 0x2e0u);
        int32_t c_slide = (int32_t)mem_rd32(mem, session + 0x2c0u);
        int64_t cy_q16 = (int64_t)(bh + 8) * (int64_t)c_slide -
                         (((int64_t)(main_h - bh) * -65536LL) / 2LL) - 0x400000LL;
        bx = cx_px - bw / 2;
        by = (sh / 2) + (int32_t)(cy_q16 >> 16) - bh / 2;
    }
    if (bw <= 0 || bh <= 0) return false;
    if (out_x) *out_x = bx;
    if (out_y) *out_y = by;
    if (out_w) *out_w = bw;
    if (out_h) *out_h = bh;
    if (out_state) *out_state = st;
    return true;
}

bool wwp_ui_can_switch_worm(WWPProcess* p) {
    uint32_t env = 0;
    uint32_t session = get_in_match_session(p, NULL, &env);
    if (!session || !env) return false;
    if (wwp_ui_is_esc_menu_open(p)) return false;
    uint32_t tm = get_active_turn_mgr(p, env);
    if (!tm) return false;
    uint8_t* mem = p->cpu.mem;
    if (mem_rd32(mem, tm + 0x38u) == 0u) return false;
    uint32_t team_idx = mem_rd32(mem, tm + 0x34u);
    if (team_idx >= 16u) return false;
    // Exact local-human-turn check from sub_4582c0 (0x458302..0x45833a):
    //   sub_42a6c0(env + 0x2254, team_idx) != 0 (team active/controllable)
    //   sub_4470b0(tm, team_idx) != 0           (env + 0x5e00 + team_idx*4 != 0: local human team)
    //   mem[env + 0x9df0] == 0                  (turn input not locked)
    uint8_t team_ok = mem_rd8(mem, env + 0x2254u + team_idx * 0x584u + 0x8u);
    uint32_t is_local = mem_rd32(mem, env + 0x5e00u + team_idx * 4u);
    uint32_t locked = mem_rd32(mem, env + 0x9df0u);
    return (team_ok != 0u) && (is_local != 0u) && (locked == 0u);
}

bool wwp_ui_is_targeting_mode(WWPProcess* p) {
    uint32_t env = 0;
    uint32_t session = get_in_match_session(p, NULL, &env);
    if (!session || !env) return false;
    if (wwp_ui_is_esc_menu_open(p)) return false;
    if (wwp_ui_get_weapon_panel_info(p, NULL)) return false;
    uint32_t tm = get_active_turn_mgr(p, env);
    if (!tm) return false;
    return mem_rd32(p->cpu.mem, tm + 0xa8u) != 0u;
}

void wwp_ui_pan_camera(WWPProcess* p, int32_t dx_px, int32_t dy_px) {
    uint32_t app = 0, env = 0;
    uint32_t session = get_in_match_session(p, &app, &env);
    if (!session || !app || !env) return;
    uint8_t* mem = p->cpu.mem;

    // Natural 1:1 touch drag: dragging finger right (dx > 0) shifts camera left (cam_x decreases)
    uint32_t cam = env + 0x9318u;
    int64_t cam_x = (int64_t)(int32_t)mem_rd32(mem, cam + 0x04u) - ((int64_t)dx_px << 16);
    int64_t cam_y = (int64_t)(int32_t)mem_rd32(mem, cam + 0x08u) - ((int64_t)dy_px << 16);

    // Clamp softly to generous world boundaries
    int64_t lo_x = -256LL * 65536LL, hi_x = 4096LL * 65536LL;
    int64_t lo_y = -640LL * 65536LL, hi_y = 2048LL * 65536LL;
    if (cam_x < lo_x) cam_x = lo_x;
    if (cam_x > hi_x) cam_x = hi_x;
    if (cam_y < lo_y) cam_y = lo_y;
    if (cam_y > hi_y) cam_y = hi_y;

    mem_wr32(mem, cam + 0x04u, (uint32_t)(int32_t)cam_x);
    mem_wr32(mem, cam + 0x08u, (uint32_t)(int32_t)cam_y);

    uint32_t cm = get_active_cam_mgr(p, env);
    if (cm) {
        bool targeting = wwp_ui_is_targeting_mode(p);
        mem_wr32(mem, cm + 0x90u, targeting ? 600u : 300u);
    }
    zero_mouse_deltas(mem, app, -1, -1);
}

void wwp_ui_refocus_camera(WWPProcess* p) {
    uint32_t app = 0, env = 0;
    uint32_t session = get_in_match_session(p, &app, &env);
    if (!session || !app || !env) return;
    uint32_t cm = get_active_cam_mgr(p, env);
    if (cm) {
        mem_wr32(p->cpu.mem, cm + 0x90u, 0u);
    }
    zero_mouse_deltas(p->cpu.mem, app, -1, -1);
}

bool wwp_ui_quit_match_to_menu(WWPProcess* p) {
    uint32_t app = 0, env = 0;
    uint32_t session = get_in_match_session(p, &app, &env);
    if (!session || !env) return false;
    uint8_t* mem = p->cpu.mem;

    // Close Weapon Panel & Esc Pause overlay so transition back to frontend is immediate
    uint32_t tm = get_active_turn_mgr(p, env);
    if (tm) {
        mem_wr32(mem, tm + 0xe0u, 0u);
        mem_wr32(mem, tm + 0xd4u, 0u);
    }
    mem_wr32(mem, session + 0x2c8u, 0u);
    mem_wr32(mem, session + 0x304u, 1u);

    // Exact native Quit-Match handler (matches sub_435420 at 0x435700..0x435737)
    uint32_t is_net = mem_rd32(mem, env + 0x1cu);
    CpuContext* c = &p->cpu;
    CpuContext saved = *c;
    c->ecx = session;
    if (is_net == 0u) {
        push32(c, 0u);
        push32(c, 0xdeadf030u);
        recomp_dispatch(c, 0x00431ff0u); // sub_431ff0(session, 0) — offline/hotseat/mission quit
    } else {
        push32(c, 0xdeadf031u);
        recomp_dispatch(c, 0x00431d60u); // sub_431d60(session) — Wi-Fi/LAN graceful disconnect
    }
    *c = saved;
    return true;
}

void wwp_ui_sync_in_match_cursor(WWPProcess* p, int32_t gx, int32_t gy) {
    uint32_t app = 0, env = 0;
    uint32_t session = get_in_match_session(p, &app, &env);
    if (!session || !app || !env) return;
    uint8_t* mem = p->cpu.mem;

    // Case 1: Esc Pause Menu or Confirm Popup open -> snap box-local cursor directly
    int32_t ex = 0, ey = 0, ew = 0, eh = 0;
    uint32_t est = 0;
    if (wwp_ui_get_esc_menu_rect(p, &ex, &ey, &ew, &eh, &est)) {
        uint32_t box = mem_rd32(mem, session + ((est == 2u) ? 0x24u : 0x1cu));
        if (wwp_ptr_ok(box, 0x34u)) {
            int32_t lx = gx - ex;
            int32_t ly = gy - ey;
            if (lx < 0) lx = 0;
            if (lx >= ew) lx = ew - 1;
            if (ly < 0) ly = 0;
            if (ly >= eh) ly = eh - 1;
            mem_wr32(mem, box + 0x14u, (uint32_t)lx);
            mem_wr32(mem, box + 0x18u, (uint32_t)ly);
            mem_wr32(mem, box + 0x1cu, 1u);
        }
        zero_mouse_deltas(mem, app, gx, gy);
        return;
    }

    // Case 2: Weapon Panel open -> snap 16.16 cursor & hovered weapon slot immediately
    WWPWeaponPanelInfo wpi_info;
    if (wwp_ui_get_weapon_panel_info(p, &wpi_info)) {
        uint32_t tm = get_active_turn_mgr(p, env);
        uint32_t wpi = tm ? mem_rd32(mem, tm + 0x110u) : 0u;
        if (wwp_ptr_ok(wpi, 0x18cu)) {
            int32_t lx = gx - wpi_info.panel_x;
            int32_t ly = gy - wpi_info.panel_y;
            if (lx < 0) lx = 0;
            if (lx >= wpi_info.panel_w) lx = wpi_info.panel_w - 1;
            if (ly < 0) ly = 0;
            if (ly >= wpi_info.panel_h) ly = wpi_info.panel_h - 1;
            mem_wr32(mem, wpi + 0x30u, (uint32_t)(lx << 16));
            mem_wr32(mem, wpi + 0x34u, (uint32_t)(ly << 16));
            mem_wr32(mem, wpi + 0x10u, 0u);
            mem_wr32(mem, wpi + 0x14u, 0u);
            mem_wr32(mem, wpi + 0x18u, 0u);
            mem_wr32(mem, wpi + 0x1cu, 0u);

            // Instant hover-slot sync matching sub_467370 / sub_467d50 (29px cell pitch, 5 cols)
            int32_t cols = (int32_t)mem_rd32(mem, wpi + 0x184u);
            int32_t rows = (int32_t)mem_rd32(mem, wpi + 0x188u);
            if (cols > 0 && cols <= 8 && rows > 0 && rows <= 16) {
                int32_t gx0 = (int32_t)mem_rd32(mem, wpi + 0x3cu);
                int32_t gy0 = (int32_t)mem_rd32(mem, wpi + 0x40u);
                int32_t col = (lx - gx0) / 29;
                int32_t row = (ly - gy0 - 4) / 29;
                if (col < 0) col = 0;
                if (col >= cols) col = cols - 1;
                if (row < 0) row = 0;
                if (row >= rows) row = rows - 1;
                uint32_t slot_off = 0x4cu + (uint32_t)(col + row * 5) * 4u;
                if (slot_off <= 0x180u) {
                    uint32_t wid = mem_rd32(mem, wpi + slot_off);
                    if (wid != 0u) {
                        mem_wr32(mem, tm + 0x114u, wid);
                        mem_wr32(mem, env + 0x8b30u, wid);
                    }
                }
            }
        }
        zero_mouse_deltas(mem, app, gx, gy);
        return;
    }

    // Case 3: World-space weapon targeting (Homing Missile, Air Strike, Teleport, Girder, etc.)
    if (wwp_ui_is_targeting_mode(p)) {
        int32_t sw = (int32_t)mem_rd32(mem, env + 0x579cu);
        int32_t sh = (int32_t)mem_rd32(mem, env + 0x57a0u);
        if (sw <= 0) sw = (int32_t)(p->fb_width ? p->fb_width : 1280u);
        if (sh <= 0) sh = (int32_t)(p->fb_height ? p->fb_height : 720u);
        int32_t cam_x = (int32_t)mem_rd32(mem, env + 0x9318u + 0x04u);
        int32_t cam_y = (int32_t)mem_rd32(mem, env + 0x9318u + 0x08u);
        int32_t wx_q16 = cam_x + ((gx - sw / 2) << 16);
        int32_t wy_q16 = cam_y + ((gy - sh / 2) << 16);
        mem_wr32(mem, env + 0x5358u, (uint32_t)wx_q16);
        mem_wr32(mem, env + 0x535cu, (uint32_t)wy_q16);
        zero_mouse_deltas(mem, app, gx, gy);
        return;
    }

    // Normal in-match mouse move: keep relative deltas zeroed so accidental touch moves
    // never cause runaway edge-scroll or cursor drift.
    zero_mouse_deltas(mem, app, gx, gy);
}
