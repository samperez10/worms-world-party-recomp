#define _GNU_SOURCE
#include "wwp_runtime.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern uint32_t wwp_gdi_get_window_dc(WWPProcess* p, uint32_t hwnd);
extern void wwp_gdi_release_dc(WWPProcess* p, uint32_t hdc);
extern uint32_t wwp_load_bmp_file(WWPProcess* p, const char* win_path);
void wwp_ui_get_window_origin(WWPProcess* p, uint32_t hwnd, int32_t* out_x, int32_t* out_y);

// Synthetic WndProc VAs for built-in Win32 controls (supports MFC SubclassWindow / CallWindowProcA!)
#define WWP_PROC_GENERIC   (WWP_WNDPROC_BASE + 0u)
#define WWP_PROC_DIALOG    (WWP_WNDPROC_BASE + 4u)
#define WWP_PROC_BUTTON    (WWP_WNDPROC_BASE + 8u)
#define WWP_PROC_STATIC    (WWP_WNDPROC_BASE + 12u)
#define WWP_PROC_EDIT      (WWP_WNDPROC_BASE + 16u)
#define WWP_PROC_LISTBOX   (WWP_WNDPROC_BASE + 20u)
#define WWP_PROC_SCROLLBAR (WWP_WNDPROC_BASE + 24u)

static WWPWindow* find_win(WWPProcess* p, uint32_t hwnd) {
    if (!hwnd) return NULL;
    int lim = p->max_win_slot;
    if (lim > WWP_MAX_WINDOWS) lim = WWP_MAX_WINDOWS;
    for (int i = 0; i < lim; i++) {
        if (p->windows[i].used && p->windows[i].hwnd == hwnd) return &p->windows[i];
    }
    return NULL;
}

static WWPWndClass* find_class(WWPProcess* p, const char* name) {
    if (!name) return NULL;
    for (int i = 0; i < WWP_MAX_CLASSES; i++) {
        if (p->classes[i].used && !strcasecmp(p->classes[i].name, name)) return &p->classes[i];
    }
    return NULL;
}

static void register_builtin_class(WWPProcess* p, const char* name, WWPCtrlKind kind, uint32_t proc) {
    for (int i = 0; i < WWP_MAX_CLASSES; i++) {
        if (!p->classes[i].used) {
            p->classes[i].used = true;
            snprintf(p->classes[i].name, sizeof(p->classes[i].name), "%s", name);
            p->classes[i].ctrl_kind = kind;
            p->classes[i].wndproc = proc;
            return;
        }
    }
}

void wwp_ui_init(WWPProcess* p) {
    register_builtin_class(p, "#32770", WWP_CTRL_DIALOG, WWP_PROC_DIALOG);
    register_builtin_class(p, "BUTTON", WWP_CTRL_BUTTON, WWP_PROC_BUTTON);
    register_builtin_class(p, "STATIC", WWP_CTRL_STATIC, WWP_PROC_STATIC);
    register_builtin_class(p, "EDIT", WWP_CTRL_EDIT, WWP_PROC_EDIT);
    register_builtin_class(p, "LISTBOX", WWP_CTRL_LISTBOX, WWP_PROC_LISTBOX);
    register_builtin_class(p, "SCROLLBAR", WWP_CTRL_SCROLLBAR, WWP_PROC_SCROLLBAR);
    register_builtin_class(p, "RICHEDIT", WWP_CTRL_EDIT, WWP_PROC_EDIT);
}

uint32_t wwp_call_wndproc(WWPProcess* p, uint32_t proc_va, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!proc_va) return 0;
    CpuContext* c = &p->cpu;
    uint32_t saved_esp = c->esp;
    push32(c, lp);
    push32(c, wp);
    push32(c, msg);
    push32(c, hwnd);
    push32(c, 0xdeadf00du);
    recomp_dispatch(c, proc_va);
    c->esp = saved_esp;
    return c->eax;
}

static void destroy_window_recursive(WWPProcess* p, uint32_t hwnd);

static const char* maybe_relabel_wifi_text(const char* s) {
    if (!s) return "";
    if (!strcasecmp(s, "TCP/IP") || !strcasecmp(s, "IPX/SPX") || !strcasecmp(s, "Local network")) return "Wi-Fi / LAN";
    if (!strcasecmp(s, "Direct TCP/IP")) return "Join by Wi-Fi IP";
    if (!strcasecmp(s, "Local area network game") || !strcasecmp(s, "LOCAL NETWORK")) return "Wi-Fi / LAN Game";
    if (strcasestr(s, "IPX/SPX and TCP/IP")) return "Wi-Fi / LAN multiplayer protocol.";
    if (strcasestr(s, "local area network")) return "Tap to host or join a Wi-Fi / LAN game.";
    if (strcasestr(s, "for TCP/IP play") || strcasestr(s, "for IPX/SPX play")) return "Unable to initialise Wi-Fi / LAN network!";
    if (strcasestr(s, "TCP Protocol Detected")) return "Wi-Fi / LAN Ready";
    return s;
}

static void mark_window_and_parent_dirty(WWPProcess* p, WWPWindow* w, bool also_main) {
    if (w) {
        w->needs_paint = true;
        if (w->parent) {
            WWPWindow* par = find_win(p, w->parent);
            if (par) par->needs_paint = true;
        }
    }
    if (also_main && p->main_hwnd) {
        WWPWindow* mw = find_win(p, p->main_hwnd);
        if (mw) mw->needs_paint = true;
    }
}

static void send_set_window_text(WWPProcess* p, WWPWindow* w, uint32_t str_va) {
    if (!w) return;
    const char* raw = str_va ? (const char*)(p->cpu.mem + str_va) : "";
    const char* mapped = maybe_relabel_wifi_text(raw);
    snprintf(w->text, sizeof(w->text), "%s", mapped);
    if (mapped != raw) {
        size_t len = strlen(mapped) + 1u;
        uint32_t tmp_va = wwp_heap_alloc(p, (uint32_t)len, false);
        if (tmp_va) {
            memcpy(p->cpu.mem + tmp_va, mapped, len);
            wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x000cu, 0u, tmp_va);
            wwp_heap_free(p, tmp_va);
        }
    } else if (str_va) {
        wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x000cu, 0u, str_va);
    }
    mark_window_and_parent_dirty(p, w, false);
}

static uint32_t def_window_proc(WWPProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    WWPWindow* w = find_win(p, hwnd);
    switch (msg) {
    case 0x0001u: return 0u; // WM_CREATE
    case 0x0081u: return 1u; // WM_NCCREATE
    case 0x0010u: // WM_CLOSE
        destroy_window_recursive(p, hwnd);
        return 0u;
    case 0x0014u: return 1u; // WM_ERASEBKGND
    case 0x000cu: // WM_SETTEXT
        if (w && lp) {
            const char* mapped = maybe_relabel_wifi_text((const char*)(p->cpu.mem + lp));
            snprintf(w->text, sizeof(w->text), "%s", mapped);
            w->needs_paint = true;
        }
        return 1u;
    case 0x000du: // WM_GETTEXT
        if (w && lp && wp > 0) {
            snprintf((char*)(p->cpu.mem + lp), wp, "%s", w->text);
            return (uint32_t)strlen((const char*)(p->cpu.mem + lp));
        }
        return 0u;
    case 0x000eu: // WM_GETTEXTLENGTH
        return w ? (uint32_t)strlen(w->text) : 0u;
    case 0x0030u: // WM_SETFONT
        if (w) w->hfont = wp;
        return 0u;
    case 0x0031u: // WM_GETFONT
        return w ? w->hfont : 0u;
    default:
        return 0u;
    }
}

static void notify_parent_cmd(WWPProcess* p, WWPWindow* w, uint16_t code) {
    if (!w || !w->parent) return;
    WWPWindow* par = find_win(p, w->parent);
    if (!par) return;
    uint32_t wp = ((uint32_t)code << 16) | (w->ctrl_id & 0xffffu);
    wwp_call_wndproc(p, par->wndproc, par->hwnd, 0x0111u, wp, w->hwnd); // WM_COMMAND
}

static void update_focus_and_ime(WWPProcess* p, uint32_t new_focus, bool user_initiated) {
    if (p->focus_hwnd == new_focus) {
        WWPWindow* nw = find_win(p, new_focus);
        if (user_initiated && nw && nw->ctrl_kind == WWP_CTRL_EDIT &&
            nw->visible && nw->enabled && !(nw->style & 0x0800u) && !p->ime_visible) {
            p->ime_visible = true;
            if (p->on_ime_request) p->on_ime_request(p, true, nw->text);
        }
        return;
    }
    uint32_t old = p->focus_hwnd;
    p->focus_hwnd = new_focus;
    if (old) {
        WWPWindow* ow = find_win(p, old);
        if (ow) wwp_call_wndproc(p, ow->wndproc, old, 0x0008u, new_focus, 0); // WM_KILLFOCUS
    }
    WWPWindow* nw = find_win(p, new_focus);
    if (nw) wwp_call_wndproc(p, nw->wndproc, new_focus, 0x0007u, old, 0); // WM_SETFOCUS
    bool can_ime = (nw && nw->ctrl_kind == WWP_CTRL_EDIT && nw->visible && nw->enabled && !(nw->style & 0x0800u));
    // Never auto-open the soft keyboard from programmatic SetFocus() (e.g. MFC
    // WM_INITDIALOG focusing the first EDIT box when opening the Wi-Fi/LAN lobby).
    // Only open IME on an explicit user tap, while still dismissing IME if focus
    // leaves an editable EDIT control.
    bool want_ime = can_ime ? (user_initiated || p->ime_visible) : false;
    if (want_ime != p->ime_visible) {
        p->ime_visible = want_ime;
        if (p->on_ime_request) p->on_ime_request(p, want_ime, want_ime ? nw->text : NULL);
    } else if (want_ime && user_initiated && p->on_ime_request) {
        p->on_ime_request(p, true, nw->text);
    }
}

