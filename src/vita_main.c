/* PS Vita entry point. Allocation scheme copied from the working loader in
 * Rinnegatamante/fink_vita (loader/so_util.c): fixed-address RX block for code,
 * fixed-address RW block for data, writes into RX via kuKernelCpuUnrestrictedMemcpy. */
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <kubridge.h>
#include <stdio.h>
#include <unistd.h>
#include <pthread.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "macho.h"
#include "objc_rt.h"
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/power.h>

#ifndef SCE_KERNEL_MEMBLOCK_TYPE_USER_RX
#define SCE_KERNEL_MEMBLOCK_TYPE_USER_RX 0x0C20D050
#endif

#define LOAD_BASE 0x98000000u   /* guest vmaddr vm_low (0x1000) is mapped here */

extern void *shim_for_import(int idx);

/* staging buffer: all patching happens here in plain RW memory, then it is committed */
uint8_t *platform_alloc_image(uint32_t size) { return calloc(1, size); }
void platform_flush_icache(void *p, uint32_t s) { kuKernelFlushCaches(p, s); }
extern uint32_t shim_resolve(int idx);
int platform_poll_quit(void) {
    SceCtrlData pad; sceCtrlPeekBufferPositive(0, &pad, 1);
    return (pad.buttons & SCE_CTRL_START) && (pad.buttons & SCE_CTRL_SELECT);
}
/* ---------------- Vita buttons/sticks -> virtual touches on the iOS touch UI (vita.cfg can move every target) ----------------
 * Positions are UIKit points of the 480x320 game screen (the [touch] log lines print where a real tap lands).
 *   left stick  : movement (virtual finger held on the left half, offset by the stick)
 *   right stick : camera (virtual finger dragged on the right half; re-centres when it runs out of room)
 *   buttons     : a finger held on a target while the button is held */
extern void gl_game_to_screen(float gx, float gy, float *nx, float *ny);
extern float gl_screen_points_w(void);
/* Target positions are written for the original 480-point-wide layout. On a wider screen (568 = 16:9) the right half of the
 * HUD is assumed to move with the right edge, so x > 240 is shifted by the extra width (vita.cfg hudanchor=0 turns that off). */
static int g_hud_anchor = 0;
static float hud_x(float x) { return (g_hud_anchor && x > 240.f) ? x + (gl_screen_points_w() - 480.f) : x; }
enum { T_ATTACK, T_USE, T_PREV, T_NEXT, T_ITEM, T_MAP, T_VIEW, T_LOCK, T_CONFIG, T_PAUSE, T_NONE, NT };
static const char *t_names[NT] = { "attack", "use", "prev", "next", "item", "map", "view", "lock", "config", "pause", "none" };
static float t_pos[NT][2] = { {330, 170}, {364, 292}, {265, 291}, {456, 291}, {465, 128}, {465, 74}, {465, 184}, {465, 238}, {465, 18}, {11, 11}, {0, 0} };
enum { B_CROSS, B_CIRCLE, B_SQUARE, B_TRIANGLE, B_L, B_R, B_START, B_SELECT, B_UP, B_DOWN, B_LEFT, B_RIGHT, NB };
static const char *b_names[NB] = { "cross", "circle", "square", "triangle", "l", "r", "start", "select", "up", "down", "left", "right" };
static const unsigned b_mask[NB] = { SCE_CTRL_CROSS, SCE_CTRL_CIRCLE, SCE_CTRL_SQUARE, SCE_CTRL_TRIANGLE, SCE_CTRL_LTRIGGER, SCE_CTRL_RTRIGGER,
                                     SCE_CTRL_START, SCE_CTRL_SELECT, SCE_CTRL_UP, SCE_CTRL_DOWN, SCE_CTRL_LEFT, SCE_CTRL_RIGHT };
static int b_map[NB] = { T_ATTACK, T_USE, T_ITEM, T_MAP, T_VIEW, T_LOCK, T_PAUSE, T_NONE, T_NONE, T_NONE, T_PREV, T_NEXT };   /* D-pad left/right = item slot */   /* SELECT = pointer mode */
static float ls_x = 100, ls_y = 220, ls_r = 50, rs_x = 330, rs_y = 150, rs_speed = 9, rs_room = 90, pad_dead = 0.22f;
static int g_pad_on = 1, g_pad_log;
static int g_padspy = 0;                       /* vita.cfg padspy=0: no game-pad logging */
static unsigned inj_hold[NB], inj_trig[NB];    /* vita.cfg inj_<button>=0xMASK (pad word +8), injt_<button>=0xMASK (pad word +4) */
/* native pad: the game's internal pad is a PS2 pad (bits SELECT 1, L3 2, R3 4, START 8, UP 10, RIGHT 20, DOWN 40, LEFT 80,
 * L2 100, R2 200, L1 400, R1 800, TRIANGLE 1000, CIRCLE 2000, CROSS 4000, SQUARE 8000). Each Vita button sets one PS2 button;
 * the game's own key config (pad+0x320: actions 0..7 = L2 R2 R1 L1 SQ CI CR TR by default) decides what it does. */
static int g_pad_hooked; static int g_native = 1;                         /* vita.cfg nativepad=0: old virtual-touch buttons/sticks */
/* Measured with padspy (update128): the touch layer sends attack-tap = R2 (0x200) on release, attack held >= 12 frames =
 * R1 (0x800) held (charge), MAP button = R3 (0x4), a tap in menus = L2 (0x100). ITEM/VIEW/LOCK/CONFIG/pause/item slot are
 * handled by the HUD itself (no pad bits), so those stay virtual touches. ps2_<button>=0 -> the button stays a virtual touch;
 * 10000 = the attack macro (tap/charge exactly like the touch layer). */
#define PS2_ATTACK 0x10000u
static unsigned ps2_map[NB] = { PS2_ATTACK, 0, 0, 0x4, 0, 0, 0, 0, 0, 0, 0, 0 };
/* camera follow distance: the follow camera (0x76b22..) places the eye from two globals in __data: 0x2696d4 = 185 (height)
 * and 0x2696d8 = 300 (distance behind). The PS2 camera sits ~1.6x further back. */
static float g_camdist = 1.0f, g_camheight = -1.f;
static float g_camdistance = 0.f;   /* old approach (stretch the follow camera's own eye-target distance): no visible effect, off */
static float g_camzoom = 1.0f, g_camraise = 0.f;   /* moving cam+0x48 had no visible effect (update175): off; the pull-back is done in gl_shims */   /* vita.cfg camzoom= (render distance x, 1 = iOS) / camraise= (world units up) */
static int g_game_fps = 30;   /* the game's frame-limiter target (int at vm 0x297c20, read at 0xaec0a; the game sets 20) - vita.cfg fps= */   /* vita.cfg camdistance=: follow-camera distance (iOS 250, 0 = leave alone) */   /* vita.cfg camdist= / camheight= (height defaults to camdist) */
static int g_qt_btn = B_DOWN, g_ac_btn = B_UP, g_qt_frames = 1;   /* vita.cfg quickturn=N frames (1 = instant) */   /* D-pad up = camera auto-centre */   /* quick turn button (L1 in the iOS key config opens the item menu, so it is done directly) */
/* D-pad: digital movement (written into the game's stick); PS2 D-pad bits made the hero run on the spot (update130-134) */
#define DPAD_MOVE 0
static unsigned ps2_rear_l = 0, ps2_rear_r = 0;   /* vita.cfg ps2_rearl/ps2_rearr: PS2 bits for the rear touch halves (off) */
static int g_rear_items = 0;   /* update196: rear touch off entirely - it was the phantom menu taps */
static int g_hide_stick = 1;   /* vita.cfg hidestick=0: keep the on-screen virtual stick graphic */
/* pointer mode (SELECT toggles): left stick / D-pad move an on-screen crosshair, X taps where it points. For the touch menus. */
static int g_ptr_on, g_ptr_btn = B_SELECT; static float g_ptr_x = 240, g_ptr_y = 160, g_ptr_speed = 7.f;
int pad_pointer(float *x, float *y) { *x = g_ptr_x; *y = g_ptr_y; return g_ptr_on; }   /* rear touch left / right half = previous / next item (virtual touch on the item arrows) */
static float ns_lscale = 1.f, ns_rscale = 2.1f, ns_rcurve = 1.8f;   /* camera: value = scale * |stick|^curve (fine control near the centre) */ static int ns_rinv_y;
/* called by gl_shims for every vita.cfg line (gl_init runs on the normal C stack: file I/O on the guest's 4-byte aligned
 * stack inside the run loop crashed in _fopen_r in update125) */
