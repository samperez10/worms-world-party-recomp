#pragma once
#include "recomp_runtime.h"
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define WWP_ARENA_SIZE        0x38000000u
#define WWP_TEB_VA            0x00050000u
#define WWP_CMDLINE_VA        0x00060000u
#define WWP_ENV_VA            0x00064000u
#define WWP_STACK_TOP         0x003f0000u
#define WWP_HEAP_START        0x01000000u
#define WWP_HEAP_LIMIT        0x1f000000u

// Synthetic external code VAs routed via wwp_dispatch_external()
#define WWP_THUNK_BASE        0x20000000u
#define WWP_THUNK_LIMIT       0x20010000u
#define WWP_COM_BASE          0x20010000u
#define WWP_COM_DSOUND_BASE   0x20010000u
#define WWP_COM_DSOUND_LIMIT  0x20011000u
#define WWP_COM_D3D9_BASE     0x20011000u
#define WWP_COM_D3D9_LIMIT    0x20012000u
#define WWP_COM_GALAXY_BASE   0x20012000u
#define WWP_COM_GALAXY_LIMIT  0x20013000u
#define WWP_COM_OLE_BASE      0x20013000u
#define WWP_COM_OLE_LIMIT     0x20014000u
#define WWP_COM_LIMIT         0x20020000u
#define WWP_WNDPROC_BASE      0x20020000u
#define WWP_WNDPROC_LIMIT     0x20021000u

#define WWP_MAX_THUNKS        2048
#define WWP_MAX_FILES         512
#define WWP_MAX_FINDS         64
#define WWP_MAX_MAPPINGS      64
#define WWP_MAX_REG_ENTRIES   512
#define WWP_MAX_REG_HANDLES   128
#define WWP_MAX_ATOMS         512
#define WWP_MAX_CLASSES       128
#define WWP_MAX_WINDOWS       1024
#define WWP_MAX_PROPS         32
#define WWP_MAX_MSGS          2048
#define WWP_MAX_TIMERS        64
#define WWP_MAX_GDI_OBJS      4096
#define WWP_MAX_DCS           256
#define WWP_MAX_LB_ITEMS      512
#define WWP_MAX_IMAGELISTS    64
#define WWP_MAX_STREAMS       64

typedef enum {
    WWP_CTRL_GENERIC = 0,
    WWP_CTRL_DIALOG  = 1,
    WWP_CTRL_BUTTON  = 2,
    WWP_CTRL_STATIC  = 3,
    WWP_CTRL_EDIT    = 4,
    WWP_CTRL_LISTBOX = 5,
    WWP_CTRL_SCROLLBAR = 6,
} WWPCtrlKind;

typedef struct {
    char dll[64];
    char name[128];
} WWPThunk;

typedef struct {
    FILE* fp;
    bool is_write;
    char path[512];
} WWPFileSlot;

typedef struct {
    bool active;
    char dir[512];
    char pattern[128];
    void* dirp;
    char** entries;
    bool* is_dirs;
    uint32_t* sizes;
    uint32_t count;
    uint32_t index;
} WWPFindSlot;

typedef struct {
    bool active;
    uint32_t file_handle;
    uint32_t size;
    uint32_t view_va;
} WWPMapping;

typedef struct {
    bool used;
    char key[192];
    char name[96];
    uint32_t type; // 1=REG_SZ, 3=REG_BINARY, 4=REG_DWORD
    uint32_t dword_val;
    uint8_t data[256];
    uint32_t data_len;
} WWPRegEntry;

typedef struct {
    bool used;
    char path[192];
} WWPRegHandle;

typedef struct {
    bool used;
    uint32_t id;
    char name[128];
} WWPAtom;

typedef struct {
    bool used;
    char name[96];
    uint32_t style;
    uint32_t wndproc;
    int32_t cls_extra;
    int32_t wnd_extra;
    uint32_t hinstance;
    uint32_t hicon;
    uint32_t hcursor;
    uint32_t hbr_bg;
    WWPCtrlKind ctrl_kind;
} WWPWndClass;