bool wwp_ui_dispatch_builtin_wndproc(WWPProcess* p, uint32_t va) {
    CpuContext* c = &p->cpu;
    uint32_t hwnd = wwp_arg(c, 0), msg = wwp_arg(c, 1), wp = wwp_arg(c, 2), lp = wwp_arg(c, 3);
    WWPWindow* w = find_win(p, hwnd);
    uint32_t res = 0;

    if (va == WWP_PROC_BUTTON) {
        if (msg == 0x00f0u) res = w ? w->btn_check_state : 0u; // BM_GETCHECK
        else if (msg == 0x00f1u) { if (w) { w->btn_check_state = wp; w->needs_paint = true; } res = 0u; } // BM_SETCHECK
        else if (msg == 0x00f2u) res = 0u; // BM_GETSTATE
        else if (msg == 0x00f3u) res = 0u; // BM_SETSTATE
        else if (msg == 0x00f4u) { if (w) w->style = (w->style & ~0xffffu) | (wp & 0xffffu); res = 0u; } // BM_SETSTYLE
        else if (msg == 0x00f5u) { if (w) notify_parent_cmd(p, w, 0u); res = 0u; } // BM_CLICK
        else if (msg == 0x00f7u) { if (w) w->hbitmap = lp; res = 0u; } // BM_SETIMAGE
        else if (msg == 0x0201u) { // WM_LBUTTONDOWN
            if (w && w->enabled) {
                w->btn_pressed = true;
                p->capture_hwnd = hwnd;
                update_focus_and_ime(p, hwnd, false);
                w->needs_paint = true;
            }
            res = 0u;
        } else if (msg == 0x0202u) { // WM_LBUTTONUP
            bool was_pressed = (w && w->btn_pressed);
            if (w) w->btn_pressed = false;
            if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
            // Authentic Win32 BUTTON behavior: ONLY fire BN_CLICKED if BUTTON itself
            // received WM_LBUTTONDOWN. Subclassed CButtonBase handles WM_LBUTTONDOWN
            // without calling Default() and posts WM_COMMAND(BN_CLICKED) itself in
            // sub_41cf90; firing here too caused double-clicks & stray bounce-backs!
            if (w && w->enabled && was_pressed) {
                int16_t cx = (int16_t)(lp & 0xffffu), cy = (int16_t)((lp >> 16) & 0xffffu);
                if (cx >= 0 && cy >= 0 && cx < w->w && cy < w->h) {
                    uint32_t bs = w->style & 0x0fu;
                    if (bs == 3u) w->btn_check_state = w->btn_check_state ? 0u : 1u; // BS_AUTOCHECKBOX
                    else if (bs == 9u) w->btn_check_state = 1u; // BS_AUTORADIOBUTTON
                    notify_parent_cmd(p, w, 0u); // BN_CLICKED
                }
                w->needs_paint = true;
            }
            res = 0u;
        } else if (msg == 0x001fu || msg == 0x0215u) { // WM_CANCELMODE / WM_CAPTURECHANGED
            if (w) w->btn_pressed = false;
            if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WWP_PROC_STATIC) {
        if (msg == 0x0172u) { uint32_t prev = w ? w->hbitmap : 0u; if (w) w->hbitmap = lp; res = prev; } // STM_SETIMAGE
        else if (msg == 0x0173u) res = w ? w->hbitmap : 0u; // STM_GETIMAGE
        else if (msg == 0x0201u && w && (w->style & 0x0100u)) { // SS_NOTIFY
            notify_parent_cmd(p, w, 0u); // STN_CLICKED
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WWP_PROC_EDIT) {
        if (msg == 0x0201u && w && w->enabled) {
            update_focus_and_ime(p, hwnd, true);
            w->edit_sel_start = w->edit_sel_end = (uint32_t)strlen(w->text);
            res = 0u;
        } else if (msg == 0x00b0u && w) { // EM_GETSEL
            if (wp) mem_wr32(c->mem, wp, w->edit_sel_start);
            if (lp) mem_wr32(c->mem, lp, w->edit_sel_end);
            res = ((w->edit_sel_end & 0xffffu) << 16) | (w->edit_sel_start & 0xffffu);
        } else if (msg == 0x00b1u && w) { // EM_SETSEL
            uint32_t len = (uint32_t)strlen(w->text);
            int32_t s = (int32_t)wp, e = (int32_t)lp;
            if (s < 0) s = (int32_t)len;
            if (e < 0 || (uint32_t)e > len) e = (int32_t)len;
            if (s > e) s = e;
            w->edit_sel_start = (uint32_t)s; w->edit_sel_end = (uint32_t)e;
            res = 0u;
        } else if (msg == 0x00c5u && w) { // EM_LIMITTEXT
            w->edit_limit = wp; res = 0u;
        } else if (msg == 0x00c2u && w && lp) { // EM_REPLACESEL
            const char* ins = (const char*)(c->mem + lp);
            size_t len = strlen(w->text), ins_len = strlen(ins);
            uint32_t s = w->edit_sel_start <= len ? w->edit_sel_start : (uint32_t)len;
            uint32_t e = w->edit_sel_end <= len ? w->edit_sel_end : (uint32_t)len;
            if (s > e) { uint32_t t = s; s = e; e = t; }
            char tmp[512];
            size_t max_len = (w->edit_limit && w->edit_limit < sizeof(tmp) - 1) ? w->edit_limit : (sizeof(tmp) - 1);
            size_t n = 0;
            for (size_t i = 0; i < s && n < max_len; i++) tmp[n++] = w->text[i];
            for (size_t i = 0; i < ins_len && n < max_len; i++) tmp[n++] = ins[i];
            uint32_t new_pos = (uint32_t)n;
            for (size_t i = e; i < len && n < max_len; i++) tmp[n++] = w->text[i];
            tmp[n] = '\0';
            strcpy(w->text, tmp);
            w->edit_sel_start = w->edit_sel_end = new_pos;
            w->needs_paint = true;
            notify_parent_cmd(p, w, 0x0400u); // EN_UPDATE
            notify_parent_cmd(p, w, 0x0300u); // EN_CHANGE
            res = 0u;
        } else if (msg == 0x0100u && w && !(w->style & 0x0800u)) { // WM_KEYDOWN (VK_DELETE)
            if (wp == 0x2eu) {
                size_t len = strlen(w->text);
                if (len > 0) { w->text[len - 1] = '\0'; w->edit_sel_start = w->edit_sel_end = (uint32_t)(len - 1); }
                w->needs_paint = true;
                notify_parent_cmd(p, w, 0x0400u);
                notify_parent_cmd(p, w, 0x0300u);
            }
            res = 0u;
        } else if (msg == 0x0102u && w && !(w->style & 0x0800u)) { // WM_CHAR
            uint32_t ch = wp;
            size_t len = strlen(w->text);
            size_t max_len = (w->edit_limit && w->edit_limit < sizeof(w->text) - 1) ? w->edit_limit : (sizeof(w->text) - 1);
            if (ch == 8u) { // Backspace
                if (len > 0) { w->text[len - 1] = '\0'; w->edit_sel_start = w->edit_sel_end = (uint32_t)(len - 1); }
                w->needs_paint = true;
                notify_parent_cmd(p, w, 0x0400u);
                notify_parent_cmd(p, w, 0x0300u);
            } else if (ch >= 32u && ch < 127u && len < max_len) {
                w->text[len] = (char)ch; w->text[len + 1] = '\0';
                w->edit_sel_start = w->edit_sel_end = (uint32_t)(len + 1);
                w->needs_paint = true;
                notify_parent_cmd(p, w, 0x0400u);
                notify_parent_cmd(p, w, 0x0300u);
            }
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WWP_PROC_LISTBOX) {
        if (w && (msg == 0x0180u || msg == 0x0181u)) { // LB_ADDSTRING / LB_INSERTSTRING
            if (w->lb_count == w->lb_cap) {
                w->lb_cap = w->lb_cap ? w->lb_cap * 2 : 32;
                w->lb_items = (WWPListItem*)realloc(w->lb_items, w->lb_cap * sizeof(WWPListItem));
            }
            uint32_t idx = (msg == 0x0181u && (int32_t)wp >= 0 && wp < w->lb_count) ? wp : w->lb_count;
            if (idx < w->lb_count) {
                memmove(&w->lb_items[idx + 1], &w->lb_items[idx], (w->lb_count - idx) * sizeof(WWPListItem));
            }
            w->lb_count++;
            memset(&w->lb_items[idx], 0, sizeof(WWPListItem));
            bool owner_no_str = ((w->style & 0x0030u) != 0) && !(w->style & 0x0040u); // LBS_OWNERDRAW without LBS_HASSTRINGS
            if (lp && !owner_no_str) snprintf(w->lb_items[idx].text, sizeof(w->lb_items[idx].text), "%s", (const char*)(c->mem + lp));
            else w->lb_items[idx].item_data = lp;
            w->needs_paint = true;
            res = idx;
        } else if (w && msg == 0x0182u) { // LB_DELETESTRING
            if (wp < w->lb_count) {
                memmove(&w->lb_items[wp], &w->lb_items[wp + 1], (w->lb_count - wp - 1) * sizeof(WWPListItem));
                w->lb_count--;
                if (w->lb_cursel >= (int32_t)w->lb_count) w->lb_cursel = (int32_t)w->lb_count - 1;
                res = w->lb_count;
            } else res = 0xffffffffu;
        } else if (w && msg == 0x0184u) { w->lb_count = 0; w->lb_cursel = -1; w->lb_topindex = 0; res = 0u; } // LB_RESETCONTENT
        else if (w && msg == 0x0185u) { // LB_SETSEL
            if ((int32_t)lp == -1) { for (uint32_t i = 0; i < w->lb_count; i++) w->lb_items[i].selected = (wp != 0); }
            else if (lp < w->lb_count) w->lb_items[lp].selected = (wp != 0);
            res = 0u;
        } else if (w && msg == 0x0186u) { w->lb_cursel = (int32_t)wp; res = 0u; } // LB_SETCURSEL
        else if (w && msg == 0x0187u) { res = (wp < w->lb_count) ? (uint32_t)w->lb_items[wp].selected : 0xffffffffu; } // LB_GETSEL
        else if (w && msg == 0x0188u) res = (uint32_t)w->lb_cursel; // LB_GETCURSEL
        else if (w && msg == 0x0189u) { // LB_GETTEXT
            if (wp < w->lb_count && lp) { strcpy((char*)(c->mem + lp), w->lb_items[wp].text); res = (uint32_t)strlen(w->lb_items[wp].text); }
            else res = 0xffffffffu;
        } else if (w && msg == 0x018au) res = (wp < w->lb_count) ? (uint32_t)strlen(w->lb_items[wp].text) : 0xffffffffu; // LB_GETTEXTLEN
        else if (w && msg == 0x018bu) res = w->lb_count; // LB_GETCOUNT
        else if (w && msg == 0x018eu) res = (uint32_t)w->lb_topindex; // LB_GETTOPINDEX
        else if (w && msg == 0x0190u) { // LB_GETSELCOUNT
            uint32_t cnt = 0;
            for (uint32_t i = 0; i < w->lb_count; i++) if (w->lb_items[i].selected) cnt++;
            res = cnt;
        } else if (w && msg == 0x0191u) { // LB_GETSELITEMS
            uint32_t max_n = wp, written = 0;
            if (lp) {
                for (uint32_t i = 0; i < w->lb_count && written < max_n; i++) {
                    if (w->lb_items[i].selected) {
                        mem_wr32(c->mem, lp + written * 4u, i);
                        written++;
                    }
                }
            }
            res = written;
        } else if (w && msg == 0x0197u) { w->lb_topindex = (int32_t)wp; w->needs_paint = true; res = 0u; } // LB_SETTOPINDEX
        else if (w && msg == 0x0198u) { // LB_GETITEMRECT
            if (wp < w->lb_count && lp) {
                int32_t ih = w->lb_item_height > 0 ? w->lb_item_height : 16;
                int32_t y0 = ((int32_t)wp - w->lb_topindex) * ih;
                mem_wr32(c->mem, lp + 0u, 0u);
                mem_wr32(c->mem, lp + 4u, (uint32_t)y0);
                mem_wr32(c->mem, lp + 8u, (uint32_t)w->w);
                mem_wr32(c->mem, lp + 12u, (uint32_t)(y0 + ih));
                res = 1u;
            } else res = 0xffffffffu;
        } else if (w && msg == 0x0199u) res = (wp < w->lb_count) ? w->lb_items[wp].item_data : 0xffffffffu; // LB_GETITEMDATA
        else if (w && msg == 0x019au) { if (wp < w->lb_count) w->lb_items[wp].item_data = lp; res = 0u; } // LB_SETITEMDATA
        else if (w && msg == 0x01a0u) { w->lb_item_height = (int32_t)(lp & 0xffffu); res = 0u; } // LB_SETITEMHEIGHT
        else if (w && msg == 0x01a1u) res = (uint32_t)(w->lb_item_height > 0 ? w->lb_item_height : 16); // LB_GETITEMHEIGHT
        else if (w && (msg == 0x018fu || msg == 0x01a2u) && lp) { // LB_FINDSTRING / LB_FINDSTRINGEXACT
            const char* needle = (const char*)(c->mem + lp);
            size_t nlen = strlen(needle);
            bool exact = (msg == 0x01a2u);
            res = 0xffffffffu;
            int32_t start = (int32_t)wp + 1;
            if (start < 0 || (uint32_t)start >= w->lb_count) start = 0;
            for (uint32_t i = 0; i < w->lb_count; i++) {
                uint32_t idx = ((uint32_t)start + i) % w->lb_count;
                if (exact ? (!strcasecmp(w->lb_items[idx].text, needle)) : (!strncasecmp(w->lb_items[idx].text, needle, nlen))) {
                    res = idx; break;
                }
            }
        } else if (w && (msg == 0x0201u || msg == 0x0203u)) { // WM_LBUTTONDOWN / WM_LBUTTONDBLCLK
            int16_t cy = (int16_t)((lp >> 16) & 0xffffu);
            int32_t ih = w->lb_item_height > 0 ? w->lb_item_height : 16;
            int32_t idx = w->lb_topindex + (cy / ih);
            if (idx >= 0 && (uint32_t)idx < w->lb_count) {
                w->lb_cursel = idx;
                w->needs_paint = true;
                notify_parent_cmd(p, w, (msg == 0x0203u) ? 2u : 1u); // LBN_DBLCLK=2, LBN_SELCHANGE=1
            }
            if (msg == 0x0201u) {
                p->capture_hwnd = hwnd;
                p->builtin_drag_capture_hwnd = hwnd;
                w->extra[14] = (uint32_t)(int32_t)cy;
                w->extra[15] = (uint32_t)w->lb_topindex;
            }
            update_focus_and_ime(p, hwnd, false);
            res = 0u;
        } else if (w && msg == 0x0200u && p->capture_hwnd == hwnd && (wp & 1u)) { // WM_MOUSEMOVE touch-drag scroll
            int16_t cy = (int16_t)((lp >> 16) & 0xffffu);
            int32_t ih = w->lb_item_height > 0 ? w->lb_item_height : 16;
            int32_t dy = (int32_t)cy - (int32_t)w->extra[14];
            int32_t vis_rows = w->h > ih ? (w->h / ih) : 1;
            int32_t max_top = (int32_t)w->lb_count > vis_rows ? (int32_t)w->lb_count - vis_rows : 0;
            int32_t nt = (int32_t)w->extra[15] - (dy / ih);
            if (nt < 0) nt = 0;
            if (nt > max_top) nt = max_top;
            if (nt != w->lb_topindex) { w->lb_topindex = nt; w->needs_paint = true; }
            res = 0u;
        } else if (w && msg == 0x0202u) {
            if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
            if (p->builtin_drag_capture_hwnd == hwnd) p->builtin_drag_capture_hwnd = 0;
            res = 0u;
        } else if (w && msg == 0x020au) { // WM_MOUSEWHEEL
            int16_t delta = (int16_t)((wp >> 16) & 0xffffu);
            int32_t ih = w->lb_item_height > 0 ? w->lb_item_height : 16;
            int32_t vis_rows = w->h > ih ? (w->h / ih) : 1;
            int32_t max_top = (int32_t)w->lb_count > vis_rows ? (int32_t)w->lb_count - vis_rows : 0;
            int32_t nt = w->lb_topindex + (delta > 0 ? -3 : 3);
            if (nt < 0) nt = 0;
            if (nt > max_top) nt = max_top;
            w->lb_topindex = nt;
            w->needs_paint = true;
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WWP_PROC_SCROLLBAR) {
        if (w && msg == 0x00e0u) { // SBM_SETPOS
            int32_t old = w->sb_pos;
            int32_t nv = (int32_t)wp;
            if (nv < w->sb_min) nv = w->sb_min;
            if (w->sb_max > w->sb_min && nv > w->sb_max) nv = w->sb_max;
            w->sb_pos = nv;
            if (lp) w->needs_paint = true;
            res = (uint32_t)old;
        } else if (w && msg == 0x00e1u) { // SBM_GETPOS
            res = (uint32_t)w->sb_pos;
        } else if (w && (msg == 0x00e2u || msg == 0x00e6u)) { // SBM_SETRANGE / SBM_SETRANGEREDRAW
            int32_t old = w->sb_pos;
            w->sb_min = (int32_t)wp;
            w->sb_max = (int32_t)lp;
            if (w->sb_pos < w->sb_min) w->sb_pos = w->sb_min;
            if (w->sb_pos > w->sb_max) w->sb_pos = w->sb_max;
            if (msg == 0x00e6u) w->needs_paint = true;
            res = (uint32_t)old;
        } else if (w && msg == 0x00e3u) { // SBM_GETRANGE
            if (wp) mem_wr32(c->mem, wp, (uint32_t)w->sb_min);
            if (lp) mem_wr32(c->mem, lp, (uint32_t)w->sb_max);
            res = 0u;
        } else if (w && msg == 0x00e9u) { // SBM_SETSCROLLINFO
            if (lp) {
                uint32_t mask = mem_rd32(c->mem, lp + 4u);
                if (mask & 1u) { w->sb_min = (int32_t)mem_rd32(c->mem, lp + 8u); w->sb_max = (int32_t)mem_rd32(c->mem, lp + 12u); }
                if (mask & 2u) w->sb_page = (int32_t)mem_rd32(c->mem, lp + 16u);
                if (mask & 4u) w->sb_pos = (int32_t)mem_rd32(c->mem, lp + 20u);
                if (wp) w->needs_paint = true;
            }
            res = (uint32_t)w->sb_pos;
        } else if (w && msg == 0x00eau) { // SBM_GETSCROLLINFO
            if (lp) {
                mem_wr32(c->mem, lp + 8u, (uint32_t)w->sb_min);
                mem_wr32(c->mem, lp + 12u, (uint32_t)w->sb_max);
                mem_wr32(c->mem, lp + 16u, (uint32_t)w->sb_page);
                mem_wr32(c->mem, lp + 20u, (uint32_t)w->sb_pos);
                mem_wr32(c->mem, lp + 24u, (uint32_t)w->sb_pos);
            }
            res = 1u;
        } else if (w && (msg == 0x0201u || (msg == 0x0200u && p->capture_hwnd == hwnd && (wp & 1u)))) {
            if (msg == 0x0201u) {
                p->capture_hwnd = hwnd;
                p->builtin_drag_capture_hwnd = hwnd;
            }
            bool vert = (w->style & 1u) != 0 || (w->h > w->w);
            int32_t coord = vert ? (int16_t)((lp >> 16) & 0xffffu) : (int16_t)(lp & 0xffffu);
            int32_t span = vert ? (w->h > 1 ? w->h : 1) : (w->w > 1 ? w->w : 1);
            if (coord < 0) coord = 0;
            if (coord > span) coord = span;
            int32_t range = w->sb_max - w->sb_min;
            int32_t npos = w->sb_min + (range > 0 ? (int32_t)((int64_t)coord * range / span) : 0);
            w->sb_pos = npos;
            w->needs_paint = true;
            if (w->parent) {
                WWPWindow* par = find_win(p, w->parent);
                if (par) {
                    uint32_t smsg = vert ? 0x0115u : 0x0114u; // WM_VSCROLL / WM_HSCROLL
                    uint32_t swp = ((uint32_t)(npos & 0xffff) << 16) | 5u; // SB_THUMBTRACK
                    wwp_call_wndproc(p, par->wndproc, par->hwnd, smsg, swp, w->hwnd);
                }
            }
            res = 0u;
        } else if (w && msg == 0x0202u) {
            if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
            if (p->builtin_drag_capture_hwnd == hwnd) p->builtin_drag_capture_hwnd = 0;
            if (w->parent) {
                WWPWindow* par = find_win(p, w->parent);
                if (par) {
                    bool vert = (w->style & 1u) != 0 || (w->h > w->w);
                    uint32_t smsg = vert ? 0x0115u : 0x0114u;
                    uint32_t swp = ((uint32_t)(w->sb_pos & 0xffff) << 16) | 4u; // SB_THUMBPOSITION
                    wwp_call_wndproc(p, par->wndproc, par->hwnd, smsg, swp, w->hwnd);
                }
            }
            res = 0u;
        } else res = def_window_proc(p, hwnd, msg, wp, lp);
    } else if (va == WWP_PROC_DIALOG) {
        if (w && w->dlgproc) res = wwp_call_wndproc(p, w->dlgproc, hwnd, msg, wp, lp);
        if (!res) res = def_window_proc(p, hwnd, msg, wp, lp);
    } else {
        res = def_window_proc(p, hwnd, msg, wp, lp);
    }
    wwp_ret(c, 4, res);
    return true;
}

void wwp_dump_window_tree(WWPProcess* p) {
    printf("[WWP WindowTree]\n");
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        WWPWindow* w = &p->windows[i];
        if (!w->used) continue;
        printf("  hwnd=%08x parent=%08x cls='%s' id=%u vis=%d en=%d style=%08x proc=%08x rect=(%d,%d %dx%d) txt='%s'\n",
               w->hwnd, w->parent, w->class_name, w->ctrl_id, (int)w->visible, (int)w->enabled,
               w->style, w->wndproc, w->x, w->y, w->w, w->h, w->text);
    }
    fflush(stdout);
}

uint32_t wwp_find_worms2_hwnd(WWPProcess* p) {
    if (!p) return 0u;
    for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
        WWPWindow* w = &p->windows[i];
        if (w->used && w->visible && !strcasecmp(w->class_name, "Worms2")) {
            return w->hwnd;
        }
    }
    return 0u;
}

bool wwp_is_in_match(WWPProcess* p) {
    if (!p) return false;
    bool im = (wwp_find_worms2_hwnd(p) != 0u);
    p->in_match = im;
    return im;
}

static uint32_t hit_test_window_at(WWPProcess* p, int32_t x, int32_t y, bool use_capture) {
    uint32_t w2 = wwp_find_worms2_hwnd(p);
    if (w2) return w2;
    if (use_capture && p->capture_hwnd && find_win(p, p->capture_hwnd)) return p->capture_hwnd;
    uint32_t best = p->main_hwnd;
    int best_depth = -1;
    for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
        WWPWindow* w = &p->windows[i];
        if (!w->used || !w->visible) continue;
        // Check ancestor visibility and depth
        int depth = 0;
        bool vis = true;
        uint32_t cur = w->parent;
        while (cur && depth < 16) {
            WWPWindow* par = find_win(p, cur);
            if (!par || !par->visible) { vis = false; break; }
            depth++;
            cur = par->parent;
        }
        if (!vis) continue;
        // Authentic Win32: BS_GROUPBOX (BUTTON style & 0x0F == 7) and default STATIC
        // controls without SS_NOTIFY (0x0100) return HTTRANSPARENT on WM_NCHITTEST!
        // (WWP's CEdit creates a child STATIC overlay over every EDIT box.)
        if (w->ctrl_kind == WWP_CTRL_BUTTON && (w->style & 0x0fu) == 7u) continue;
        if (w->ctrl_kind == WWP_CTRL_STATIC && w->wndproc == WWP_PROC_STATIC && !(w->style & 0x0100u)) continue;
        int32_t ox = 0, oy = 0;
        wwp_ui_get_window_origin(p, w->hwnd, &ox, &oy);
        if (x >= ox && x < ox + w->w && y >= oy && y < oy + w->h) {
            if (depth > best_depth) { best_depth = depth; best = w->hwnd; }
        }
    }
    return best;
}

static uint32_t hit_test_window(WWPProcess* p, int32_t x, int32_t y) {
    return hit_test_window_at(p, x, y, true);
}

static void purge_stale_mouse_msgs(WWPProcess* p) {
    if (!p) return;
    p->capture_hwnd = 0;
    p->builtin_drag_capture_hwnd = 0;
    p->mouse_buttons = 0;
    p->key_state[0x01] = 0;
    p->key_state[0x02] = 0;
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        if (p->windows[i].used) p->windows[i].btn_pressed = false;
    }
    if (p->msg_count == 0) return;
    uint32_t k = 0;
    for (uint32_t i = 0; i < p->msg_count; i++) {
        WWPMsg m = p->msgs[(p->msg_head + i) % WWP_MAX_MSGS];
        bool is_mouse = (m.msg >= 0x0200u && m.msg <= 0x020au);
        if (!is_mouse) {
            p->msgs[(p->msg_head + k) % WWP_MAX_MSGS] = m;
            k++;
        }
    }
    p->msg_tail = (p->msg_head + k) % WWP_MAX_MSGS;
    p->msg_count = k;
}

void wwp_inject_mouse_move(WWPProcess* p, int32_t x, int32_t y) {
    p->mouse_x = x; p->mouse_y = y;
    wwp_ui_sync_in_match_cursor(p, x, y);
    uint32_t target = hit_test_window(p, x, y);
    if (!target) return;
    int32_t ox = 0, oy = 0;
    wwp_ui_get_window_origin(p, target, &ox, &oy);
    uint32_t lp = ((uint32_t)((y - oy) & 0xffff) << 16) | (uint32_t)((x - ox) & 0xffff);
    wwp_post_msg(p, target, 0x0200u, p->mouse_buttons, lp);
}

bool wwp_ui_is_point_in_edit(WWPProcess* p, int32_t x, int32_t y) {
    uint32_t target = hit_test_window(p, x, y);
    WWPWindow* w = find_win(p, target);
    return w && w->ctrl_kind == WWP_CTRL_EDIT && w->visible && w->enabled && !(w->style & 0x0800u);
}

static bool is_window_input_enabled(WWPProcess* p, WWPWindow* w) {
    if (!w || !w->used || !w->visible || !w->enabled) return false;
    WWPWindow* cur = w;
    for (int depth = 0; depth < 16 && (cur->style & 0x40000000u) && cur->parent; depth++) {
        WWPWindow* par = find_win(p, cur->parent);
        if (!par || !par->visible || !par->enabled) return false;
        cur = par;
    }
    return true;
}