void pad_cfg_line(const char *line) {
    char k[32], v[32]; float a, b, c; int n;
    if (sscanf(line, "pad=%d", &n) == 1) g_pad_on = n;
    else if (sscanf(line, "padlog=%d", &n) == 1) g_pad_log = n;
    else if (sscanf(line, "lstick=%f,%f,%f", &a, &b, &c) == 3) { ls_x = a; ls_y = b; ls_r = c; }
    else if (sscanf(line, "rstick=%f,%f,%f", &a, &b, &c) == 3) { rs_x = a; rs_y = b; rs_speed = c; }
    else if (sscanf(line, "deadzone=%f", &a) == 1) pad_dead = a;
    else if (sscanf(line, "padspy=%d", &n) == 1) g_padspy = n;
    else if (sscanf(line, "nativepad=%d", &n) == 1) g_native = n;
    else if (sscanf(line, "hidestick=%d", &n) == 1) g_hide_stick = n;
    else if (sscanf(line, "hudanchor=%d", &n) == 1) g_hud_anchor = n;
    else if (sscanf(line, "pointerspeed=%f", &a) == 1) g_ptr_speed = a;
    else if (sscanf(line, "lscale=%f", &a) == 1) ns_lscale = a;
    else if (sscanf(line, "rscale=%f", &a) == 1) ns_rscale = a;
    else if (sscanf(line, "rcurve=%f", &a) == 1) ns_rcurve = a;
    else if (sscanf(line, "quickturn=%d", &n) == 1) g_qt_frames = n;
    else if (sscanf(line, "camdist=%f", &a) == 1) g_camdist = a;
    else if (sscanf(line, "camdistance=%f", &a) == 1) g_camdistance = a;
    else if (sscanf(line, "fps=%d", &n) == 1 && n >= 10 && n <= 60) g_game_fps = n;
    else if (sscanf(line, "camheight=%f", &a) == 1) g_camheight = a;
    else if (sscanf(line, "rinverty=%d", &n) == 1) ns_rinv_y = n;
    else if (sscanf(line, "ps2_rearl=%x", (unsigned *)&n) == 1) ps2_rear_l = (unsigned)n;
    else if (sscanf(line, "ps2_rearr=%x", (unsigned *)&n) == 1) ps2_rear_r = (unsigned)n;
    else if (sscanf(line, "ps2_%31[a-z]=%x", k, (unsigned *)&n) == 2) { for (int i = 0; i < NB; i++) if (!strcmp(k, b_names[i])) ps2_map[i] = (unsigned)n; }
    else if (sscanf(line, "injt_%31[a-z]=%x", k, (unsigned *)&n) == 2) { for (int i = 0; i < NB; i++) if (!strcmp(k, b_names[i])) inj_trig[i] = (unsigned)n; }
    else if (sscanf(line, "inj_%31[a-z]=%x", k, (unsigned *)&n) == 2) { for (int i = 0; i < NB; i++) if (!strcmp(k, b_names[i])) inj_hold[i] = (unsigned)n; }
    else if (sscanf(line, "pos_%31[a-z]=%f,%f", k, &a, &b) == 3) { for (int i = 0; i < NT; i++) if (!strcmp(k, t_names[i])) { t_pos[i][0] = a; t_pos[i][1] = b; } }
    else if (sscanf(line, "btn_%31[a-z]=%31[a-z]", k, v) == 2) { for (int i = 0; i < NB; i++) if (!strcmp(k, b_names[i])) for (int j = 0; j < NT; j++) if (!strcmp(v, t_names[j])) b_map[i] = j; }
}
void pad_init(void) { sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE); sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_STOP); fprintf(stderr, "[pad] buttons -> touch %s (vita.cfg pad=0 turns it off)\n", g_pad_on ? "ON" : "off"); fflush(stderr); }
static int pad_virtual(int max, int n, int *ids, float *xs, float *ys) {
    static int ls_on, rs_on, rs_restart; static float rs_dx, rs_dy;
    if (!g_pad_on) return n;
    SceCtrlData pad; memset(&pad, 0, sizeof pad); sceCtrlPeekBufferPositive(0, &pad, 1);
    if ((pad.buttons & SCE_CTRL_START) && (pad.buttons & SCE_CTRL_SELECT)) return n;
#define ADD(id_, gx_, gy_) do { if (n < max) { float nx_, ny_; gl_game_to_screen((gx_), (gy_), &nx_, &ny_); ids[n] = (id_); xs[n] = nx_; ys[n] = ny_; n++; } } while (0)
    float lx = (pad.lx - 128) / 127.f, ly = (pad.ly - 128) / 127.f, rx = (pad.rx - 128) / 127.f, ry = (pad.ry - 128) / 127.f;
    { static int prev_sel; int sel = (pad.buttons & b_mask[g_ptr_btn]) != 0;
      if (sel && !prev_sel) { g_ptr_on = !g_ptr_on; fprintf(stderr, "[pad] pointer mode %s\n", g_ptr_on ? "ON" : "off"); fflush(stderr); }
      prev_sel = sel; }
    if (g_ptr_on) {
        float mx = 0, my = 0, m = sqrtf(lx * lx + ly * ly);
        if (m > pad_dead) { mx = lx; my = ly; }
        if (pad.buttons & SCE_CTRL_LEFT) mx = -0.6f; if (pad.buttons & SCE_CTRL_RIGHT) mx = 0.6f;
        if (pad.buttons & SCE_CTRL_UP) my = -0.6f; if (pad.buttons & SCE_CTRL_DOWN) my = 0.6f;
        g_ptr_x += mx * g_ptr_speed; g_ptr_y += my * g_ptr_speed;
        if (g_ptr_x < 0) g_ptr_x = 0; if (g_ptr_x > 479) g_ptr_x = 479;   /* touch space is 480 wide (see gl_touch_sx) */ if (g_ptr_y < 0) g_ptr_y = 0; if (g_ptr_y > 319) g_ptr_y = 319;
        if (pad.buttons & SCE_CTRL_CROSS) ADD(240, g_ptr_x, g_ptr_y);
        return n;
    }
    if (g_native && g_pad_hooked) { lx = ly = rx = ry = 0; }   /* sticks go straight into the game's pad (pad_hook_c) */
    /* left stick: first frame touches the anchor, later frames are offset by the stick */
    if (lx * lx + ly * ly > pad_dead * pad_dead) { if (!ls_on) { ls_on = 1; ADD(200, ls_x, ls_y); } else ADD(200, ls_x + (lx > 1 ? 1 : lx) * ls_r, ls_y + (ly > 1 ? 1 : ly) * ls_r); }
    else ls_on = 0;
    /* right stick: drag a finger, lift it when it runs out of room and put it back at the anchor */
    if (!rs_restart && rx * rx + ry * ry > pad_dead * pad_dead) {
        if (!rs_on) { rs_on = 1; rs_dx = rs_dy = 0; }
        else { rs_dx += rx * rs_speed; rs_dy += ry * rs_speed; }
        if (rs_dx > rs_room || rs_dx < -rs_room || rs_dy > rs_room * 0.6f || rs_dy < -rs_room * 0.6f) { rs_on = 0; rs_restart = 1; }
        else ADD(201, rs_x + rs_dx, rs_y + rs_dy);
    } else { rs_on = 0; rs_restart = 0; }
    /* rear touch: tap the back left/right half = previous/next item */
    if (g_rear_items) { SceTouchData bt; memset(&bt, 0, sizeof bt);
        if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &bt, 1) > 0 && bt.reportNum > 0) { int t = bt.report[0].x < 960 ? T_PREV : T_NEXT; ADD(230 + t, hud_x(t_pos[t][0]), t_pos[t][1]); } }
    /* buttons */
    for (int i = 0; i < NB; i++) if ((pad.buttons & b_mask[i]) && b_map[i] != T_NONE) {
        int dup = 0; for (int j = 0; j < i; j++) if ((pad.buttons & b_mask[j]) && b_map[j] == b_map[i]) dup = 1;
        if (!dup && !(g_native && g_pad_hooked && ps2_map[i])) ADD(210 + b_map[i], hud_x(t_pos[b_map[i]][0]), t_pos[b_map[i]][1]);
    }
    if (g_pad_log) { static unsigned prev; if (pad.buttons != prev) { prev = pad.buttons; fprintf(stderr, "[pad] buttons=%08x sticks L %d,%d R %d,%d\n", pad.buttons, pad.lx, pad.ly, pad.rx, pad.ry); fflush(stderr); } }
#undef ADD
    return n;
}
int platform_touch_poll(int max, int *ids, float *xs, float *ys) {
    static int inited;
    if (!inited) { inited = 1; sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START); }
    SceTouchData td; memset(&td, 0, sizeof td);
    int n = 0;
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) > 0) {
        n = td.reportNum < max ? td.reportNum : max;
        for (int i = 0; i < n; i++) { ids[i] = td.report[i].id; xs[i] = td.report[i].x / 1920.0f; ys[i] = td.report[i].y / 1088.0f; }
    }
    return pad_virtual(max, n, ids, xs, ys);
}
uint32_t platform_resolve(int idx) { return shim_resolve(idx); }

