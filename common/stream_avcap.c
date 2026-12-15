/* Copied from geodox/ps5-discord-ng stream/stream_avcap.c (MIT, see common/
 * LICENSE.ps5-discord-ng). Changes: Opus encoder removed; raw PCM read added. */
#include "stream_avcap.h"
#include "stream_log.h"
#include "avcap_legacy4.h"

#include <ps5/kernel.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int sceKernelLoadStartModule(const char *path, size_t args, const void *argp,
                                    uint32_t flags, const void *opts, int *res);

typedef int (*fn_init_t)(void);
typedef int (*fn_term_t)(void);
typedef int (*fn_get_support_t)(void *info32);
typedef int (*fn_get_vout_mode_t)(uint32_t *mode);
typedef int (*fn_query_mem_t)(const void *q90, uint64_t *size_a, uint64_t *size_b);
typedef int (*fn_alloc_mem_t)(uint64_t size_a, uint64_t size_b, void *out_a, void *out_b);
typedef int (*fn_free_mem_t)(void *a, void *b);
typedef int (*fn_open_video_t)(uint64_t *handle, const void *block, uint32_t flags);
typedef int (*fn_open_audio_t)(uint64_t *handle, const void *params, uint32_t flags);
typedef int (*fn_start_t)(uint64_t handle);
typedef int (*fn_stop_t)(uint64_t handle);
typedef int (*fn_close_t)(uint64_t handle);
typedef int (*fn_get_non_vcl2_t)(const void *req28, void *out1a8);
typedef int (*fn_read_video_t)(uint64_t handle, void *buf, uint64_t cap, void *info70, int flags);
typedef int (*fn_read_audio_t)(uint64_t handle, void *buf, uint64_t cap, void *info10, int flags);
typedef int (*fn_req_keyframe_t)(uint64_t handle);

typedef int (*fn_ra_slot_t)(uint32_t fid, uint32_t *slot, uint32_t *x);
typedef int (*fn_ra_change_state_t)(uint32_t fid, const char *state, uint32_t arg3, uint32_t pid);
typedef int (*fn_ra_list_t)(int32_t out[32]);                        /* fBX+DBOwNis: active ids, -1 = empty */
typedef int (*fn_ra_is_executable_t)(uint32_t fid, const char *state); /* 3iZXcGeRgJk: 1 = could run */

#define RA_FID_SCREEN_SHARE 165u /* 0xa5: SCE_RESOURCE_ARBITRATOR_FEATURE_ID_SCREEN_SHARE */
/* Above 1080p, H.264 opens only on the 4K-capable encoder profiles 177/182
 * (SceRemotePlay's own ids); on 165 it fails with 0x8195000a. Source:
 * ProsperoSunshine docs/re/avcap2-exports.md#L335-L339. The capture mode
 * (purpose 5, ShareScreen) and its encoder preset stay the same. */
#define RA_FID_4K 182u
/* 1440p beside the console's background recorder (profile 110): profile 11
 * (vcn 40, scan-in 1440P, prio 2) gets the third scan-in slot in the normal
 * "1440P" mode, so the recorder keeps running and its mix (with the mic)
 * stays alive. 182/177/10 need the single-slot "4K" mode and stop the
 * recorder. Found with the v7.7.12 probe; PlayBridge uses 11 for 1440p. */
#define RA_FID_1440 11u
static volatile uint32_t g_hi_profile = RA_FID_1440; /* test setting "hi_profile" can pick 182/177/10 */
void stream_avcap_set_hi_profile(uint32_t ra) { g_hi_profile = ra ? ra : RA_FID_1440; }
uint32_t stream_avcap_hi_profile(void) { return g_hi_profile; }
/* Firmware 4.x: the capture runs as Remote Play (purpose 2) on resource 180,
 * with a different, 0x230-byte OpenVideo request and no encoder memory step.
 * Contributed for 4.03 in GitHub issue #1 (rediskoolaid-collab); the request
 * layout is from PBS-Payload's 4.03 offset profile as documented in
 * ProsperoSunshine issue #75 (both GPL-3.0; offsets and constants only). */
#define RA_FID_LEGACY4 180u /* LEGACY4_PURPOSE (2) is in avcap_legacy4.h */

static struct {
    int loaded;
    int is_1360;
    int is_legacy4; /* firmware 4.00-4.51 */
    fn_init_t          Initialize;
    fn_term_t          Terminate;
    fn_get_support_t   GetSupportInformation;
    fn_get_vout_mode_t GetVideoOutMode;
    fn_query_mem_t     QueryVideoEncoderMemorySize;
    fn_alloc_mem_t     AllocateVideoEncoderMemory;
    fn_free_mem_t      FreeEncoderVideoMemory;
    fn_open_video_t    OpenVideo;
    fn_open_audio_t    OpenAudio;
    fn_start_t         Start;
    fn_stop_t          Stop;
    fn_close_t         Close;
    fn_get_non_vcl2_t  GetNonVclNalUnitStream2;
    fn_read_video_t    ReadVideo;
    fn_read_audio_t    ReadAudio;
    fn_req_keyframe_t  RequestKeyFrame;
    fn_ra_slot_t         ra_slot;
    fn_ra_change_state_t ra_change_state;
    fn_ra_list_t         ra_list;
    fn_ra_is_executable_t ra_is_executable;
} g_av;

