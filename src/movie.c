/* Movie playback (the three intro/event videos) through the Vita's SceAvPlayer.
 *
 * vita.cfg:  movies=1   turns it on (default off: the game's movie request is answered with an instant "finished", as before)
 *            movieuv=1  swap the chroma order if the colours look wrong (default 0 = V first, the order SceAvPlayer hands out)
 *
 * Flow: objc_rt.c calls movie_start(path) when the game asks for a movie. A host thread pulls video and audio from the player,
 * converts each video frame to RGBA and publishes it; gl_shims.c uploads it and draws it 4:3 centred instead of the game image.
 * When the movie ends (or START / X / O is pressed) movie_state() becomes 2 and objc_rt.c delivers the game's "finished" notification.
 * Anything that goes wrong returns 0 / ends at once, so the game just carries on as it did before.
 * Never touches the game thread: no memory-card I/O happens on it (only the SceAvPlayer's own reader threads read the file). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <malloc.h>
#include <pthread.h>
#include <psp2/types.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/sysmodule.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#ifndef BQ_NO_AVPLAYER
#include <psp2/avplayer.h>
#endif

static int g_enabled, g_uvswap;
void movie_set_enabled(int v) { g_enabled = v; }
void movie_set_uvswap(int v) { g_uvswap = v; }
int movie_enabled(void) { return g_enabled; }

static volatile int g_state;                 /* 0 idle, 1 playing, 2 finished (waiting to be collected) */
int movie_state(void) { return g_state; }
void movie_reset(void) { if (g_state == 2) g_state = 0; }

#define MW 640
#define MH 480
static uint32_t *g_buf[2];                   /* RGBA frames: the thread writes g_buf[w], the renderer reads the published one */
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_pub = -1, g_taken = -1, g_w, g_h;

/* The renderer calls this once per presented frame: returns the newest unseen frame or NULL. */
const void *movie_take_frame(int *w, int *h) {
    const void *r = NULL;
    pthread_mutex_lock(&g_mx);
    if (g_pub >= 0 && g_pub != g_taken) { g_taken = g_pub; r = g_buf[g_pub]; *w = g_w; *h = g_h; }
    pthread_mutex_unlock(&g_mx);
    return r;
}
int movie_have_frame(void) { return g_pub >= 0; }

#ifndef BQ_NO_AVPLAYER
static void *av_alloc(void *a, uint32_t align, uint32_t size) { (void)a; return memalign(align < 8 ? 8 : align, size); }
static void av_free(void *a, void *p) { (void)a; free(p); }
/* Decoded video frames: the decoder needs GPU-visible, physically contiguous memory. vitaGL claims nearly all of it at start-up, so the
 * frames come out of vitaGL's own pools (VRAM first, then its physically contiguous RAM); plain kernel blocks are the last resort. */
extern void *vglAlloc(uint32_t size, int type) __attribute__((weak));   /* type: 0 = VRAM, 2 = PHYCONT (vitaGL.h vglMemType) */
extern void vglFree(void *addr) __attribute__((weak));
typedef struct { void *raw, *base; SceUID uid; int kind; } FrameMem;      /* kind: 0 vitaGL vram, 1 vitaGL phycont, 2 kernel block */
static FrameMem g_fm[16];
static void *av_alloc_frame(void *a, uint32_t align, uint32_t size) {
    (void)a; if (align < 256) align = 256;
    static const char *const names[3] = { "vitaGL vram", "vitaGL phycont", "kernel block" };
    static int good = -1;
    for (int i = 0; i < 16; i++) if (!g_fm[i].base) {
        for (int k = (good >= 0 ? good : 0); k < 3; k++) {
            void *raw = NULL, *base = NULL; SceUID uid = -1;
            if (k < 2) { if (!vglAlloc || !vglFree) continue; raw = vglAlloc(size + align, k == 0 ? 0 : 2); if (!raw) goto fail; base = (void *)(((uintptr_t)raw + align - 1) & ~(uintptr_t)(align - 1)); }
            else {
                uint32_t sz = (size + 0xFFFFF) & ~0xFFFFFu;
                uid = sceKernelAllocMemBlock("movie_frame", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, sz, NULL);
                if (uid < 0) goto fail;
                sceKernelGetMemBlockBase(uid, &base); raw = base;
            }
            if (good < 0) { good = k; fprintf(stderr, "[movie] frame memory: %s (%u bytes, align %u)\n", names[k], size, align); fflush(stderr); }
            g_fm[i].raw = raw; g_fm[i].base = base; g_fm[i].uid = uid; g_fm[i].kind = k; return base;
          fail:
            fprintf(stderr, "[movie] frame alloc %u from %s failed\n", size, names[k]); fflush(stderr);
            if (good >= 0) break;
        }
        return NULL;
    }
    return NULL;
}
static void av_free_frame(void *a, void *p) {
    (void)a;
    for (int i = 0; i < 16; i++) if (g_fm[i].base == p) {
        if (g_fm[i].kind < 2) { if (vglFree) vglFree(g_fm[i].raw); } else sceKernelFreeMemBlock(g_fm[i].uid);
        g_fm[i].base = NULL; return;
    }
}
static int g_ev_n;
static void av_event(void *p, int32_t id, int32_t src, void *data) {
    (void)p; (void)data;
    if (g_ev_n++ < 60) { fprintf(stderr, "[movie] event 0x%x source %d\n", (unsigned)id, (int)src); }
}