static int alloc_fixed(const char *name, int type, uint32_t addr, uint32_t size) {
    SceKernelAllocMemBlockKernelOpt opt;
    memset(&opt, 0, sizeof opt);
    opt.size = sizeof opt;
    opt.attr = 0x1;
    opt.field_C = addr;
    return kuKernelAllocMemBlock(name, type, (size + 0xfff) & ~0xfffu, &opt);
}

/* heap for the guest allocator's sbrk: same kubridge call as the image (no extra imports) */
void *platform_alloc_heap(uint32_t size) {
    if (alloc_fixed("baroque_heap", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, 0x9a000000u, size) < 0) return NULL;
    return (void *)0x9a000000u;
}

/* segment index 1 = __TEXT (RX), 2 = __DATA (RW) */
static int commit_image(const macho_t *m) {
    uint32_t t_off = m->seg[1].vmaddr - m->vm_low, d_off = m->seg[2].vmaddr - m->vm_low;
    if (alloc_fixed("baroque_text", SCE_KERNEL_MEMBLOCK_TYPE_USER_RX, LOAD_BASE + t_off, m->seg[1].vmsize) < 0) return -1;
    if (alloc_fixed("baroque_data", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, LOAD_BASE + d_off, m->seg[2].vmsize) < 0) return -2;
    kuKernelCpuUnrestrictedMemcpy((void *)(LOAD_BASE + t_off), m->base + t_off, m->seg[1].vmsize);
    kuKernelCpuUnrestrictedMemcpy((void *)(LOAD_BASE + d_off), m->base + d_off, m->seg[2].vmsize);
    kuKernelFlushCaches((void *)(LOAD_BASE + t_off), m->seg[1].vmsize);
    return 0;
}

extern void sys_start_watchdog(void);
extern void sys_preallocate_heap(void);
extern void gl_init(void);

/* ---------------- game pad hook ----------------
 * Reverse engineered from the iOS binary (vm addresses):
 *   0xd470  Pad::Update(pad)   called once per game frame from 0xd56a; calls 0xcfcc, 0xcd2c (virtual stick -> +0x304..),
 *           0xbb74 (touch zones -> button bits: pad+4 and pad+8 |= mask from the table)
 *   pad object  = value of the non-lazy pointer at 0x2603ac (touch slots: 5 x 0x3c bytes at pad+0x110)
 *   mask table  = value of the non-lazy pointer at 0x260440 (u32 masks the touch code ORs in)
 * The call at 0xd56a is redirected (through a cave in the unused __stub_helper at 0x2188bc) to pad_hook_entry, which runs
 * the real Pad::Update and then logs / injects. */
#define VM_PAD_UPDATE 0xd470u
#define VM_PAD_CALL   0xd56au
#define VM_CAVE       0x2188bcu
#define VM_NL_PAD     0x2603acu
#define VM_NL_TABLE   0x260440u
static uint32_t g_vm_low = 0x1000, g_pad_upd;
static void cam_frame(void);
static int g_play;   /* update191: gameplay running (cam_frame); the sticks only reach the game then - drift made the touch menus freak out */
static int g_cam_nudge;   /* frames of right-stick wiggle left (cam_hook_c sets, pad_hook_c spends) */