struct stream_avcap {
    stream_avcap_cfg_t cfg;
    uint64_t vh;
    uint64_t ah;
    int v_started;
    int a_started;
    int a_profile;   /* twitch: audio profile the open handle uses */
    uint64_t ah2;    /* twitch: second audio handle (game feed beside the mic mix) */
    int a2_started;
    uint8_t *abuf2;
    int av_inited;
    uint32_t ra_id;   /* resource profile claimed for this capture (165, or 182 above 1080p), 0 = none */
    uint32_t ra_extra; /* 165 claimed as well, after 182 (above 1080p), 0 = none */
    int have_enc_mem;
    uint8_t enc_mem[0x50];

    /* Cached SPS / PPS (raw NAL bytes without start code) */
    uint8_t sps[0x80];
    size_t  sps_len;
    uint8_t pps[0x80];
    size_t  pps_len;

    /* Aligned read buffers */
    uint8_t *vbuf;
    size_t   vcap;
    uint8_t *abuf;
    volatile int probe_stop, probe_vdone; /* audio probe's video drain thread */
    size_t   acap;

};

static inline void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static inline __attribute__((unused)) uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

int stream_avcap_global_init(void) {
    if (g_av.loaded) return 0;

    uint32_t fw_raw = kernel_get_fw_version();
    uint32_t fw_hi = (fw_raw >> 16) & 0xffff;
    g_av.is_1360 = (fw_hi >= 0x1340);
    g_av.is_legacy4 = (fw_raw >= 0x04000000u && fw_raw < 0x05000000u);
    slog("[avcap] fw=%#x is_1360=%d legacy4=%d pid=%d\n", fw_raw, g_av.is_1360, g_av.is_legacy4, (int)getpid());

    int res = 0;
    pid_t me = getpid();
    sceKernelLoadStartModule("/system/common/lib/libSceLibcInternal.sprx", 0, NULL, 0, NULL, &res);
    sceKernelLoadStartModule("/system/common/lib/libSceIpmi.sprx", 0, NULL, 0, NULL, &res);
    sceKernelLoadStartModule("/system/common/lib/libSceAvSetting.sprx", 0, NULL, 0, NULL, &res);
    int h_ra = sceKernelLoadStartModule("/system/common/lib/libSceResourceArbitrator.sprx", 0, NULL, 0, NULL, &res);
    if (h_ra >= 0) {
        g_av.ra_slot         = (fn_ra_slot_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "rMJnXXj6GIo");
        g_av.ra_change_state = (fn_ra_change_state_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "CYjfezkWcaE");
        g_av.ra_list = (fn_ra_list_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "fBX+DBOwNis");
        g_av.ra_is_executable = (fn_ra_is_executable_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "3iZXcGeRgJk");
    }

    int h = sceKernelLoadStartModule("/system/common/lib/libSceAvcap2.sprx", 0, NULL, 0, NULL, &res);
    if (h < 0) {
        slog("[avcap] LoadStart libSceAvcap2.sprx failed: %#x\n", h);
        return -1;
    }

    #define R(field, nid) do { \
        g_av.field = (void *)kernel_dynlib_resolve(me, (uint32_t)h, nid); \
        if (!g_av.field) { slog("[avcap] FAIL resolve %s (%s)\n", #field, nid); return -1; } \
    } while (0)

    R(Initialize,                  "svzPXluOz8U");
    R(Terminate,                   "gojqghDU+1Y");
    R(GetSupportInformation,       "RW88AiwmL+Y");
    R(GetVideoOutMode,             "DHFDHdKAr9U");
    R(QueryVideoEncoderMemorySize, "Dht3tcbRoEY");
    R(AllocateVideoEncoderMemory,  "CYgd06bO5q0");
    R(FreeEncoderVideoMemory,      "96UQhNnBlxc");
    R(OpenVideo,                   "4jwUgirLFrA");
    R(OpenAudio,                   "3nHpE7Dp5SE");
    R(Start,                       "8CGNCwBsItI");
    R(Stop,                        "Z5dKK0xnQ8g");
    R(Close,                       "tR7gPe1i8hw");
    R(GetNonVclNalUnitStream2,     "VAFgNc0Pfp8");
    R(ReadVideo,                   "pN0hIQZsMzc");
    R(ReadAudio,                   "WhsHggqdwcg");
    R(RequestKeyFrame,             "YaXDckFygvw");
    #undef R

    g_av.loaded = 1;
    slog("[avcap] resolved all libSceAvcap2 + ResourceArbitrator NIDs\n");
    return 0;
}

int stream_avcap_is_legacy4(void) { return g_av.is_legacy4; }

static int open_audio(stream_avcap_t *c);
static int open_audio_handle(uint32_t profile, uint64_t *out);
static volatile uint32_t g_audio_profile = 5;
static volatile uint32_t g_ra_override; /* the audio probe picks 177 or 182 */
static volatile int g_audio_swap;        /* test: above 1080p, open the audio under 165 first */
void stream_avcap_set_audio_swap(int on) { g_audio_swap = on ? 1 : 0; }
void stream_avcap_set_ra_override(uint32_t ra) { g_ra_override = ra; }

stream_avcap_t *stream_avcap_open(const stream_avcap_cfg_t *cfg) {
    if (!g_av.loaded && stream_avcap_global_init() != 0) return NULL;

    stream_avcap_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->cfg = *cfg;

    const int delta = g_av.is_1360 ? 8 : 0;
    /* 3=1280x720, 4=1920x1080, 5=2560x1440 (6=3840x2160), as mapped by
     * ProsperoSunshine's docs/re/avcap2-exports.md */
    /* 4.x: 1440p at most (no 4K path there; 1440p itself is untested on 4.x) */
    const uint32_t res_code = (cfg->height >= 2160 && !g_av.is_legacy4) ? 6u
                              : (cfg->height >= 1440)                   ? 5u
                              : (cfg->height >= 1080)                   ? 4u
                                                                        : 3u;
    const uint32_t fps_code = (cfg->fps >= 60) ? 1u : 0u;      /* 0=30fps, 1=60fps */
    const uint32_t fps_num  = (cfg->fps >= 60) ? 60u : 30u;
    const uint32_t bitrate  = cfg->bitrate ? cfg->bitrate : 5000000u;

    int rc = g_av.Initialize();
    if (rc < 0) {
        slog("[avcap] Initialize failed: %#x\n", rc);
        goto fail;
    }
    c->av_inited = 1;

    uint32_t vout_mode = 0;
    rc = g_av.GetVideoOutMode(&vout_mode);
    if (rc < 0) {
        slog("[avcap] GetVideoOutMode failed: %#x\n", rc);
        goto fail;
    }

    /* One profile per capture: 165 up to 1080p, 182 above (only that one:
     * holding 165 as well may keep 182 from being granted). */
    const uint32_t ra = g_ra_override ? g_ra_override
                        : g_av.is_legacy4 ? RA_FID_LEGACY4
                        : res_code >= 6 ? RA_FID_4K
                        : res_code == 5 ? g_hi_profile
                                        : RA_FID_SCREEN_SHARE;
    /* Swap test: with 182 held, the PS5's mix with the mic (purpose 0) is
     * silent. Open the audio feeds under 165 as at 1080p, release 165, then
     * claim 182 for the video, and see if the open handles keep delivering. */
    int audio_early = 0;
    if (ra != RA_FID_SCREEN_SHARE && !g_av.is_legacy4 && g_audio_swap && g_av.ra_change_state) {
        int crc = g_av.ra_change_state(RA_FID_SCREEN_SHARE, "RUNNING", 0, (uint32_t)getpid());
        uint32_t slot = 0xffffffffu, x = 0;
        if (g_av.ra_slot) g_av.ra_slot(RA_FID_SCREEN_SHARE, &slot, &x);
        int arc = open_audio(c);
        int a2rc = -1;
        if (arc >= 0 && g_audio_profile == 0) { /* the game feed beside the mic mix, as the streamer would */
            if (!c->abuf2) c->abuf2 = aligned_alloc(64, 0x2000);
            uint64_t ah = 0;
            a2rc = c->abuf2 ? open_audio_handle(5, &ah) : -1;
            if (a2rc >= 0) {
                c->ah2 = ah;
                c->a2_started = 1;
            }
        }
        int src = g_av.ra_change_state(RA_FID_SCREEN_SHARE, "STOP", 0, (uint32_t)getpid());
        slog("[avcap] swap test: 165 RUNNING %#x slot %#x -> audio purpose %u %#x, game feed %#x -> 165 STOP %#x\n", crc,
             slot, g_audio_profile, arc, a2rc, src);
        audio_early = arc >= 0;
    }
    if (g_av.ra_change_state) {
        int crc = g_av.ra_change_state(ra, "RUNNING", 0, (uint32_t)getpid());
        slog("[avcap] RA ChangeState(%u, RUNNING) -> %#x\n", ra, crc);
        if (crc >= 0) c->ra_id = ra;
    }
    if (g_av.ra_slot) {
        /* 165 gets its slot at once; 182 may take a moment: wait up to 6 s for it */
        uint32_t slot = 0xffffffffu, x = 0;
        int srs = 0, tries = 0, max_tries = (ra == RA_FID_SCREEN_SHARE || g_av.is_legacy4) ? 1 : 30;
        for (; tries < max_tries; tries++) {
            slot = 0xffffffffu;
            srs = g_av.ra_slot(ra, &slot, &x);
            if (slot != 0xffffffffu) break;
            if (tries + 1 < max_tries) usleep(200 * 1000);
        }
        slog("[avcap] RA slot(%u) -> rc=%#x slot=%#x after %d ms\n", ra, srs, slot, tries * 200);
    }
    /* Above 1080p, once 182 is granted, also claim 165: the audio feeds (the
     * game-only one the mic mixer subtracts) may need it. Claimed first, 165
     * kept 182 from ever being granted (v7.7.2). */
    if ((ra == RA_FID_4K || ra == 177u) && g_av.ra_change_state) { /* v7.7.4 test path; 165 never got a slot */
        int crc = g_av.ra_change_state(RA_FID_SCREEN_SHARE, "RUNNING", 0, (uint32_t)getpid());
        if (crc >= 0) c->ra_extra = RA_FID_SCREEN_SHARE;
        uint32_t slot = 0xffffffffu, x = 0;
        int srs = g_av.ra_slot ? g_av.ra_slot(RA_FID_SCREEN_SHARE, &slot, &x) : -1;
        slog("[avcap] RA ChangeState(165, RUNNING) -> %#x, slot -> rc=%#x slot=%#x\n", crc, srs, slot);
    }

    /* Fetch SPS/PPS */
    uint8_t nreq[0x28] = {0}, nout[0x1a8] = {0};
    put64(nreq + 0x00, 0x28);
    put32(nreq + 0x08, 0);
    put32(nreq + 0x0c, g_av.is_legacy4 ? LEGACY4_PURPOSE : 5u); /* 5 = ShareScreen, 2 = Remote Play (4.x) */
    put32(nreq + 0x10, res_code);
    put32(nreq + 0x14, fps_code);
    put32(nreq + 0x1c, 0); /* codec 0 = H.264 */
    put32(nreq + 0x20, ra);
    rc = g_av.GetNonVclNalUnitStream2(nreq, nout);
    if (rc >= 0) {
        uint64_t sl = get64(nout + 0x10);
        uint64_t pl = get64(nout + 0x98);
        if (sl > 0 && sl <= sizeof(c->sps)) {
            memcpy(c->sps, nout + 0x18, (size_t)sl);
            c->sps_len = (size_t)sl;
        }
        if (pl > 0 && pl <= sizeof(c->pps)) {
            memcpy(c->pps, nout + 0xa0, (size_t)pl);
            c->pps_len = (size_t)pl;
        }
        slog("[avcap] SPS=%zu B PPS=%zu B\n", c->sps_len, c->pps_len);
    }

    uint8_t blk[0x300];
    memset(blk, 0, sizeof(blk));
    if (g_av.is_legacy4) { /* 4.x: its own request, and no encoder memory to allocate */
        avcap_legacy4_request(blk, res_code, fps_code, fps_num, bitrate, vout_mode, ra);
        slog("[avcap] 4.x request (0x230 bytes, purpose %u, resource %u, %ux%u)\n", LEGACY4_PURPOSE, ra,
             res_code >= 5u ? 2560u : res_code == 4u ? 1920u : 1280u, res_code >= 5u ? 1440u : res_code == 4u ? 1080u : 720u);
        goto open_video;
    }

    /* Query & allocate encoder memory */
    uint8_t q[0x90];
    memset(q, 0, sizeof(q));
    put64(q + 0x00, 0x90);
    put64(q + 0x08, 0x28);
    put32(q + 0x10, 0);
    put32(q + 0x14, 5);
    put32(q + 0x18, res_code);
    put32(q + 0x1c, fps_code);
    put32(q + 0x24, 0);
    put32(q + 0x28, ra);
    put64(q + 0x30, 0x58);
    put64(q + 0x38, 0x18);
    put64(q + 0x50, 0x10);
    q[0x58] = 1;
    put32(q + 0x5c, 9);
    put64(q + 0x60, 0x18);
    q[0x68] = 1;
    put32(q + 0x6c, 0xdc);

    uint64_t size_a = 0, size_b = 0;
    rc = g_av.QueryVideoEncoderMemorySize(q, &size_a, &size_b);
    if (rc < 0 || size_a == 0) {
        slog("[avcap] QueryVideoEncoderMemorySize failed: %#x\n", rc);
        goto fail;
    }

    put64(c->enc_mem + 0x00, 0x50);
    put32(c->enc_mem + 0x08, 1);
    rc = g_av.AllocateVideoEncoderMemory(size_a, size_b, c->enc_mem + 0x10, c->enc_mem + 0x30);
    if (rc < 0) {
        slog("[avcap] AllocateVideoEncoderMemory failed: %#x\n", rc);
        goto fail;
    }
    c->have_enc_mem = 1;

    /* OpenVideo request (every firmware but 4.x) */
    put64(blk + 0x000, (uint64_t)(0x2e0 + delta));
    put64(blk + 0x008, 0x28);
    put32(blk + 0x010, 0);
    put32(blk + 0x014, 5);
    put32(blk + 0x018, res_code);
    put32(blk + 0x01c, fps_code);
    put32(blk + 0x024, 0);
    put32(blk + 0x028, ra);

    put64(blk + 0x030, 0x58);
    put64(blk + 0x038, 0x18);
    put64(blk + 0x050, 0x10);
    blk[0x058] = 1;
    put32(blk + 0x05c, 9);
    put64(blk + 0x060, 0x18);
    blk[0x068] = 1;
    put32(blk + 0x06c, 0xdc);

    put64(blk + 0x088, 0x30);
    put32(blk + 0x090, 0xdc);

    uint32_t per_frame = (uint32_t)(((uint64_t)bitrate * 1001ULL) / ((uint64_t)fps_num * 1000ULL));
    put64(blk + 0x0b8, (uint64_t)(0xe0 + delta));
    put64(blk + 0x0c0, 0x20);
    put32(blk + 0x0c8, bitrate);
    put32(blk + 0x0cc, bitrate);
    put32(blk + 0x0d0, per_frame);
    put32(blk + 0x0d4, 0x23);
    put32(blk + 0x0d8, 0x33);
    put64(blk + 0x100, 0x20);
    blk[0x108] = 0;
    put32(blk + 0x10c, per_frame >> 3);

    memcpy(blk + 0x198 + delta, c->enc_mem, 0x50);
    put64(blk + 0x1e8 + delta, 8);
    put32(blk + 0x2a0 + delta, vout_mode);
    put32(blk + 0x2a4 + delta, (vout_mode & 1) ? 5 : ((vout_mode & 2) ? 7 : 1));
    blk[0x2b4 + delta] = 1;

open_video:
    rc = g_av.OpenVideo(&c->vh, blk, 0);
    /* a freshly claimed profile may not be granted yet: 0x81950008 = not active */
    for (int i = 0; rc == (int)0x81950008 && ra != RA_FID_SCREEN_SHARE && !g_av.is_legacy4 && i < 10; i++) {
        usleep(200 * 1000);
        rc = g_av.OpenVideo(&c->vh, blk, 0);
    }
    if (rc < 0) {
        slog("[avcap] OpenVideo(%ux%u@%u %u bps) failed: %#x\n",
             cfg->width, cfg->height, fps_num, bitrate, rc);
        goto fail;
    }
    rc = g_av.Start(c->vh);
    if (rc < 0) {
        slog("[avcap] Start(video) failed: %#x\n", rc);
        goto fail;
    }
    c->v_started = 1;
    g_av.RequestKeyFrame(c->vh);

    rc = audio_early ? 0 : open_audio(c);
    if (rc < 0)
        slog("[avcap] audio capture not available yet: %#x (retrying while live)\n", rc);

    c->vcap = 0x17e800;
    c->vbuf = aligned_alloc(64, c->vcap);
    c->acap = 0x2000;
    c->abuf = aligned_alloc(64, c->acap);
    if (!c->vbuf || !c->abuf) goto fail;

    slog("[avcap] opened %ux%u@%u %u bps (vh=%#lx ah=%#lx)\n",
         cfg->width, cfg->height, fps_num, bitrate,
         (unsigned long)c->vh, (unsigned long)c->ah);
    return c;

fail:
    stream_avcap_close(c);
    return NULL;
}

/* twitch: which audio feed to open. 5 = screen share (game audio only),
 * 0 = the feed the PS5's own video clips use, which includes the mic when
 * "Include Your Mic's Audio" is on (found 2026-12-10 with tools/avaudio-probe:
 * profiles 0-7 open from a payload, 8+ give 0x81950001). */
void stream_avcap_set_audio_profile(uint32_t profile) { g_audio_profile = profile; }
int stream_avcap_audio_profile(stream_avcap_t *c) { return c && c->a_started ? c->a_profile : -1; }

/* OpenAudio: profile 5 (share ring) or as set above, format 0 (48kHz stereo
 * float32 PCM). On the Home screen OpenAudio returns 0x81950008 (busy) until a game runs. */

static int open_audio(stream_avcap_t *c) {
    uint32_t profile = g_audio_profile;
    uint64_t ah = 0;
    int rc = open_audio_handle(profile, &ah);
    if (rc < 0) return rc;
    c->ah = ah;
    c->a_started = 1;
    c->a_profile = (int)profile;
    return 0;
}

/* OpenAudio + Start for one profile (format 0: 48 kHz stereo float32). */
static int open_audio_handle(uint32_t profile, uint64_t *out) {
    uint8_t ap[0x38] = {0};
    put64(ap + 0x00, 0x38);
    put64(ap + 0x08, 0x18);
    put32(ap + 0x10, 0);
    put32(ap + 0x14, profile);
    put32(ap + 0x18, 0);
    uint64_t ah = 0;
    int rc = g_av.OpenAudio(&ah, ap, 0);
    if (rc < 0) return rc;
    rc = g_av.Start(ah);
    if (rc < 0) {
        g_av.Close(ah);
        return rc;
    }
    *out = ah;
    return 0;
}

/* twitch: second audio handle, read from the same thread as the first (both
 * deliver 1024 frames every 21.3 ms; checked 2026-12-10 with tools/duck-probe). */
int stream_avcap_ensure_audio2(stream_avcap_t *c, uint32_t profile) {
    if (!c) return 0;
    if (c->a2_started) return 1;
    if (!c->abuf2) c->abuf2 = aligned_alloc(64, 0x2000);
    if (!c->abuf2) return 0;
    uint64_t ah = 0;
    if (open_audio_handle(profile, &ah) < 0) return 0;
    c->ah2 = ah;
    c->a2_started = 1;
    return 1;
}

int stream_avcap_read_audio2_pcm(stream_avcap_t *c, float *out, size_t max_frames, uint8_t *info16) {
    if (!c || !c->a2_started) return -1;
    uint8_t ainfo[0x10] = {0};
    int n = g_av.ReadAudio(c->ah2, c->abuf2, 0x2000, ainfo, 0 /* blocking */);
    if (n < 0) return n;
    size_t frames = (size_t)n / (2 * sizeof(float));
    if (frames > max_frames) frames = max_frames;
    memcpy(out, c->abuf2, frames * 2 * sizeof(float));
    if (info16) memcpy(info16, ainfo, sizeof ainfo);
    return (int)frames;
}

void stream_avcap_reset_audio2(stream_avcap_t *c) {
    if (!c || !c->ah2) return;
    if (c->a2_started) g_av.Stop(c->ah2);
    g_av.Close(c->ah2);
    c->ah2 = 0;
    c->a2_started = 0;
}

int stream_avcap_ensure_audio(stream_avcap_t *c) {
    if (!c) return 0;
    if (c->a_started) return 1;
    if (open_audio(c) < 0) return 0;
    slog("[avcap] audio capture opened\n");
    return 1;
}

/* twitch: drop the audio handle so the next stream_avcap_ensure_audio()
 * reopens it (used after ReadAudio errors). */
void stream_avcap_reset_audio(stream_avcap_t *c) {
    if (!c || !c->ah) return;
    if (c->a_started) g_av.Stop(c->ah);
    g_av.Close(c->ah);
    c->ah = 0;
    c->a_started = 0;
}

void stream_avcap_close(stream_avcap_t *c) {
    if (!c) return;
    if (c->v_started && c->vh) g_av.Stop(c->vh);
    if (c->vh) g_av.Close(c->vh);
    if (c->a_started && c->ah) g_av.Stop(c->ah);
    if (c->ah) g_av.Close(c->ah);
    if (c->a2_started && c->ah2) g_av.Stop(c->ah2);
    if (c->ah2) g_av.Close(c->ah2);
    if (c->have_enc_mem) g_av.FreeEncoderVideoMemory(c->enc_mem + 0x10, c->enc_mem + 0x30);
    if (c->av_inited) g_av.Terminate();
    if (c->ra_extra && g_av.ra_change_state) g_av.ra_change_state(c->ra_extra, "STOP", 0, (uint32_t)getpid());
    if (c->ra_id && g_av.ra_change_state) g_av.ra_change_state(c->ra_id, "STOP", 0, (uint32_t)getpid());
    free(c->vbuf);
    free(c->abuf);
    free(c->abuf2);
    free(c);
}

void stream_avcap_request_keyframe(stream_avcap_t *c) {
    if (c && c->v_started && c->vh) {
        g_av.RequestKeyFrame(c->vh);
    }
}

static int starts_with_sps(const uint8_t *buf, size_t len) {
    if (len < 5) return 0;
    if (buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 1)
        return (buf[4] & 0x1f) == 7;
    if (buf[0] == 0 && buf[1] == 0 && buf[2] == 1)
        return (buf[3] & 0x1f) == 7;
    return 0;
}

int stream_avcap_read_video(stream_avcap_t *c,
                            uint8_t *out, size_t out_cap,
                            int *is_keyframe, uint64_t *pts_us) {
    if (!c || !c->v_started) return -1;
    uint8_t info[0x70] = {0};
    int n = g_av.ReadVideo(c->vh, c->vbuf, c->vcap, info, 0 /* blocking */);
    if (n == (int)0x8195000e) {
        /* Privacy guard / blocked screen frame: skip without dying */
        return 0;
    }
    if (n < 0) return n;

    /* twitch: info+0x14 is non-zero on every frame (checked 2026-12-08), so
     * decide from the first VCL NAL unit instead: type 5 = IDR. */
    int key = 0;
    for (int i = 0; i + 3 < n; i++) {
        if (c->vbuf[i] == 0 && c->vbuf[i + 1] == 0 && c->vbuf[i + 2] == 1) {
            int t = c->vbuf[i + 3] & 0x1f;
            if (t == 5) { key = 1; break; }
            if (t == 1) break;
            i += 2;
        }
    }
    if (is_keyframe) *is_keyframe = key;
    if (pts_us) *pts_us = get64(info + 0x00);

    size_t pos = 0;
    if (key && !starts_with_sps(c->vbuf, (size_t)n) && c->sps_len > 0 && c->pps_len > 0) {
        static const uint8_t sc[4] = {0, 0, 0, 1};
        size_t hdr_need = 4 + c->sps_len + 4 + c->pps_len;
        if (hdr_need + (size_t)n <= out_cap) {
            memcpy(out + pos, sc, 4); pos += 4;
            memcpy(out + pos, c->sps, c->sps_len); pos += c->sps_len;
            memcpy(out + pos, sc, 4); pos += 4;
            memcpy(out + pos, c->pps, c->pps_len); pos += c->pps_len;
        }
    }
    if (pos + (size_t)n > out_cap) return -1;
    memcpy(out + pos, c->vbuf, (size_t)n);
    return (int)(pos + (size_t)n);
}

/* twitch: raw PCM instead of Opus. One blocking ReadAudio call.
 * Copies up to max_frames stereo float32 frames into out and the 16-byte
 * info block into info16 (may be NULL). Returns frames copied, or <0. */
int stream_avcap_read_audio_pcm(stream_avcap_t *c, float *out, size_t max_frames,
                                uint8_t *info16) {
    if (!c || !c->a_started) return -1;
    uint8_t ainfo[0x10] = {0};
    int n = g_av.ReadAudio(c->ah, c->abuf, c->acap, ainfo, 0 /* blocking */);
    if (n < 0) return n;
    size_t frames = (size_t)n / (2 * sizeof(float));
    if (frames > max_frames) frames = max_frames;
    memcpy(out, c->abuf, frames * 2 * sizeof(float));
    if (info16) memcpy(info16, ainfo, sizeof ainfo);
    return (int)frames;
}

/* ---------------- debug: audio feed probe ---------------- */

/* Which audio feeds are alive while a 1440p capture holds resource profile
 * `ra` (177 or 182), and which carry the mic: every OpenAudio purpose 0-7,
 * with the profile at cfg+0x1c and without, read at once (one thread each,
 * blocking reads) for a quiet window then a talking window. Results go to
 * the log. Not for streaming: the caller makes sure no stream runs. */
typedef struct {
    uint64_t h;
    int purpose, rafield, open_rc;
    volatile int stop, done;
    long t0_ms, quiet_ms;
    double e[2];  /* energy per window */
    long n[2];    /* samples per window */
    long zeros[2];
    float peak[2];
    long reads, errs;
    int last_err;
    FILE *dump; /* raw float32 stereo 48 kHz, flushed every read */
} probe_ch_t;

static long probe_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void *probe_reader(void *arg) {
    probe_ch_t *p = arg;
    float *buf = malloc(0x4000);
    uint8_t info[0x10];
    while (buf && !p->stop) {
        int n = g_av.ReadAudio(p->h, buf, 0x4000, info, 0);
        if (n < 0) {
            p->errs++;
            p->last_err = n;
            if (p->errs > 50) break;
            usleep(20 * 1000);
            continue;
        }
        p->reads++;
        if (p->dump && n > 0) {
            fwrite(buf, 1, (size_t)n, p->dump);
            fflush(p->dump);
        }
        int w = probe_now_ms() - p->t0_ms < p->quiet_ms ? 0 : 1;
        int cnt = n / (int)sizeof(float);
        for (int i = 0; i < cnt; i++) {
            float x = buf[i];
            p->e[w] += (double)x * x;
            if (x == 0.0f) p->zeros[w]++;
            float a = x < 0 ? -x : x;
            if (a > p->peak[w]) p->peak[w] = a;
        }
        p->n[w] += cnt;
    }
    free(buf);
    p->done = 1;
    return NULL;
}

static void *probe_video(void *arg) {
    stream_avcap_t *c = arg;
    uint8_t *out = malloc(4u << 20);
    int key;
    uint64_t pts;
    while (out && !c->probe_stop) stream_avcap_read_video(c, out, 4u << 20, &key, &pts);
    free(out);
    c->probe_vdone = 1;
    return NULL;
}

static double probe_db(double e, long n) {
    if (n <= 0) return -999;
    double r = e / (double)n;
    return r > 1e-20 ? 10.0 * log10(r) : -200;
}

int stream_avcap_audio_probe(uint32_t ra, int quiet_ms, int talk_ms, void (*cue)(const char *msg),
                             const char *dump_dir) {
    stream_avcap_cfg_t cfg = {2560, 1440, 60, 15000000u, 0};
    g_ra_override = ra;
    stream_avcap_t *c = stream_avcap_open(&cfg);
    g_ra_override = 0;
    if (!c) {
        slog("[probe] RA %u: 1440p capture would not open\n", ra);
        return -1;
    }
    slog("[probe] RA %u: 1440p capture open (main audio purpose %d)\n", ra, c->a_profile);
    pthread_t vt;
    c->probe_stop = 0;
    c->probe_vdone = 0;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 256 * 1024);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&vt, &at, probe_video, c);

    static probe_ch_t ch[16]; /* outlives the call if a reader stays blocked */
    memset(ch, 0, sizeof ch);
    int nch = 0;
    for (int purpose = 0; purpose < 8; purpose++) {
        for (int v = 0; v < 2; v++) {
            probe_ch_t *p = &ch[nch++];
            p->purpose = purpose;
            p->rafield = v ? (int)ra : 0;
            uint8_t ap[0x38] = {0};
            put64(ap + 0x00, 0x38);
            put64(ap + 0x08, 0x18);
            put32(ap + 0x10, 0);
            put32(ap + 0x14, (uint32_t)purpose);
            put32(ap + 0x18, 0);
            put32(ap + 0x1c, (uint32_t)p->rafield);
            p->open_rc = g_av.OpenAudio(&p->h, ap, 0);
            if (dump_dir && v == 0 && p->open_rc >= 0) { /* the profile field changed nothing: one copy each */
                char path[300];
                snprintf(path, sizeof path, "%s/ra%u_p%d.f32", dump_dir, ra, purpose);
                p->dump = fopen(path, "wb");
            }
            if (p->open_rc >= 0) {
                int src = g_av.Start(p->h);
                if (src < 0) {
                    g_av.Close(p->h);
                    p->h = 0;
                    p->open_rc = src;
                }
            } else {
                p->h = 0;
            }
        }
    }
    if (cue) cue("Audio probe: stay quiet");
    long t0 = probe_now_ms();
    for (int i = 0; i < nch; i++) {
        if (!ch[i].h) continue;
        ch[i].t0_ms = t0;
        ch[i].quiet_ms = quiet_ms;
        pthread_t t;
        if (pthread_create(&t, &at, probe_reader, &ch[i]) != 0) ch[i].done = 1;
    }
    while (probe_now_ms() - t0 < quiet_ms) usleep(50 * 1000);
    if (cue) cue("Audio probe: TALK NOW");
    while (probe_now_ms() - t0 < quiet_ms + talk_ms) usleep(50 * 1000);
    if (cue) cue("Audio probe: done, thanks");
    for (int i = 0; i < nch; i++) ch[i].stop = 1;
    for (int i = 0; i < nch; i++)
        if (ch[i].h) g_av.Stop(ch[i].h);
    for (int k = 0; k < 40; k++) { /* up to 2 s for the readers to see it */
        int busy = 0;
        for (int i = 0; i < nch; i++) busy |= ch[i].h && !ch[i].done;
        if (!busy) break;
        usleep(50 * 1000);
    }
    slog("[probe] RA %u results: purpose/profile-field: open, reads, quiet dB (zero%%), talk dB (zero%%), peak\n", ra);
    for (int i = 0; i < nch; i++) {
        probe_ch_t *p = &ch[i];
        if (!p->h) {
            slog("[probe]   p%d ra=%d: open failed %#x\n", p->purpose, p->rafield, p->open_rc);
            continue;
        }
        slog("[probe]   p%d ra=%d: reads %ld errs %ld (%#x) | quiet %.1f dB (%.0f%% zero) | talk %.1f dB (%.0f%% zero) | peak %.3f%s\n",
             p->purpose, p->rafield, p->reads, p->errs, p->last_err, probe_db(p->e[0], p->n[0]),
             p->n[0] ? 100.0 * p->zeros[0] / p->n[0] : 0, probe_db(p->e[1], p->n[1]),
             p->n[1] ? 100.0 * p->zeros[1] / p->n[1] : 0, p->peak[0] > p->peak[1] ? p->peak[0] : p->peak[1],
             p->done ? "" : " (reader still blocked)");
    }
    /* close what the readers are done with; a reader still blocked keeps its handle (leaked on purpose) */
    for (int i = 0; i < nch; i++)
        if (ch[i].h && ch[i].done) g_av.Close(ch[i].h);
    c->probe_stop = 1;
    for (int k = 0; k < 40 && !c->probe_vdone; k++) usleep(50 * 1000);
    pthread_attr_destroy(&at);
    int leaked = 0;
    for (int i = 0; i < nch; i++) leaked |= ch[i].h && !ch[i].done;
    if (leaked || !c->probe_vdone) {
        slog("[probe] a reader is still blocked: keeping the capture open (restart the daemon after the probe)\n");
        return 1;
    }
    stream_avcap_close(c);
    return 0;
}