void wwp_inject_mouse_button(WWPProcess* p, int button, bool down, int32_t x, int32_t y) {
    uint32_t prev_buttons = p->mouse_buttons;
    p->mouse_x = x; p->mouse_y = y;
    wwp_ui_sync_in_match_cursor(p, x, y);
    // On touchscreens, taps jump directly to a new control without intermediate mouse-move
    // frames. If a frontend control (e.g. Barracks CListBox or hover-tracked button) kept
    // SetCapture while no mouse button was held, send it an out-of-bounds hover-leave move
    // and release capture so the very first tap reaches the newly tapped button!
    if (down && (prev_buttons & 3u) == 0u && p->capture_hwnd && !wwp_find_worms2_hwnd(p)) {
        uint32_t cap = p->capture_hwnd;
        WWPWindow* cw = find_win(p, cap);
        if (cw) {
            int32_t cox = 0, coy = 0;
            wwp_ui_get_window_origin(p, cap, &cox, &coy);
            if (x < cox || x >= cox + cw->w || y < coy || y >= coy + cw->h) {
                // Drop queued WM_MOUSEMOVE for the old capture owner so it cannot re-acquire
                // hover-capture after release, then synchronously send the hover-leave move
                // while GetCapture() == cap so its own !PtInRect -> ReleaseCapture() runs cleanly.
                if (p->msg_count > 0u) {
                    uint32_t k = 0u;
                    for (uint32_t i = 0u; i < p->msg_count; i++) {
                        WWPMsg m = p->msgs[(p->msg_head + i) % WWP_MAX_MSGS];
                        if (m.hwnd == cap && m.msg == 0x0200u) continue;
                        p->msgs[(p->msg_head + k) % WWP_MAX_MSGS] = m;
                        k++;
                    }
                    p->msg_tail = (p->msg_head + k) % WWP_MAX_MSGS;
                    p->msg_count = k;
                }
                uint32_t clp = ((uint32_t)((y - coy) & 0xffff) << 16) | (uint32_t)((x - cox) & 0xffff);
                wwp_call_wndproc(p, cw->wndproc, cap, 0x0200u, 0u, clp);
                if (p->capture_hwnd == cap) p->capture_hwnd = 0u;
                p->builtin_drag_capture_hwnd = 0u;
            }
        } else {
            p->capture_hwnd = 0u;
            p->builtin_drag_capture_hwnd = 0u;
        }
    }
    uint32_t mk = (button == 0) ? 1u : 2u; // MK_LBUTTON=1, MK_RBUTTON=2
    if (down) p->mouse_buttons |= mk; else p->mouse_buttons &= ~mk;
    p->key_state[(button == 0) ? 0x01 : 0x02] = down ? 0x80 : 0x00;
    uint32_t target = hit_test_window(p, x, y);
    if (!target) return;
    WWPWindow* tw = find_win(p, target);
    // Authentic Win32: disabled controls (WS_DISABLED / EnableWindow(FALSE)) must NEVER
    // receive mouse clicks or double-clicks! Subclassed MFC CButtonBase buttons (such as
    // LAN START before teams/ready or Mission PLAY before selecting a mission) bypass
    // WWP_PROC_BUTTON and fire BN_CLICKED unconditionally if WM_LBUTTONDOWN/UP reach them.
    if (!wwp_find_worms2_hwnd(p) && !is_window_input_enabled(p, tw) && (down || target != p->capture_hwnd)) {
        if (button == 0 && !down && p->builtin_drag_capture_hwnd) {
            if (p->capture_hwnd == p->builtin_drag_capture_hwnd) p->capture_hwnd = 0;
            p->builtin_drag_capture_hwnd = 0;
        }
        return;
    }
    // Open IME when user taps an editable EDIT control (including subclassed
    // CEdit boxes), and blur/dismiss IME when tapping outside a focused EDIT.
    if (down && button == 0) {
        if (tw && tw->ctrl_kind == WWP_CTRL_EDIT && tw->visible && tw->enabled && !(tw->style & 0x0800u)) {
            update_focus_and_ime(p, target, true);
        } else if (p->focus_hwnd && p->focus_hwnd != target) {
            WWPWindow* fw = find_win(p, p->focus_hwnd);
            if (fw && fw->ctrl_kind == WWP_CTRL_EDIT) {
                update_focus_and_ime(p, target, false);
            }
        }
    }
    int32_t ox = 0, oy = 0;
    wwp_ui_get_window_origin(p, target, &ox, &oy);
    uint32_t lp = ((uint32_t)((y - oy) & 0xffff) << 16) | (uint32_t)((x - ox) & 0xffff);
    uint32_t msg = (button == 0) ? (down ? 0x0201u : 0x0202u) : (down ? 0x0204u : 0x0205u);
    wwp_post_msg(p, target, msg, p->mouse_buttons, lp);
    // WWP's subclassed CListBox/CScrollBar controls often consume WM_LBUTTONUP without
    // forwarding to WWP_PROC_LISTBOX/WWP_PROC_SCROLLBAR; release our built-in drag
    // capture on button-up so the next tap (e.g. START) is never swallowed!
    if (button == 0 && !down && p->builtin_drag_capture_hwnd) {
        if (p->capture_hwnd == p->builtin_drag_capture_hwnd) p->capture_hwnd = 0;
        p->builtin_drag_capture_hwnd = 0;
    }
}

void wwp_inject_mouse_dblclk(WWPProcess* p, int button, int32_t x, int32_t y) {
    p->mouse_x = x; p->mouse_y = y;
    uint32_t target = hit_test_window(p, x, y);
    if (!target) return;
    WWPWindow* tw = find_win(p, target);
    if (!wwp_find_worms2_hwnd(p) && !is_window_input_enabled(p, tw)) return;
    int32_t ox = 0, oy = 0;
    wwp_ui_get_window_origin(p, target, &ox, &oy);
    uint32_t lp = ((uint32_t)((y - oy) & 0xffff) << 16) | (uint32_t)((x - ox) & 0xffff);
    wwp_post_msg(p, target, (button == 0) ? 0x0203u : 0x0206u, p->mouse_buttons, lp);
}

void wwp_inject_mouse_wheel(WWPProcess* p, int32_t delta, int32_t x, int32_t y) {
    uint32_t target = hit_test_window(p, x, y);
    if (!target) return;
    uint32_t wp = ((uint32_t)(delta & 0xffff) << 16) | (p->mouse_buttons & 0xffffu);
    uint32_t lp = ((uint32_t)(y & 0xffff) << 16) | (uint32_t)(x & 0xffff);
    wwp_post_msg(p, target, 0x020au, wp, lp);
}

static bool try_dialog_escape_back(WWPProcess* p, uint32_t hwnd, bool down) {
    // Find the active visible frontend dialog (either enclosing hwnd or child of main_hwnd;
    // never fires during a live match where no frontend dialog is visible).
    uint32_t cur = hwnd;
    WWPWindow* dw = NULL;
    for (int depth = 0; depth < 8 && cur; depth++) {
        WWPWindow* w = find_win(p, cur);
        if (!w) break;
        if (w->is_dialog && w->visible) { dw = w; break; }
        cur = w->parent;
    }
    if (!dw) {
        for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
            if (p->windows[i].used && p->windows[i].is_dialog && p->windows[i].visible) {
                dw = &p->windows[i];
                break;
            }
        }
    }
    if (!dw) return false;
    // Never auto-click Main Menu's QUIT button (ctrl_id 1753 present = Main Menu)
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        WWPWindow* ch = &p->windows[i];
        if (ch->used && ch->parent == dw->hwnd && ch->visible && ch->ctrl_id == 1753u) return false;
    }
    WWPWindow* back_btn = NULL;
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        WWPWindow* ch = &p->windows[i];
        if (!ch->used || ch->parent != dw->hwnd || !ch->visible || !ch->enabled) continue;
        if (ch->ctrl_kind != WWP_CTRL_BUTTON) continue;
        if (ch->ctrl_id == 2u) { back_btn = ch; break; }
        if (strcasestr(ch->text, "BACK") || strcasestr(ch->text, "CANCEL") ||
            strcasestr(ch->text, "EXIT") || strcasestr(ch->text, "QUIT")) {
            back_btn = ch;
        }
    }
    if (back_btn) {
        int32_t ox = 0, oy = 0;
        wwp_ui_get_window_origin(p, back_btn->hwnd, &ox, &oy);
        int32_t cx = ox + back_btn->w / 2;
        int32_t cy = oy + back_btn->h / 2;
        if (down) wwp_inject_mouse_move(p, cx, cy);
        wwp_inject_mouse_button(p, 0, down, cx, cy);
        return true;
    }
    return false;
}

void wwp_inject_key(WWPProcess* p, uint32_t vk, bool down) {
    if (vk < 256u) p->key_state[vk] = down ? 0x80 : 0x00;
    uint32_t w2 = wwp_find_worms2_hwnd(p);
    if (w2) {
        // Live match: route all keystrokes directly to the Worms2 game window
        // (never to hidden #32770 frontend dialogs behind it).
        uint32_t lp = down ? 1u : 0xc0000001u;
        wwp_post_msg(p, w2, down ? 0x0100u : 0x0101u, vk, lp);
        return;
    }
    uint32_t target = 0;
    if (p->focus_hwnd) {
        WWPWindow* fw = find_win(p, p->focus_hwnd);
        if (fw && fw->visible) target = p->focus_hwnd;
    }
    if (!target) {
        for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
            if (p->windows[i].used && p->windows[i].visible && p->windows[i].is_dialog) {
                target = p->windows[i].hwnd;
                break;
            }
        }
    }
    if (!target) target = p->main_hwnd;
    if (!target) return;
    if (vk == 0x1bu && try_dialog_escape_back(p, target, down)) {
        return;
    }
    wwp_post_msg(p, target, down ? 0x0100u : 0x0101u, vk, down ? 1u : 0xc0000001u);
}

void wwp_inject_char(WWPProcess* p, uint32_t ch) {
    uint32_t target = p->focus_hwnd ? p->focus_hwnd : p->main_hwnd;
    if (!target) return;
    wwp_post_msg(p, target, 0x0102u, ch, 1u);
}

void wwp_ui_get_window_origin(WWPProcess* p, uint32_t hwnd, int32_t* out_x, int32_t* out_y) {
    int32_t ox = 0, oy = 0;
    uint32_t cur = hwnd;
    for (int depth = 0; depth < 8 && cur; depth++) {
        WWPWindow* w = find_win(p, cur);
        if (!w) break;
        if (w->hwnd != p->main_hwnd) { ox += w->x; oy += w->y; }
        // In Win32, only WS_CHILD (0x40000000) coordinates are relative to the parent;
        // WS_POPUP/overlapped dialogs are in screen coordinates (their parent is an owner).
        if (!(w->style & 0x40000000u)) break;
        cur = w->parent;
    }
    if (out_x) *out_x = ox;
    if (out_y) *out_y = oy;
}

static void paint_window_tree(WWPProcess* p, uint32_t hwnd) {
    WWPWindow* w = find_win(p, hwnd);
    if (!w || !w->visible) return;
    uint32_t hdc = wwp_gdi_get_window_dc(p, hwnd);
    wwp_call_wndproc(p, w->wndproc, hwnd, 0x0014u, hdc, 0); // WM_ERASEBKGND
    wwp_gdi_release_dc(p, hdc);
    w->needs_paint = false;
    wwp_call_wndproc(p, w->wndproc, hwnd, 0x000fu, 0, 0);    // WM_PAINT

    // Paint visible child windows/dialogs and controls
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        WWPWindow* ch = &p->windows[i];
        if (!ch->used || ch->parent != hwnd || !ch->visible) continue;
        bool is_owner_btn = (ch->ctrl_kind == WWP_CTRL_BUTTON && ((ch->style & 0x0fu) == 0x0bu));
        bool is_owner_stc = (ch->ctrl_kind == WWP_CTRL_STATIC && ((ch->style & 0x1fu) == 0x0du));
        if (is_owner_btn || is_owner_stc) {
            uint32_t chdc = wwp_gdi_get_window_dc(p, ch->hwnd);
            uint32_t dis = wwp_heap_alloc(p, 48, true);
            mem_wr32(p->cpu.mem, dis + 0u, is_owner_btn ? 4u : 5u); // ODT_BUTTON=4, ODT_STATIC=5
            mem_wr32(p->cpu.mem, dis + 4u, ch->ctrl_id);
            mem_wr32(p->cpu.mem, dis + 8u, 0u);
            mem_wr32(p->cpu.mem, dis + 12u, 1u); // ODA_DRAWENTIRE
            mem_wr32(p->cpu.mem, dis + 16u, ch->enabled ? 0u : 4u); // ODS_DISABLED=4
            mem_wr32(p->cpu.mem, dis + 20u, ch->hwnd);
            mem_wr32(p->cpu.mem, dis + 24u, chdc);
            mem_wr32(p->cpu.mem, dis + 28u, 0u);
            mem_wr32(p->cpu.mem, dis + 32u, 0u);
            mem_wr32(p->cpu.mem, dis + 36u, (uint32_t)ch->w);
            mem_wr32(p->cpu.mem, dis + 40u, (uint32_t)ch->h);
            wwp_call_wndproc(p, w->wndproc, hwnd, 0x002bu, ch->ctrl_id, dis); // WM_DRAWITEM
            wwp_heap_free(p, dis);
            wwp_gdi_release_dc(p, chdc);
        } else {
            paint_window_tree(p, ch->hwnd);
        }
    }
}

static bool tree_needs_paint(WWPProcess* p, uint32_t hwnd) {
    WWPWindow* w = find_win(p, hwnd);
    if (!w || !w->visible) return false;
    if (w->needs_paint) return true;
    int lim = p->max_win_slot;
    if (lim > WWP_MAX_WINDOWS) lim = WWP_MAX_WINDOWS;
    for (int i = 0; i < lim; i++) {
        if (p->windows[i].used && p->windows[i].parent == hwnd && tree_needs_paint(p, p->windows[i].hwnd)) return true;
    }
    return false;
}

static void tick_timers_and_paint(WWPProcess* p) {
    wwp_net_poll(p);
    static bool dumped_tree = false;
    if (!dumped_tree && p->main_hwnd) {
        dumped_tree = true;
        printf("[WWP WindowTree]\n");
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            WWPWindow* w = &p->windows[i];
            if (!w->used) continue;
            printf("  hwnd=%08x parent=%08x cls='%s' id=%u vis=%d style=%08x proc=%08x rect=(%d,%d %dx%d) dlg=%d\n",
                   w->hwnd, w->parent, w->class_name, w->ctrl_id, (int)w->visible, w->style, w->wndproc, w->x, w->y, w->w, w->h, (int)w->is_dialog);
        }
        fflush(stdout);
    }
    uint32_t now = wwp_now_ms(p);
    for (int i = 0; i < WWP_MAX_TIMERS; i++) {
        WWPTimer* t = &p->timers[i];
        if (!t->active) continue;
        if ((int32_t)(now - t->next_fire_ms) >= 0) {
            uint32_t cb = t->callback, tid = t->id, user = t->user_data, thwnd = t->hwnd;
            bool is_mm = t->is_mm_timer;
            if (t->oneshot) t->active = false;
            else t->next_fire_ms = now + (t->period_ms ? t->period_ms : 16u);
            if (is_mm && cb) {
                // LPTIMECALLBACK(uTimerID, uMsg, dwUser, dw1, dw2) stdcall
                CpuContext* c = &p->cpu;
                uint32_t saved_esp = c->esp;
                push32(c, 0u);
                push32(c, 0u);
                push32(c, user);
                push32(c, 0u);
                push32(c, tid);
                push32(c, 0xdeadf00fu);
                recomp_dispatch(c, cb);
                c->esp = saved_esp;
            } else if (cb) {
                wwp_call_wndproc(p, cb, thwnd, 0x0113u, tid, now);
            } else {
                wwp_post_msg(p, thwnd ? thwnd : p->main_hwnd, 0x0113u, tid, 0);
            }
        }
    }
    if (!wwp_is_in_match(p)) {
        bool painted = false;
        int lim = p->max_win_slot;
        if (lim > WWP_MAX_WINDOWS) lim = WWP_MAX_WINDOWS;
        for (int i = 0; i < lim; i++) {
            WWPWindow* w = &p->windows[i];
            if (w->used && w->visible && !w->parent && tree_needs_paint(p, w->hwnd)) {
                paint_window_tree(p, w->hwnd);
                painted = true;
            }
        }
        if ((painted || p->fb_dirty) && !p->in_game_d3d9) {
            wwp_present_framebuffer(p);
        }
    }
}

bool wwp_post_msg(WWPProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    // Coalesce consecutive WM_MOUSEMOVE events for the same window to avoid queue bloat
    if (msg == 0x0200u && p->msg_count > 0u) {
        uint32_t last = (p->msg_tail + WWP_MAX_MSGS - 1u) % WWP_MAX_MSGS;
        if (p->msgs[last].hwnd == hwnd && p->msgs[last].msg == 0x0200u) {
            p->msgs[last].wparam = wp;
            p->msgs[last].lparam = lp;
            p->msgs[last].time = wwp_now_ms(p);
            p->msgs[last].x = p->mouse_x;
            p->msgs[last].y = p->mouse_y;
            return true;
        }
    }
    if (p->msg_count >= WWP_MAX_MSGS) return false;
    WWPMsg* m = &p->msgs[p->msg_tail];
    m->hwnd = hwnd; m->msg = msg; m->wparam = wp; m->lparam = lp;
    m->time = wwp_now_ms(p); m->x = p->mouse_x; m->y = p->mouse_y;
    p->msg_tail = (p->msg_tail + 1u) % WWP_MAX_MSGS;
    p->msg_count++;
    return true;
}