int guest_call2(void *fn, uintptr_t a, uintptr_t b);
static uint32_t gvm(uint32_t vm) { return LOAD_BASE + vm - g_vm_low; }
uint32_t gvm_addr(uint32_t vm) { return gvm(vm); }
__attribute__((used)) int pad_hook_c(uint32_t obj) {
    extern unsigned long long gl_prof_now(void); extern void gl_note_padhook(unsigned long long since_present_start, unsigned long long upd, unsigned long long ours);
    unsigned long long h0 = gl_prof_now();
    int r = guest_call2((void *)(uintptr_t)(g_pad_upd | 1), obj, 0);
    cam_frame();
    unsigned long long h1 = gl_prof_now();
    volatile uint32_t *P = (volatile uint32_t *)(uintptr_t)obj;
    /* the game's frame limiter target (int at vm 0x297c20, via nl ptr 0x260554; the limiter's budget is 1000/fps ms).
     * The game sets it to 20; with the game pacing itself (pace=2) it must be 30. */
    { extern int gl_fps_cap(void); volatile int32_t *fps = (volatile int32_t *)(uintptr_t)gvm(0x297c20); int want = gl_fps_cap();
      if (want >= 15 && want <= 60 && *fps >= 10 && *fps <= 60 && *fps != want) {
          static int logs; if (logs < 4) { logs++; fprintf(stderr, "[fps] game frame limiter target %d -> %d fps\n", *fps, want); fflush(stderr); }
          *fps = want; } }
    { volatile int32_t *gf = (volatile int32_t *)(uintptr_t)gvm(0x297c20);   /* the game's own fps target */
      static int logged; if (*gf != g_game_fps) { if (logged < 3) { logged++; fprintf(stderr, "[fps] game frame limiter target %d -> %d\n", (int)*gf, g_game_fps); fflush(stderr); } *gf = g_game_fps; } }
    { static int cam_done; if (!cam_done) { cam_done = 1;
        volatile float *H = (volatile float *)(uintptr_t)gvm(0x2696d4), *D = (volatile float *)(uintptr_t)gvm(0x2696d8);
        float hf = g_camheight > 0.f ? g_camheight : g_camdist;
        if (g_camdist != 1.f && *H > 100.f && *H < 300.f && *D > 200.f && *D < 450.f && g_camdist > 0.3f && g_camdist < 4.f) {
            fprintf(stderr, "[cam] follow camera height %.0f -> %.0f, distance %.0f -> %.0f\n", (double)*H, (double)(*H * hf), (double)*D, (double)(*D * g_camdist)); fflush(stderr);
            *H *= hf; *D *= g_camdist; }
        else { fprintf(stderr, "[cam] unexpected camera values %.1f %.1f - not changed\n", (double)*H, (double)*D); fflush(stderr); } } }
    SceCtrlData pad; memset(&pad, 0, sizeof pad); sceCtrlPeekBufferPositive(0, &pad, 1);
    for (int i = 0; i < NB; i++) if (pad.buttons & b_mask[i]) { P[2] |= inj_hold[i]; P[1] |= inj_trig[i]; }
    /* hide the virtual stick graphic (sprites at pad+0x240 / +0x244, colour via the sprite lookup at 0xb02e4; this is what
     * the game itself does when the stick finger lifts, see 0xd006) unless a real finger is on the stick (pad+0x280 != -1) */
    if (g_native && g_hide_stick && P[0x280 / 4] == 0xffffffffu) {
        for (int k = 0; k < 2; k++) { uint32_t spr = P[(0x240 + 4 * k) / 4];
            if (spr) { uint32_t col = (uint32_t)guest_call2((void *)(uintptr_t)(gvm(0xb02e4) | 1), spr, 0);
                if (col >= 0x98000000u && col < 0xa0000000u) { volatile uint32_t *C = (volatile uint32_t *)(uintptr_t)col; C[0x50 / 4] = C[0x54 / 4] = C[0x58 / 4] = C[0x5c / 4] = 0; } } }
        P[0x2b8 / 4] = 0; P[0x2bc / 4] = 0;
    }
    /* follow-camera distance. The follow camera (0x76580..) keeps the eye at the distance it already has from its target
     * (s18 = |target - eye|, eye = target + dir * s18 at 0x76ac2), so stretching eye-target here makes it hold the new
     * distance. Only in follow mode ((*O & 0x20) == 0, O = *(nl 0x260454), cam = *(O + 4); eye +0x7c, target +0x94). */
    if (g_camdistance > 0.f) {
        uint32_t O = *(volatile uint32_t *)(uintptr_t)gvm(0x260454);
        uint32_t cam = (O >= 0x81000000u && O < 0xa0000000u && !(*(volatile uint32_t *)(uintptr_t)O & 0x20)) ? *(volatile uint32_t *)(uintptr_t)(O + 4) : 0;
        if (cam >= 0x81000000u && cam < 0xa0000000u) {
            volatile float *E = (volatile float *)(uintptr_t)(cam + 0x7c), *T = (volatile float *)(uintptr_t)(cam + 0x94);
            float dx = E[0] - T[0], dy = E[1] - T[1], dz = E[2] - T[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
            static int logs;
            if (d > 120.f && d < 700.f && (d < g_camdistance * 0.97f || d > g_camdistance * 1.03f)) {
                float k = g_camdistance / d;
                if (logs < 12) { logs++; fprintf(stderr, "[cam] distance %.1f -> %.1f\n", (double)d, (double)g_camdistance); fflush(stderr); }
                E[0] = T[0] + dx * k; E[2] = T[2] + dz * k; E[1] = T[1] + dy * k;
            } else if (logs > 0 && logs < 20) { logs++; fprintf(stderr, "[cam] distance holds at %.1f\n", (double)d); fflush(stderr); }
        }
    }
    if (g_native && !g_ptr_on && !((pad.buttons & SCE_CTRL_START) && (pad.buttons & SCE_CTRL_SELECT))) {
        static unsigned prev_held;
        unsigned held = 0; int atk = 0;
        for (int i = 0; i < NB; i++) if (pad.buttons & b_mask[i]) { if (ps2_map[i] == PS2_ATTACK) atk = 1; else held |= ps2_map[i]; }
        { static int atk_frames, atk_play;    /* attack macro: tap -> R2 pressed on release; hold >= 12 frames -> R1 held (charge) */
          if (atk) { if (atk_frames == 0) atk_play = g_play; atk_frames++; if (atk_frames >= 12) { P[1] |= 0x800; if (atk_frames == 12) P[2] |= 0x800; } }
          else { if (atk_frames > 0 && atk_frames < 12 && atk_play == g_play) P[2] |= 0x200; atk_frames = 0; } }   /* update193: a press begun in gameplay does not land in a menu that opened meanwhile */
        SceTouchData bt; memset(&bt, 0, sizeof bt);
        if (0 && sceTouchPeek(SCE_TOUCH_PORT_BACK, &bt, 1) > 0) for (int i = 0; i < (int)bt.reportNum; i++) held |= bt.report[i].x < 960 ? ps2_rear_l : ps2_rear_r;
        P[1] |= held;                       /* +4: buttons held */
        P[2] |= held & ~prev_held;          /* +8: pressed this frame */
        prev_held = held;
        float lx = (pad.lx - 128) / 127.f, ly = (pad.ly - 128) / 127.f, rx = (pad.rx - 128) / 127.f, ry = (pad.ry - 128) / 127.f;
        if (DPAD_MOVE && (pad.buttons & (SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) && !(ps2_map[B_UP] | ps2_map[B_DOWN] | ps2_map[B_LEFT] | ps2_map[B_RIGHT])) {
            float dx = (pad.buttons & SCE_CTRL_RIGHT ? 1.f : 0.f) - (pad.buttons & SCE_CTRL_LEFT ? 1.f : 0.f);
            float dy = (pad.buttons & SCE_CTRL_DOWN ? 1.f : 0.f) - (pad.buttons & SCE_CTRL_UP ? 1.f : 0.f);
            float dm = sqrtf(dx * dx + dy * dy); if (dm > 0) { lx = dx / dm; ly = dy / dm; } }
        float lm = sqrtf(lx * lx + ly * ly), rm = sqrtf(rx * rx + ry * ry);
        { static int was_play;   /* update193: when gameplay stops, centre both sticks once - otherwise the game kept the last
                                  * value we wrote (e.g. walking into the portal) and the menu scrolled to "quit" by itself */
          if (!g_play && was_play) { float *F = (float *)P; for (int o = 0x1c; o <= 0x30; o += 4) F[o / 4] = 0.f; }
          was_play = g_play; }
        if (!g_play) { lm = rm = 0.f; }
        if (lm > pad_dead) { if (lm > 1.f) { lx /= lm; ly /= lm; lm = 1.f; }
            float k = (lm - pad_dead) / (1.f - pad_dead) / lm;   /* rescale past the dead zone */
            float vx = lx * k * ns_lscale, vy = ly * k * ns_lscale, vm = sqrtf(vx * vx + vy * vy);
            float *F = (float *)P; F[0x1c / 4] = vx; F[0x20 / 4] = vy; F[0x24 / 4] = vm > 1.f ? 1.f : vm; }
        /* camera: the game's camera code (0x73d80) ignores each axis below 0.5 and turns by (value - 0.5). So every axis
         * past the dead zone starts at 0.5 and adds |stick|^curve * (rscale - 0.5): no dead band, rscale = top speed. */
        if (rm > pad_dead) {
            float ax[2] = { rx, ns_rinv_y ? -ry : ry }, out[2];
            for (int k = 0; k < 2; k++) { float a = ax[k] < 0 ? -ax[k] : ax[k];
                if (a <= pad_dead * 0.7f) { out[k] = 0.f; continue; }
                float lin = (a - pad_dead * 0.7f) / (1.f - pad_dead * 0.7f); if (lin > 1.f) lin = 1.f;
                float v = 0.5f + powf(lin, ns_rcurve) * (ns_rscale - 0.5f); out[k] = ax[k] < 0 ? -v : v; }
            float *F = (float *)P; F[0x28 / 4] = out[0]; F[0x2c / 4] = out[1]; F[0x30 / 4] = 1.f; }
        else if (g_cam_nudge > 0) { float *F = (float *)P; F[0x28 / 4] = (g_cam_nudge & 1) ? 0.53f : -0.53f; F[0x2c / 4] = 0.f; F[0x30 / 4] = 1.f; g_cam_nudge--; }
        /* quick turn (D-pad down): rotate the player by pi with the game's own turn function 0x2e70c(obj, angle) - the one
         * the camera code calls - on obj = *(*(nl 0x260434) + 0x14) */
        { static int prev_qt, left; int qt = (pad.buttons & b_mask[g_qt_btn]) != 0;
          if (qt && !prev_qt && !left) left = g_qt_frames < 1 ? 1 : g_qt_frames;     /* spread the half turn over a few frames */
          if (left) { uint32_t G = *(volatile uint32_t *)(uintptr_t)gvm(0x260434);
              uint32_t obj = (G >= 0x81000000u && G < 0xa0000000u) ? *(volatile uint32_t *)(uintptr_t)(G + 0x14) : 0;
              int n = g_qt_frames < 1 ? 1 : g_qt_frames;
              if (obj >= 0x81000000u && obj < 0xa0000000u) { float step = 3.14159265f / (float)n; uint32_t bits; memcpy(&bits, &step, 4);
                  guest_call2((void *)(uintptr_t)(gvm(0x2e70c) | 1), obj, bits); left--; } else left = 0; }
          prev_qt = qt; }
        /* auto-centre (D-pad up): call the game's re-centre 0x76270(cam), cam = *(*(nl 0x260434..0x260454) + 4) - what the
         * double-tap code (0xbc64) and 0x4612e do. (Pressing key-config slot 8 instead opened CONFIG, update139.) */
        { static int prev_ac; int ac = (pad.buttons & b_mask[g_ac_btn]) != 0;
          if (ac && !prev_ac) { uint32_t O = *(volatile uint32_t *)(uintptr_t)gvm(0x260454);
              uint32_t cam = (O >= 0x81000000u && O < 0xa0000000u) ? *(volatile uint32_t *)(uintptr_t)(O + 4) : 0;
              if (cam >= 0x81000000u && cam < 0xa0000000u) {
                  { static int dumps; if (dumps < 3) { dumps++;    /* camera object dump (to find the follow distance) */
                      fprintf(stderr, "[cam] obj %08x:", cam);
                      for (int i = 0; i < 0x140 / 4; i++) { uint32_t v = ((volatile uint32_t *)(uintptr_t)cam)[i]; float f; memcpy(&f, &v, 4);
                          if ((v & 0x7f800000) && (v & 0x7f800000) != 0x7f800000 && f > -100000.f && f < 100000.f) fprintf(stderr, " %x=%.3f", i * 4, (double)f); else fprintf(stderr, " %x=#%x", i * 4, v); }
                      fprintf(stderr, "\n"); fflush(stderr); } }
                  guest_call2((void *)(uintptr_t)(gvm(0x76270) | 1), cam, 0); } }
          prev_ac = ac; }
    }
    if (g_padspy) {
        static int lines, once; static uint32_t prev[0x340 / 4]; static unsigned char noisy[0x340 / 4]; static unsigned short nchg[0x340 / 4]; static unsigned frames;
        frames++;
        if (!once) { once = 1;
            uint32_t tab = *(volatile uint32_t *)(uintptr_t)gvm(VM_NL_TABLE), po = *(volatile uint32_t *)(uintptr_t)gvm(VM_NL_PAD);
            fprintf(stderr, "[padspy] pad object %08x (nl ptr says %08x), mask table %08x:", obj, po, tab);
            if (tab >= 0x81000000u && tab < 0xa0000000u) for (int i = 0; i < 24; i++) fprintf(stderr, " %d=%x", i, ((volatile uint32_t *)(uintptr_t)tab)[i]);
            fprintf(stderr, "\n"); fflush(stderr);
            for (int i = 0; i < 0x340 / 4; i++) prev[i] = P[i];
        }
        if (lines < 6000) {
            char buf[700]; int n = 0;
            for (int i = 1; i < 0x340 / 4; i++) {
                uint32_t v = P[i];
                if (v == prev[i]) continue;
                if (++nchg[i] > 60 && nchg[i] * 2 > frames && i != 1 && i != 2) noisy[i] = 1;   /* changes almost every frame (timers): ignore */
                if (!noisy[i] && n < 640) { float f; memcpy(&f, &v, 4);
                    if ((v & 0x7f800000) && (v & 0x7f800000) != 0x7f800000 && f > -10000.f && f < 10000.f) n += snprintf(buf + n, sizeof buf - n, " +%x=%.2f", i * 4, (double)f);
                    else n += snprintf(buf + n, sizeof buf - n, " +%x=%x", i * 4, v); }
                prev[i] = v;
            }
            if (n) { lines++; fprintf(stderr, "[padspy] f%u btn=%08x%s\n", frames, pad.buttons, buf); fflush(stderr); }
        }
    }
    gl_note_padhook(h0, h1 - h0, gl_prof_now() - h1);
    return r;
}
__attribute__((naked, noinline)) void pad_hook_entry(void) {   /* guest calls this like Pad::Update(pad): align the stack, call C */
    __asm__ volatile(".syntax unified\n"
        "push {r4, lr}\n"
        "mov r4, sp\n"
        "bic r3, r4, #7\n"   /* r0-r2 carry the guest arguments */
        "mov sp, r3\n"
        "bl pad_hook_c\n"
        "mov sp, r4\n"
        "pop {r4, pc}\n");
}
/* ---------------- camera hook ----------------
 * 0x2cc7c calls the camera update 0x75090(O) (O = *(nl 0x260454), the camera controller; cam = *(O + 4)). The update
 * writes the eye (+0x7c), the look-at target (+0x94) and the render position (+0x48 = eye + shake, see 0x76f5a) that the
 * view is built from. Right after it, in follow mode ((*O & 0x20) == 0), the render position is moved further back
 * along the target->eye line (camzoom) and up (camraise). The camera's own state is untouched, so nothing accumulates. */
#define VM_CAM_CALL   0x2cc7cu
#define VM_CAM_UPDATE 0x75090u
#define VM_CAVE2      (VM_CAVE + 8)
/* Camera clipping (update183). The extra pull-back is done in GL and knows nothing about the level, so each frame we ask
 * the game's own collision where the pulled-back eye may go: 0x3ad5c(origin, offset, &radius) is the sphere sweep its
 * follow camera uses (0x767ec: origin = hero position, offset = eye - hero, radius 20.0 at 0x767be); non-zero = hit.
 * We sweep from the look-at point (cam +0x94) to the pulled-back eye; on a hit a short binary search finds how much
 * pull-back fits. Ground: the pull-back moves along the view direction, so looking up drives the camera down; gl_shims
 * adds a world-up lift so the camera never ends up lower than the game's own. World is Y-up.
 * Cutscenes: the pull-back only applies while the camera looks at the hero (target within 90 units of the hero,
 * eye 120..600 from the target); cutscene cameras look elsewhere -> g_cam_ok = 0, no pull-back at all. */
float g_pull_scale = 1.f, g_cam_cosp = 1.f, g_cam_sinp = 0.f; int g_cam_ok;
/* update188: camera rotation is exactly world-aligned (the start / after-first-person camera: level, facing +z). Then the
 * level's own modelviews look just like the HUD's (no rotation) and gl_shims' HUD test must be skipped. */
int g_view_diag;
static int guest_call3(void *fn, uintptr_t a, uintptr_t b, uintptr_t c);
int g_clip_on = 1;   /* vita.cfg camclip=0: no wall/ground sweeps (update194 test: do the sweeps disturb the floors?) */
static int cam_sweep(const float *T, const float *E, const float *D, float s, float raise, float pull, float cosp, float sinp) {
    /* eye as gl_shims will draw it: game eye + s*pull back along the view + raise along camera-up + lift along world up */
    float dh = raise * cosp + pull * s * sinp, lift = dh < 0.f ? -dh : 0.f;
    float up[3] = { 0.f, 1.f, 0.f };
    if (cosp > 0.05f) { up[0] = -D[1] * D[0] / cosp; up[1] = (1.f - D[1] * D[1]) / cosp; up[2] = -D[1] * D[2] / cosp; }
    float off[3], o[3] = { T[0], T[1], T[2] }, rad = 20.f;
    for (int k = 0; k < 3; k++) off[k] = E[k] - D[k] * pull * s + up[k] * raise - T[k];
    off[1] += lift;
    return guest_call3((void *)(uintptr_t)(gvm(0x3ad5c) | 1), (uintptr_t)o, (uintptr_t)off, (uintptr_t)&rad) != 0;
}
/* update197 test (vita.cfg camreal=1): move the game's own camera (+0x48 = position of the drawn camera) instead of
 * shifting in GL, so the game's culling sees the pulled-back camera too (floor tiles near the bottom of the screen were
 * culled by the game - they are outside the game camera's view). The offset is taken off again before the game's camera
 * update and before we read the camera, so its smoothing never sees it. */
static int g_first_person_c(void);
/* update202: the game draws from a view matrix (column-major 4x4) found at 0x9829d150 in update201's dump - its
 * rotation is the transpose of cam +0x18 and its translation is -R*pos. camreal=1 puts the pull-back into that matrix
 * itself (at the start of the frame and again at glClear) so the game's culling sees it too; GL shift is then off. */
extern int g_camreal;
static float g_sh13, g_sh14; static volatile float *g_V; static float g_Vw[3], g_Vs[3]; static int g_Vw_on; int g_vreal_ok;
static int v_matches(const volatile float *V, uint32_t cam) {
    const volatile float *M = (const volatile float *)(uintptr_t)(cam + 0x18), *P = (const volatile float *)(uintptr_t)(cam + 0x48);
    if (V[15] != 1.f || fabsf(V[3]) > 1e-4f || fabsf(V[7]) > 1e-4f || fabsf(V[11]) > 1e-4f) return 0;
    for (int c = 0; c < 3; c++) for (int r = 0; r < 3; r++) if (fabsf(V[c * 4 + r] - M[r * 4 + c]) > 0.03f) return 0;
    for (int r = 0; r < 3; r++) { float t = -(M[r * 4] * P[0] + M[r * 4 + 1] * P[1] + M[r * 4 + 2] * P[2]);
        float vt = V[12 + r]; if (g_Vw_on && V == g_V) vt += g_Vs[r];   /* undo our own shift for the comparison */
        if (fabsf(vt - t) > 60.f) return 0; }
    return 1;
}
static void v_find(uint32_t O, uint32_t cam) {
    extern void plog(const char *, ...);
    if (g_V && v_matches(g_V, cam)) return;
    static unsigned tries; if (g_V) { g_V = NULL; g_Vw_on = 0; }
    if ((tries++ % 30) != 0) return;   /* re-search at most once a second */
    SceKernelMemBlockInfo mi; memset(&mi, 0, sizeof mi); mi.size = sizeof mi;
    if (sceKernelGetMemBlockInfoByAddr((void *)(uintptr_t)O, &mi) < 0) return;
    const volatile float *p = (const volatile float *)mi.mappedBase, *e = (const volatile float *)((uint8_t *)mi.mappedBase + mi.mappedSize - 64);
    int n = 0; const volatile float *hit = NULL;
    for (; p < e; p++) if (p[15] == 1.f && v_matches(p, cam)) { if (!hit) hit = p; n++; }
    const volatile float *M = (const volatile float *)(uintptr_t)(cam + 0x18);
    int level = fabsf(M[1]) + fabsf(M[2]) + fabsf(M[4]) + fabsf(M[6]) < 1e-3f;
    if (n == 1 || (hit && !level)) g_V = (volatile float *)hit;
    plog("[vreal] search: %d matches, first %p -> %s", n, (void *)hit, g_V ? "using it" : "none");
}
void vreal_apply(void) {   /* engine thread: frame start (pad hook) and glClear */
    volatile float *V = g_V; if (!V) { g_vreal_ok = 0; return; }
    int on = g_camreal && g_cam_ok && !g_first_person_c();
    int ours = g_Vw_on && V[12] == g_Vw[0] && V[13] == g_Vw[1] && V[14] == g_Vw[2];
    if (!ours) g_Vw_on = 0;   /* the game rewrote it: fresh base */
    if (!on) { if (ours) { V[12] += g_Vs[0]; V[13] += g_Vs[1]; V[14] += g_Vs[2]; } g_Vw_on = 0; g_vreal_ok = 0; return; }
    float b0 = V[12], b1 = V[13], b2 = V[14];
    if (ours) { b0 += g_Vs[0]; b1 += g_Vs[1]; b2 += g_Vs[2]; }
    g_Vs[0] = 0.f; g_Vs[1] = g_sh13; g_Vs[2] = g_sh14;
    V[12] = b0 - g_Vs[0]; V[13] = b1 - g_Vs[1]; V[14] = b2 - g_Vs[2];
    g_Vw[0] = V[12]; g_Vw[1] = V[13]; g_Vw[2] = V[14]; g_Vw_on = 1; g_vreal_ok = 1;
}
int g_camreal = 1; static float g_dW[3], g_dA[3]; static int g_dA_on; static uint32_t g_dA_cam;
static void cam_undo(void) {
    if (!g_dA_on) return;
    volatile float *R = (volatile float *)(uintptr_t)(g_dA_cam + 0x48); for (int k = 0; k < 3; k++) R[k] -= g_dA[k]; g_dA_on = 0;
}
static void cam_apply(uint32_t cam) {
    if (1 || !g_camreal || !g_cam_ok || g_first_person_c() || !(cam >= 0x81000000u && cam < 0xa0000000u)) return;   /* update202: R move had no effect */
    volatile float *R = (volatile float *)(uintptr_t)(cam + 0x48); for (int k = 0; k < 3; k++) { g_dA[k] = g_dW[k]; R[k] += g_dA[k]; }
    g_dA_cam = cam; g_dA_on = 1;
}
static void cam_clip_update(uint32_t O, uint32_t cam) {
    extern float gl_campull(void), gl_camraise(void);
    /* update186: use the camera's actual transform (what is drawn), not the desired eye/target (+0x7c/+0x94), which the
     * game leaves stale after first person and at the start until the right stick moves: cam +0x38 = its Z axis (points
     * from the target back to the eye), +0x48 = its position. The look-at point is found later as the spot on the view
     * ray nearest the hero. */
    volatile float *Rv = (volatile float *)(uintptr_t)(cam + 0x48), *Zv = (volatile float *)(uintptr_t)(cam + 0x38);
    { volatile float *M = (volatile float *)(uintptr_t)(cam + 0x18);   /* rotation rows at +0x18/+0x28/+0x38 */
      float off = fabsf(M[1]) + fabsf(M[2]) + fabsf(M[4]) + fabsf(M[6]) + fabsf(M[8]) + fabsf(M[9]);
      g_view_diag = off < 2e-3f && M[0] > 0.f && M[5] > 0.f && M[10] > 0.f; }
    float E[3] = { Rv[0], Rv[1], Rv[2] }, T[3] = { Rv[0], Rv[1], Rv[2] }, Dn[3] = { -Zv[0], -Zv[1], -Zv[2] };
    float zl = sqrtf(Dn[0] * Dn[0] + Dn[1] * Dn[1] + Dn[2] * Dn[2]);
    int ok = zl > 0.9f && zl < 1.1f;
    float hx = 0, hy = 0, hz = 0, d = 0, fx = 0, fy = 0, fz = 0;
    if (ok) {   /* hero position: *(*(*(nl 0x260434) + 0x14) + 0x20) + 0xc (what the follow camera reads, 0x766e8) */
        uint32_t G = *(volatile uint32_t *)(uintptr_t)gvm(0x260434), ob = 0, tr = 0;
        if (G >= 0x81000000u && G < 0xa0000000u) ob = *(volatile uint32_t *)(uintptr_t)(G + 0x14);
        if (ob >= 0x81000000u && ob < 0xa0000000u) tr = *(volatile uint32_t *)(uintptr_t)(ob + 0x20);
        if (tr >= 0x81000000u && tr < 0xa0000000u) {
            volatile float *H = (volatile float *)(uintptr_t)(tr + 0xc); hx = H[0]; hy = H[1]; hz = H[2];
            for (int k = 0; k < 3; k++) Dn[k] /= zl;
            d = (hx - E[0]) * Dn[0] + (hy - E[1]) * Dn[1] + (hz - E[2]) * Dn[2];   /* along the view ray to the hero */
            for (int k = 0; k < 3; k++) T[k] = E[k] + Dn[k] * d;
            float dx = T[0] - hx, dy = T[1] - hy, dz = T[2] - hz;
            ok = d > 100.f && d < 700.f && dx * dx + dy * dy + dz * dz < 160.f * 160.f;   /* looking at the hero = gameplay */
            fx = T[0] - E[0]; fy = T[1] - E[1]; fz = T[2] - E[2];
        } else ok = 0;
    }
    if (!ok) { g_cam_ok = 0; g_pull_scale = 0.f; }
    else {
        float D[3] = { fx / d, fy / d, fz / d };
        g_cam_sinp = -D[1]; g_cam_cosp = sqrtf(fmaxf(0.f, 1.f - g_cam_sinp * g_cam_sinp));
        float pull = gl_campull(), raise = gl_camraise(), want = 1.f;
        if (g_clip_on && pull > 0.f && cam_sweep(T, E, D, 1.f, raise, pull, g_cam_cosp, g_cam_sinp)) {
            float lo = 0.f, hi = 1.f;
            for (int it = 0; it < 4; it++) { float mid = (lo + hi) * 0.5f; if (cam_sweep(T, E, D, mid, raise, pull, g_cam_cosp, g_cam_sinp)) hi = mid; else lo = mid; }
            want = lo;
        }
        /* update184: no snapping. Pulling in is quick but smooth (~6 frames); after any pull-in the camera holds for
         * ~0.7 s before easing back out, so at the ground it settles instead of bouncing in and out every few frames. */
        static int hold;
        if (!g_cam_ok) { g_pull_scale = want; hold = 0; }        /* coming out of a cutscene: no easing */
        else if (want < g_pull_scale - 0.01f) { g_pull_scale += (want - g_pull_scale) * 0.3f; hold = 20; }
        else if (hold > 0) hold--;
        else g_pull_scale += (want - g_pull_scale) * 0.05f;       /* clear for a while: ease back out */
        g_cam_ok = 1;
        { float pe = pull * g_pull_scale, dh = raise * g_cam_cosp + pe * g_cam_sinp, lift = dh < 0.f ? -dh : 0.f;   /* world offset (as gl_shims draws it) */
          float up[3] = { 0.f, 1.f, 0.f };
          if (g_cam_cosp > 0.05f) { up[0] = -D[1] * D[0] / g_cam_cosp; up[1] = (1.f - D[1] * D[1]) / g_cam_cosp; up[2] = -D[1] * D[2] / g_cam_cosp; }
          for (int k = 0; k < 3; k++) g_dW[k] = -D[k] * pe + up[k] * raise; g_dW[1] += lift; }
        { float pe = pull * g_pull_scale, dh = raise * g_cam_cosp + pe * g_cam_sinp, e = dh < 0.f ? -dh : 0.f;
          g_sh13 = raise + e * g_cam_cosp; g_sh14 = pe + e * g_cam_sinp; }   /* eye-space: view[13] -= g_sh13, view[14] -= g_sh14 */
    }
    static unsigned n; if ((++n % 60) == 0) { extern void plog(const char *, ...);
        plog("[cam] ok %d flags %x dist %d pull %d%% pitch %d tgt-hero %d,%d,%d", g_cam_ok, *(volatile uint32_t *)(uintptr_t)O, (int)d,
             (int)(g_pull_scale * 100.f), (int)(asinf(g_cam_sinp) * 57.3f), (int)(T[0] - hx), (int)(T[1] - hy), (int)(T[2] - hz)); }
}
/* update187: the game only runs its camera update (0x2cc7c) while the hero's "camera dirty" bit (+0x24 bit 0) is set -
 * after first person and at the start of story mode it stays clear until the right stick moves, so anything driven by
 * that call stayed off. This runs every frame from the pad hook instead: gameplay = the game's run flags
 * (**(nl 0x26045c) & 3, the same test 0x2cc4c makes before any camera work) and third person (*O & 0x20 clear). */
int g_first_person;
volatile unsigned g_follow_tick;
/* update198 diagnostic: where else does the camera live? Every ~10 s of gameplay, scan the game heap for copies of the
 * camera position (cam +0x48), the desired eye (+0x7c) and target (+0x94): 3 consecutive floats, exact bits. */
static void scan_range(const char *rn, const uint8_t *lo, uint32_t len, uint32_t cam) {
    extern void plog(const char *, ...);
    static const int offs[3] = { 0x48, 0x18, 0x38 }; static const char *nm[3] = { "pos", "rotX", "col0" };
    plog("[scan] %s %p +%u MB", rn, lo, len >> 20);
    for (int w = 0; w < 3; w++) {
        const uint32_t *v = (const uint32_t *)(uintptr_t)(cam + offs[w]); uint32_t a = v[0], b = v[1], c = v[2]; int hits = 0;
        if (w == 2) { const uint32_t *M = (const uint32_t *)(uintptr_t)(cam + 0x18); a = M[0]; b = M[4]; c = M[8]; }   /* first column = view matrix row */
        if (!a && !b) continue;
        const uint32_t *p = (const uint32_t *)(lo + 48), *e = (const uint32_t *)(lo + len - 96);
        for (; p < e; p++) if (*p == a && p[1] == b && p[2] == c) {
            uintptr_t at = (uintptr_t)p; if (at == cam + offs[w]) continue;
            const float *f = (const float *)p;
            if (at >= cam && at < cam + 0xb0) continue;
            plog("[scan] %s copy at %08x (cam%+d)  -8..: %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f | %.3f %.3f %.3f | +3..: %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f",
                 nm[w], (unsigned)at, (int)(at - cam), f[-8], f[-7], f[-6], f[-5], f[-4], f[-3], f[-2], f[-1], f[0], f[1], f[2],
                 f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17], f[18]);
            if (++hits >= 12) break;
        }
        plog("[scan] %s in %s: %d copies", nm[w], rn, hits);
    }
}
static void dump16(const char *nm, uint32_t a) {
    extern void plog(const char *, ...); SceKernelMemBlockInfo mi; memset(&mi, 0, sizeof mi); mi.size = sizeof mi;
    if (sceKernelGetMemBlockInfoByAddr((void *)(uintptr_t)a, &mi) < 0) return;
    const float *f = (const float *)(uintptr_t)a;
    plog("[dump] %s %08x: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.2f %.2f %.2f %.3f | %.2f %.2f %.2f %.2f", nm, a,
         f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17], f[18], f[19]);
}
static void cam_scan(uint32_t O, uint32_t cam) {
    /* update201: candidates from update200: a view matrix (translation = -camera position) near 0x9829d15c, and a
     * position + right-vector pair at O+0x2804 that trails the camera by ~40 units */
    dump16("view?", 0x9829d15c); dump16("view?-0x40", 0x9829d11c); dump16("O+27f4", O + 0x27f4);
    extern void sys_heap_info(uint8_t **base, uint32_t *used); extern void plog(const char *, ...);
    uint8_t *hb; uint32_t hu; sys_heap_info(&hb, &hu);
    { const float *c = (const float *)(uintptr_t)cam;
      plog("[scan] cam mat %.3f %.3f %.3f | %.3f %.3f %.3f | %.3f %.3f %.3f | pos %.2f %.2f %.2f  eye %.2f %.2f %.2f  tgt %.2f %.2f %.2f",
           c[6], c[7], c[8], c[10], c[11], c[12], c[14], c[15], c[16], c[18], c[19], c[20], c[31], c[32], c[33], c[37], c[38], c[39]); }
    plog("[scan] O %08x cam %08x pos %.2f %.2f %.2f", O, cam,
         ((float *)(uintptr_t)(cam + 0x48))[0], ((float *)(uintptr_t)(cam + 0x48))[1], ((float *)(uintptr_t)(cam + 0x48))[2]);
    if (hb && hu > 64) scan_range("sbrk", hb, hu, cam);
    uintptr_t done[2] = { 0, 0 }; uint32_t addrs[2] = { cam, O };
    for (int k = 0; k < 2; k++) {
        SceKernelMemBlockInfo mi; memset(&mi, 0, sizeof mi); mi.size = sizeof mi;
        if (sceKernelGetMemBlockInfoByAddr((void *)(uintptr_t)addrs[k], &mi) < 0) { plog("[scan] no block for %08x", addrs[k]); continue; }
        uintptr_t b = (uintptr_t)mi.mappedBase; if (b == done[0] || b == done[1]) continue; done[k] = b;
        uint32_t len = mi.mappedSize; if (len > (256u << 20)) len = 256u << 20;
        scan_range(k ? "block(O)" : "block(cam)", (const uint8_t *)b, len, cam);
    }
}
static int g_first_person_c(void) { return g_first_person; }
static void cam_frame(void) {
    cam_undo();
    uint32_t Op = *(volatile uint32_t *)(uintptr_t)gvm(0x260454), Fp = *(volatile uint32_t *)(uintptr_t)gvm(0x26045c);
    if (!(Op >= 0x81000000u && Op < 0xa0000000u && Fp >= 0x81000000u && Fp < 0xa0000000u)) { g_cam_ok = 0; g_play = 0; return; }
    uint32_t flags = *(volatile uint32_t *)(uintptr_t)Op, cam = *(volatile uint32_t *)(uintptr_t)(Op + 4);
    int run = (*(volatile uint8_t *)(uintptr_t)Fp & 3) != 0;
    { int play = run; if (play != g_play) { extern void plog(const char *, ...); plog("[play] %d (run flags %x)", play, *(volatile uint8_t *)(uintptr_t)Fp); } g_play = play; }
    g_first_person = (flags & 0x20) != 0;
    if (run && !g_first_person && cam >= 0x81000000u && cam < 0xa0000000u) { cam_clip_update(Op, cam); g_follow_tick++; cam_apply(cam); if (g_camreal) v_find(Op, cam);
        { static unsigned sc; if (0 && g_cam_ok && (++sc % 300) == 150) cam_scan(Op, cam); } }
    else { g_cam_ok = 0; if (run && g_first_person) g_follow_tick++; }   /* first person still counts as gameplay (FOV) */
    vreal_apply();
}
__attribute__((used)) int cam_hook_c(uint32_t O, uint32_t a1) {   /* 0x75090(O, a1): a1 = the caller's r4 (update142+174 crash: passed 0) */
    cam_undo();
    int r = guest_call2((void *)(uintptr_t)(gvm(VM_CAM_UPDATE) | 1), O, a1);
    if (O >= 0x81000000u && O < 0xa0000000u && !(*(volatile uint32_t *)(uintptr_t)O & 0x20)) cam_apply(*(volatile uint32_t *)(uintptr_t)(O + 4));
    if (O >= 0x81000000u && O < 0xa0000000u) {
        uint32_t flags = *(volatile uint32_t *)(uintptr_t)O, cam = *(volatile uint32_t *)(uintptr_t)(O + 4);
        g_first_person = (flags & 0x20) != 0; (void)cam;   /* pull-back/clip: cam_frame(), every frame from the pad hook */
        if (!g_first_person && cam >= 0x81000000u && cam < 0xa0000000u && (g_camzoom != 1.f || g_camraise != 0.f)) {
            volatile float *E = (volatile float *)(uintptr_t)(cam + 0x7c), *T = (volatile float *)(uintptr_t)(cam + 0x94), *R = (volatile float *)(uintptr_t)(cam + 0x48);
            float sx = R[0] - E[0], sy = R[1] - E[1], sz = R[2] - E[2];   /* keep the game's camera shake */
            R[0] = T[0] + (E[0] - T[0]) * g_camzoom + sx;
            R[1] = T[1] + (E[1] - T[1]) * g_camzoom + sy + g_camraise;
            R[2] = T[2] + (E[2] - T[2]) * g_camzoom + sz;
        }
    }
    return r;
}
__attribute__((naked, noinline)) void cam_hook_entry(void) {
    __asm__ volatile(".syntax unified\n"
        "push {r4, lr}\n"
        "mov r4, sp\n"
        "bic r3, r4, #7\n"   /* r0-r2 carry the guest arguments */
        "mov sp, r3\n"
        "bl cam_hook_c\n"
        "mov sp, r4\n"
        "pop {r4, pc}\n");
}
static uint32_t enc_bl(uint32_t src, uint32_t dst) {   /* Thumb-2 BL (src = address of the instruction) */
    int32_t off = (int32_t)(dst - (src + 4));
    uint32_t S = (off >> 24) & 1, I1 = (off >> 23) & 1, I2 = (off >> 22) & 1, imm10 = (off >> 12) & 0x3ff, imm11 = (off >> 1) & 0x7ff;
    uint32_t J1 = (~I1 ^ S) & 1, J2 = (~I2 ^ S) & 1;
    uint16_t h1 = 0xf000 | (S << 10) | imm10, h2 = 0xd000 | (J1 << 13) | (J2 << 11) | imm11;
    return (uint32_t)h1 | ((uint32_t)h2 << 16);
}
/* Frame skip. The game's frame limiter (end of the frame function, vm 0xaec14..) measures each frame; when one takes
 * >= 1.5x the budget (1000/fps ms) it sets a skip counter (global, max 3) and the next frame(s) run the update without
 * drawing. A skipped frame folded into the next shown frame makes that one >= 1.5x too -> self-sustaining 'tick'
 * (update148-152: 2 'execute' per slow frame). The two stores of the counter (0xaecb4, 0xaecbc) become NOPs:
 * slow frames just run slow, like on the PS2. vita.cfg frameskip=1 keeps the game's original behaviour. */