/* ---------------- debug: resource profile probe ---------------- */

static void ra_list_log(const char *when) {
    if (!g_av.ra_list) {
        slog("[raprobe] %s: list function not resolved\n", when);
        return;
    }
    int32_t ids[32];
    for (int i = 0; i < 32; i++) ids[i] = -1;
    int rc = g_av.ra_list(ids);
    char line[400];
    size_t n = (size_t)snprintf(line, sizeof line, "[raprobe] %s: list rc=%#x active:", when, rc);
    for (int i = 0; i < 32 && n < sizeof line; i++)
        if (ids[i] >= 0) n += (size_t)snprintf(line + n, sizeof line - n, " %d", ids[i]);
    slog("%s\n", line);
}

/* Kernel-log lines from the resource arbitrator (owner, state, budget, priority). */
static void klog_drain(int fd, int show) {
    static char acc[8192];
    static size_t used;
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (used + 1 < sizeof acc) acc[used++] = buf[i];
            if (buf[i] == '\n' || used + 1 >= sizeof acc) {
                acc[used] = 0;
                if (show && (strstr(acc, "Arbitrator") || strstr(acc, "scanin") || strstr(acc, "Kicking") ||
                             strstr(acc, "Target id") || strstr(acc, "mode:[")))
                    slog("[raprobe] klog: %s", acc[used - 1] == '\n' ? acc : strcat(acc, "\n"));
                used = 0;
            }
        }
    }
}