typedef struct {
    uint32_t key_atom;
    char key_name[64];
    uint32_t value;
} WWPWndProp;

typedef struct {
    char text[192];
    uint32_t item_data;
    bool selected;
} WWPListItem;

typedef struct {
    bool used;
    uint32_t hwnd;
    uint32_t parent;
    uint32_t owner;
    uint32_t wndproc;
    uint32_t dlgproc;
    WWPCtrlKind ctrl_kind;
    char class_name[96];
    char text[512];
    uint32_t style;
    uint32_t ex_style;
    uint32_t ctrl_id;
    int32_t x, y, w, h;
    bool visible;
    bool enabled;
    bool needs_paint;
    bool is_dialog;
    bool dialog_ended;
    int32_t dialog_result;
    uint32_t hfont;
    uint32_t hbitmap;
    uint32_t hicon;
    uint32_t user_data;
    uint32_t extra[16];
    WWPWndProp props[WWP_MAX_PROPS];
    uint32_t prop_count;
    uint32_t btn_check_state;
    bool btn_pressed;
    uint32_t edit_sel_start, edit_sel_end;
    uint32_t edit_limit;
    WWPListItem* lb_items;
    uint32_t lb_count;
    uint32_t lb_cap;
    int32_t lb_cursel;
    int32_t lb_topindex;
    int32_t lb_item_height;
    int32_t sb_min, sb_max, sb_pos, sb_page;
} WWPWindow;

typedef struct {
    uint32_t hwnd;
    uint32_t msg;
    uint32_t wparam;
    uint32_t lparam;
    uint32_t time;
    int32_t x, y;
} WWPMsg;

typedef struct {
    bool active;
    uint32_t hwnd;
    uint32_t id;
    uint32_t period_ms;
    uint32_t next_fire_ms;
    uint32_t callback;
    uint32_t user_data;
    bool is_mm_timer;
    bool oneshot;
} WWPTimer;

typedef enum {
    WWP_GDI_NONE = 0,
    WWP_GDI_BITMAP,
    WWP_GDI_BRUSH,
    WWP_GDI_PEN,
    WWP_GDI_FONT,
    WWP_GDI_PALETTE,
    WWP_GDI_REGION,
} WWPGdiKind;

typedef struct {
    bool used;
    WWPGdiKind kind;
    int32_t width, height;
    int32_t bpp;
    int32_t pitch;
    uint32_t bits_va;
    uint8_t* host_pixels;
    uint32_t palette_rgba[256];
    uint32_t palette_count;
    uint32_t color;
    int32_t pen_width;
    uint32_t style;
    int32_t font_height;
    int32_t font_weight;
    char font_name[64];
} WWPGdiObj;

typedef struct {
    bool used;
    uint32_t hwnd;
    uint32_t sel_bitmap;
    uint32_t sel_brush;
    uint32_t sel_pen;
    uint32_t sel_font;
    uint32_t sel_palette;
    uint32_t text_color;
    uint32_t bk_color;
    int32_t bk_mode;
    int32_t cur_x, cur_y;
    int32_t vport_ox, vport_oy;
    int32_t clip_l, clip_t, clip_r, clip_b;
    bool has_clip;
    bool is_screen;
} WWPDc;

typedef struct {
    bool used;
    uint32_t obj_va;
    uint32_t hglobal;
    uint32_t pos;
    uint32_t size;
    bool delete_on_release;
    int32_t refcount;
} WWPOleStream;