static void frameskip_patch(macho_t *m) {
    int keep = 0; FILE *f = fopen("ux0:data/baroque/vita.cfg", "r");
    if (f) { char line[128]; int v; while (fgets(line, sizeof line, f)) if (sscanf(line, "frameskip=%d", &v) == 1) keep = v; fclose(f); }
    if (keep) { fprintf(stderr, "[frameskip] game frame skipping kept (frameskip=1)\n"); return; }
    static const uint32_t at[2] = { 0xaecb4, 0xaecbc };
    for (int i = 0; i < 2; i++) {
        uint16_t *p = (uint16_t *)(m->base + (at[i] - m->vm_low));
        if (*p != 0x6020) { fprintf(stderr, "[frameskip] unexpected code at %x (%04x) - not patched\n", at[i], *p); return; }
    }
    for (int i = 0; i < 2; i++) *(uint16_t *)(m->base + (at[i] - m->vm_low)) = 0xbf00;   /* str r0, [r4] -> nop */
    fprintf(stderr, "[frameskip] game frame skipping disabled\n"); fflush(stderr);
}
/* Personal unlock for the in-app purchase (vita.cfg unlock=1, off by default).
 * The iOS game asks the App Store about its IAP (jp.co.sting.baroque.product001), and the store is gone, so there is no way
 * to restore it here. checkProductUnlock: (vm 0x70ec, BOOL return) compares a stored token with one built from the install path;
 * with unlock=1 it is replaced by "movs r0,#1; bx lr". Original bytes are checked first; nothing happens without the switch. */