int stream_avcap_ra_probe(const uint32_t *claims, int nclaims, int watch_s) {
    if (!g_av.loaded && stream_avcap_global_init() != 0) return -1;
    slog("[raprobe] start (list=%p is_executable=%p change_state=%p)\n", (void *)g_av.ra_list,
         (void *)g_av.ra_is_executable, (void *)g_av.ra_change_state);
    ra_list_log("before");
    static const uint32_t cand[] = {0, 100, 110, 140, 160, 165, 170, 175, 177, 180, 182, 185, 190};
    if (g_av.ra_is_executable) {
        char line[400];
        size_t n = (size_t)snprintf(line, sizeof line, "[raprobe] could run now (1 = yes):");
        for (size_t i = 0; i < sizeof cand / sizeof cand[0] && n < sizeof line; i++)
            n += (size_t)snprintf(line + n, sizeof line - n, " %u=%d", cand[i], g_av.ra_is_executable(cand[i], "RUNNING"));
        slog("%s\n", line);
    }
    int fd = open("/dev/klog", O_RDONLY | O_NONBLOCK);
    if (fd < 0) slog("[raprobe] /dev/klog: can't open (errno %d)\n", errno);
    else klog_drain(fd, 0); /* old lines */
    /* the same 165 claim and release every 1080p stream makes */
    if (g_av.ra_change_state) {
        int crc = g_av.ra_change_state(RA_FID_SCREEN_SHARE, "RUNNING", 0, (uint32_t)getpid());
        usleep(700 * 1000);
        uint32_t slot = 0xffffffffu, x = 0;
        if (g_av.ra_slot) g_av.ra_slot(RA_FID_SCREEN_SHARE, &slot, &x);
        slog("[raprobe] 165 RUNNING -> %#x, slot %#x\n", crc, slot);
        ra_list_log("with 165");
        if (fd >= 0) klog_drain(fd, 1);
        int src = g_av.ra_change_state(RA_FID_SCREEN_SHARE, "STOP", 0, (uint32_t)getpid());
        usleep(700 * 1000);
        slog("[raprobe] 165 STOP -> %#x\n", src);
        ra_list_log("after");
        if (fd >= 0) klog_drain(fd, 1);
    }
    /* optional: claim each profile briefly to see its budget and what the arbitrator does to the recorder (110) */
    for (int ci = 0; ci < nclaims && g_av.ra_change_state; ci++) {
        uint32_t claim = claims[ci];
        if (ci) usleep(1000 * 1000); /* let the recorder settle between claims */
        if (fd >= 0) klog_drain(fd, 0);
        int crc = g_av.ra_change_state(claim, "RUNNING", 0, (uint32_t)getpid());
        uint32_t slot = 0xffffffffu, x = 0;
        int waited = 0;
        for (; waited < 1500; waited += 100) {
            usleep(100 * 1000);
            slot = 0xffffffffu;
            if (g_av.ra_slot) g_av.ra_slot(claim, &slot, &x);
            if (slot != 0xffffffffu && waited >= 500) break;
        }
        slog("[raprobe] %u RUNNING -> %#x, slot %#x after %d ms\n", claim, crc, slot, waited);
        ra_list_log("with the claim");
        if (fd >= 0) klog_drain(fd, 1);
        int src = g_av.ra_change_state(claim, "STOP", 0, (uint32_t)getpid());
        slog("[raprobe] %u STOP -> %#x\n", claim, src);
        for (int i = 0; i < 6; i++) { /* 3 s: does the recorder come back? */
            usleep(500 * 1000);
            if (fd >= 0) klog_drain(fd, 1);
        }
        ra_list_log("3 s after release");
    }
    /* optional: only read the log for a while (e.g. while the PS5 starts its own 4K recording) */
    if (watch_s > 0) {
        slog("[raprobe] watching the resource log for %d s\n", watch_s);
        if (fd >= 0) klog_drain(fd, 0);
        for (int i = 0; i < watch_s * 2; i++) {
            usleep(500 * 1000);
            if (fd >= 0) klog_drain(fd, 1);
            if (i % 10 == 9) ra_list_log("watch");
        }
    }
    if (fd >= 0) close(fd);
    slog("[raprobe] done\n");
    return 0;
}