bool wwp_post_msg_priority(WWPProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (p->msg_count >= WWP_MAX_MSGS) return false;
    // Place right after any already-queued priority socket messages (>= WM_USER = 0x0400)
    // so network packets preserve strict FIFO order while jumping ahead of mouse/timer noise.
    uint32_t ins = 0u;
    while (ins < p->msg_count) {
        uint32_t idx = (p->msg_head + ins) % WWP_MAX_MSGS;
        if (p->msgs[idx].msg < 0x0400u) break;
        ins++;
    }
    if (ins == p->msg_count) {
        return wwp_post_msg(p, hwnd, msg, wp, lp);
    }
    for (uint32_t i = p->msg_count; i > ins; i--) {
        uint32_t dst = (p->msg_head + i) % WWP_MAX_MSGS;
        uint32_t src = (p->msg_head + i - 1u) % WWP_MAX_MSGS;
        p->msgs[dst] = p->msgs[src];
    }
    uint32_t slot = (p->msg_head + ins) % WWP_MAX_MSGS;
    WWPMsg* m = &p->msgs[slot];
    m->hwnd = hwnd; m->msg = msg; m->wparam = wp; m->lparam = lp;
    m->time = wwp_now_ms(p); m->x = p->mouse_x; m->y = p->mouse_y;
    p->msg_tail = (p->msg_tail + 1u) % WWP_MAX_MSGS;
    p->msg_count++;
    return true;
}

static uint32_t create_window_internal(WWPProcess* p, const char* cls_name, const char* title,
                                       uint32_t style, uint32_t ex_style, int32_t x, int32_t y,
                                       int32_t w, int32_t h, uint32_t parent, uint32_t ctrl_id,
                                       uint32_t lparam, bool is_dlg, uint32_t dlgproc) {
    WWPWndClass* wc = find_class(p, cls_name);
    int slot = -1;
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) if (!p->windows[i].used) { slot = i; break; }
    if (slot < 0) return 0;
    WWPWindow* win = &p->windows[slot];
    memset(win, 0, sizeof(*win));
    win->used = true;
    if (slot + 1 > p->max_win_slot) p->max_win_slot = slot + 1;
    win->hwnd = ++p->next_hwnd;
    win->parent = parent;
    win->style = style;
    win->ex_style = ex_style;
    win->ctrl_id = ctrl_id;
    if (x == (int32_t)0x80000000u) x = 0;
    if (y == (int32_t)0x80000000u) y = 0;
    win->x = x; win->y = y; win->w = w > 0 ? w : 640; win->h = h > 0 ? h : 480;
    win->visible = (style & 0x10000000u) != 0;
    win->needs_paint = true;
    win->enabled = (style & 0x08000000u) == 0;
    win->is_dialog = is_dlg;
    win->dlgproc = dlgproc;
    win->lb_cursel = -1;
    win->lb_item_height = 16;
    win->wndproc = wc ? wc->wndproc : WWP_PROC_GENERIC;
    win->ctrl_kind = wc ? wc->ctrl_kind : WWP_CTRL_GENERIC;
    snprintf(win->class_name, sizeof(win->class_name), "%s", cls_name ? cls_name : "");
    snprintf(win->text, sizeof(win->text), "%s", maybe_relabel_wifi_text(title ? title : ""));
    if (!parent && !p->main_hwnd) p->main_hwnd = win->hwnd;

    // Send WH_CBT (HCBT_CREATEWND = 3) so MFC's _AfxCbtFilterHook attaches CWnd/CDialog!
    uint32_t cs_va = wwp_heap_alloc(p, 64, true);
    mem_wr32(p->cpu.mem, cs_va + 0u, lparam);
    mem_wr32(p->cpu.mem, cs_va + 12u, parent);
    mem_wr32(p->cpu.mem, cs_va + 16u, (uint32_t)win->h);
    mem_wr32(p->cpu.mem, cs_va + 20u, (uint32_t)win->w);
    mem_wr32(p->cpu.mem, cs_va + 24u, (uint32_t)win->y);
    mem_wr32(p->cpu.mem, cs_va + 28u, (uint32_t)win->x);
    mem_wr32(p->cpu.mem, cs_va + 32u, style);
    if (p->cbt_hook_proc) {
        uint32_t cbt_va = cs_va + 48u;
        mem_wr32(p->cpu.mem, cbt_va + 0u, cs_va);
        mem_wr32(p->cpu.mem, cbt_va + 4u, 0u);
        uint32_t hook = p->cbt_hook_proc;
        CpuContext* c = &p->cpu;
        uint32_t saved_esp = c->esp;
        push32(c, cbt_va);
        push32(c, win->hwnd);
        push32(c, 3u); // HCBT_CREATEWND
        push32(c, 0xdeadf00eu);
        recomp_dispatch(c, hook);
        c->esp = saved_esp;
    }
    // Re-fetch wndproc because _AfxCbtFilterHook usually subclasses via SetWindowLongA!
    wwp_call_wndproc(p, win->wndproc, win->hwnd, 0x0081u, 0, cs_va);
    wwp_call_wndproc(p, win->wndproc, win->hwnd, 0x0001u, 0, cs_va);
    wwp_heap_free(p, cs_va);
    return win->hwnd;
}

// Format wsprintfA / wvsprintfA safely from guest stack/va_list
static uint32_t format_guest_sprintf(uint8_t* mem, char* out, size_t cap, const char* fmt, uint32_t args_va) {
    size_t pos = 0;
    uint32_t arg_off = 0;
    for (const char* f = fmt; *f && pos + 1 < cap; f++) {
        if (*f != '%') { out[pos++] = *f; continue; }
        f++;
        if (*f == '%') { out[pos++] = '%'; continue; }
        char spec[32]; size_t sp = 0; spec[sp++] = '%';
        while (*f && strchr("-+ #0123456789.*lh", *f) && sp + 2 < sizeof(spec)) spec[sp++] = *f++;
        if (!*f) break;
        char conv = *f;
        spec[sp++] = conv; spec[sp] = '\0';
        uint32_t v = mem_rd32(mem, args_va + arg_off);
        arg_off += 4u;
        int n = 0;
        if (conv == 's') n = snprintf(out + pos, cap - pos, "%s", v ? (const char*)(mem + v) : "(null)");
        else if (conv == 'c') n = snprintf(out + pos, cap - pos, "%c", (int)(v & 0xffu));
        else n = snprintf(out + pos, cap - pos, spec, v);
        if (n > 0) pos += ((size_t)n < cap - pos) ? (size_t)n : (cap - pos - 1);
    }
    out[pos] = '\0';
    return (uint32_t)pos;
}

static void destroy_send_destroy_pass(WWPProcess* p, uint32_t hwnd) {
    WWPWindow* w = find_win(p, hwnd);
    if (!w) return;
    // Authentic Win32 teardown: parent receives WM_DESTROY BEFORE children!
    w->visible = false;
    wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x0002u, 0, 0); // WM_DESTROY
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        if (p->windows[i].used && p->windows[i].parent == hwnd) {
            destroy_send_destroy_pass(p, p->windows[i].hwnd);
        }
    }
}

static void destroy_send_ncdestroy_and_free(WWPProcess* p, uint32_t hwnd) {
    // Authentic Win32 teardown: children receive WM_NCDESTROY before parent!
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        if (p->windows[i].used && p->windows[i].parent == hwnd) {
            destroy_send_ncdestroy_and_free(p, p->windows[i].hwnd);
        }
    }
    WWPWindow* w = find_win(p, hwnd);
    if (!w) return;
    for (int i = 0; i < WWP_MAX_TIMERS; i++) {
        if (p->timers[i].active && !p->timers[i].is_mm_timer && p->timers[i].hwnd == hwnd) {
            p->timers[i].active = false;
        }
    }
    if (p->capture_hwnd == hwnd) p->capture_hwnd = 0;
    if (p->builtin_drag_capture_hwnd == hwnd) p->builtin_drag_capture_hwnd = 0;
    if (p->focus_hwnd == hwnd) {
        p->focus_hwnd = 0;
        if (p->ime_visible) {
            p->ime_visible = false;
            if (p->on_ime_request) p->on_ime_request(p, false, NULL);
        }
    }
    if (p->active_hwnd == hwnd) p->active_hwnd = 0;
    wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x0082u, 0, 0); // WM_NCDESTROY
    w = find_win(p, hwnd);
    if (!w) return;
    free(w->lb_items);
    w->lb_items = NULL;
    w->lb_count = w->lb_cap = 0;
    w->visible = false;
    w->used = false;
    while (p->max_win_slot > 0 && !p->windows[p->max_win_slot - 1].used) {
        p->max_win_slot--;
    }
}

static void destroy_window_recursive(WWPProcess* p, uint32_t hwnd) {
    WWPWindow* root = hwnd ? find_win(p, hwnd) : NULL;
    if (!root) return;
    bool was_dialog = root->is_dialog;
    destroy_send_destroy_pass(p, hwnd);
    destroy_send_ncdestroy_and_free(p, hwnd);
    if (was_dialog) purge_stale_mouse_msgs(p);
    // Repaint backdrop and remaining visible windows so closed popups leave zero leftover artifacts
    for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
        if (p->windows[i].used && p->windows[i].visible) {
            p->windows[i].needs_paint = true;
        }
    }
}