static void unlock_patch(macho_t *m) {
    int on = 0; FILE *f = fopen("ux0:data/baroque/vita.cfg", "r");
    if (f) { char line[128]; int v; while (fgets(line, sizeof line, f)) if (sscanf(line, "unlock=%d", &v) == 1) on = v; fclose(f); }
    if (!on) return;
    uint16_t *p = (uint16_t *)(m->base + (0x70ec - m->vm_low));
    if (p[0] != 0xb5f0 || p[1] != 0xaf03) { fprintf(stderr, "[unlock] unexpected code at 70ec (%04x %04x) - not patched\n", p[0], p[1]); return; }
    p[0] = 0x2001; p[1] = 0x4770;                  /* movs r0, #1 ; bx lr */
    fprintf(stderr, "[unlock] checkProductUnlock: forced to YES (unlock=1)\n"); fflush(stderr);
}
static void pad_patch(macho_t *m) {
    frameskip_patch(m);
    unlock_patch(m);
    g_vm_low = m->vm_low; g_pad_upd = gvm(VM_PAD_UPDATE);
    uint8_t *call = m->base + (VM_PAD_CALL - m->vm_low), *cave = m->base + (VM_CAVE - m->vm_low);
    uint32_t cur; memcpy(&cur, call, 4);
    if (cur != enc_bl(VM_PAD_CALL, VM_PAD_UPDATE)) { fprintf(stderr, "[padhook] call site does not match (%08x) - not hooked\n", cur); return; }
    uint32_t ins = 0xf000f8dfu;                    /* ldr.w pc, [pc, #0] */
    uint32_t tgt = (uint32_t)(uintptr_t)pad_hook_entry | 1;
    memcpy(cave, &ins, 4); memcpy(cave + 4, &tgt, 4);
    uint32_t bl = enc_bl(VM_PAD_CALL, VM_CAVE); memcpy(call, &bl, 4);
    g_pad_hooked = 1;
    fprintf(stderr, "[padhook] Pad::Update hooked (call %x -> cave %x -> %08x)\n", VM_PAD_CALL, VM_CAVE, tgt); fflush(stderr);
    { uint8_t *c2 = m->base + (VM_CAM_CALL - m->vm_low), *cv2 = m->base + (VM_CAVE2 - m->vm_low); uint32_t cc; memcpy(&cc, c2, 4);
      if (cc != enc_bl(VM_CAM_CALL, VM_CAM_UPDATE)) { fprintf(stderr, "[camhook] call site does not match (%08x) - not hooked\n", cc); return; }
      uint32_t t2 = (uint32_t)(uintptr_t)cam_hook_entry | 1; memcpy(cv2, &ins, 4); memcpy(cv2 + 4, &t2, 4);
      uint32_t b2 = enc_bl(VM_CAM_CALL, VM_CAVE2); memcpy(c2, &b2, 4);
      fprintf(stderr, "[camhook] camera update hooked\n"); fflush(stderr); }
}