static inline uint32_t clamp8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : (uint32_t)v); }
/* 4:2:0 semi-planar (Y plane, then interleaved chroma) -> RGBA8888, BT.601 limited range */
static void convert(const uint8_t *src, int w, int h, uint32_t *dst, int swap) {
    const uint8_t *uv = src + (size_t)w * h;
    for (int y = 0; y < h; y += 2) {
        const uint8_t *y0 = src + (size_t)y * w, *y1 = y0 + w, *c = uv + (size_t)(y >> 1) * w;
        uint32_t *d0 = dst + (size_t)y * w, *d1 = d0 + w;
        for (int x = 0; x < w; x += 2) {
            int a = c[x], b = c[x + 1];
            int V = (swap ? b : a) - 128, U = (swap ? a : b) - 128;
            int rr = 409 * V + 128, gg = -100 * U - 208 * V + 128, bb = 516 * U + 128;
            int Y;
            Y = 298 * (y0[x] - 16);     d0[x]     = clamp8((Y + rr) >> 8) | (clamp8((Y + gg) >> 8) << 8) | (clamp8((Y + bb) >> 8) << 16) | 0xFF000000u;
            Y = 298 * (y0[x + 1] - 16); d0[x + 1] = clamp8((Y + rr) >> 8) | (clamp8((Y + gg) >> 8) << 8) | (clamp8((Y + bb) >> 8) << 16) | 0xFF000000u;
            Y = 298 * (y1[x] - 16);     d1[x]     = clamp8((Y + rr) >> 8) | (clamp8((Y + gg) >> 8) << 8) | (clamp8((Y + bb) >> 8) << 16) | 0xFF000000u;
            Y = 298 * (y1[x + 1] - 16); d1[x + 1] = clamp8((Y + rr) >> 8) | (clamp8((Y + gg) >> 8) << 8) | (clamp8((Y + bb) >> 8) << 16) | 0xFF000000u;
        }
    }
}