bool wwp_user32_call(WWPProcess* p, const char* name) {
    CpuContext* c = &p->cpu;

    if (!strcmp(name, "wsprintfA")) { // cdecl!
        uint32_t dst = wwp_arg(c, 0), fmt_va = wwp_arg(c, 1);
        uint32_t n = format_guest_sprintf(c->mem, (char*)(c->mem + dst), 1024, (const char*)(c->mem + fmt_va), c->esp + 12u);
        c->eax = n;
        (void)pop32(c);
        return true;
    }
    if (!strcmp(name, "wvsprintfA")) {
        uint32_t dst = wwp_arg(c, 0), fmt_va = wwp_arg(c, 1), va_list = wwp_arg(c, 2);
        uint32_t n = format_guest_sprintf(c->mem, (char*)(c->mem + dst), 1024, (const char*)(c->mem + fmt_va), va_list);
        wwp_ret(c, 3, n);
        return true;
    }
    if (!strcmp(name, "RegisterClassA") || !strcmp(name, "RegisterClassExA")) {
        bool ex = !strcmp(name, "RegisterClassExA");
        uint32_t lp = wwp_arg(c, 0);
        uint32_t style = mem_rd32(c->mem, lp + (ex ? 4u : 0u));
        uint32_t proc = mem_rd32(c->mem, lp + (ex ? 8u : 4u));
        uint32_t nm_va = mem_rd32(c->mem, lp + (ex ? 40u : 36u));
        const char* nm = (nm_va >= 0x10000u) ? (const char*)(c->mem + nm_va) : "#cls";
        WWPWndClass* wc = find_class(p, nm);
        if (!wc) {
            for (int i = 0; i < WWP_MAX_CLASSES; i++) if (!p->classes[i].used) { wc = &p->classes[i]; break; }
        }
        if (wc) {
            wc->used = true;
            snprintf(wc->name, sizeof(wc->name), "%s", nm);
            wc->style = style;
            wc->wndproc = proc;
        }
        wwp_ret(c, 1, 0xc100u);
        return true;
    }
    if (!strcmp(name, "UnregisterClassA")) { wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "GetClassInfoA") || !strcmp(name, "GetClassInfoExA")) {
        uint32_t nm_va = wwp_arg(c, 1), out_va = wwp_arg(c, 2);
        const char* nm = (nm_va >= 0x10000u) ? (const char*)(c->mem + nm_va) : "#32770";
        WWPWndClass* wc = find_class(p, nm);
        if (wc && out_va) {
            bool ex = !strcmp(name, "GetClassInfoExA");
            mem_wr32(c->mem, out_va + (ex ? 4u : 0u), wc->style);
            mem_wr32(c->mem, out_va + (ex ? 8u : 4u), wc->wndproc);
            wwp_ret(c, 3, 1u);
            return true;
        }
        wwp_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "CreateWindowExA")) {
        uint32_t ex = wwp_arg(c, 0), cls_va = wwp_arg(c, 1), title_va = wwp_arg(c, 2), style = wwp_arg(c, 3);
        int32_t x = (int32_t)wwp_arg(c, 4), y = (int32_t)wwp_arg(c, 5), w = (int32_t)wwp_arg(c, 6), h = (int32_t)wwp_arg(c, 7);
        uint32_t parent = wwp_arg(c, 8), menu = wwp_arg(c, 9), lp = wwp_arg(c, 11);
        const char* cls = (cls_va >= 0x10000u) ? (const char*)(c->mem + cls_va) : "#32770";
        const char* title = title_va ? (const char*)(c->mem + title_va) : "";
        uint32_t hwnd = create_window_internal(p, cls, title, style, ex, x, y, w, h, parent, menu, lp, false, 0);
        wwp_ret(c, 12, hwnd);
        return true;
    }
    if (!strcmp(name, "DestroyWindow")) {
        destroy_window_recursive(p, wwp_arg(c, 0));
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "DefWindowProcA")) {
        uint32_t res = def_window_proc(p, wwp_arg(c, 0), wwp_arg(c, 1), wwp_arg(c, 2), wwp_arg(c, 3));
        wwp_ret(c, 4, res);
        return true;
    }
    if (!strcmp(name, "CallWindowProcA")) {
        uint32_t res = wwp_call_wndproc(p, wwp_arg(c, 0), wwp_arg(c, 1), wwp_arg(c, 2), wwp_arg(c, 3), wwp_arg(c, 4));
        wwp_ret(c, 5, res);
        return true;
    }
    if (!strcmp(name, "SendMessageA")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t res = w ? wwp_call_wndproc(p, w->wndproc, w->hwnd, wwp_arg(c, 1), wwp_arg(c, 2), wwp_arg(c, 3)) : 0u;
        wwp_ret(c, 4, res);
        return true;
    }
    if (!strcmp(name, "PostMessageA")) {
        wwp_ret(c, 4, wwp_post_msg(p, wwp_arg(c, 0), wwp_arg(c, 1), wwp_arg(c, 2), wwp_arg(c, 3)) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "PostThreadMessageA")) {
        wwp_ret(c, 4, wwp_post_msg(p, 0, wwp_arg(c, 1), wwp_arg(c, 2), wwp_arg(c, 3)) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "PostQuitMessage")) {
        p->quit_posted = true;
        wwp_post_msg(p, 0, 0x0012u, wwp_arg(c, 0), 0);
        wwp_ret(c, 1, 0u);
        return true;
    }
    if (!strcmp(name, "PeekMessageA") || !strcmp(name, "GetMessageA")) {
        bool is_peek = !strcmp(name, "PeekMessageA");
        uint32_t lp = wwp_arg(c, 0);
        uint32_t filter_hwnd = wwp_arg(c, 1);
        uint32_t filter_min = wwp_arg(c, 2);
        uint32_t filter_max = wwp_arg(c, 3);
        uint32_t remove_flag = is_peek ? wwp_arg(c, 4) : 1u;
        tick_timers_and_paint(p);

        int match_offset = -1;
        uint32_t empty_spins = 0;
        for (;;) {
            for (uint32_t i = 0; i < p->msg_count; i++) {
                WWPMsg* cand = &p->msgs[(p->msg_head + i) % WWP_MAX_MSGS];
                bool hwnd_ok = (filter_hwnd == 0u || cand->hwnd == filter_hwnd);
                if (!hwnd_ok && filter_hwnd != 0u && cand->hwnd != 0u) {
                    uint32_t cur = cand->hwnd;
                    for (int d = 0; d < 16 && cur; d++) {
                        WWPWindow* cw = find_win(p, cur);
                        if (!cw) break;
                        if (cw->parent == filter_hwnd) { hwnd_ok = true; break; }
                        cur = cw->parent;
                    }
                }
                bool range_ok = (filter_min == 0u && filter_max == 0u) ||
                                (cand->msg >= filter_min && cand->msg <= filter_max);
                if (hwnd_ok && range_ok) { match_offset = (int)i; break; }
            }
            if (match_offset >= 0) break;
            if (is_peek) {
                if (empty_spins > 0 || !p->on_idle) break;
                // Pump host/Android input events once; also poll sockets immediately after
                // ppoll() wakeup so incoming LAN packets dispatch on the exact same call
                // without firing WM_TIMERs (which would starve MFC RunModalLoop's idle branch).
                p->on_idle(p);
                wwp_net_poll(p);
                empty_spins++;
                continue;
            }
            // Authentic blocking GetMessageA wait (required by CGameLaunchDlg's 1000ms timer
            // in Deathmatch, Custom, Missions, Training, and LAN): keep pumping on_idle + timers
            // until a real message arrives instead of fabricating a fake WM_QUIT!
            if (p->quit_posted) {
                wwp_post_msg(p, p->main_hwnd, 0x0012u, p->exit_code, 0);
                continue;
            }
            if (p->on_idle) {
                p->on_idle(p);
                tick_timers_and_paint(p);
                empty_spins++;
                if (empty_spins > 100000u) break;
            } else {
                bool has_timer = false;
                for (int i = 0; i < WWP_MAX_TIMERS; i++) {
                    if (p->timers[i].active) { has_timer = true; break; }
                }
                if (!has_timer && ++empty_spins > 64u) break;
                p->time_offset_ms += 16u;
                tick_timers_and_paint(p);
            }
        }
        if (match_offset < 0) {
            if (is_peek) { wwp_ret(c, 5, 0u); return true; }
            wwp_post_msg(p, p->main_hwnd, 0x0012u, 0, 0); // safety quit only when truly idle with no producer
            match_offset = (int)(p->msg_count - 1u);
        }
        uint32_t idx = (p->msg_head + (uint32_t)match_offset) % WWP_MAX_MSGS;
        WWPMsg m = p->msgs[idx];
        if (remove_flag & 1u) {
            if (match_offset == 0) {
                p->msg_head = (p->msg_head + 1u) % WWP_MAX_MSGS;
            } else {
                for (uint32_t i = (uint32_t)match_offset; i + 1u < p->msg_count; i++) {
                    uint32_t dst = (p->msg_head + i) % WWP_MAX_MSGS;
                    uint32_t src = (p->msg_head + i + 1u) % WWP_MAX_MSGS;
                    p->msgs[dst] = p->msgs[src];
                }
                p->msg_tail = (p->msg_tail + WWP_MAX_MSGS - 1u) % WWP_MAX_MSGS;
            }
            p->msg_count--;
        }
        if (lp) {
            mem_wr32(c->mem, lp + 0u, m.hwnd);
            mem_wr32(c->mem, lp + 4u, m.msg);
            mem_wr32(c->mem, lp + 8u, m.wparam);
            mem_wr32(c->mem, lp + 12u, m.lparam);
            mem_wr32(c->mem, lp + 16u, m.time);
            mem_wr32(c->mem, lp + 20u, (uint32_t)m.x);
            mem_wr32(c->mem, lp + 24u, (uint32_t)m.y);
        }
        wwp_ret(c, is_peek ? 5 : 4, (!is_peek && m.msg == 0x0012u) ? 0u : 1u);
        return true;
    }
    if (!strcmp(name, "TranslateMessage")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "DispatchMessageA")) {
        uint32_t lp = wwp_arg(c, 0);
        uint32_t hwnd = mem_rd32(c->mem, lp), msg = mem_rd32(c->mem, lp + 4u);
        uint32_t wp = mem_rd32(c->mem, lp + 8u), lpm = mem_rd32(c->mem, lp + 12u);
        WWPWindow* w = find_win(p, hwnd);
        uint32_t res = w ? wwp_call_wndproc(p, w->wndproc, hwnd, msg, wp, lpm) : 0u;
        wwp_ret(c, 1, res);
        return true;
    }
    if (!strcmp(name, "GetWindowLongA") || !strcmp(name, "SetWindowLongA")) {
        bool set = !strcmp(name, "SetWindowLongA");
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        int32_t idx = (int32_t)wwp_arg(c, 1);
        uint32_t nv = set ? wwp_arg(c, 2) : 0u;
        uint32_t old = 0u;
        if (w) {
            if (idx == -4) { old = w->wndproc; if (set) w->wndproc = nv; }
            else if (idx == -16) { old = w->style; if (set) w->style = nv; }
            else if (idx == -20) { old = w->ex_style; if (set) w->ex_style = nv; }
            else if (idx == -21) { old = w->user_data; if (set) w->user_data = nv; }
            else if (idx == -12) { old = w->ctrl_id; if (set) w->ctrl_id = nv; }
            else if (idx >= 0 && idx < 64) { old = w->extra[idx / 4]; if (set) w->extra[idx / 4] = nv; }
        }
        wwp_ret(c, set ? 3 : 2, old);
        return true;
    }
    if (!strcmp(name, "GetPropA") || !strcmp(name, "SetPropA") || !strcmp(name, "RemovePropA")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t key = wwp_arg(c, 1);
        const char* kstr = (key >= 0x10000u) ? (const char*)(c->mem + key) : NULL;
        if (!strcmp(name, "SetPropA")) {
            uint32_t val = wwp_arg(c, 2);
            if (w) {
                for (uint32_t i = 0; i < w->prop_count; i++) {
                    bool match = kstr ? (!strcasecmp(w->props[i].key_name, kstr)) : (w->props[i].key_atom == key);
                    if (match) { w->props[i].value = val; wwp_ret(c, 3, 1u); return true; }
                }
                if (w->prop_count < WWP_MAX_PROPS) {
                    WWPWndProp* pr = &w->props[w->prop_count++];
                    pr->key_atom = kstr ? 0u : key;
                    snprintf(pr->key_name, sizeof(pr->key_name), "%s", kstr ? kstr : "");
                    pr->value = val;
                }
            }
            wwp_ret(c, 3, 1u);
            return true;
        }
        uint32_t found = 0u;
        if (w) {
            for (uint32_t i = 0; i < w->prop_count; i++) {
                bool match = kstr ? (!strcasecmp(w->props[i].key_name, kstr)) : (w->props[i].key_atom == key);
                if (match) {
                    found = w->props[i].value;
                    if (!strcmp(name, "RemovePropA")) { w->props[i] = w->props[--w->prop_count]; }
                    break;
                }
            }
        }
        wwp_ret(c, 2, found);
        return true;
    }
    if (!strcmp(name, "GetSystemMetrics")) {
        uint32_t idx = wwp_arg(c, 0);
        uint32_t v = 0;
        if (idx == 0u) v = 1280u; // SM_CXSCREEN
        else if (idx == 1u) v = 720u; // SM_CYSCREEN
        else if (idx == 2u || idx == 3u) v = 16u; // scrollbars
        else if (idx == 4u) v = 20u; // caption
        else if (idx == 11u || idx == 12u) v = 32u; // icon
        else if (idx == 13u || idx == 14u) v = 32u; // cursor
        else if (idx == 43u) v = 2u; // mouse buttons
        wwp_ret(c, 1, v);
        return true;
    }
    if (!strcmp(name, "GetSysColor")) { wwp_ret(c, 1, 0x00c0c0c0u); return true; }
    if (!strcmp(name, "GetSysColorBrush")) { wwp_ret(c, 1, 0x80000001u); return true; }
    if (!strcmp(name, "GetDC")) { wwp_ret(c, 1, wwp_gdi_get_window_dc(p, wwp_arg(c, 0))); return true; }
    if (!strcmp(name, "ReleaseDC")) { wwp_gdi_release_dc(p, wwp_arg(c, 1)); wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "BeginPaint")) {
        uint32_t hwnd = wwp_arg(c, 0), ps = wwp_arg(c, 1);
        uint32_t hdc = wwp_gdi_get_window_dc(p, hwnd);
        if (ps) {
            memset(c->mem + ps, 0, 64);
            mem_wr32(c->mem, ps + 0u, hdc);
            mem_wr32(c->mem, ps + 4u, 1u);
            mem_wr32(c->mem, ps + 16u, p->fb_width);
            mem_wr32(c->mem, ps + 20u, p->fb_height);
        }
        wwp_ret(c, 2, hdc);
        return true;
    }
    if (!strcmp(name, "EndPaint")) {
        uint32_t ps = wwp_arg(c, 1);
        if (ps) wwp_gdi_release_dc(p, mem_rd32(c->mem, ps));
        if (p->fb_dirty && !p->in_game_d3d9) wwp_present_framebuffer(p);
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetClientRect") || !strcmp(name, "GetWindowRect")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t r = wwp_arg(c, 1);
        if (r) {
            bool wr = !strcmp(name, "GetWindowRect");
            int32_t x = 0, y = 0;
            if (w && wr) wwp_ui_get_window_origin(p, w->hwnd, &x, &y);
            int32_t ww = w ? w->w : (int32_t)p->fb_width, hh = w ? w->h : (int32_t)p->fb_height;
            mem_wr32(c->mem, r + 0u, (uint32_t)x);
            mem_wr32(c->mem, r + 4u, (uint32_t)y);
            mem_wr32(c->mem, r + 8u, (uint32_t)(x + ww));
            mem_wr32(c->mem, r + 12u, (uint32_t)(y + hh));
        }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "ShowWindow")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        if (w) {
            bool was_vis = w->visible;
            w->visible = (wwp_arg(c, 1) != 0);
            if (w->visible) {
                if (w->is_dialog) p->active_hwnd = w->hwnd;
                mark_window_and_parent_dirty(p, w, false);
            } else if (was_vis) {
                w->btn_pressed = false;
                if (p->active_hwnd == w->hwnd) p->active_hwnd = 0u;
                if (w->is_dialog) purge_stale_mouse_msgs(p);
                mark_window_and_parent_dirty(p, w, true);
            }
        }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "UpdateWindow")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        if (w && w->visible) {
            paint_window_tree(p, w->hwnd);
            if (p->fb_dirty && !p->in_game_d3d9) wwp_present_framebuffer(p);
        }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "InvalidateRect")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        if (w) {
            w->needs_paint = true;
            WWPWindow* par = w->parent ? find_win(p, w->parent) : NULL;
            if (par) par->needs_paint = true;
        }
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "ValidateRect")) {
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "MoveWindow")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        if (w) {
            int32_t nx = (int32_t)wwp_arg(c, 1), ny = (int32_t)wwp_arg(c, 2);
            int32_t nw = (int32_t)wwp_arg(c, 3), nh = (int32_t)wwp_arg(c, 4);
            // MFC CenterWindow() centers popups against 1280x720 desktop metrics while WWP's
            // frontend renders dialogs in 640x480 logical space; keep small popups centered in 640x480!
            if (w->is_dialog && nw > 0 && nw < 580 && nh > 0 && nh < 420 &&
                (nx + nw > 640 || ny + nh > 480)) {
                nx = (640 - nw) / 2;
                ny = (480 - nh) / 2;
            }
            bool moved = (nx != w->x || ny != w->y);
            bool sized = (nw != w->w || nh != w->h);
            w->x = nx; w->y = ny; w->w = nw; w->h = nh;
            if (moved) {
                uint32_t lp = ((uint32_t)(ny & 0xffff) << 16) | (uint32_t)(nx & 0xffff);
                wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x0003u, 0u, lp); // WM_MOVE
            }
            if (sized) {
                uint32_t lp = ((uint32_t)(nh & 0xffff) << 16) | (uint32_t)(nw & 0xffff);
                wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x0005u, 0u, lp); // WM_SIZE
            }
            mark_window_and_parent_dirty(p, w, moved || sized);
        }
        wwp_ret(c, 6, 1u);
        return true;
    }
    if (!strcmp(name, "SetWindowPos")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t flags = wwp_arg(c, 6);
        if (w) {
            int32_t old_x = w->x, old_y = w->y, old_w = w->w, old_h = w->h;
            bool vis_changed = false;
            if (!(flags & 2u)) {
                w->x = (int32_t)wwp_arg(c, 2);
                w->y = (int32_t)wwp_arg(c, 3);
            }
            if (!(flags & 1u)) {
                w->w = (int32_t)wwp_arg(c, 4);
                w->h = (int32_t)wwp_arg(c, 5);
            }
            if (w->is_dialog && w->w > 0 && w->w < 580 && w->h > 0 && w->h < 420 &&
                (w->x + w->w > 640 || w->y + w->h > 480)) {
                w->x = (640 - w->w) / 2;
                w->y = (480 - w->h) / 2;
            }
            bool moved = (w->x != old_x || w->y != old_y);
            bool sized = (w->w != old_w || w->h != old_h);
            if (flags & 0x40u) { if (!w->visible) vis_changed = true; w->visible = true; }
            if (flags & 0x80u) { if (w->visible) vis_changed = true; w->visible = false; }
            if (moved) {
                uint32_t lp = ((uint32_t)(w->y & 0xffff) << 16) | (uint32_t)(w->x & 0xffff);
                wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x0003u, 0u, lp); // WM_MOVE
            }
            if (sized) {
                uint32_t lp = ((uint32_t)(w->h & 0xffff) << 16) | (uint32_t)(w->w & 0xffff);
                wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x0005u, 0u, lp); // WM_SIZE
            }
            if (moved || sized || vis_changed) {
                mark_window_and_parent_dirty(p, w, true);
            }
        }
        wwp_ret(c, 7, 1u);
        return true;
    }
    if (!strcmp(name, "LoadBitmapA")) {
        uint32_t id = wwp_arg(c, 1);
        const char* nm = (id >= 0x10000u) ? (const char*)(c->mem + id) : NULL;
        wwp_ret(c, 2, wwp_load_bitmap_resource(p, nm ? 0u : id, nm));
        return true;
    }
    if (!strcmp(name, "LoadCursorA") || !strcmp(name, "LoadIconA")) { wwp_ret(c, 2, 0x91000001u); return true; }
    if (!strcmp(name, "LoadImageA")) {
        uint32_t nm_va = wwp_arg(c, 1), type = wwp_arg(c, 2), flags = wwp_arg(c, 5);
        if (type == 0u) { // IMAGE_BITMAP
            if ((flags & 0x10u) && nm_va >= 0x10000u) { // LR_LOADFROMFILE
                const char* fn = (const char*)(c->mem + nm_va);
                uint32_t hbm = wwp_load_bmp_file(p, fn);
                wwp_ret(c, 6, hbm);
                return true;
            }
            const char* rn = (nm_va >= 0x10000u) ? (const char*)(c->mem + nm_va) : NULL;
            wwp_ret(c, 6, wwp_load_bitmap_resource(p, rn ? 0u : nm_va, rn));
            return true;
        }
        wwp_ret(c, 6, 0x91000002u);
        return true;
    }
    if (!strcmp(name, "SetCursor")) { wwp_ret(c, 1, 0x91000001u); return true; }
    if (!strcmp(name, "ShowCursor")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "SetWindowsHookExA")) {
        uint32_t id_hook = wwp_arg(c, 0), lpfn = wwp_arg(c, 1);
        if (id_hook == 5u) { // WH_CBT
            p->cbt_hook_proc = lpfn;
            wwp_ret(c, 4, 0x92000005u);
            return true;
        }
        wwp_ret(c, 4, 0x92000001u);
        return true;
    }
    if (!strcmp(name, "UnhookWindowsHookEx")) {
        if (wwp_arg(c, 0) == 0x92000005u) p->cbt_hook_proc = 0u;
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "CallNextHookEx")) { wwp_ret(c, 4, 0u); return true; }
    if (!strcmp(name, "RegisterWindowMessageA")) {
        static uint32_t next_rm = 0xc000u;
        wwp_ret(c, 1, next_rm++);
        return true;
    }
    if (!strcmp(name, "MessageBoxA")) {
        uint32_t txt = wwp_arg(c, 1), cap = wwp_arg(c, 2);
        fprintf(stderr, "[WWP MessageBox] %s: %s\n", cap ? (const char*)(c->mem + cap) : "", txt ? (const char*)(c->mem + txt) : "");
        wwp_ret(c, 4, 1u); // IDOK
        return true;
    }
    if (!strcmp(name, "GetDesktopWindow")) { wwp_ret(c, 0, 0x00000001u); return true; }
    if (!strcmp(name, "GetActiveWindow") || !strcmp(name, "GetForegroundWindow")) {
        uint32_t act = p->active_hwnd;
        WWPWindow* aw = act ? find_win(p, act) : NULL;
        if (!aw || !aw->visible) act = p->main_hwnd;
        wwp_ret(c, 0, act);
        return true;
    }
    if (!strcmp(name, "SetFocus")) {
        uint32_t prev = p->focus_hwnd;
        update_focus_and_ime(p, wwp_arg(c, 0), false);
        wwp_ret(c, 1, prev); return true;
    }
    if (!strcmp(name, "SetActiveWindow") || !strcmp(name, "SetForegroundWindow") || !strcmp(name, "BringWindowToTop")) {
        uint32_t prev = p->active_hwnd ? p->active_hwnd : p->main_hwnd;
        uint32_t target = wwp_arg(c, 0);
        if (target && find_win(p, target)) p->active_hwnd = target;
        wwp_ret(c, 1, !strcmp(name, "SetActiveWindow") ? prev : 1u);
        return true;
    }
    if (!strcmp(name, "GetFocus")) { wwp_ret(c, 0, p->focus_hwnd ? p->focus_hwnd : p->main_hwnd); return true; }
    if (!strcmp(name, "GetCapture")) { wwp_ret(c, 0, p->capture_hwnd); return true; }
    if (!strcmp(name, "SetCapture")) { uint32_t prev = p->capture_hwnd; p->capture_hwnd = wwp_arg(c, 0); p->builtin_drag_capture_hwnd = 0; wwp_ret(c, 1, prev); return true; }
    if (!strcmp(name, "ReleaseCapture")) { p->capture_hwnd = 0; p->builtin_drag_capture_hwnd = 0; wwp_ret(c, 0, 1u); return true; }
    if (!strcmp(name, "GetParent")) { WWPWindow* w = find_win(p, wwp_arg(c, 0)); wwp_ret(c, 1, w ? (w->parent ? w->parent : w->owner) : 0u); return true; }
    if (!strcmp(name, "SetParent")) { WWPWindow* w = find_win(p, wwp_arg(c, 0)); uint32_t pr = w ? w->parent : 0u; if (w) w->parent = wwp_arg(c, 1); wwp_ret(c, 2, pr); return true; }
    if (!strcmp(name, "IsWindow")) { wwp_ret(c, 1, find_win(p, wwp_arg(c, 0)) ? 1u : 0u); return true; }
    if (!strcmp(name, "IsWindowVisible")) { WWPWindow* w = find_win(p, wwp_arg(c, 0)); wwp_ret(c, 1, (w && w->visible) ? 1u : 0u); return true; }
    if (!strcmp(name, "IsWindowEnabled")) { WWPWindow* w = find_win(p, wwp_arg(c, 0)); wwp_ret(c, 1, (w && w->enabled) ? 1u : 0u); return true; }
    if (!strcmp(name, "EnableWindow")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t en = wwp_arg(c, 1);
        uint32_t prev_disabled = 0u;
        if (w) {
            prev_disabled = w->enabled ? 0u : 1u;
            bool changed = (w->enabled != (en != 0));
            w->enabled = (en != 0);
            if (changed) {
                wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x000au, en ? 1u : 0u, 0u); // WM_ENABLE
                mark_window_and_parent_dirty(p, w, false);
            }
        }
        wwp_ret(c, 2, prev_disabled);
        return true;
    }
    if (!strcmp(name, "IsIconic")) { wwp_ret(c, 1, 0u); return true; }
    if (!strcmp(name, "IsChild")) {
        uint32_t par = wwp_arg(c, 0), cur = wwp_arg(c, 1);
        uint32_t ok = 0u;
        for (int depth = 0; depth < 16 && cur; depth++) {
            WWPWindow* w = find_win(p, cur);
            if (!w) break;
            if (w->parent == par) { ok = 1u; break; }
            cur = w->parent;
        }
        wwp_ret(c, 2, ok);
        return true;
    }
    if (!strcmp(name, "GetDlgCtrlID")) { WWPWindow* w = find_win(p, wwp_arg(c, 0)); wwp_ret(c, 1, w ? w->ctrl_id : 0u); return true; }
    if (!strcmp(name, "GetDlgItem")) {
        uint32_t par = wwp_arg(c, 0), id = wwp_arg(c, 1), res = 0u;
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) { res = p->windows[i].hwnd; break; }
        }
        wwp_ret(c, 2, res);
        return true;
    }
    if (!strcmp(name, "GetWindowTextA")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t buf = wwp_arg(c, 1), mx = wwp_arg(c, 2);
        uint32_t len = 0u;
        if (w && buf && mx > 0) {
            ((char*)(c->mem + buf))[0] = '\0';
            len = wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x000du, mx, buf); // WM_GETTEXT
            if (len == 0u && w->text[0] != '\0') {
                snprintf((char*)(c->mem + buf), mx, "%s", w->text);
                len = (uint32_t)strlen((const char*)(c->mem + buf));
            }
        }
        wwp_ret(c, 3, len);
        return true;
    }
    if (!strcmp(name, "GetWindowTextLengthA")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t len = 0u;
        if (w) {
            len = wwp_call_wndproc(p, w->wndproc, w->hwnd, 0x000eu, 0u, 0u); // WM_GETTEXTLENGTH
            if (len == 0u && w->text[0] != '\0') len = (uint32_t)strlen(w->text);
        }
        wwp_ret(c, 1, len);
        return true;
    }
    if (!strcmp(name, "SetWindowTextA")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        send_set_window_text(p, w, wwp_arg(c, 1));
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GetClassNameA")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0)); uint32_t buf = wwp_arg(c, 1), mx = wwp_arg(c, 2);
        if (w && buf && mx > 0) { snprintf((char*)(c->mem + buf), mx, "%s", w->class_name); wwp_ret(c, 3, (uint32_t)strlen((const char*)(c->mem + buf))); return true; }
        wwp_ret(c, 3, 0u);
        return true;
    }
    if (!strcmp(name, "GetWindowThreadProcessId")) {
        uint32_t pid_va = wwp_arg(c, 1);
        if (pid_va) mem_wr32(c->mem, pid_va, 0x1000u);
        wwp_ret(c, 2, 0x1004u);
        return true;
    }
    if (!strcmp(name, "GetCursorPos")) {
        uint32_t pt = wwp_arg(c, 0);
        if (pt) { mem_wr32(c->mem, pt, (uint32_t)p->mouse_x); mem_wr32(c->mem, pt + 4u, (uint32_t)p->mouse_y); }
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "SetCursorPos")) { p->mouse_x = (int32_t)wwp_arg(c, 0); p->mouse_y = (int32_t)wwp_arg(c, 1); wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "GetKeyState") || !strcmp(name, "GetAsyncKeyState")) {
        uint32_t vk = wwp_arg(c, 0) & 0xffu;
        wwp_ret(c, 1, (p->key_state[vk] & 0x80u) ? 0x8000u : 0u);
        return true;
    }
    if (!strcmp(name, "GetKeyboardState")) {
        uint32_t dst = wwp_arg(c, 0);
        if (dst) memcpy(c->mem + dst, p->key_state, 256);
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "SetKeyboardState")) {
        uint32_t src = wwp_arg(c, 0);
        if (src) memcpy(p->key_state, c->mem + src, 256);
        wwp_ret(c, 1, 1u);
        return true;
    }
    if (!strcmp(name, "GetKeyboardLayout")) { wwp_ret(c, 1, 0x04090409u); return true; }
    if (!strcmp(name, "MapVirtualKeyA")) { wwp_ret(c, 2, wwp_arg(c, 0)); return true; }
    if (!strcmp(name, "VkKeyScanA")) { wwp_ret(c, 1, wwp_arg(c, 0) & 0xffu); return true; }
    if (!strcmp(name, "ClientToScreen") || !strcmp(name, "ScreenToClient")) {
        uint32_t hwnd = wwp_arg(c, 0), pt = wwp_arg(c, 1);
        if (pt) {
            int32_t ox = 0, oy = 0;
            wwp_ui_get_window_origin(p, hwnd, &ox, &oy);
            int32_t px = (int32_t)mem_rd32(c->mem, pt);
            int32_t py = (int32_t)mem_rd32(c->mem, pt + 4u);
            if (!strcmp(name, "ClientToScreen")) { px += ox; py += oy; }
            else { px -= ox; py -= oy; }
            mem_wr32(c->mem, pt, (uint32_t)px);
            mem_wr32(c->mem, pt + 4u, (uint32_t)py);
        }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "SetTimer")) {
        uint32_t hwnd = wwp_arg(c, 0), id = wwp_arg(c, 1), elapse = wwp_arg(c, 2), cb = wwp_arg(c, 3);
        if (!id) id = 1u;
        int slot = -1;
        for (int i = 0; i < WWP_MAX_TIMERS; i++) {
            if (p->timers[i].active && p->timers[i].hwnd == hwnd && p->timers[i].id == id) { slot = i; break; }
            if (!p->timers[i].active && slot < 0) slot = i;
        }
        if (slot >= 0) {
            p->timers[slot].active = true;
            p->timers[slot].hwnd = hwnd;
            p->timers[slot].id = id;
            p->timers[slot].period_ms = elapse ? elapse : 16u;
            p->timers[slot].next_fire_ms = wwp_now_ms(p) + p->timers[slot].period_ms;
            p->timers[slot].callback = cb;
        }
        wwp_ret(c, 4, id);
        return true;
    }
    if (!strcmp(name, "KillTimer")) {
        uint32_t hwnd = wwp_arg(c, 0), id = wwp_arg(c, 1);
        for (int i = 0; i < WWP_MAX_TIMERS; i++) {
            if (p->timers[i].active && p->timers[i].hwnd == hwnd && p->timers[i].id == id) {
                p->timers[i].active = false;
            }
        }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "EnumDisplaySettingsA")) {
        uint32_t idx = wwp_arg(c, 1), dm = wwp_arg(c, 2);
        static const uint32_t modes[][2] = {{640, 480}, {800, 600}, {1024, 576}, {1024, 768}, {1280, 720}};
        uint32_t nmodes = (uint32_t)(sizeof(modes) / sizeof(modes[0]));
        if (idx == 0xffffffffu || idx == 0xfffffffeu) idx = 1u;
        if (idx >= nmodes) { wwp_ret(c, 3, 0u); return true; }
        if (dm) {
            mem_wr16(c->mem, dm + 36u, 156u); // dmSize
            mem_wr32(c->mem, dm + 40u, 0x001c0000u);
            mem_wr32(c->mem, dm + 104u, 32u); // dmBitsPerPel
            mem_wr32(c->mem, dm + 108u, modes[idx][0]);
            mem_wr32(c->mem, dm + 112u, modes[idx][1]);
            mem_wr32(c->mem, dm + 120u, 60u);
        }
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "ChangeDisplaySettingsA")) { wwp_ret(c, 2, 0u); return true; } // DISP_CHANGE_SUCCESSFUL
    if (!strcmp(name, "FindWindowA")) { wwp_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "FindWindowExA")) { wwp_ret(c, 4, 0u); return true; }
    if (!strcmp(name, "OpenInputDesktop")) { wwp_ret(c, 3, 0x93000001u); return true; }
    if (!strcmp(name, "CloseDesktop")) { wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "SystemParametersInfoA")) { wwp_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "CharUpperA")) {
        uint32_t s = wwp_arg(c, 0);
        if (s < 0x10000u) { wwp_ret(c, 1, (uint32_t)toupper((int)(s & 0xffu))); return true; }
        for (char* q = (char*)(c->mem + s); *q; q++) *q = (char)toupper((unsigned char)*q);
        wwp_ret(c, 1, s);
        return true;
    }
    if (!strcmp(name, "AdjustWindowRect") || !strcmp(name, "AdjustWindowRectEx")) {
        wwp_ret(c, !strcmp(name, "AdjustWindowRect") ? 3 : 4, 1u); return true;
    }
    if (!strcmp(name, "SetRect")) {
        uint32_t r = wwp_arg(c, 0);
        if (r) { mem_wr32(c->mem, r, wwp_arg(c, 1)); mem_wr32(c->mem, r + 4, wwp_arg(c, 2)); mem_wr32(c->mem, r + 8, wwp_arg(c, 3)); mem_wr32(c->mem, r + 12, wwp_arg(c, 4)); }
        wwp_ret(c, 5, 1u); return true;
    }
    if (!strcmp(name, "CopyRect")) { memcpy(c->mem + wwp_arg(c, 0), c->mem + wwp_arg(c, 1), 16); wwp_ret(c, 2, 1u); return true; }
    if (!strcmp(name, "SetRectEmpty")) { memset(c->mem + wwp_arg(c, 0), 0, 16); wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "EqualRect")) { wwp_ret(c, 2, memcmp(c->mem + wwp_arg(c, 0), c->mem + wwp_arg(c, 1), 16) == 0 ? 1u : 0u); return true; }
    if (!strcmp(name, "PtInRect")) {
        uint32_t r = wwp_arg(c, 0); int32_t x = (int32_t)wwp_arg(c, 1), y = (int32_t)wwp_arg(c, 2);
        int32_t l = (int32_t)mem_rd32(c->mem, r), t = (int32_t)mem_rd32(c->mem, r + 4), ri = (int32_t)mem_rd32(c->mem, r + 8), b = (int32_t)mem_rd32(c->mem, r + 12);
        wwp_ret(c, 3, (x >= l && x < ri && y >= t && y < b) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "OffsetRect")) {
        uint32_t r = wwp_arg(c, 0); int32_t dx = (int32_t)wwp_arg(c, 1), dy = (int32_t)wwp_arg(c, 2);
        mem_wr32(c->mem, r, (uint32_t)((int32_t)mem_rd32(c->mem, r) + dx));
        mem_wr32(c->mem, r + 4, (uint32_t)((int32_t)mem_rd32(c->mem, r + 4) + dy));
        mem_wr32(c->mem, r + 8, (uint32_t)((int32_t)mem_rd32(c->mem, r + 8) + dx));
        mem_wr32(c->mem, r + 12, (uint32_t)((int32_t)mem_rd32(c->mem, r + 12) + dy));
        wwp_ret(c, 3, 1u); return true;
    }
    if (!strcmp(name, "InflateRect")) {
        uint32_t r = wwp_arg(c, 0); int32_t dx = (int32_t)wwp_arg(c, 1), dy = (int32_t)wwp_arg(c, 2);
        mem_wr32(c->mem, r, (uint32_t)((int32_t)mem_rd32(c->mem, r) - dx));
        mem_wr32(c->mem, r + 4, (uint32_t)((int32_t)mem_rd32(c->mem, r + 4) - dy));
        mem_wr32(c->mem, r + 8, (uint32_t)((int32_t)mem_rd32(c->mem, r + 8) + dx));
        mem_wr32(c->mem, r + 12, (uint32_t)((int32_t)mem_rd32(c->mem, r + 12) + dy));
        wwp_ret(c, 3, 1u); return true;
    }
    if (!strcmp(name, "GetTopWindow")) {
        uint32_t par = wwp_arg(c, 0), found = 0u;
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par) { found = p->windows[i].hwnd; break; }
        }
        wwp_ret(c, 1, found);
        return true;
    }
    if (!strcmp(name, "GetWindow")) {
        uint32_t hwnd = wwp_arg(c, 0), cmd = wwp_arg(c, 1), found = 0u;
        WWPWindow* w = find_win(p, hwnd);
        if (w) {
            if (cmd == 5u) { // GW_CHILD
                for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                    if (p->windows[i].used && p->windows[i].parent == hwnd) { found = p->windows[i].hwnd; break; }
                }
            } else if (cmd == 4u) { // GW_OWNER
                found = w->parent;
            } else if (cmd == 0u || cmd == 1u) { // GW_HWNDFIRST / GW_HWNDLAST
                for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                    if (p->windows[i].used && p->windows[i].parent == w->parent) {
                        found = p->windows[i].hwnd;
                        if (cmd == 0u) break;
                    }
                }
            } else if (cmd == 2u) { // GW_HWNDNEXT
                bool seen = false;
                for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                    if (!p->windows[i].used || p->windows[i].parent != w->parent) continue;
                    if (seen) { found = p->windows[i].hwnd; break; }
                    if (p->windows[i].hwnd == hwnd) seen = true;
                }
            } else if (cmd == 3u) { // GW_HWNDPREV
                uint32_t prev = 0u;
                for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
                    if (!p->windows[i].used || p->windows[i].parent != w->parent) continue;
                    if (p->windows[i].hwnd == hwnd) { found = prev; break; }
                    prev = p->windows[i].hwnd;
                }
            }
        }
        wwp_ret(c, 2, found);
        return true;
    }
    if (!strcmp(name, "GetLastActivePopup")) {
        uint32_t root = wwp_arg(c, 0);
        uint32_t best = root;
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            WWPWindow* w = &p->windows[i];
            if (w->used && w->visible && w->is_dialog && w->hwnd > best &&
                (w->parent == root || w->owner == root)) {
                best = w->hwnd;
            }
        }
        wwp_ret(c, 1, best);
        return true;
    }
    if (!strcmp(name, "GetMenu") || !strcmp(name, "GetSubMenu")) {
        wwp_ret(c, !strcmp(name, "GetSubMenu") ? 2 : 1, 0u); return true;
    }
    if (!strcmp(name, "GetMenuItemCount") || !strcmp(name, "GetMenuItemID") || !strcmp(name, "GetMenuState")) {
        wwp_ret(c, !strcmp(name, "GetMenuItemCount") ? 1 : (!strcmp(name, "GetMenuItemID") ? 2 : 3), 0u); return true;
    }
    if (!strcmp(name, "GetMenuCheckMarkDimensions")) { wwp_ret(c, 0, 0x000d000du); return true; }
    if (!strcmp(name, "DestroyMenu") || !strcmp(name, "DestroyIcon") || !strcmp(name, "ClipCursor") || !strcmp(name, "LockWindowUpdate")) {
        wwp_ret(c, 1, 1u); return true;
    }
    if (!strcmp(name, "GetQueueStatus")) { wwp_ret(c, 1, p->msg_count ? 0x00ffu : 0u); return true; }
    if (!strcmp(name, "GetMessageTime")) { wwp_ret(c, 0, wwp_now_ms(p)); return true; }
    if (!strcmp(name, "GetMessagePos")) { wwp_ret(c, 0, ((uint32_t)(p->mouse_y & 0xffff) << 16) | (uint32_t)(p->mouse_x & 0xffff)); return true; }
    if (!strcmp(name, "DrawTextA") || !strcmp(name, "DrawTextExA")) { wwp_ret(c, !strcmp(name, "DrawTextA") ? 5 : 6, 14u); return true; }
    if (!strcmp(name, "MessageBeep")) { wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "GetWindowPlacement")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t lp = wwp_arg(c, 1);
        if (w && lp) {
            mem_wr32(c->mem, lp + 0u, 44u);
            mem_wr32(c->mem, lp + 4u, 0u);
            mem_wr32(c->mem, lp + 8u, w->visible ? 1u : 0u); // SW_SHOWNORMAL / SW_HIDE
            mem_wr32(c->mem, lp + 12u, 0xffffffffu);
            mem_wr32(c->mem, lp + 16u, 0xffffffffu);
            mem_wr32(c->mem, lp + 20u, 0xffffffffu);
            mem_wr32(c->mem, lp + 24u, 0xffffffffu);
            mem_wr32(c->mem, lp + 28u, (uint32_t)w->x);
            mem_wr32(c->mem, lp + 32u, (uint32_t)w->y);
            mem_wr32(c->mem, lp + 36u, (uint32_t)(w->x + w->w));
            mem_wr32(c->mem, lp + 40u, (uint32_t)(w->y + w->h));
        }
        wwp_ret(c, 2, w ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "SetWindowPlacement")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t lp = wwp_arg(c, 1);
        if (w && lp) {
            int32_t l = (int32_t)mem_rd32(c->mem, lp + 28u);
            int32_t t = (int32_t)mem_rd32(c->mem, lp + 32u);
            int32_t r = (int32_t)mem_rd32(c->mem, lp + 36u);
            int32_t b = (int32_t)mem_rd32(c->mem, lp + 40u);
            if (r > l && b > t) { w->x = l; w->y = t; w->w = r - l; w->h = b - t; }
            w->needs_paint = true;
        }
        wwp_ret(c, 2, w ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "FlashWindow")) { wwp_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "RegisterClipboardFormatA")) {
        static uint32_t next_cf = 0xc200u;
        wwp_ret(c, 1, next_cf++);
        return true;
    }
    if (!strcmp(name, "OpenClipboard") || !strcmp(name, "CloseClipboard") || !strcmp(name, "EmptyClipboard") ||
        !strcmp(name, "IsClipboardFormatAvailable") || !strcmp(name, "GetClipboardData")) {
        wwp_ret(c, (!strcmp(name, "CloseClipboard") || !strcmp(name, "EmptyClipboard")) ? 0 : 1, 0u);
        return true;
    }
    if (!strcmp(name, "SetClipboardData")) { wwp_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "GetClassLongA")) { wwp_ret(c, 2, 0u); return true; }
    if (!strcmp(name, "CheckMenuItem") || !strcmp(name, "EnableMenuItem")) { wwp_ret(c, 3, 0u); return true; }
    if (!strcmp(name, "ModifyMenuA") || !strcmp(name, "SetMenuItemBitmaps")) { wwp_ret(c, 5, 1u); return true; }
    if (!strcmp(name, "CreateIconIndirect")) { wwp_ret(c, 1, 0x91000003u); return true; }
    if (!strcmp(name, "IntersectRect")) {
        uint32_t d = wwp_arg(c, 0), a = wwp_arg(c, 1), b = wwp_arg(c, 2);
        int32_t l = (int32_t)mem_rd32(c->mem, a), t = (int32_t)mem_rd32(c->mem, a + 4);
        int32_t r = (int32_t)mem_rd32(c->mem, a + 8), bt = (int32_t)mem_rd32(c->mem, a + 12);
        int32_t l2 = (int32_t)mem_rd32(c->mem, b), t2 = (int32_t)mem_rd32(c->mem, b + 4);
        int32_t r2 = (int32_t)mem_rd32(c->mem, b + 8), bt2 = (int32_t)mem_rd32(c->mem, b + 12);
        if (l2 > l) l = l2;
        if (t2 > t) t = t2;
        if (r2 < r) r = r2;
        if (bt2 < bt) bt = bt2;
        if (l < r && t < bt) {
            mem_wr32(c->mem, d, (uint32_t)l); mem_wr32(c->mem, d + 4, (uint32_t)t);
            mem_wr32(c->mem, d + 8, (uint32_t)r); mem_wr32(c->mem, d + 12, (uint32_t)bt);
            wwp_ret(c, 3, 1u);
        } else {
            memset(c->mem + d, 0, 16);
            wwp_ret(c, 3, 0u);
        }
        return true;
    }
    if (!strcmp(name, "SubtractRect")) {
        uint32_t d = wwp_arg(c, 0), a = wwp_arg(c, 1), b = wwp_arg(c, 2);
        int32_t l1 = (int32_t)mem_rd32(c->mem, a), t1 = (int32_t)mem_rd32(c->mem, a + 4);
        int32_t r1 = (int32_t)mem_rd32(c->mem, a + 8), b1 = (int32_t)mem_rd32(c->mem, a + 12);
        int32_t l2 = (int32_t)mem_rd32(c->mem, b), t2 = (int32_t)mem_rd32(c->mem, b + 4);
        int32_t r2 = (int32_t)mem_rd32(c->mem, b + 8), b2 = (int32_t)mem_rd32(c->mem, b + 12);
        if (l2 <= l1 && r2 >= r1) {
            if (t2 <= t1 && b2 > t1) t1 = b2;
            else if (b2 >= b1 && t2 < b1) b1 = t2;
        }
        if (t2 <= t1 && b2 >= b1) {
            if (l2 <= l1 && r2 > l1) l1 = r2;
            else if (r2 >= r1 && l2 < r1) r1 = l2;
        }
        if (l1 < r1 && t1 < b1) {
            mem_wr32(c->mem, d, (uint32_t)l1); mem_wr32(c->mem, d + 4, (uint32_t)t1);
            mem_wr32(c->mem, d + 8, (uint32_t)r1); mem_wr32(c->mem, d + 12, (uint32_t)b1);
            wwp_ret(c, 3, 1u);
        } else {
            memset(c->mem + d, 0, 16);
            wwp_ret(c, 3, 0u);
        }
        return true;
    }
    if (!strcmp(name, "MapWindowPoints")) {
        uint32_t hfrom = wwp_arg(c, 0), hto = wwp_arg(c, 1), pts = wwp_arg(c, 2), cnt = wwp_arg(c, 3);
        int32_t fx = 0, fy = 0, tx = 0, ty = 0;
        if (hfrom) wwp_ui_get_window_origin(p, hfrom, &fx, &fy);
        if (hto) wwp_ui_get_window_origin(p, hto, &tx, &ty);
        int32_t dx = fx - tx, dy = fy - ty;
        for (uint32_t i = 0; i < cnt && pts; i++) {
            int32_t x = (int32_t)mem_rd32(c->mem, pts + i * 8u) + dx;
            int32_t y = (int32_t)mem_rd32(c->mem, pts + i * 8u + 4u) + dy;
            mem_wr32(c->mem, pts + i * 8u, (uint32_t)x);
            mem_wr32(c->mem, pts + i * 8u + 4u, (uint32_t)y);
        }
        wwp_ret(c, 4, ((uint32_t)(dy & 0xffff) << 16) | (uint32_t)(dx & 0xffff));
        return true;
    }
    if (!strcmp(name, "WindowFromPoint")) {
        int32_t x = (int32_t)wwp_arg(c, 0), y = (int32_t)wwp_arg(c, 1);
        uint32_t found = hit_test_window_at(p, x, y, false);
        wwp_ret(c, 2, found);
        return true;
    }
    if (!strcmp(name, "ChildWindowFromPointEx")) {
        uint32_t par = wwp_arg(c, 0);
        int32_t x = (int32_t)wwp_arg(c, 1), y = (int32_t)wwp_arg(c, 2);
        uint32_t flags = wwp_arg(c, 3);
        uint32_t found = par;
        for (int i = WWP_MAX_WINDOWS - 1; i >= 0; i--) {
            WWPWindow* w = &p->windows[i];
            if (!w->used || w->parent != par) continue;
            if ((flags & 1u) && !w->visible) continue;
            if ((flags & 2u) && !w->enabled) continue;
            if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h) { found = w->hwnd; break; }
        }
        wwp_ret(c, 4, found);
        return true;
    }
    if (!strcmp(name, "MapDialogRect")) {
        uint32_t r = wwp_arg(c, 1);
        if (r) {
            int32_t l = (int32_t)mem_rd32(c->mem, r + 0u);
            int32_t t = (int32_t)mem_rd32(c->mem, r + 4u);
            int32_t ri = (int32_t)mem_rd32(c->mem, r + 8u);
            int32_t b = (int32_t)mem_rd32(c->mem, r + 12u);
            mem_wr32(c->mem, r + 0u, (uint32_t)((l * 6 + (l >= 0 ? 2 : -2)) / 4));
            mem_wr32(c->mem, r + 4u, (uint32_t)((t * 13 + (t >= 0 ? 4 : -4)) / 8));
            mem_wr32(c->mem, r + 8u, (uint32_t)((ri * 6 + (ri >= 0 ? 2 : -2)) / 4));
            mem_wr32(c->mem, r + 12u, (uint32_t)((b * 13 + (b >= 0 ? 4 : -4)) / 8));
        }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "IsDialogMessageA")) {
        uint32_t hdlg = wwp_arg(c, 0), lpmsg = wwp_arg(c, 1);
        WWPWindow* dw = find_win(p, hdlg);
        if (dw && dw->visible && lpmsg) {
            uint32_t m_msg = mem_rd32(c->mem, lpmsg + 4u);
            uint32_t m_wp = mem_rd32(c->mem, lpmsg + 8u);
            if (m_msg == 0x0100u && m_wp == 0x1bu) { // WM_KEYDOWN(VK_ESCAPE)
                wwp_call_wndproc(p, dw->wndproc, hdlg, 0x0111u, 2u, 0u); // IDCANCEL
                wwp_ret(c, 2, 1u);
                return true;
            }
            if (m_msg == 0x0100u && m_wp == 0x0du) { // WM_KEYDOWN(VK_RETURN) -> WM_COMMAND(IDOK=1)
                WWPWindow* fw = p->focus_hwnd ? find_win(p, p->focus_hwnd) : NULL;
                if (!fw || fw->ctrl_kind != WWP_CTRL_EDIT) {
                    wwp_call_wndproc(p, dw->wndproc, hdlg, 0x0111u, 1u, 0u);
                    wwp_ret(c, 2, 1u);
                    return true;
                }
            }
        }
        wwp_ret(c, 2, 0u);
        return true;
    }
    if (!strcmp(name, "GetNextDlgTabItem")) { wwp_ret(c, 3, wwp_arg(c, 1)); return true; }
    if (!strcmp(name, "SendDlgItemMessageA")) {
        uint32_t par = wwp_arg(c, 0), id = wwp_arg(c, 1), msg = wwp_arg(c, 2), wp = wwp_arg(c, 3), lp = wwp_arg(c, 4);
        uint32_t res = 0u;
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) {
                res = wwp_call_wndproc(p, p->windows[i].wndproc, p->windows[i].hwnd, msg, wp, lp);
                break;
            }
        }
        wwp_ret(c, 5, res);
        return true;
    }
    if (!strcmp(name, "IsDlgButtonChecked")) {
        uint32_t par = wwp_arg(c, 0), id = wwp_arg(c, 1), res = 0u;
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) {
                res = p->windows[i].btn_check_state;
                break;
            }
        }
        wwp_ret(c, 2, res);
        return true;
    }
    if (!strcmp(name, "GetDlgItemTextA")) {
        uint32_t par = wwp_arg(c, 0), id = wwp_arg(c, 1), dst = wwp_arg(c, 2), mx = wwp_arg(c, 3);
        uint32_t len = 0u;
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            WWPWindow* ch = &p->windows[i];
            if (ch->used && ch->parent == par && ch->ctrl_id == id) {
                if (dst && mx > 0) {
                    ((char*)(c->mem + dst))[0] = '\0';
                    len = wwp_call_wndproc(p, ch->wndproc, ch->hwnd, 0x000du, mx, dst);
                    if (len == 0u && ch->text[0] != '\0') {
                        snprintf((char*)(c->mem + dst), mx, "%s", ch->text);
                        len = (uint32_t)strlen((const char*)(c->mem + dst));
                    }
                }
                break;
            }
        }
        wwp_ret(c, 4, len);
        return true;
    }
    if (!strcmp(name, "SetDlgItemTextA")) {
        uint32_t par = wwp_arg(c, 0), id = wwp_arg(c, 1), src = wwp_arg(c, 2);
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) {
                send_set_window_text(p, &p->windows[i], src);
                break;
            }
        }
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "GetDlgItemInt")) {
        uint32_t par = wwp_arg(c, 0), id = wwp_arg(c, 1), ok_va = wwp_arg(c, 2);
        int val = 0; bool ok = false;
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == par && p->windows[i].ctrl_id == id) {
                val = atoi(p->windows[i].text); ok = true; break;
            }
        }
        if (ok_va) mem_wr32(c->mem, ok_va, ok ? 1u : 0u);
        wwp_ret(c, 4, (uint32_t)val);
        return true;
    }
    if (!strcmp(name, "EndDialog")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        if (w) { w->dialog_ended = true; w->dialog_result = (int32_t)wwp_arg(c, 1); }
        purge_stale_mouse_msgs(p);
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "GrayStringA")) { wwp_ret(c, 9, 1u); return true; }
    if (!strcmp(name, "TabbedTextOutA")) { wwp_ret(c, 8, 0x000e0040u); return true; }
    if (!strcmp(name, "WinHelpA")) { wwp_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "mouse_event")) { wwp_ret(c, 5, 0u); return true; }
    if (!strcmp(name, "SetProcessDPIAware")) { wwp_ret(c, 0, 1u); return true; }
    if (!strcmp(name, "AllowSetForegroundWindow")) { wwp_ret(c, 1, 1u); return true; }
    if (!strcmp(name, "SetLayeredWindowAttributes")) { wwp_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "NotifyWinEvent")) { wwp_ret(c, 4, 0u); return true; }
    if (!strcmp(name, "GetMonitorInfoA")) {
        uint32_t lpmi = wwp_arg(c, 1);
        if (lpmi) {
            // MONITORINFO: cbSize(0), rcMonitor(4..16), rcWork(20..32), dwFlags(36)
            mem_wr32(c->mem, lpmi + 4u, 0u);
            mem_wr32(c->mem, lpmi + 8u, 0u);
            mem_wr32(c->mem, lpmi + 12u, 1280u);
            mem_wr32(c->mem, lpmi + 16u, 720u);
            mem_wr32(c->mem, lpmi + 20u, 0u);
            mem_wr32(c->mem, lpmi + 24u, 0u);
            mem_wr32(c->mem, lpmi + 28u, 1280u);
            mem_wr32(c->mem, lpmi + 32u, 720u);
            mem_wr32(c->mem, lpmi + 36u, 1u); // MONITORINFOF_PRIMARY
        }
        wwp_ret(c, 2, 1u);
        return true;
    }
    if (!strcmp(name, "SetScrollInfo")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t lpsi = wwp_arg(c, 2), redraw = wwp_arg(c, 3);
        if (w && lpsi) {
            uint32_t mask = mem_rd32(c->mem, lpsi + 4u);
            if (mask & 1u) { w->sb_min = (int32_t)mem_rd32(c->mem, lpsi + 8u); w->sb_max = (int32_t)mem_rd32(c->mem, lpsi + 12u); }
            if (mask & 2u) w->sb_page = (int32_t)mem_rd32(c->mem, lpsi + 16u);
            if (mask & 4u) w->sb_pos = (int32_t)mem_rd32(c->mem, lpsi + 20u);
            if (redraw) w->needs_paint = true;
        }
        wwp_ret(c, 4, w ? (uint32_t)w->sb_pos : 0u);
        return true;
    }
    if (!strcmp(name, "GetScrollInfo")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t lpsi = wwp_arg(c, 2);
        if (w && lpsi) {
            mem_wr32(c->mem, lpsi + 8u, (uint32_t)w->sb_min);
            mem_wr32(c->mem, lpsi + 12u, (uint32_t)w->sb_max);
            mem_wr32(c->mem, lpsi + 16u, (uint32_t)w->sb_page);
            mem_wr32(c->mem, lpsi + 20u, (uint32_t)w->sb_pos);
            mem_wr32(c->mem, lpsi + 24u, (uint32_t)w->sb_pos);
        }
        wwp_ret(c, 3, w ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "SetScrollPos")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        int32_t old = w ? w->sb_pos : 0;
        if (w) { w->sb_pos = (int32_t)wwp_arg(c, 2); if (wwp_arg(c, 3)) w->needs_paint = true; }
        wwp_ret(c, 4, (uint32_t)old);
        return true;
    }
    if (!strcmp(name, "GetScrollPos")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        wwp_ret(c, 2, w ? (uint32_t)w->sb_pos : 0u);
        return true;
    }
    if (!strcmp(name, "SetScrollRange")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        if (w) { w->sb_min = (int32_t)wwp_arg(c, 2); w->sb_max = (int32_t)wwp_arg(c, 3); if (wwp_arg(c, 4)) w->needs_paint = true; }
        wwp_ret(c, 5, 1u);
        return true;
    }
    if (!strcmp(name, "GetScrollRange")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t pmin = wwp_arg(c, 2), pmax = wwp_arg(c, 3);
        if (w) {
            if (pmin) mem_wr32(c->mem, pmin, (uint32_t)w->sb_min);
            if (pmax) mem_wr32(c->mem, pmax, (uint32_t)w->sb_max);
        }
        wwp_ret(c, 4, w ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "CreateDialogParamA") || !strcmp(name, "CreateDialogIndirectParamA") || !strcmp(name, "DialogBoxParamA")) {
        bool indirect = !strcmp(name, "CreateDialogIndirectParamA");
        bool modal = !strcmp(name, "DialogBoxParamA");
        uint32_t tmpl_arg = wwp_arg(c, 1), parent = wwp_arg(c, 2), dlgproc = wwp_arg(c, 3), init_lp = wwp_arg(c, 4);
        uint32_t tmpl_va = 0, tmpl_sz = 0;
        if (indirect) {
            tmpl_va = tmpl_arg;
            tmpl_sz = 65536u;
        } else {
            const char* rn = (tmpl_arg >= 0x10000u) ? (const char*)(c->mem + tmpl_arg) : NULL;
            wwp_find_resource(p, 5u, NULL, rn ? 0u : tmpl_arg, rn, &tmpl_va, &tmpl_sz); // RT_DIALOG = 5
        }
        if (!tmpl_va) { wwp_ret(c, 5, modal ? UINT32_MAX : 0u); return true; }

        // Parse DLGTEMPLATE or DLGTEMPLATEEX
        uint32_t off = tmpl_va;
        bool ex = (mem_rd16(c->mem, off) == 1u && mem_rd16(c->mem, off + 2u) == 0xffffu);
        uint32_t style = 0, exstyle = 0;
        uint16_t cdit = 0;
        int16_t dx = 0, dy = 0, dcx = 640, dcy = 480;
        if (ex) {
            exstyle = mem_rd32(c->mem, off + 8u);
            style = mem_rd32(c->mem, off + 12u);
            cdit = mem_rd16(c->mem, off + 16u);
            dx = (int16_t)mem_rd16(c->mem, off + 18u);
            dy = (int16_t)mem_rd16(c->mem, off + 20u);
            dcx = (int16_t)mem_rd16(c->mem, off + 22u);
            dcy = (int16_t)mem_rd16(c->mem, off + 24u);
            off += 26u;
        } else {
            style = mem_rd32(c->mem, off + 0u);
            exstyle = mem_rd32(c->mem, off + 4u);
            cdit = mem_rd16(c->mem, off + 8u);
            dx = (int16_t)mem_rd16(c->mem, off + 10u);
            dy = (int16_t)mem_rd16(c->mem, off + 12u);
            dcx = (int16_t)mem_rd16(c->mem, off + 14u);
            dcy = (int16_t)mem_rd16(c->mem, off + 16u);
            off += 18u;
        }
        // Skip menu, class, read title
        for (int field = 0; field < 2; field++) {
            uint16_t v = mem_rd16(c->mem, off);
            if (v == 0u) off += 2u;
            else if (v == 0xffffu) off += 4u;
            else { while (mem_rd16(c->mem, off)) off += 2u; off += 2u; }
        }
        char dlg_title[128]; size_t ti = 0;
        while (mem_rd16(c->mem, off)) {
            uint16_t ch = mem_rd16(c->mem, off); off += 2u;
            if (ti + 1 < sizeof(dlg_title)) dlg_title[ti++] = (char)(ch & 0xffu);
        }
        dlg_title[ti] = '\0'; off += 2u;
        if (style & 0x40u) { // DS_SETFONT
            off += ex ? 6u : 2u;
            while (mem_rd16(c->mem, off)) off += 2u;
            off += 2u;
        }
        // Convert dialog units (DLUs) to pixels matching Windows 96 DPI MS Sans Serif 8pt (baseX=6, baseY=13)
        int32_t dlu_bx = (style & 0x40u) ? 6 : 8;
        int32_t dlu_by = (style & 0x40u) ? 13 : 16;
        int32_t px_dx  = (dx  * dlu_bx + (dx  >= 0 ? 2 : -2)) / 4;
        int32_t px_dy  = (dy  * dlu_by + (dy  >= 0 ? 4 : -4)) / 8;
        int32_t px_dcx = (dcx * dlu_bx + (dcx >= 0 ? 2 : -2)) / 4;
        int32_t px_dcy = (dcy * dlu_by + (dcy >= 0 ? 4 : -4)) / 8;
        // Authentic Win32: keep template origin (0,0) before WM_INITDIALOG!
        // CBaseDlg::OnInitDialog centers the dialog via SetWindowPos BEFORE doubling HD
        // child coordinates, and MFC CheckAutoCenter() skips post-init CenterWindow() only
        // when the dialog actually moved away from its pre-WM_INITDIALOG position.
        printf("[WWP Dialog] Creating %s dialog (id=%u, %dx%d @ %d,%d, controls=%u, title='%s')\n",
               modal ? "modal" : "modeless", tmpl_arg < 0x10000u ? tmpl_arg : 0u, px_dcx, px_dcy, px_dx, px_dy, cdit, dlg_title);
        fflush(stdout);

        uint32_t hdlg = create_window_internal(p, "#32770", dlg_title, style, exstyle, px_dx, px_dy, px_dcx, px_dcy, parent, 0, init_lp, true, dlgproc);
        // Instantiate all child controls
        for (uint16_t i = 0; i < cdit; i++) {
            off = (off + 3u) & ~3u;
            uint32_t cstyle = 0, cex = 0, cid = 0;
            int16_t cx = 0, cy = 0, cw = 0, ch = 0;
            if (ex) {
                cex = mem_rd32(c->mem, off + 4u);
                cstyle = mem_rd32(c->mem, off + 8u);
                cx = (int16_t)mem_rd16(c->mem, off + 12u);
                cy = (int16_t)mem_rd16(c->mem, off + 14u);
                cw = (int16_t)mem_rd16(c->mem, off + 16u);
                ch = (int16_t)mem_rd16(c->mem, off + 18u);
                cid = mem_rd32(c->mem, off + 20u);
                off += 24u;
            } else {
                cstyle = mem_rd32(c->mem, off + 0u);
                cex = mem_rd32(c->mem, off + 4u);
                cx = (int16_t)mem_rd16(c->mem, off + 8u);
                cy = (int16_t)mem_rd16(c->mem, off + 10u);
                cw = (int16_t)mem_rd16(c->mem, off + 12u);
                ch = (int16_t)mem_rd16(c->mem, off + 14u);
                cid = mem_rd16(c->mem, off + 16u);
                off += 18u;
            }
            char ccls[64] = "STATIC";
            uint16_t cv = mem_rd16(c->mem, off);
            if (cv == 0xffffu) {
                uint16_t atom = mem_rd16(c->mem, off + 2u); off += 4u;
                if (atom == 0x80u) strcpy(ccls, "BUTTON");
                else if (atom == 0x81u) strcpy(ccls, "EDIT");
                else if (atom == 0x82u) strcpy(ccls, "STATIC");
                else if (atom == 0x83u) strcpy(ccls, "LISTBOX");
                else if (atom == 0x84u) strcpy(ccls, "SCROLLBAR");
                else if (atom == 0x85u) strcpy(ccls, "COMBOBOX");
            } else if (cv == 0u) {
                off += 2u;
            } else {
                size_t ci = 0;
                while (mem_rd16(c->mem, off)) {
                    uint16_t ch2 = mem_rd16(c->mem, off); off += 2u;
                    if (ci + 1 < sizeof(ccls)) ccls[ci++] = (char)(ch2 & 0xffu);
                }
                ccls[ci] = '\0'; off += 2u;
            }
            char ctxt[128] = "";
            uint16_t tv = mem_rd16(c->mem, off);
            if (tv == 0xffffu) {
                off += 4u;
            } else if (tv == 0u) {
                off += 2u;
            } else {
                size_t cti = 0;
                while (mem_rd16(c->mem, off)) {
                    uint16_t ch2 = mem_rd16(c->mem, off); off += 2u;
                    if (cti + 1 < sizeof(ctxt)) ctxt[cti++] = (char)(ch2 & 0xffu);
                }
                ctxt[cti] = '\0'; off += 2u;
            }
            uint16_t extra_sz = mem_rd16(c->mem, off);
            off += 2u + extra_sz;
            int32_t px_cx = (cx * dlu_bx + (cx >= 0 ? 2 : -2)) / 4;
            int32_t px_cy = (cy * dlu_by + (cy >= 0 ? 4 : -4)) / 8;
            int32_t px_cw = (cw * dlu_bx + (cw >= 0 ? 2 : -2)) / 4;
            int32_t px_ch = (ch * dlu_by + (ch >= 0 ? 4 : -4)) / 8;
            create_window_internal(p, ccls, ctxt, cstyle, cex, px_cx, px_cy, px_cw, px_ch, hdlg, cid, 0, false, 0);
        }

        // Send WM_INITDIALOG (0x0110)
        WWPWindow* dw = find_win(p, hdlg);
        if (dw) {
            wwp_call_wndproc(p, dw->wndproc, hdlg, 0x0110u, 0, init_lp);
        }
        if (modal) {
            // Pump until EndDialog or quit (avoid premature exit on momentary empty queue)
            uint32_t empty_spins = 0;
            while (dw && dw->used && !dw->dialog_ended && !p->quit_posted) {
                tick_timers_and_paint(p);
                if (p->msg_count == 0 && p->on_idle) p->on_idle(p);
                if (p->msg_count == 0) tick_timers_and_paint(p);
                if (p->msg_count > 0) {
                    empty_spins = 0;
                    WWPMsg m = p->msgs[p->msg_head];
                    p->msg_head = (p->msg_head + 1u) % WWP_MAX_MSGS;
                    p->msg_count--;
                    WWPWindow* mw = find_win(p, m.hwnd);
                    if (mw) wwp_call_wndproc(p, mw->wndproc, m.hwnd, m.msg, m.wparam, m.lparam);
                } else if (!p->on_idle && ++empty_spins > 64u) {
                    break;
                }
            }
            int32_t dr = dw ? dw->dialog_result : 0;
            destroy_window_recursive(p, hdlg);
            wwp_ret(c, 5, (uint32_t)dr);
            return true;
        }
        wwp_ret(c, 5, hdlg);
        return true;
    }
    // ---------------- Additional USER32 imports for WWP / MFC ----------------
    if (!strcmp(name, "LoadStringA")) {
        uint32_t id = wwp_arg(c, 1), dst = wwp_arg(c, 2), maxc = wwp_arg(c, 3);
        uint32_t blk_id = (id >> 4) + 1u, idx = id & 15u;
        uint32_t data_va = 0, sz = 0;
        if (wwp_find_resource(p, 6u, NULL, blk_id, NULL, &data_va, &sz) && dst && maxc > 0) {
            uint32_t off = data_va, end = data_va + sz;
            for (uint32_t i = 0; i <= idx && off + 2u <= end; i++) {
                uint16_t len = mem_rd16(c->mem, off);
                off += 2u;
                if (i == idx) {
                    uint32_t n = len < (maxc - 1u) ? len : (maxc - 1u);
                    for (uint32_t j = 0; j < n && off + j * 2u + 1u < end; j++) {
                        c->mem[dst + j] = (uint8_t)(mem_rd16(c->mem, off + j * 2u) & 0xffu);
                    }
                    c->mem[dst + n] = 0;
                    wwp_ret(c, 4, n);
                    return true;
                }
                off += (uint32_t)len * 2u;
            }
        }
        if (dst && maxc > 0) c->mem[dst] = 0;
        wwp_ret(c, 4, 0u);
        return true;
    }
    if (!strcmp(name, "FillRect")) {
        uint32_t hdc = wwp_arg(c, 0), r_va = wwp_arg(c, 1), hbr = wwp_arg(c, 2);
        uint32_t* argb = NULL; int32_t bw = 0, bh = 0, ox = 0, oy = 0; bool scr = false;
        if (r_va && wwp_gdi_get_dc_target(p, hdc, &argb, &bw, &bh, &ox, &oy, &scr) && argb) {
            int32_t l = (int32_t)mem_rd32(c->mem, r_va) + ox;
            int32_t t = (int32_t)mem_rd32(c->mem, r_va + 4u) + oy;
            int32_t r = (int32_t)mem_rd32(c->mem, r_va + 8u) + ox;
            int32_t b = (int32_t)mem_rd32(c->mem, r_va + 12u) + oy;
            uint32_t col = 0xff000000u;
            if (hbr >= 0x80000000u && (hbr - 0x80000000u) < WWP_MAX_GDI_OBJS && p->gdi_objs[hbr - 0x80000000u].used) {
                uint32_t cr = p->gdi_objs[hbr - 0x80000000u].color;
                col = 0xff000000u | ((cr & 0xffu) << 16) | (cr & 0x00ff00u) | ((cr >> 16) & 0xffu);
            }
            if (l < 0) l = 0;
            if (t < 0) t = 0;
            if (r > bw) r = bw;
            if (b > bh) b = bh;
            for (int32_t y = t; y < b; y++)
                for (int32_t x = l; x < r; x++)
                    argb[(size_t)y * (size_t)bw + (size_t)x] = col;
            if (scr) p->fb_dirty = true;
        }
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "FrameRect") || !strcmp(name, "InvertRect") || !strcmp(name, "DrawFocusRect")) {
        wwp_ret(c, !strcmp(name, "FrameRect") ? 3 : 2, 1u); return true;
    }
    if (!strcmp(name, "IsRectEmpty")) {
        uint32_t r = wwp_arg(c, 0);
        bool empty = !r || ((int32_t)mem_rd32(c->mem, r + 8u) <= (int32_t)mem_rd32(c->mem, r)) ||
                           ((int32_t)mem_rd32(c->mem, r + 12u) <= (int32_t)mem_rd32(c->mem, r + 4u));
        wwp_ret(c, 1, empty ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "UnionRect")) {
        uint32_t dst = wwp_arg(c, 0), a = wwp_arg(c, 1), b = wwp_arg(c, 2);
        if (dst && a && b) {
            int32_t al = (int32_t)mem_rd32(c->mem, a), at = (int32_t)mem_rd32(c->mem, a+4), ar = (int32_t)mem_rd32(c->mem, a+8), ab = (int32_t)mem_rd32(c->mem, a+12);
            int32_t bl = (int32_t)mem_rd32(c->mem, b), bt = (int32_t)mem_rd32(c->mem, b+4), br = (int32_t)mem_rd32(c->mem, b+8), bb = (int32_t)mem_rd32(c->mem, b+12);
            mem_wr32(c->mem, dst, (uint32_t)(al < bl ? al : bl));
            mem_wr32(c->mem, dst+4, (uint32_t)(at < bt ? at : bt));
            mem_wr32(c->mem, dst+8, (uint32_t)(ar > br ? ar : br));
            mem_wr32(c->mem, dst+12, (uint32_t)(ab > bb ? ab : bb));
        }
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "GetWindowDC")) { wwp_ret(c, 1, wwp_gdi_get_window_dc(p, wwp_arg(c, 0))); return true; }
    if (!strcmp(name, "GetDCEx")) { wwp_ret(c, 3, wwp_gdi_get_window_dc(p, wwp_arg(c, 0))); return true; }
    if (!strcmp(name, "WindowFromDC")) { wwp_ret(c, 1, p->main_hwnd); return true; }
    if (!strcmp(name, "RedrawWindow")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        if (w) w->needs_paint = true;
        wwp_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "GetUpdateRect")) {
        uint32_t r = wwp_arg(c, 1);
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        if (r && w) { mem_wr32(c->mem, r, 0); mem_wr32(c->mem, r+4, 0); mem_wr32(c->mem, r+8, (uint32_t)w->w); mem_wr32(c->mem, r+12, (uint32_t)w->h); }
        wwp_ret(c, 3, (w && w->needs_paint) ? 1u : 0u);
        return true;
    }
    if (!strcmp(name, "GetAncestor")) {
        WWPWindow* w = find_win(p, wwp_arg(c, 0));
        uint32_t fl = wwp_arg(c, 1);
        if (!w) { wwp_ret(c, 2, 0u); return true; }
        if (fl == 1u) { wwp_ret(c, 2, w->parent); return true; }
        while (w->parent) { WWPWindow* par = find_win(p, w->parent); if (!par) break; w = par; }
        wwp_ret(c, 2, w->hwnd);
        return true;
    }
    if (!strcmp(name, "MonitorFromWindow") || !strcmp(name, "MonitorFromPoint")) {
        wwp_ret(c, !strcmp(name, "MonitorFromPoint") ? 3 : 2, 0x10001u); return true;
    }
    if (!strcmp(name, "EnumDisplayMonitors")) { wwp_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "EnumChildWindows")) { wwp_ret(c, 3, 1u); return true; }
    if (!strcmp(name, "GetDoubleClickTime")) { wwp_ret(c, 0, 500u); return true; }
    if (!strcmp(name, "GetDialogBaseUnits")) { wwp_ret(c, 0, (16u << 16) | 8u); return true; }
    if (!strcmp(name, "CharNextA")) {
        uint32_t s = wwp_arg(c, 0);
        wwp_ret(c, 1, (s && c->mem[s]) ? s + 1u : s);
        return true;
    }
    if (!strcmp(name, "CharUpperBuffA")) {
        uint32_t s = wwp_arg(c, 0), n = wwp_arg(c, 1);
        if (s) for (uint32_t i = 0; i < n; i++) c->mem[s + i] = (uint8_t)toupper(c->mem[s + i]);
        wwp_ret(c, 2, n);
        return true;
    }
    if (!strcmp(name, "IsCharLowerA")) { wwp_ret(c, 1, islower((int)(wwp_arg(c, 0) & 0xffu)) ? 1u : 0u); return true; }
    if (!strcmp(name, "CheckDlgButton")) {
        WWPWindow* w = NULL;
        uint32_t dlg = wwp_arg(c, 0), cid = wwp_arg(c, 1), chk = wwp_arg(c, 2);
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == dlg && p->windows[i].ctrl_id == cid) {
                w = &p->windows[i]; break;
            }
        }
        if (w) w->btn_check_state = chk;
        wwp_ret(c, 3, 1u);
        return true;
    }
    if (!strcmp(name, "CheckRadioButton")) { wwp_ret(c, 4, 1u); return true; }
    if (!strcmp(name, "SetDlgItemInt")) {
        uint32_t dlg = wwp_arg(c, 0), cid = wwp_arg(c, 1), val = wwp_arg(c, 2), sign = wwp_arg(c, 3);
        for (int i = 0; i < WWP_MAX_WINDOWS; i++) {
            if (p->windows[i].used && p->windows[i].parent == dlg && p->windows[i].ctrl_id == cid) {
                if (sign) snprintf(p->windows[i].text, sizeof(p->windows[i].text), "%d", (int32_t)val);
                else snprintf(p->windows[i].text, sizeof(p->windows[i].text), "%u", val);
                break;
            }
        }
        wwp_ret(c, 4, 1u);
        return true;
    }
    if (!strcmp(name, "SetClassLongA")) { wwp_ret(c, 3, 0u); return true; }
    if (!strcmp(name, "IsZoomed") || !strcmp(name, "InSendMessage") || !strcmp(name, "IsMenu")) {
        wwp_ret(c, !strcmp(name, "InSendMessage") ? 0 : 1, 0u); return true;
    }
    if (!strcmp(name, "WaitMessage")) { wwp_ret(c, 0, 1u); return true; }
    if (!strcmp(name, "LoadCursorW") || !strcmp(name, "LoadIconW") || !strcmp(name, "LoadBitmapW") ||
        !strcmp(name, "LoadMenuA") || !strcmp(name, "LoadMenuW") || !strcmp(name, "LoadAcceleratorsA") ||
        !strcmp(name, "LoadAcceleratorsW") || !strcmp(name, "GetSystemMenu")) {
        wwp_ret(c, 2, 0x72000001u); return true;
    }
    if (!strcmp(name, "LoadImageW")) { wwp_ret(c, 6, 0x72000002u); return true; }
    if (!strcmp(name, "CopyImage")) { wwp_ret(c, 5, wwp_arg(c, 0)); return true; }
    if (!strcmp(name, "CopyIcon") || !strcmp(name, "DestroyCursor") || !strcmp(name, "DestroyAcceleratorTable") ||
        !strcmp(name, "DrawMenuBar") || !strcmp(name, "HideCaret") || !strcmp(name, "EndDeferWindowPos") ||
        !strcmp(name, "BeginDeferWindowPos")) {
        wwp_ret(c, 1, 1u); return true;
    }
    if (!strcmp(name, "CreateMenu") || !strcmp(name, "CreatePopupMenu")) { wwp_ret(c, 0, 0x73000001u); return true; }
    if (!strcmp(name, "SetMenu") || !strcmp(name, "SetWindowContextHelpId") || !strcmp(name, "ShowOwnedPopups") ||
        !strcmp(name, "GetWindowRgn") || !strcmp(name, "GetIconInfo") || !strcmp(name, "CreateAcceleratorTableA")) {
        wwp_ret(c, 2, 1u); return true;
    }
    if (!strcmp(name, "SetWindowRgn") || !strcmp(name, "InvalidateRgn") || !strcmp(name, "ShowScrollBar") ||
        !strcmp(name, "EnableScrollBar") || !strcmp(name, "DeleteMenu") || !strcmp(name, "RemoveMenu") ||
        !strcmp(name, "SetMenuDefaultItem") || !strcmp(name, "GetMenuDefaultItem") || !strcmp(name, "GetNextDlgGroupItem") ||
        !strcmp(name, "TranslateAcceleratorA") || !strcmp(name, "CopyAcceleratorTableA") || !strcmp(name, "GetKeyNameTextA") ||
        !strcmp(name, "MapVirtualKeyExA") || !strcmp(name, "RealChildWindowFromPoint") || !strcmp(name, "SendInput")) {
        wwp_ret(c, 3, 0u); return true;
    }
    if (!strcmp(name, "AppendMenuA") || !strcmp(name, "InsertMenuItemA") || !strcmp(name, "GetMenuItemInfoA") ||
        !strcmp(name, "GetMenuBarInfo") || !strcmp(name, "DrawIcon") || !strcmp(name, "DrawEdge") ||
        !strcmp(name, "DrawFrameControl") || !strcmp(name, "SendNotifyMessageA") || !strcmp(name, "keybd_event") ||
        !strcmp(name, "DefMDIChildProcA")) {
        wwp_ret(c, 4, 0u); return true;
    }
    if (!strcmp(name, "InsertMenuA") || !strcmp(name, "GetMenuStringA") || !strcmp(name, "ScrollWindow") ||
        !strcmp(name, "DefFrameProcA") || !strcmp(name, "GetTabbedTextExtentA") || !strcmp(name, "GetTabbedTextExtentW")) {
        wwp_ret(c, 5, 0u); return true;
    }
    if (!strcmp(name, "TrackPopupMenuEx")) { wwp_ret(c, 6, 0u); return true; }
    if (!strcmp(name, "TrackPopupMenu") || !strcmp(name, "ToAsciiEx")) { wwp_ret(c, 7, 0u); return true; }
    if (!strcmp(name, "DeferWindowPos") || !strcmp(name, "ScrollWindowEx")) { wwp_ret(c, 8, 1u); return true; }
    if (!strcmp(name, "DrawIconEx") || !strcmp(name, "UpdateLayeredWindow")) { wwp_ret(c, 9, 1u); return true; }
    if (!strcmp(name, "DrawStateA")) { wwp_ret(c, 10, 1u); return true; }
    if (!strcmp(name, "TranslateMDISysAccel") || !strcmp(name, "UnpackDDElParam")) { wwp_ret(c, !strcmp(name, "UnpackDDElParam") ? 4 : 2, 0u); return true; }
    if (!strcmp(name, "ReuseDDElParam")) { wwp_ret(c, 5, 0u); return true; }
    return false;
}