/* Calls into guest code save r9 (scratch on iOS armv7, callee-saved for us). Without this the guest initializers
 * clobbered the format-string pointer the init loop kept in r9 (update121/122 crashed in fprintf). */
__attribute__((naked, noinline)) int guest_call2(void *fn, uintptr_t a, uintptr_t b) {
    __asm__ volatile(".syntax unified\n"
        "push {r4, r5, r9, lr}\n"
        "mov r4, r0\n"
        "mov r0, r1\n"
        "mov r1, r2\n"
        "blx r4\n"
        "pop {r4, r5, r9, pc}\n");
}
static __attribute__((naked, noinline)) int guest_call3(void *fn, uintptr_t a, uintptr_t b, uintptr_t c) {
    __asm__ volatile(".syntax unified\n"
        "push {r4, r5, r9, lr}\n"
        "mov r4, r0\n"
        "mov r0, r1\n"
        "mov r1, r2\n"
        "mov r2, r3\n"
        "blx r4\n"
        "pop {r4, r5, r9, pc}\n");
}
#undef fflush
static int g_synclog;
int bq_fflush(FILE *f) { if (f == stderr && !g_synclog) return 0; return fflush(f); }
static void *log_flusher(void *arg) {   /* writes the buffered log from core 0 at low priority */
    (void)arg;
    extern int sceKernelChangeThreadPriority(int thid, int prio) __attribute__((weak));
    extern int sceKernelChangeThreadCpuAffinityMask(int thid, int mask) __attribute__((weak));
    if (sceKernelChangeThreadPriority) sceKernelChangeThreadPriority(0, 190);
    if (sceKernelChangeThreadCpuAffinityMask) sceKernelChangeThreadCpuAffinityMask(0, 0x10000);
    for (;;) { usleep(250000); fflush(stderr); }
    return NULL;
}
int main(void) {
    FILE *log = freopen("ux0:data/baroque/loader.txt", "w", stderr); (void)log;
    scePowerSetArmClockFrequency(444); scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222); scePowerSetGpuXbarClockFrequency(166);
    { FILE *cf = fopen("ux0:data/baroque/vita.cfg", "r");
      if (cf) { char line[128]; int v; while (fgets(line, sizeof line, cf)) if (sscanf(line, "synclog=%d", &v) == 1) g_synclog = v; fclose(cf); } }
    if (g_synclog) setvbuf(stderr, NULL, _IONBF, 0);
    else { static char logbuf[256 * 1024]; setvbuf(stderr, logbuf, _IOFBF, sizeof logbuf);
           pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 0x4000); pthread_create(&th, &at, log_flusher, NULL); }
    stdout = stderr;   /* guest puts/printf also land in log.txt */
    fprintf(stderr, "[baroque] BUILD update216 %s %s", __DATE__, __TIME__);