typedef struct WWPProcess {
    CpuContext cpu;
    const char* game_dir;
    const char* save_dir;
    char cur_dir[512];
    uint32_t last_error;
    uint32_t heap_next;
    uint32_t free_blocks[27];
    uint32_t tls[64];
    uint64_t tls_used;
    uint64_t time_offset_ms;
    uint32_t boot_ms;
    uint64_t boot_us;
    uint64_t paused_us;
    uint32_t sleep_hint_ms;
    bool quit_posted;
    uint32_t exit_code;
    jmp_buf* exit_jump;

    // Landgen.exe PE memory image (loaded once from landgen/image.bin)
    uint8_t* landgen_image;
    uint32_t landgen_image_size;
    uint32_t landgen_runs;

    // Dynamic GetProcAddress thunks
    WWPThunk thunks[WWP_MAX_THUNKS];
    uint32_t thunk_count;

    // Files, finds, mappings, OLE streams
    WWPFileSlot files[WWP_MAX_FILES];
    WWPFindSlot finds[WWP_MAX_FINDS];
    WWPMapping mappings[WWP_MAX_MAPPINGS];
    WWPOleStream streams[WWP_MAX_STREAMS];
    uint32_t ole_stream_vtbl_va;

    // Registry & atoms
    WWPRegEntry reg_entries[WWP_MAX_REG_ENTRIES];
    WWPRegHandle reg_handles[WWP_MAX_REG_HANDLES];
    WWPAtom atoms[WWP_MAX_ATOMS];

    // Window manager & UI
    WWPWndClass classes[WWP_MAX_CLASSES];
    WWPWindow windows[WWP_MAX_WINDOWS];
    int max_win_slot;
    uint32_t next_hwnd;
    uint32_t main_hwnd;
    uint32_t active_hwnd;
    uint32_t focus_hwnd;
    uint32_t capture_hwnd;
    uint32_t builtin_drag_capture_hwnd;
    uint32_t cbt_hook_proc;
    int32_t mouse_x, mouse_y;
    uint32_t mouse_buttons;
    uint8_t key_state[256];
    WWPMsg msgs[WWP_MAX_MSGS];
    uint32_t msg_head, msg_tail, msg_count;
    WWPTimer timers[WWP_MAX_TIMERS];

    // GDI & framebuffer
    WWPGdiObj gdi_objs[WWP_MAX_GDI_OBJS];
    WWPDc dcs[WWP_MAX_DCS];
    uint32_t fb_width, fb_height;
    uint32_t* fb_rgba; // 0xAARRGGBB (host ARGB matching WA presenter convention)
    bool fb_dirty;
    uint64_t present_count;
    bool in_game_d3d9;

    // Subsystem states
    void* d3d9_state;
    void* gdiplus_state;
    void* audio_state;
    bool audio_muted;
    bool audio_paused;
    void* net_state;
    void* galaxy_state;
    void* xinput_state;

    // Android AAssetManager + dir_index VFS state
    void* android_asset_mgr;
    char asset_prefix[64];
    void* vfs_index;

    // Callbacks provided by host test or Android JNI
    void (*on_present)(struct WWPProcess* p, const uint32_t* argb, uint32_t w, uint32_t h);
    void (*on_present_ex)(struct WWPProcess* p, const uint32_t* argb,
                          uint32_t src_w, uint32_t src_h, uint32_t disp_w, uint32_t disp_h,
                          float fade_amount, float fade_r, float fade_g, float fade_b);
    void (*on_idle)(struct WWPProcess* p);
    void (*on_ime_request)(struct WWPProcess* p, bool show, const char* text);
    bool ime_visible;
    bool in_match;
    bool hide_cursor;
    uint32_t resume_str_va;
    uint32_t active_cam_mgr;
    uint32_t active_turn_mgr;
    uint32_t last_esc_state;
    void* host_userdata;
} WWPProcess;

typedef struct {
    bool open;
    int32_t slide_t;
    int32_t panel_x;
    int32_t panel_y;
    int32_t panel_w;
    int32_t panel_h;
} WWPWeaponPanelInfo;

static inline uint32_t wwp_arg(CpuContext* cpu, unsigned idx) {
    return mem_rd32(cpu->mem, cpu->esp + 4u * (idx + 1u));
}

static inline void wwp_ret(CpuContext* cpu, unsigned stdcall_args, uint32_t val) {
    cpu->eax = val;
    cpu->esp += (stdcall_args + 1u) * 4u;
}