static char g_path[512];
static void *movie_thread(void *arg) {
    (void)arg;
    SceAvPlayerInitData id; memset(&id, 0, sizeof id);
    id.memoryReplacement.allocate = av_alloc; id.memoryReplacement.deallocate = av_free;
    id.memoryReplacement.allocateTexture = av_alloc_frame; id.memoryReplacement.deallocateTexture = av_free_frame;
    id.eventReplacement.eventCallback = av_event; g_ev_n = 0;
    id.basePriority = 0xA0; id.numOutputVideoFrameBuffers = 4; id.autoStart = 1; id.debugLevel = 0; id.defaultLanguage = "eng";
    int ok = 0, port = -1, frames = 0, wr = 0; uint64_t t_start = 0; unsigned prev_btn = ~0u; uint64_t loops = 0;
    SceAvPlayerHandle h = sceAvPlayerInit(&id);
    if (h == 0 || (uint32_t)h == 0x806A0001u || (uint32_t)h == 0x806A0003u) { fprintf(stderr, "[movie] sceAvPlayerInit failed 0x%x\n", h); goto done; }   /* the handle is a pointer, so values >= 0x80000000 are normal */
    { int ar = sceAvPlayerAddSource(h, g_path); fprintf(stderr, "[movie] player %p, AddSource -> 0x%x\n", (void *)(uintptr_t)h, ar); fflush(stderr); if (ar < 0) { sceAvPlayerClose(h); goto done; } }
    t_start = sceKernelGetProcessTimeWide(); ok = 1;
    for (;;) {
        SceAvPlayerFrameInfo vi, ai; int did = 0;
        uint64_t el = (sceKernelGetProcessTimeWide() - t_start) / 1000;
        if (!sceAvPlayerIsActive(h) && (frames > 0 || el > 4000)) { fprintf(stderr, "[movie] player inactive at %llu ms, %d frames\n", (unsigned long long)el, frames); break; }   /* finished (or never started) */
        if (sceAvPlayerGetVideoData(h, &vi) && vi.pData) {
            int w = (int)vi.details.video.width, hh = (int)vi.details.video.height;
            if (frames == 0) { fprintf(stderr, "[movie] first frame %dx%d at %llu ms\n", w, hh, (unsigned long long)el); fflush(stderr); }
            if (w == MW && hh == MH) {
                convert(vi.pData, w, hh, g_buf[wr], g_uvswap);
                pthread_mutex_lock(&g_mx); g_pub = wr; g_w = w; g_h = hh; pthread_mutex_unlock(&g_mx);
                wr ^= 1; frames++; did = 1;
            }
        }
        if (sceAvPlayerGetAudioData(h, &ai) && ai.pData) {
            if (port < 0) {
                int n = (int)ai.details.audio.size / (2 * (ai.details.audio.channelCount ? ai.details.audio.channelCount : 2));
                port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, n, (int)ai.details.audio.sampleRate,
                                           ai.details.audio.channelCount == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO);
                fprintf(stderr, "[movie] audio %u Hz x%u, %d samples/frame -> port %d\n", (unsigned)ai.details.audio.sampleRate,
                        (unsigned)ai.details.audio.channelCount, n, port); fflush(stderr);
            }
            if (port >= 0) sceAudioOutOutput(port, ai.pData); else sceKernelDelayThread(4000);
            did = 1;
        }
        if (!did) sceKernelDelayThread(3000);
        if ((++loops & 7) == 0) {                                                  /* START / X / O skips */
            SceCtrlData pad;
            if (sceCtrlPeekBufferPositive(0, &pad, 1) > 0) {
                unsigned b = pad.buttons, nb = b & ~prev_btn; prev_btn = b;
                if (nb & (SCE_CTRL_START | SCE_CTRL_CROSS | SCE_CTRL_CIRCLE)) { fprintf(stderr, "[movie] skipped by button\n"); break; }
            }
        }
        if (el > 400000) break;                                                    /* safety: never longer than ~6.5 min */
    }
    sceAvPlayerStop(h); sceAvPlayerClose(h);
done:
    if (port >= 0) sceAudioOutReleasePort(port);
    fprintf(stderr, "[movie] done (%s, %d frames)\n", ok ? "played" : "failed", frames); fflush(stderr);
    pthread_mutex_lock(&g_mx); g_pub = -1; g_taken = -1; pthread_mutex_unlock(&g_mx);
    free(g_buf[0]); free(g_buf[1]); g_buf[0] = g_buf[1] = NULL;
    g_state = 2;
    return NULL;
}

/* Called through aligned_call from the game's movie request (guest stack). Returns 1 when playback was started. */
int movie_start(const char *path) {
    if (!g_enabled || g_state != 0 || !path || !*path) return 0;
    const char *use = path; FILE *f = fopen(use, "rb");
    char alt[512];
    if (!f) {                                                                      /* try the game folder by file name */
        const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
        snprintf(alt, sizeof alt, "ux0:data/baroque/%s", b); use = alt; f = fopen(use, "rb");
    }
    if (!f) { fprintf(stderr, "[movie] file not found: %s (skipping)\n", path); fflush(stderr); return 0; }
    fclose(f);
    snprintf(g_path, sizeof g_path, "%s", use);
    static int mod_loaded;
    if (!mod_loaded) {
        int r = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
        if (r < 0) { fprintf(stderr, "[movie] AvPlayer module load failed 0x%x (skipping)\n", r); fflush(stderr); return 0; }
        mod_loaded = 1;
    }
    g_buf[0] = (uint32_t *)malloc((size_t)MW * MH * 4); g_buf[1] = (uint32_t *)malloc((size_t)MW * MH * 4);
    if (!g_buf[0] || !g_buf[1]) { free(g_buf[0]); free(g_buf[1]); g_buf[0] = g_buf[1] = NULL; fprintf(stderr, "[movie] out of memory (skipping)\n"); return 0; }
    g_pub = -1; g_taken = -1; g_state = 1;
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 128 * 1024);
    if (pthread_create(&th, &at, movie_thread, NULL)) {
        fprintf(stderr, "[movie] thread failed (skipping)\n"); free(g_buf[0]); free(g_buf[1]); g_buf[0] = g_buf[1] = NULL; g_state = 0; return 0;
    }
    pthread_detach(th);
    fprintf(stderr, "[movie] playing %s\n", g_path); fflush(stderr);
    return 1;
}
#else
int movie_start(const char *path) { (void)path; return 0; }
#endif