#ifdef NO_FILE_TRACE
    fprintf(stderr, " NO_FILE_TRACE");
#endif
#ifdef NO_CALL_TRACE
    fprintf(stderr, " NO_CALL_TRACE");
#endif
    fprintf(stderr, "\n");
    const char *path = "ux0:data/baroque/BAROQUE";   /* the Mach-O from Payload/BAROQUE.app */
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) { fprintf(stderr, "cannot open %s (%08x)\n", path, fd); return 1; }
    SceOff len = sceIoLseek(fd, 0, SCE_SEEK_END); sceIoLseek(fd, 0, SCE_SEEK_SET);
    uint8_t *f = malloc(len); sceIoRead(fd, f, len); sceIoClose(fd);

    macho_t m;
    int r = macho_parse(&m, f, len);
    if (r) { fprintf(stderr, "parse failed %d\n", r); return 2; }
    m.final_base = LOAD_BASE;
    if (macho_map(&m, f) || macho_rebase(&m, f) || macho_bind(&m)) { fprintf(stderr, "map/rebase/bind failed\n"); return 3; }
    objc_rt_init(&m);   /* classes + selector fixups must be applied before the image is committed */
    pad_patch(&m);
    r = commit_image(&m);
    fprintf(stderr, "image committed (%d), rebased %u, bound %u\n", r, m.n_rebased, m.n_bound); fflush(stderr);
    if (r) return 4;

    sys_preallocate_heap();
    gl_init();
    /* Milestone 1: static initializers, then main() directly (skip crt `start`). */
    for (uint32_t i = 0; i < m.mod_init_count; i++) {
        uint32_t fn = macho_ptr(&m, m.mod_init_addr)[i];
        fprintf(stderr, "init %u/%u @ %08x\n", i + 1, m.mod_init_count, fn); fflush(stderr);
        guest_call2((void *)(uintptr_t)fn, 0, 0);
    }
    int (*guest_main)(int, char **) = (void *)(uintptr_t)(LOAD_BASE + (0x4508 - m.vm_low) + 1);   /* Thumb */
    char *argv[] = {"BAROQUE", NULL};
    sys_start_watchdog();
    fprintf(stderr, "calling main\n"); fflush(stderr);
    int rc = guest_call2((void *)guest_main, 1, (uintptr_t)argv);
    fprintf(stderr, "main returned %d\n", rc);
    return rc;
}