// Initialization & teardown
void wwp_process_init(WWPProcess* p, uint8_t* arena, const char* game_dir, const char* save_dir);
void wwp_process_destroy(WWPProcess* p);
uint32_t wwp_now_ms(WWPProcess* p);
uint64_t wwp_now_us(WWPProcess* p);
void wwp_set_resolution(WWPProcess* p, uint32_t w, uint32_t h);
bool wwp_load_landgen_image(WWPProcess* p, const char* path);
void wwp_set_landgen_image(WWPProcess* p, const uint8_t* data, uint32_t size);
int wwp_run_landgen(WWPProcess* p, const char* cmdline, const char* cwd);
void wwp_landgen_import_call(CpuContext* ctx, uint32_t slot, const char* dll, const char* name);

// Allocator & path / VFS helpers
uint32_t wwp_heap_alloc(WWPProcess* p, uint32_t bytes, bool zero);
uint32_t wwp_heap_realloc(WWPProcess* p, uint32_t ptr, uint32_t bytes, bool zero);
bool wwp_heap_free(WWPProcess* p, uint32_t ptr);
uint32_t wwp_heap_size(WWPProcess* p, uint32_t ptr);
bool wwp_resolve_path(WWPProcess* p, const char* win_path, bool for_write, char* out, size_t cap);
void wwp_normalize_win_path(WWPProcess* p, const char* win_path, char* out_rel, size_t cap);
void wwp_vfs_set_android_assets(WWPProcess* p, void* aasset_mgr, const char* prefix);
void wwp_vfs_seed_defaults(WWPProcess* p);
void wwp_vfs_destroy(WWPProcess* p);
FILE* wwp_vfs_open_read(WWPProcess* p, const char* win_path);
bool wwp_vfs_read_all(WWPProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size);
bool wwp_vfs_stat(WWPProcess* p, const char* win_path, bool* out_is_dir, uint32_t* out_size);
bool wwp_vfs_list_dir(WWPProcess* p, const char* win_dir,
                      char*** out_names, bool** out_is_dirs, uint32_t** out_sizes, uint32_t* out_count);
bool wwp_audio_decode_to_wav(const uint8_t* compressed, size_t len, uint8_t** out_wav, size_t* out_size);
uint32_t wwp_register_thunk(WWPProcess* p, const char* dll, const char* name);
FILE* wwp_get_file_fp(WWPProcess* p, uint32_t handle);

// Input & UI inspection
void wwp_inject_mouse_move(WWPProcess* p, int32_t x, int32_t y);
void wwp_inject_mouse_button(WWPProcess* p, int button, bool down, int32_t x, int32_t y);
void wwp_inject_mouse_dblclk(WWPProcess* p, int button, int32_t x, int32_t y);
void wwp_inject_mouse_wheel(WWPProcess* p, int32_t delta, int32_t x, int32_t y);
void wwp_inject_key(WWPProcess* p, uint32_t vk, bool down);
void wwp_inject_char(WWPProcess* p, uint32_t ch);
void wwp_dump_window_tree(WWPProcess* p);
bool wwp_ui_is_point_in_edit(WWPProcess* p, int32_t x, int32_t y);
uint32_t wwp_find_worms2_hwnd(WWPProcess* p);
bool wwp_is_in_match(WWPProcess* p);
bool wwp_ui_is_match_ready(WWPProcess* p);
bool wwp_ui_get_weapon_panel_info(WWPProcess* p, WWPWeaponPanelInfo* out);
bool wwp_ui_is_esc_menu_open(WWPProcess* p);
bool wwp_ui_get_esc_menu_rect(WWPProcess* p, int32_t* out_x, int32_t* out_y,
                              int32_t* out_w, int32_t* out_h, uint32_t* out_state);
bool wwp_ui_can_switch_worm(WWPProcess* p);
bool wwp_ui_is_targeting_mode(WWPProcess* p);
void wwp_ui_pan_camera(WWPProcess* p, int32_t dx_px, int32_t dy_px);
void wwp_ui_refocus_camera(WWPProcess* p);
bool wwp_ui_quit_match_to_menu(WWPProcess* p);
void wwp_ui_sync_in_match_cursor(WWPProcess* p, int32_t gx, int32_t gy);

// External call dispatchers
bool wwp_dispatch_external(WWPProcess* p, uint32_t va);
void recomp_import_call(CpuContext* ctx, uint32_t slot, const char* dll, const char* name);

// Per-DLL subsystem handlers
bool wwp_kernel32_call(WWPProcess* p, const char* name);
bool wwp_advapi32_call(WWPProcess* p, const char* name);
bool wwp_user32_call(WWPProcess* p, const char* name);
bool wwp_gdi32_call(WWPProcess* p, const char* name);
bool wwp_gdiplus_call(WWPProcess* p, const char* name);
bool wwp_d3d9_call(WWPProcess* p, const char* dll, const char* name);
bool wwp_audio_call(WWPProcess* p, const char* dll, const char* name);
bool wwp_leadtools_call(WWPProcess* p, const char* dll, const char* name);
bool wwp_net_call(WWPProcess* p, const char* dll, const char* name);
bool wwp_galaxy_call(WWPProcess* p, const char* name);
bool wwp_xinput_call(WWPProcess* p, const char* name);
bool wwp_shell_misc_call(WWPProcess* p, const char* dll, const char* name);

// COM & subsystem dispatchers / lifecycle
bool wwp_dsound_com_call(WWPProcess* p, uint32_t va);
bool wwp_d3d9_com_call(WWPProcess* p, uint32_t va);
bool wwp_galaxy_com_call(WWPProcess* p, uint32_t va);
bool wwp_ole_com_call(WWPProcess* p, uint32_t va);
bool wwp_ole_stream_read_all(WWPProcess* p, uint32_t stream_va, uint8_t** out_buf, size_t* out_size);

void wwp_ui_init(WWPProcess* p);
void wwp_gdi_init(WWPProcess* p);
float wwp_d3d9_get_fade_amount(WWPProcess* p);
void wwp_d3d9_destroy(WWPProcess* p);
void wwp_gdiplus_destroy(WWPProcess* p);
void wwp_audio_destroy(WWPProcess* p);
void wwp_net_poll(WWPProcess* p);
bool wwp_net_wait_us(WWPProcess* p, int wake_fd, uint32_t timeout_us);
bool wwp_net_has_active_tcp(WWPProcess* p);
int wwp_net_get_lan_rtt_ms(WWPProcess* p);
uint32_t wwp_net_get_local_ipv4(void);
void wwp_net_destroy(WWPProcess* p);
void wwp_galaxy_destroy(WWPProcess* p);
void wwp_leadtools_destroy(void);
void wwp_xinput_set_state(WWPProcess* p, bool connected, uint16_t buttons,
                          uint8_t lt, uint8_t rt, int16_t lx, int16_t ly, int16_t rx, int16_t ry);
void wwp_audio_mix_frames(WWPProcess* p, float* out_stereo, uint32_t frame_count);
bool wwp_ui_dispatch_builtin_wndproc(WWPProcess* p, uint32_t va);
uint32_t wwp_call_wndproc(WWPProcess* p, uint32_t proc_va, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
bool wwp_post_msg(WWPProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
bool wwp_post_msg_priority(WWPProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
void wwp_present_framebuffer(WWPProcess* p);
bool wwp_find_resource(WWPProcess* p, uint32_t type_id, const char* type_name,
                       uint32_t res_id, const char* res_name,
                       uint32_t* out_data_va, uint32_t* out_size);
uint32_t wwp_load_bitmap_resource(WWPProcess* p, uint32_t res_id, const char* res_name);
uint32_t wwp_gdi_create_bitmap_from_rgba(WWPProcess* p, int32_t w, int32_t h, const uint8_t* rgba);
bool wwp_gdi_get_dc_target(WWPProcess* p, uint32_t hdc, uint32_t** out_argb, int32_t* out_w, int32_t* out_h,
                           int32_t* out_ox, int32_t* out_oy, bool* out_is_screen);
bool wwp_gdi_get_bitmap_rgba(WWPProcess* p, uint32_t hbm, uint8_t** out_rgba, int32_t* out_w, int32_t* out_h);
