/* streamer: capture -> AAC/FLV -> RTMP(S), with the "Be right back" clip
 * while capture is blocked and automatic reconnects (phase 6 logic, moved out
 * of rtmp-sender/main.c so the control daemon can start and stop it).
 * Log lines go through slog(). The stream key is never logged. */

#include "streamer.h"
#include "focus.h"
#include "h264_fade.h"
#include "mic_mix.h"

#include "av_mux.h"
#include "placeholder.h"
#include "placeholder1440.h"
#include "placeholder1440_in.h"
#include "placeholder_in.h"
#include "stream_avcap.h"
#include "stream_log.h"
#include "stream_out.h"

#include <math.h>
#include <pthread.h>
#include "thread.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define KEY_EVERY_MS 2000L
#define STATS_EVERY_MS 30000L
#define BLOCKED_PAUSE_MS 500L   /* no real frame for this long -> placeholder */
#define PROBE_EVERY_MS 250L
#define REOPEN_EVERY_MS 2000L

static stream_avcap_cfg_t g_cfg;
static stream_avcap_t *g_cap;              /* swapped only by the video thread, under g_cap_mtx */
static pthread_mutex_t g_cap_mtx = PTHREAD_MUTEX_INITIALIZER;
static av_mux_t g_mux;
static stream_out_t *g_out[STREAMER_MAX_OUT]; /* set before capture starts, cleared after it stops */
static int g_nout;
static long g_t0;
static volatile int g_stop;
static volatile int g_key_wanted;
static const char *g_reason = "stopped";
static pthread_t g_ctl;
static pthread_mutex_t g_out_mtx = PTHREAD_MUTEX_INITIALIZER; /* guards g_out/g_nout for status readers */
static volatile int g_running;
static streamer_cfg_t g_scfg;
static long g_kbps;

static long g_blocked_reads, g_audio_errors, g_audio_reopens, g_pauses, g_cap_reopens;
static long g_placeholder_frames;
static volatile int g_paused;
static volatile int g_brb_manual;     /* "Be right back" button */
static volatile int g_brb_auto = 1;   /* BRB whenever the game isn't in front */
static volatile int g_brb_reason;     /* 0 none, 1 manual, 2 not in game */

/* Mic: the PS5 mixes the mic into its clip feed (audio profile 0) when its
 * "Include Your Mic's Audio" setting is on; profile 5 is game audio only. */
static volatile int g_mic_on;          /* setting: include the mic */
static volatile int g_mic_muted;       /* mute button (this stream only) */
static volatile int g_mic_unavailable; /* profile 0 wouldn't open: game audio only for now */
static volatile int g_audio_live_profile = -1;
static volatile int g_mic_dual;        /* game ducking on: mix and game feeds both open */
static volatile int g_dual_unavailable;/* game feed wouldn't open beside the mix: plain PS5 mix */
static volatile float g_duck_db = -12.0f, g_mic_gain_db = 8.0f, g_game_gain_db = 0.0f;
static volatile int g_audio_kbps = 160;
static volatile int g_reopen_wanted;
static volatile int g_noise_removal; /* setting: RNNoise on the separated mic */
static volatile int g_attack_ms = 20, g_hold_ms = 300, g_release_ms = 500;
static volatile float g_voice_min_db = -60.0f;
static mic_mix_t *g_mx;                /* owned by the audio thread; stats read under g_mx_mtx */
static pthread_mutex_t g_mx_mtx = PTHREAD_MUTEX_INITIALIZER;

static uint64_t info_counter(const uint8_t info[16]) {
  uint64_t v = 0;
  for (int i = 15; i >= 8; i--) v = (v << 8) | info[i];
  return v;
}

static volatile int g_hi;           /* the stream is 2560x1440 (see the scene clips below) */
static volatile int g_res_fallback; /* asked for 1440p, the PS5 only gave 1080p */

/* The game-only audio feed: purpose 5 at 1080p. At 1440p (resource profile
 * 182) feed 0, the PS5 mix with the mic, goes silent and 5 won't open beside
 * it, so the game comes from purpose 1 and the mic is left out (v7.7.5 probe). */
static volatile int g_audio_swap; /* test: 1440p keeps the 1080p audio feeds, opened under 165 first */
static volatile int g_test_hi30;  /* test: 1440p at 30 fps on profile 165, beside the console recorder */
static int hi_no_mic(void);
static int game_feed(void) { return hi_no_mic() ? 1 : 5; }
/* Only the 4K-slot profiles stop the console recorder, whose mix carries the mic. */
static int hi_no_mic(void) {
  return g_hi && !g_audio_swap && !g_test_hi30 && stream_avcap_hi_profile() != 11u;
}

static int want_profile(long t, long retry_at) {
  if (!g_mic_on || g_mic_muted || hi_no_mic()) return game_feed();
  if (g_mic_unavailable && t < retry_at) return game_feed();
  return 0;
}

/* placeholder pacing (video thread only) */
static long g_ph_base, g_ph_count;
static int g_ph_idx;
static int g_ph_slot = -1;   /* slot whose clip is playing */
static unsigned g_ph_gen;    /* ...and which version of it */

/* Scenes: one clip per reason (NULL = built-in "Be right back"). Written by
 * streamer_set_scene(), read by the video thread; both under g_scene_mtx, so a
 * clip is never freed while a frame of it is being sent. */
static pthread_mutex_t g_scene_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct {
  scene_clip_t *clip;
  scene_clip_t *in; /* fade-in from black, played once before the loop (may be NULL) */
  scene_clip_t *clip_hi, *in_hi; /* the same at 2560x1440, for 1440p streams (may be NULL) */
  int audio;
  char id[24];
  char bgm_path[260];
  unsigned gen;
} g_slot[STREAMER_SLOTS];
static int g_ph_in;          /* playing the slot's fade-in clip (video thread only) */

/* Transitions (video thread state, see h264_fade.h): the stream's current SPS
 * and last reference frame_num, so fade frames can continue whatever is on
 * screen; FADE_FRAMES = 0.4 s at 59.94 fps. */
#define FADE_FRAMES 24
#define BLACK_HOLD_MAX_MS 1500L
static volatile int g_transitions = 1;  /* setting: fades on */
static h264_sps_t g_vsps;
static int g_vsps_ok, g_vfn = -1;
static volatile int g_fade_audio = -1;  /* SCENE_AUDIO_* we are fading toward (-1: none) */
static int g_black;                     /* faded out, holding black until the game's keyframe */
static long g_last_vt = -1000;          /* stream time of the last video frame sent */
static long g_black_since;
static const scene_clip_t g_builtin = {(uint8_t *)placeholder_data, sizeof placeholder_data,
                                       (uint32_t *)placeholder_off, PLACEHOLDER_FRAMES, 0, 0};
static const scene_clip_t g_builtin_in = {(uint8_t *)placeholder_in_data, sizeof placeholder_in_data,
                                          (uint32_t *)placeholder_in_off, PLACEHOLDER_IN_FRAMES, 0, 0};
static const scene_clip_t g_builtin_hi = {(uint8_t *)placeholder1440_data, sizeof placeholder1440_data,
                                          (uint32_t *)placeholder1440_off, PLACEHOLDER1440_FRAMES, 0, 0};
static const scene_clip_t g_builtin_hi_in = {(uint8_t *)placeholder1440_in_data, sizeof placeholder1440_in_data,
                                             (uint32_t *)placeholder1440_in_off, PLACEHOLDER1440_IN_FRAMES, 0, 0};
/* The stream is 2560x1440: every scene frame must be too, so the picture size
 * never changes mid-stream (Twitch and YouTube don't promise to cope). A scene
 * without its 1440p version yet shows the 1440p built-in clip instead. */
/* (g_hi, g_res_fallback: declared with the audio state above) */
static char g_scene_on[24];             /* id on screen, under g_scene_mtx */

/* the slot's looping clip and its fade-in clip, at the stream's size: its
 * own, or the built-in one's (under g_scene_mtx) */
static const scene_clip_t *slot_loop(int slot) {
  if (g_hi) return g_slot[slot].clip_hi ? g_slot[slot].clip_hi : &g_builtin_hi;
  return g_slot[slot].clip ? g_slot[slot].clip : &g_builtin;
}
static const scene_clip_t *slot_in(int slot) {
  if (g_hi) return g_slot[slot].clip_hi ? g_slot[slot].in_hi : &g_builtin_hi_in;
  if (g_slot[slot].in) return g_slot[slot].in;
  return g_slot[slot].clip ? NULL : &g_builtin_in;
}
static volatile int g_pause_audio;      /* SCENE_AUDIO_* of the scene on screen */
static volatile int g_pause_slot = -1;  /* active slot index when paused */

static int slot_for(int reason) {
  return reason == 1 ? STREAMER_SLOT_MANUAL : reason == 2 ? STREAMER_SLOT_AWAY : STREAMER_SLOT_BLOCKED;
}

/* Every video frame goes out through here, so the SPS / frame_num the fade
 * frames continue from are always those of the picture on screen. */
static void send_video(long t, const uint8_t *au, size_t n) {
  h264_sps_t s;
  int r = h264_find_sps(au, n, &s);
  if (r == 0) {
    g_vsps = s;
    g_vsps_ok = 1;
    g_vfn = -1;
  } else if (r == -2) {
    g_vsps_ok = 0;
  }
  int fn, ref, idr;
  if (g_vsps_ok && h264_slice_frame_num(au, n, &g_vsps, &fn, &ref, &idr) == 0 && ref) g_vfn = fn;
  av_mux_video(&g_mux, t, au, n);
  g_last_vt = t;
}

static long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void want_key(void *ctx) {
  (void)ctx;
  g_key_wanted = 1;
}

/* av_mux sink: hand each FLV tag to every destination's queue (never blocks). */
static stream_out_t *g_sink_out[STREAMER_MAX_OUT];
static int g_sink_n;
static int fan_sink(void *ctx, int type, uint32_t ts_ms, const uint8_t *body, size_t len) {
  (void)ctx;
  for (int i = 0; i < g_sink_n; i++) stream_out_sink(g_sink_out[i], type, ts_ms, body, len);
  return 0;
}

/* ---------------- video ---------------- */

/* Placeholder frame n of the current pause is due at base + n * 1001/fps ms. */
static long ph_due(void) { return g_ph_base + (g_ph_count * 1001L) / (long)g_cfg.fps; }

static long now_ms(void);

static int fade_possible(void) { return g_transitions && g_vsps_ok && g_vfn >= 0 && g_mux.flv.fade_ok; }

/* Fade the picture on screen to black over `frames` frames (frames = 0: one
 * frame that just repeats it, for holding black). Paced at 59.94 fps from
 * now; the first frame of a fade also carries our PPS in-band. */
static long frame_ms(void) { return 1001L / (long)g_cfg.fps; }

static void fade_frames(int frames, int hold) {
  uint8_t au[640];
  /* evenly spaced after the last frame sent; a hold frame goes out now (it
   * is sent when due) */
  long base = g_last_vt, nowt = now_ms() - g_t0;
  if (base < nowt - frame_ms()) base = nowt - frame_ms();
  int n = hold ? 1 : frames;
  for (int k = 1; k <= n && !g_stop; k++) {
    long due = hold ? nowt : base + (k * 1001L) / (long)g_cfg.fps;
    long wait = due - (now_ms() - g_t0);
    if (wait > 0) usleep((useconds_t)wait * 1000);
    double prev = 1.0 - (double)(k - 1) / frames, cur = 1.0 - (double)k / frames;
    double a = hold ? 0.0 : 1.0 - cur / prev;
    int fn = (g_vfn + 1) & ((1 << g_vsps.log2_max_frame_num) - 1);
    size_t o = 0, len;
    memcpy(au, "\0\0\0\1\x09\x30", 6);
    o = 6;
    if (k == 1 && !hold) o += h264_fade_pps(&g_vsps, au + o, sizeof au - o);
    uint8_t fr[512];
    len = h264_fade_frame(&g_vsps, fn, a, fr, sizeof fr);
    if (!len || o + len - 6 > sizeof au) return;
    memcpy(au + o, fr + 6, len - 6); /* the slice, after its own AUD */
    long t = due > g_last_vt ? due : g_last_vt + 1;
    send_video(t, au, o + len - 6);
    av_mux_audio_fill(&g_mux, t);
  }
}

/* Game -> scene: fade the game out first (its audio too, if the scene is
 * silent). */
static void fade_to_scene(int reason) {
  if (!fade_possible()) return;
  pthread_mutex_lock(&g_scene_mtx);
  g_fade_audio = g_slot[slot_for(reason)].audio;
  pthread_mutex_unlock(&g_scene_mtx);
  fade_frames(FADE_FRAMES, 0);
}

static void enter_pause(const char *why) {
  if (g_paused) return;
  g_black = 0;
  long nowt = now_ms() - g_t0;
  g_paused = 1;
  g_pauses++;
  g_ph_idx = 0; /* start on the clip's IDR */
  g_ph_slot = -1;
  g_ph_in = 0;
  g_ph_count = 0;
  g_ph_base = g_last_vt + frame_ms() > nowt ? g_last_vt + frame_ms() : nowt; /* one frame after the last */
  slog("[video] paused at %ld s: %s\n", g_ph_base / 1000, why);
}

static void emit_placeholder(long t) {
  static long back_since; /* when the scene stopped being wanted (still paused) */
  int slot = slot_for(g_brb_reason);
  /* Back to the game: the scene stays up until the game's keyframe arrives
   * (usually the next frame) instead of flashing the "capture blocked" one.
   * Only if the game still hasn't come back after 1.5 s is it blocked. */
  if (g_brb_reason == 0 && (g_ph_slot == STREAMER_SLOT_MANUAL || g_ph_slot == STREAMER_SLOT_AWAY)) {
    if (!back_since) back_since = t ? t : 1;
    if (t - back_since < 1500) slot = g_ph_slot;
  } else {
    back_since = 0;
  }
  pthread_mutex_lock(&g_scene_mtx);
  if ((slot != g_ph_slot || g_slot[slot].gen != g_ph_gen) && g_ph_slot >= 0 && fade_possible()) {
    /* scene -> another scene: fade the one on screen out first */
    g_fade_audio = g_slot[slot].audio;
    pthread_mutex_unlock(&g_scene_mtx);
    fade_frames(FADE_FRAMES, 0);
    pthread_mutex_lock(&g_scene_mtx);
    t = g_last_vt + frame_ms(); /* the fade took 0.4 s: the next frame follows its last one */
    g_ph_base = t;
    g_ph_count = 0;
  }
  if (slot != g_ph_slot || g_slot[slot].gen != g_ph_gen) { /* another scene: start on its keyframe */
    if (g_ph_slot >= 0) slog("[video] scene %s\n", g_slot[slot].id[0] ? g_slot[slot].id : "built-in");
    g_ph_slot = slot;
    g_ph_gen = g_slot[slot].gen;
    g_ph_idx = 0;
    g_ph_in = g_transitions && slot_in(slot) != NULL; /* fade in from black first */
  }
  if (g_ph_in && !slot_in(slot)) g_ph_in = 0;
  const scene_clip_t *c = g_ph_in ? slot_in(slot) : slot_loop(slot);
  if (g_ph_idx >= c->frames) {
    g_ph_idx = 0;
    if (g_ph_in) { /* fade-in done: on to the loop, which starts on its own keyframe */
      g_ph_in = 0;
      c = slot_loop(slot);
    }
  }
  g_pause_audio = g_slot[slot].audio;
  g_pause_slot = slot;
  snprintf(g_scene_on, sizeof g_scene_on, "%s", g_slot[slot].id);
  g_fade_audio = -1;
  int i = g_ph_idx;
  send_video(t, c->data + c->off[i], c->off[i + 1] - c->off[i]);
  pthread_mutex_unlock(&g_scene_mtx);
  av_mux_audio_fill(&g_mux, t); /* silence only if no audio went out for 300 ms */
  g_ph_idx = i + 1; /* wraps (or leaves the fade-in) on the next call */
  g_ph_count++;
  g_placeholder_frames++;
}

/* Close and reopen capture (game closed / fatal read error). Takes the lock
 * the audio thread holds while reading; gives up after 500 ms so the
 * placeholder never stalls. */
/* Open capture at the stream's size. At 1440p the PS5 refuses when its own
 * output is below 1440p (at 120 Hz often 1080p; 4K120 works on a Pro), and some games refuse; if 1080p opens
 * then, the whole stream stays 1080p from here (scenes too). Call with
 * g_cap_mtx held. */
#define FALLBACK_MAX_KBPS 12000u /* 1080p's top rate on the page */
static stream_avcap_t *open_capture(void) {
  stream_avcap_t *c = stream_avcap_open(&g_cfg);
  if (!c && g_cfg.height > 1080) {
    stream_avcap_cfg_t lo = g_cfg;
    lo.width = 1920;
    lo.height = 1080;
    /* 1080p never needs more than its own top rate; a 1440p rate at 1080p
     * only overloads the upload (issue #1: 15 Mbps backed up and dropped) */
    if (lo.bitrate > FALLBACK_MAX_KBPS * 1000u) lo.bitrate = FALLBACK_MAX_KBPS * 1000u;
    c = stream_avcap_open(&lo);
    if (c) {
      g_cfg = lo;
      g_kbps = (long)(lo.bitrate / 1000u);
      g_hi = 0;
      g_res_fallback = 1;
      av_mux_set_metadata(&g_mux, (int)lo.width, (int)lo.height, (int)lo.fps, lo.bitrate, (uint32_t)g_audio_kbps * 1000u);
      slog("[video] the PS5 wouldn't capture %up (its video output must be at least that, also at 120 Hz, and some "
           "games refuse): streaming 1080p at %ld kbps\n", g_scfg.height, g_kbps);
    }
  }
  return c;
}

static int reopen_capture(void) {
  for (int i = 0; i < 50; i++) {
    if (pthread_mutex_trylock(&g_cap_mtx) == 0) {
      if (g_cap) stream_avcap_close(g_cap);
      g_cap = open_capture();
      int ok = g_cap != NULL;
      pthread_mutex_unlock(&g_cap_mtx);
      g_cap_reopens++;
      return ok ? 0 : -1;
    }
    usleep(10 * 1000);
  }
  return -1;
}

/* 1 = manual BRB, 2 = game not in front, 0 = show the game. Checked at most
 * twice a second (the focus query is a system call). */
static int brb_wanted(long t) {
  static long next_check = 0;
  static int not_in_front = 0;
  if (g_brb_manual) return 1;
  if (!g_brb_auto) return 0;
  if (t >= next_check) {
    next_check = t + 500;
    not_in_front = focus_game_in_front() == 0;
  }
  return not_in_front ? 2 : 0;
}

static void *video_thread(void *arg) {
  (void)arg;
  size_t cap = 4 * 1024 * 1024;
  uint8_t *buf = malloc(cap);
  long next_key = 0, last_real = 0, next_probe = 0, next_reopen = 0;
  int cap_dead = g_cap == NULL, need_key = 1;

  if (!buf) return NULL;
  if (cap_dead) enter_pause("capture not available at start");

  while (!g_stop) {
    long t = now_ms() - g_t0;

    if (!g_paused) {
      if (g_reopen_wanted) {
        g_reopen_wanted = 0;
        if (reopen_capture() == 0) {
          av_mux_set_metadata(&g_mux, (int)g_cfg.width, (int)g_cfg.height, (int)g_cfg.fps, g_cfg.bitrate,
                              (uint32_t)g_audio_kbps * 1000u);
          need_key = 1;
          next_key = t + KEY_EVERY_MS;
        } else {
          cap_dead = 1;
          enter_pause("capture reopen failed after bitrate change");
        }
        continue;
      }
      int w = brb_wanted(t);
      if (w) {
        g_brb_reason = w;
        fade_to_scene(w);
        enter_pause(w == 1 ? "scene switched on" : "game not in front (Home screen or another app)");
        continue;
      }
      if (g_key_wanted || t >= next_key) {
        g_key_wanted = 0;
        stream_avcap_request_keyframe(g_cap);
        next_key = t + KEY_EVERY_MS;
      }
      int key = 0;
      uint64_t pts = 0;
      int n = stream_avcap_read_video(g_cap, buf, cap, &key, &pts);
      t = now_ms() - g_t0;
      if (n > 0) {
        if (need_key && !key) continue;
        need_key = 0;
        last_real = t;
        send_video(t, buf, (size_t)n);
      } else if (n == 0) {
        g_blocked_reads++;
        if (t - last_real > BLOCKED_PAUSE_MS) {
          fade_to_scene(0);
          enter_pause("capture blocked (Home screen or protected scene)");
        } else {
          usleep(2000);
        }
      } else {
        slog("[video] read error %#x\n", n);
        cap_dead = 1;
        fade_to_scene(0);
        enter_pause("capture ended (game closed?)");
      }
      continue;
    }

    /* ---- paused: placeholder at 59.94 fps, probe capture in between ---- */
    int brb = brb_wanted(t);
    g_brb_reason = brb;
    if (brb && g_black) { /* a scene again before the game came back: fade it in */
      g_black = 0;
      g_ph_slot = -1;
    }
    if (g_black && now_ms() - g_t0 - g_black_since > BLACK_HOLD_MAX_MS) {
      g_black = 0; /* the game isn't coming back (blocked?): show its scene */
      g_ph_slot = -1;
      slog("[video] no game keyframe after the fade: back to the scene\n");
    }
    if (brb && !cap_dead) {
      /* Game frames still arrive: read and discard them (each read waits for
       * the next frame, ~16.7 ms) so none are stale when we resume. */
      int key = 0;
      uint64_t pts = 0;
      int n = stream_avcap_read_video(g_cap, buf, cap, &key, &pts);
      if (n < 0) cap_dead = 1;
      else if (n == 0) usleep(2000);
      t = now_ms() - g_t0;
    }
    if (t >= ph_due() && g_black) { /* holding black: repeat it */
      fade_frames(FADE_FRAMES, 1);
      g_ph_base = g_last_vt; /* just sent: the next one is due a frame after it */
      g_ph_count = 1;
      continue;
    }
    if (t >= ph_due()) {
      emit_placeholder(t);
      if (ph_due() <= t) { /* fell behind (slow probe): skip ahead */
        g_ph_base = t;
        g_ph_count = 0;
      }
      continue;
    }

    if (cap_dead) {
      if (t >= next_reopen) {
        next_reopen = t + REOPEN_EVERY_MS;
        if (reopen_capture() == 0) {
          slog("[video] capture reopened at %ld s\n", t / 1000);
          cap_dead = 0;
          next_probe = 0;
        }
      }
    } else if (!brb && t >= next_probe) {
      next_probe = t + PROBE_EVERY_MS;
      g_key_wanted = 0;
      stream_avcap_request_keyframe(g_cap);
      /* Drain what the encoder has; resume on the first keyframe. */
      for (int tries = 0; tries < 30 && !g_stop; tries++) {
        int key = 0;
        uint64_t pts = 0;
        int n = stream_avcap_read_video(g_cap, buf, cap, &key, &pts);
        if (n < 0) {
          slog("[video] read error %#x while paused\n", n);
          cap_dead = 1;
          break;
        }
        if (n == 0) break;
        if (key && !g_black && fade_possible()) {
          /* scene -> game, and the game is ready: fade the scene out, hold
           * black, and cut in on a fresh keyframe (this one is stale by then) */
          slog("[video] game is back: fading the scene out\n");
          fade_frames(FADE_FRAMES, 0);
          g_black = 1;
          g_black_since = now_ms() - g_t0;
          g_ph_base = g_last_vt;
          g_ph_count = 1;
          stream_avcap_request_keyframe(g_cap);
          next_probe = 0;
          break;
        }
        if (key) {
          long tt = now_ms() - g_t0;
          slog("[video] resumed at %ld s (%ld placeholder frames so far)\n", tt / 1000, g_placeholder_frames);
          g_paused = 0;
          g_brb_reason = 0;
          g_black = 0;
          g_fade_audio = -1;
          need_key = 0;
          last_real = tt;
          next_key = tt + KEY_EVERY_MS;
          send_video(tt, buf, (size_t)n);
          break;
        }
      }
      continue;
    }
    long wait = ph_due() - (now_ms() - g_t0);
    if (wait > 0) usleep((useconds_t)(wait > 5 ? 5 : wait) * 1000);
  }
  free(buf);
  return NULL;
}

/* ---------------- audio ---------------- */

#ifdef MIX_DEBUG
/* Diagnostics (debug builds only): once a second, how long each audio read
 * waited, the counter step per read and the gap between the two feeds'
 * counters, counter jumps, time spent outside the reads, and the mixer state. */
static long mix_dbg_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}
static void mix_dbg_read(int dual, int n, int n2, const uint8_t *i1, const uint8_t *i2, long w1, long w2, mic_mix_t *mx) {
  static long win_start, reads, w1sum, w1max, w2sum, w2max, jumps1, jumps2, other_sum, other_max, last_end;
  static uint64_t prev1, prev2;
  static int have1, have2;
  static long gapmin = 1L << 40, gapmax = -(1L << 40), n1min = 1 << 30, n1max, n2min = 1 << 30, n2max;
  long now = mix_dbg_us();
  if (!win_start) win_start = now;
  if (last_end) {
    long other = now - w1 - w2 - last_end; /* time between reads (mixing, encoding, muxing) */
    other_sum += other;
    if (other > other_max) other_max = other;
  }
  last_end = now;
  reads++;
  w1sum += w1; if (w1 > w1max) w1max = w1;
  w2sum += w2; if (w2 > w2max) w2max = w2;
  uint64_t c1 = info_counter(i1), c2 = dual && n2 > 0 ? info_counter(i2) : 0;
  if (n > 0) {
    if (have1 && c1 != prev1 + (uint64_t)n * 5) jumps1++;
    prev1 = c1; have1 = 1;
    if (n < n1min) n1min = n; if (n > n1max) n1max = n;
  }
  if (dual && n2 > 0) {
    if (have2 && c2 != prev2 + (uint64_t)n2 * 5) jumps2++;
    prev2 = c2; have2 = 1;
    long gap = (long)((int64_t)(c1 - c2) / 5);
    if (gap < gapmin) gapmin = gap; if (gap > gapmax) gapmax = gap;
    if (n2 < n2min) n2min = n2; if (n2 > n2max) n2max = n2;
  }
  if (now - win_start >= 1000000L) {
    mic_mix_stats_t ms = {0};
    if (mx) mic_mix_stats(mx, &ms);
    slog("[mixdbg] reads %ld | wait mix avg %.1f max %.1f ms, game avg %.1f max %.1f ms | other avg %.2f max %.2f ms | "
         "frames mix %ld-%ld game %ld-%ld | jumps %ld/%ld | gap(mix-game) %ld..%ld samples | lag %d off %d k %.3f cancel %.0f "
         "fb %d resyncs %ld relags %ld voice %d mic %.0f\n",
         reads, w1sum / 1000.0 / reads, w1max / 1000.0, w2sum / 1000.0 / reads, w2max / 1000.0, other_sum / 1000.0 / reads,
         other_max / 1000.0, n1min, n1max, n2min, n2max, jumps1, jumps2, gapmin, gapmax, ms.lag, ms.offset,
         ms.game_in_mix, ms.cancel_db, ms.fallback, ms.resyncs, ms.relags, ms.voice, ms.mic_db);
    win_start = now; reads = w1sum = w1max = w2sum = w2max = jumps1 = jumps2 = other_sum = other_max = 0;
    gapmin = 1L << 40; gapmax = -(1L << 40); n1min = n2min = 1 << 30; n1max = n2max = 0;
  }
}
#endif

#ifdef MIX_DEBUG
#ifndef MIX_DEBUG_DIR
#define MIX_DEBUG_DIR "/data/twitch-ng/mixdump"
#endif
/* The first 10 s of both raw feeds with their counters, to replay on a PC
 * (p0.f32 / p5.f32 interleaved stereo float, reads.csv like duck-probe's). */
static void mix_dbg_dump(int dual, int n, int n2, const uint8_t *i1, const uint8_t *i2, const float *a, const float *b) {
  static FILE *f0, *f5, *fc;
  static int state; /* 0 not started, 1 recording, 2 done */
  static long start;
  if (state == 2 || !dual) return;
  long now = mix_dbg_us();
  if (state == 0) {
    mkdir(MIX_DEBUG_DIR, 0755);
    f0 = fopen(MIX_DEBUG_DIR "/p0.f32", "wb");
    f5 = fopen(MIX_DEBUG_DIR "/p5.f32", "wb");
    fc = fopen(MIX_DEBUG_DIR "/reads.csv", "w");
    if (!f0 || !f5 || !fc) { state = 2; return; }
    fputs("profile,t_us,frames,info_hex\n", fc);
    start = now;
    state = 1;
  }
  char hex[33];
  if (n > 0) {
    fwrite(a, sizeof(float) * 2, (size_t)n, f0);
    for (int k = 0; k < 16; k++) snprintf(hex + 2 * k, 3, "%02x", i1[k]);
    fprintf(fc, "0,%ld,%d,%s\n", now - start, n, hex);
  }
  if (n2 > 0) {
    fwrite(b, sizeof(float) * 2, (size_t)n2, f5);
    for (int k = 0; k < 16; k++) snprintf(hex + 2 * k, 3, "%02x", i2[k]);
    fprintf(fc, "5,%ld,%d,%s\n", now - start, n2, hex);
  }
  if (now - start > 10000000L) {
    fclose(f0); fclose(f5); fclose(fc);
    slog("[mixdbg] 10 s of raw feeds saved in " MIX_DEBUG_DIR "\n");
    state = 2;
  }
}
#endif

/* Transition audio fades (audio thread only): ramps the gain of what goes
 * out toward 1 or 0 over 0.4 s, in step with the picture fades. */
static float g_again = 1.0f;
static void audio_gain(float *pcm, int n, int on) {
  const float step = 1.0f / (48000.0f * 0.4f);
  float tg = on ? 1.0f : 0.0f;
  if (g_again == tg) {
    if (!on) memset(pcm, 0, (size_t)n * 2 * sizeof(float));
    return;
  }
  for (int i = 0; i < n; i++) {
    if (g_again < tg) g_again = g_again + step > tg ? tg : g_again + step;
    else g_again = g_again - step < tg ? tg : g_again - step;
    pcm[2 * i] *= g_again;
    pcm[2 * i + 1] *= g_again;
  }
}

static void *audio_thread(void *arg) {
  (void)arg;
  static float pcm[4096 * 2], pcm2[4096 * 2], mixed[4096 * 2];
  long next_open = 0, next_open2 = 0, mic_retry_at = 0, dual_retry_at = 0;
  int on = 0, dual = 0, consecutive = 0, consecutive2 = 0, mic_fails = 0, dual_fails = 0;
  stream_avcap_t *seen = NULL;
  mic_mix_t *mx = mic_mix_new(); /* NULL: no ducking, plain PS5 mix */
  pthread_mutex_lock(&g_mx_mtx);
  g_mx = mx;
  pthread_mutex_unlock(&g_mx_mtx);

  while (!g_stop) {
    long t = now_ms() - g_t0;
    pthread_mutex_lock(&g_cap_mtx);
    stream_avcap_t *c = g_cap;
    if (c != seen) { /* capture was reopened: audio must reopen too */
      seen = c;
      on = dual = 0;
      next_open = next_open2 = 0;
      if (mx) mic_mix_reset(mx);
    }
    if (!c) {
      pthread_mutex_unlock(&g_cap_mtx);
      usleep(50 * 1000);
      continue;
    }
    /* What to open: mic off -> game feed (5). Mic on -> the PS5's mic mix (0),
     * plus the game feed beside it for ducking; if that second feed won't
     * open, the plain mix, and mute then switches back to the game feed. */
    int mic = g_mic_on && !hi_no_mic() && !(g_mic_unavailable && t < mic_retry_at);
    int want_dual = mic && mx && !(g_dual_unavailable && t < dual_retry_at);
    int want = !mic ? game_feed() : (want_dual || !g_mic_muted) ? 0 : game_feed();
    if (on && stream_avcap_audio_profile(c) != want) { /* mic switched on/off, or muted without ducking */
      stream_avcap_reset_audio(c);
      if (dual) stream_avcap_reset_audio2(c);
      on = dual = 0;
      next_open = 0;
      g_audio_live_profile = -1;
      g_mic_dual = 0;
      pthread_mutex_unlock(&g_cap_mtx);
      if (mx) mic_mix_reset(mx);
      slog("[audio] switching to %s at %ld s\n", want == 0 ? "game + mic" : "game only", t / 1000);
      av_mux_audio_gap(&g_mux); /* known gap: fill with silence right away */
      continue;
    }
    if (dual && !want_dual) {
      stream_avcap_reset_audio2(c);
      dual = 0;
      g_mic_dual = 0;
      if (mx) mic_mix_reset(mx);
    }
    if (!on) {
      stream_avcap_set_audio_profile((uint32_t)want);
      if (t < next_open || !stream_avcap_ensure_audio(c)) {
        if (t >= next_open) {
          next_open = t + 2000;
          if (want == 0 && ++mic_fails >= 3) { /* don't stay silent: fall back to game audio */
            g_mic_unavailable = 1;
            mic_retry_at = t + 30000;
            mic_fails = 0;
            slog("[audio] mic feed won't open; game audio only, retrying in 30 s\n");
          }
        }
        pthread_mutex_unlock(&g_cap_mtx);
        usleep(50 * 1000);
        continue;
      }
      if (want == 0) {
        mic_fails = 0;
        g_mic_unavailable = 0;
      }
      on = 1;
      g_audio_live_profile = stream_avcap_audio_profile(c);
      slog("[audio] capture on at %ld s (%s)\n", t / 1000, g_audio_live_profile == 0 ? "game + mic" : "game only");
    }
    if (want_dual && !dual && t >= next_open2) {
      if (stream_avcap_ensure_audio2(c, 5)) {
        dual = 1;
        dual_fails = 0;
        g_dual_unavailable = 0;
        g_mic_dual = 1;
        if (mx) mic_mix_reset(mx);
        av_mux_audio_gap(&g_mux); /* the mixer needs a few blocks to line up */
        slog("[audio] game ducking on (game feed open beside the mic mix) at %ld s\n", t / 1000);
      } else {
        next_open2 = t + 2000;
        if (++dual_fails >= 3) {
          g_dual_unavailable = 1;
          dual_retry_at = t + 30000;
          dual_fails = 0;
          slog("[audio] game feed won't open beside the mic mix; plain PS5 mix, retrying in 30 s\n");
        }
      }
    }
    uint8_t info[16], info2[16];
#ifdef MIX_DEBUG
    long dbg_t0 = mix_dbg_us();
#endif
    int n = stream_avcap_read_audio_pcm(c, pcm, 4096, info);
#ifdef MIX_DEBUG
    long dbg_t1 = mix_dbg_us();
#endif
    int n2 = 0;
    if (dual && n >= 0) n2 = stream_avcap_read_audio2_pcm(c, pcm2, 4096, info2);
#ifdef MIX_DEBUG
    mix_dbg_read(dual, n, n2, info, info2, dbg_t1 - dbg_t0, mix_dbg_us() - dbg_t1, mx);
    mix_dbg_dump(dual, n, n2, info, info2, pcm, pcm2);
#endif
    if (n < 0 && ++consecutive >= 3) {
      stream_avcap_reset_audio(c);
      if (dual) stream_avcap_reset_audio2(c);
      g_audio_reopens++;
      on = dual = 0;
      g_mic_dual = 0;
      consecutive = 0;
      next_open = now_ms() - g_t0 + 500;
      if (mx) mic_mix_reset(mx);
    }
    if (dual && n2 < 0 && ++consecutive2 >= 3) {
      stream_avcap_reset_audio2(c);
      dual = 0;
      g_mic_dual = 0;
      consecutive2 = 0;
      next_open2 = now_ms() - g_t0 + 500;
      if (mx) mic_mix_reset(mx);
      slog("[audio] game feed beside the mic mix failed (%#x); reopening\n", n2);
    }
    pthread_mutex_unlock(&g_cap_mtx);

    if (n < 0) {
      g_audio_errors++;
      if (g_audio_errors <= 10 || g_audio_errors % 100 == 0)
        slog("[audio] read failed: %#x at %ld s (%ld total)\n", n, (now_ms() - g_t0) / 1000, g_audio_errors);
      av_mux_audio_gap(&g_mux);
      usleep(5 * 1000);
      continue;
    }
    consecutive = 0;
    if (dual && mx) {
      if (n2 >= 0) consecutive2 = 0;
      mic_mix_set(mx, g_duck_db, g_mic_gain_db, g_mic_muted);
      mic_mix_set_game_gain(mx, g_game_gain_db);
      mic_mix_set_timing(mx, g_attack_ms, g_hold_ms, g_release_ms, g_voice_min_db);
      mic_mix_set_noise_removal(mx, g_noise_removal);
      mic_mix_push_mix(mx, info_counter(info), pcm, n);
      if (n2 > 0) mic_mix_push_game(mx, info_counter(info2), pcm2, n2);
      /* While a scene is up its audio setting decides: game (+ mic), mic
       * only, or nothing (the feeds stay lined up either way). */
      /* cur: what's on screen (-1 = the game); tgt: where a transition is
       * heading (the same when none is running) */
      int cur = g_paused ? g_pause_audio : -1, tgt = g_fade_audio >= 0 ? g_fade_audio : cur;
      mic_mix_set_game_off(mx, tgt == SCENE_AUDIO_MIC || (cur == SCENE_AUDIO_MIC && tgt == SCENE_AUDIO_SILENT));
      int k;
      while ((k = mic_mix_pull(mx, mixed, 4096)) > 0) {
        /* a silent scene up and the fade done: send nothing (the video thread fills silence) */
        if (g_paused && g_fade_audio < 0 && cur == SCENE_AUDIO_SILENT && g_again == 0.0f) {
          static FILE *bgm_fp;
          static char bgm_cur[260];
          char want_bgm[260] = "";
          int sl = g_pause_slot;
          if (sl >= 0 && sl < STREAMER_SLOTS) {
            pthread_mutex_lock(&g_scene_mtx);
            snprintf(want_bgm, sizeof want_bgm, "%s", g_slot[sl].bgm_path);
            pthread_mutex_unlock(&g_scene_mtx);
          }
          if (want_bgm[0]) {
            if (!bgm_fp || strcmp(bgm_cur, want_bgm) != 0) {
              if (bgm_fp) fclose(bgm_fp);
              bgm_fp = fopen(want_bgm, "rb");
              snprintf(bgm_cur, sizeof bgm_cur, "%s", want_bgm);
            }
            if (bgm_fp && k <= 4096) {
              int16_t raw[4096 * 2];
              int got = (int)fread(raw, 4, (size_t)k, bgm_fp);
              if (got < k) {
                fseek(bgm_fp, 0, SEEK_SET);
                if (got < k) got += (int)fread(raw + got * 2, 4, (size_t)(k - got), bgm_fp);
              }
              if (got > 0) {
                for (int i = 0; i < got * 2; i++) mixed[i] = raw[i] / 32768.0f;
                av_mux_audio(&g_mux, now_ms() - g_t0, mixed, got);
              }
            }
          } else if (bgm_fp) {
            fclose(bgm_fp);
            bgm_fp = NULL;
            bgm_cur[0] = 0;
          }
          continue;
        }
        audio_gain(mixed, k, tgt != SCENE_AUDIO_SILENT);
        av_mux_audio(&g_mux, now_ms() - g_t0, mixed, k);
      }
      continue;
    }
    /* Scene up: only "game audio" keeps sending (mic only needs the separated
     * feeds above); otherwise silence, filled by the video thread. While
     * fading toward such a scene, the game fades out. */
    {
      int cur = g_paused ? g_pause_audio : -1, tgt = g_fade_audio >= 0 ? g_fade_audio : cur;
      int on = tgt < 0 || tgt == SCENE_AUDIO_GAME; /* without the separated mic, "mic only" is silent */
      if (g_paused && g_fade_audio < 0 && cur != SCENE_AUDIO_GAME && g_again == 0.0f) {
        if (cur == SCENE_AUDIO_SILENT) {
          static FILE *bgm_fp2;
          static char bgm_cur2[260];
          char want_bgm[260] = "";
          int sl = g_pause_slot;
          if (sl >= 0 && sl < STREAMER_SLOTS) {
            pthread_mutex_lock(&g_scene_mtx);
            snprintf(want_bgm, sizeof want_bgm, "%s", g_slot[sl].bgm_path);
            pthread_mutex_unlock(&g_scene_mtx);
          }
          if (want_bgm[0] && n <= 4096) {
            if (!bgm_fp2 || strcmp(bgm_cur2, want_bgm) != 0) {
              if (bgm_fp2) fclose(bgm_fp2);
              bgm_fp2 = fopen(want_bgm, "rb");
              snprintf(bgm_cur2, sizeof bgm_cur2, "%s", want_bgm);
            }
            if (bgm_fp2) {
              int16_t raw[4096 * 2];
              float fbuf[4096 * 2];
              int got = (int)fread(raw, 4, (size_t)n, bgm_fp2);
              if (got < n) {
                fseek(bgm_fp2, 0, SEEK_SET);
                if (got < n) got += (int)fread(raw + got * 2, 4, (size_t)(n - got), bgm_fp2);
              }
              if (got > 0) {
                for (int i = 0; i < got * 2; i++) fbuf[i] = raw[i] / 32768.0f;
                av_mux_audio(&g_mux, now_ms() - g_t0, fbuf, got);
              }
            }
          } else if (bgm_fp2) {
            fclose(bgm_fp2);
            bgm_fp2 = NULL;
            bgm_cur2[0] = 0;
          }
        }
        continue;
      }
      if (g_game_gain_db != 0.0f) {
        float gg = powf(10.0f, g_game_gain_db / 20.0f);
        for (int i = 0; i < n * 2; i++) {
          float v = pcm[i] * gg;
          if (v > 1.0f) v = 1.0f;
          else if (v < -1.0f) v = -1.0f;
          pcm[i] = v;
        }
      }
      audio_gain(pcm, n, on);
    }
    av_mux_audio(&g_mux, now_ms() - g_t0, pcm, n);
  }
  pthread_mutex_lock(&g_mx_mtx);
  g_mx = NULL;
  pthread_mutex_unlock(&g_mx_mtx);
  mic_mix_free(mx);
  return NULL;
}

/* ---------------- main ---------------- */

static void stats(const char *label, long t) {
  double s = t / 1000.0;
  if (s <= 0) s = 0.001;
  char net[400] = "";
  size_t n = 0;
  for (int i = 0; i < g_sink_n; i++) {
    stream_out_stats_t st;
    stream_out_stats(g_sink_out[i], &st);
    n += (size_t)snprintf(net + n, n < sizeof net ? sizeof net - n : 0,
                          " | %s %s%s %.0f kbps, queue %ld ms, %ld video dropped, %ld reconnects", g_scfg.out[i].name,
                          st.connected ? "up" : "DOWN", st.tls ? " TLS" : "", st.bytes_sent * 8.0 / s / 1000.0,
                          st.queue_ms, st.video_dropped, st.reconnects);
  }
  slog("[%s %7.1f s] %s | video %ld frames (%.1f fps) %ld keys %ld re-syncs, %ld placeholder, "
       "%ld pauses, %ld reopens | audio %.1f s, %ld silence, %ld errors%s\n",
       label, s, g_paused ? "PAUSED" : "live", g_mux.v_frames, g_mux.v_frames / s, g_mux.v_keys,
       g_mux.v_rebases, g_placeholder_frames, g_pauses, g_cap_reopens,
       g_mux.aus_out * 1024 / 48000.0, g_mux.a_silence_chunks, g_audio_errors, net);
  if (log_debug_on()) {
    dlog("[stream] blocked capture reads %ld, audio reopens %ld\n", g_blocked_reads, g_audio_reopens);
    pthread_mutex_lock(&g_mx_mtx);
    if (g_mx && g_mic_dual) {
      mic_mix_stats_t ms;
      mic_mix_stats(g_mx, &ms);
      dlog("[mix] lag %d offset %d k %.3f cancel %.0f dB fallback %d resyncs %ld relags %ld | voice %d mic %.0f dB "
           "threshold %.0f dB game %.1f dB | noise removal %d (%.2f%% CPU) | mic limiter %.1f dB, %.1f s so far\n",
           ms.lag, ms.offset, ms.game_in_mix, ms.cancel_db, ms.fallback, ms.resyncs, ms.relags, ms.voice, ms.mic_db,
           ms.threshold_db, ms.duck_db, ms.noise_removal, ms.ns_load, ms.mic_limit_db, ms.limited_s);
    }
    pthread_mutex_unlock(&g_mx_mtx);
  }
}

static void reset_counters(void) {
  g_stop = 0;
  g_vsps_ok = 0;
  g_vfn = -1;
  g_black = 0;
  g_fade_audio = -1;
  g_again = 1.0f;
  g_last_vt = -1000;
  g_key_wanted = 0;
  g_reason = "stopped";
  g_blocked_reads = g_audio_errors = g_audio_reopens = g_pauses = g_cap_reopens = 0;
  g_placeholder_frames = 0;
  g_paused = 0;
  g_mic_unavailable = 0;
  g_dual_unavailable = 0;
  g_mic_dual = 0;
  g_audio_live_profile = -1;
}

static void *controller(void *arg) {
  (void)arg;
  pthread_t vt, at;
  g_kbps = g_scfg.bitrate_kbps;
  g_audio_kbps = g_scfg.audio_kbps;
  g_reopen_wanted = 0;
  stream_out_set_congested_ms(g_scfg.congested_ms);
  /* 2160 is a capture test for now (settings API only): scenes stay 1080p */
  int hi = g_scfg.height == 1440, uhd = g_scfg.height == 2160, hd = g_scfg.height == 720;
  int fps = (hi && g_test_hi30) ? 30 : (g_scfg.fps == 30) ? 30 : 60;
  g_cfg = (stream_avcap_cfg_t){uhd ? 3840u : hi ? 2560u : hd ? 1280u : 1920u,
                               uhd ? 2160u : hi ? 1440u : hd ? 720u : 1080u, (uint32_t)fps,
                               (uint32_t)g_kbps * 1000u, 0};
  stream_avcap_set_ra_override(hi && g_test_hi30 ? 165u : 0u);
  if (hi && g_test_hi30) slog("[stream] test: 1440p at 30 fps on profile 165\n");
  g_hi = hi;
  g_res_fallback = 0;
  char dests[80] = "";
  for (int i = 0; i < g_scfg.n_out; i++)
    snprintf(dests + strlen(dests), sizeof dests - strlen(dests), "%s%s", i ? " + " : "", g_scfg.out[i].name);
  slog("[stream] starting: %ux%u@%s %ld kbps + AAC %d kbps -> %s\n", g_cfg.width, g_cfg.height,
       fps == 30 ? "29.97" : "59.94", g_kbps, g_audio_kbps, dests);

  stream_out_t *so[STREAMER_MAX_OUT] = {0};
  int ok = 1;
  for (int i = 0; i < g_scfg.n_out; i++) {
    slog("[stream] %s: %s\n", g_scfg.out[i].name, g_scfg.out[i].url);
    so[i] = stream_out_start(g_scfg.out[i].name, g_scfg.out[i].url, g_scfg.out[i].key, want_key, NULL);
    memset(g_scfg.out[i].key, 0, sizeof g_scfg.out[i].key);
    if (!so[i]) ok = 0;
  }
  if (!ok) {
    slog("[stream] FAILED: sender thread\n");
    for (int i = 0; i < g_scfg.n_out; i++) stream_out_stop(so[i]);
    g_running = 0;
    return NULL;
  }
  g_sink_n = g_scfg.n_out;
  for (int i = 0; i < g_sink_n; i++) g_sink_out[i] = so[i];
  pthread_mutex_lock(&g_out_mtx);
  for (int i = 0; i < g_sink_n; i++) g_out[i] = so[i];
  g_nout = g_sink_n;
  pthread_mutex_unlock(&g_out_mtx);
  int rc = av_mux_init(&g_mux, fan_sink, NULL, g_cfg.width, g_cfg.height, g_cfg.fps, g_cfg.bitrate,
                       (uint32_t)g_audio_kbps * 1000u);
  if (rc) {
    slog("[stream] FAILED: av_mux_init %d\n", rc);
    pthread_mutex_lock(&g_out_mtx);
    g_nout = 0;
    pthread_mutex_unlock(&g_out_mtx);
    for (int i = 0; i < g_sink_n; i++) stream_out_stop(so[i]);
    g_sink_n = 0;
    g_running = 0;
    return NULL;
  }
  /* Start capture once the first destination is up (or after 15 s), so no
   * backlog builds up; the others join at the next keyframe. */
  for (int i = 0; i < 150 && !g_stop; i++) {
    int up = 0;
    for (int k = 0; k < g_sink_n; k++) {
      stream_out_stats_t st;
      stream_out_stats(so[k], &st);
      up |= st.connected;
    }
    if (up) break;
    usleep(100 * 1000);
  }
  /* open the right audio feed from the start (the mic mix when the mic is on) */
  stream_avcap_set_audio_profile(g_mic_on && !hi_no_mic() ? 0u : (uint32_t)game_feed());
  pthread_mutex_lock(&g_cap_mtx);
  g_cap = open_capture();
  pthread_mutex_unlock(&g_cap_mtx);
  if (!g_cap) slog("[video] capture not available yet (no game running?)\n");

  g_t0 = now_ms();
  thread_start(&vt, video_thread, NULL, STACK_WORK);
  thread_start(&at, audio_thread, NULL, STACK_AUDIO);

  long next_stats = STATS_EVERY_MS, next_dyn = 1000L, last_dyn_change = 0;
  long prev_drops = 0;
  int bad_sec = 0, good_sec = 0;
  while (!g_stop) {
    long t = now_ms() - g_t0;
    if (t >= next_stats) {
      stats("live", t);
      next_stats += STATS_EVERY_MS;
    }
    if (g_scfg.dynamic_bitrate && !g_paused && t >= next_dyn) {
      next_dyn += 1000L;
      long max_q = 0, drops = 0;
      int any_up = 0;
      for (int i = 0; i < g_sink_n; i++) {
        stream_out_stats_t st;
        stream_out_stats(so[i], &st);
        if (st.connected) {
          any_up = 1;
          if (st.queue_ms > max_q) max_q = st.queue_ms;
        }
        drops += st.video_dropped;
      }
      long new_drops = drops - prev_drops;
      prev_drops = drops;
      if (any_up && (max_q > g_scfg.congested_ms / 2 || new_drops > 0)) {
        bad_sec++;
        good_sec = 0;
      } else if (any_up && max_q < 150 && new_drops == 0) {
        good_sec++;
        bad_sec = 0;
      } else {
        bad_sec = 0;
        good_sec = 0;
      }
      if (bad_sec >= 4 && t - last_dyn_change >= 15000L && g_kbps > 2500) {
        long nk = (g_kbps * 3) / 4;
        if (nk < 2500) nk = 2500;
        if (nk < g_kbps) {
          g_kbps = nk;
          g_cfg.bitrate = (uint32_t)nk * 1000u;
          g_reopen_wanted = 1;
          last_dyn_change = t;
          bad_sec = 0;
          slog("[stream] dynamic bitrate: congestion (queue %ld ms), stepping down to %ld kbps\n", max_q, g_kbps);
        }
      } else if (good_sec >= 30 && t - last_dyn_change >= 15000L && g_kbps < g_scfg.bitrate_kbps) {
        long nk = g_kbps + g_kbps / 4;
        if (nk > g_scfg.bitrate_kbps) nk = g_scfg.bitrate_kbps;
        if (nk > g_kbps) {
          g_kbps = nk;
          g_cfg.bitrate = (uint32_t)nk * 1000u;
          g_reopen_wanted = 1;
          last_dyn_change = t;
          good_sec = 0;
          slog("[stream] dynamic bitrate: connection healthy, stepping up to %ld kbps\n", g_kbps);
        }
      }
    }
    usleep(100 * 1000);
  }
  pthread_join(vt, NULL);
  pthread_join(at, NULL);
  stats("end", now_ms() - g_t0);
  slog("[stream] stopped: %s\n", g_reason);
  pthread_mutex_lock(&g_out_mtx);
  g_nout = 0;
  pthread_mutex_unlock(&g_out_mtx);
  for (int i = 0; i < g_sink_n; i++) stream_out_stop(so[i]);
  g_sink_n = 0;
  pthread_mutex_lock(&g_cap_mtx);
  if (g_cap) stream_avcap_close(g_cap);
  g_cap = NULL;
  pthread_mutex_unlock(&g_cap_mtx);
  av_mux_free(&g_mux);
  g_running = 0;
  return NULL;
}

int streamer_start(const streamer_cfg_t *cfg) {
  if (g_running) return -1;
  if (g_ctl) {
    pthread_join(g_ctl, NULL);
    g_ctl = 0;
  }
  reset_counters();
  if (cfg->n_out < 1 || cfg->n_out > STREAMER_MAX_OUT) return -2;
  g_scfg = *cfg;
  if (g_scfg.bitrate_kbps < 1000 || g_scfg.bitrate_kbps > STREAMER_MAX_KBPS) g_scfg.bitrate_kbps = 6000;
  if (g_scfg.height != 720 && g_scfg.height != 1440 && g_scfg.height != 2160) g_scfg.height = 1080;
  if (g_scfg.fps != 30) g_scfg.fps = 60;
  if (g_scfg.audio_kbps != 128 && g_scfg.audio_kbps != 160 && g_scfg.audio_kbps != 192 && g_scfg.audio_kbps != 256)
    g_scfg.audio_kbps = 160;
  if (g_scfg.congested_ms < 250 || g_scfg.congested_ms > 5000) g_scfg.congested_ms = 1000;
  g_running = 1;
  if (thread_start(&g_ctl, controller, NULL, STACK_WORK) != 0) {
    g_running = 0;
    return -1;
  }
  return 0;
}

void streamer_stop(const char *why) {
  if (!g_running && !g_ctl) return;
  if (!g_stop) g_reason = why ? why : "stopped";
  g_stop = 1;
  if (g_ctl) {
    pthread_join(g_ctl, NULL);
    g_ctl = 0;
  }
}

void streamer_status(streamer_status_t *s) {
  memset(s, 0, sizeof *s);
  s->running = g_running;
  stream_out_stats_t st[STREAMER_MAX_OUT];
  pthread_mutex_lock(&g_out_mtx);
  int n = g_nout;
  for (int i = 0; i < n; i++) stream_out_stats(g_out[i], &st[i]);
  pthread_mutex_unlock(&g_out_mtx);
  if (!g_running || !n) return;
  s->height = (int)g_cfg.height;
  s->res_fallback = g_res_fallback;
  s->mic_off_hires = g_mic_on && hi_no_mic();
  long t = now_ms() - g_t0;
  s->uptime_s = t > 0 ? t / 1000 : 0;
  s->paused = g_paused;
  s->n_out = n;
  int all_tls = 1;
  for (int i = 0; i < n; i++) {
    streamer_out_status_t *o = &s->out[i];
    snprintf(o->name, sizeof o->name, "%s", g_scfg.out[i].name);
    o->connected = st[i].connected;
    o->tls = st[i].tls;
    o->reconnects = st[i].reconnects;
    o->video_dropped = st[i].video_dropped;
    o->queue_ms = st[i].queue_ms;
    o->kbps = t > 0 ? st[i].bytes_sent * 8.0 / t : 0;
    snprintf(o->last_error, sizeof o->last_error, "%s", st[i].last_error);
    s->connected |= o->connected;
    if (o->connected && !o->tls) all_tls = 0;
    s->reconnects += o->reconnects;
    s->video_dropped += o->video_dropped;
    if (o->queue_ms > s->queue_ms) s->queue_ms = o->queue_ms;
    s->kbps += o->kbps;
    if (!s->last_error[0] && o->last_error[0])
      snprintf(s->last_error, sizeof s->last_error, n > 1 ? "%s: %s" : "%.0s%s", o->name, o->last_error);
  }
  s->tls = s->connected && all_tls;
  s->frames = g_mux.v_frames;
  s->encode_kbps = g_kbps;
  s->fps = t > 0 ? g_mux.v_frames * 1000.0 / t : 0;
  s->audio_s = g_mux.aus_out * 1024 / 48000.0;
  s->silence_chunks = g_mux.a_silence_chunks;
  s->audio_errors = g_audio_errors;
  s->pauses = g_pauses;
  s->brb_manual = g_brb_manual;
  s->mic_live = g_audio_live_profile == 0;
  s->mic_ducking = g_mic_dual;
  pthread_mutex_lock(&g_mx_mtx);
  if (g_mx && g_mic_dual) {
    mic_mix_stats_t ms;
    mic_mix_stats(g_mx, &ms);
    s->voice = ms.voice;
    s->mic_db = ms.mic_db;
    s->duck_now_db = ms.duck_db;
    s->mix_fallback = ms.fallback;
    s->mix_cancel_db = ms.cancel_db;
    s->mix_offset = ms.offset;
    s->mix_lag = ms.lag;
    s->mic_threshold_db = ms.threshold_db;
    s->noise_removal = ms.noise_removal;
    s->ns_load = ms.ns_load;
  }
  pthread_mutex_unlock(&g_mx_mtx);
  s->brb_reason = g_paused ? g_brb_reason : 0;
  if (g_paused) {
    pthread_mutex_lock(&g_scene_mtx);
    snprintf(s->scene, sizeof s->scene, "%s", g_scene_on);
    pthread_mutex_unlock(&g_scene_mtx);
  }
}

void streamer_set_brb(int on) { g_brb_manual = on ? 1 : 0; }
void streamer_set_mic(int on) { g_mic_on = on ? 1 : 0; }
void streamer_set_test_hi30(int on) { g_test_hi30 = on ? 1 : 0; }
void streamer_set_audio_swap(int on) {
  g_audio_swap = on ? 1 : 0;
  stream_avcap_set_audio_swap(on);
}
void streamer_set_mic_mute(int mute) { g_mic_muted = mute ? 1 : 0; }
int streamer_mic_muted(void) { return g_mic_muted; }
int streamer_mic_unavailable(void) { return g_mic_unavailable; }
void streamer_set_duck_timing(int attack_ms, int hold_ms, int release_ms, float voice_min_db) {
  g_attack_ms = attack_ms;
  g_hold_ms = hold_ms;
  g_release_ms = release_ms;
  g_voice_min_db = voice_min_db;
}
void streamer_set_mic_levels(float duck_db, float mic_gain_db) {
  g_duck_db = duck_db;
  g_mic_gain_db = mic_gain_db;
}
void streamer_set_game_gain(float game_gain_db) {
  if (game_gain_db < -30.0f) game_gain_db = -30.0f;
  if (game_gain_db > 6.0f) game_gain_db = 6.0f;
  g_game_gain_db = game_gain_db;
}
void streamer_set_auto_brb(int on) { g_brb_auto = on ? 1 : 0; }
void streamer_set_noise_removal(int on) { g_noise_removal = on ? 1 : 0; }

void streamer_set_transitions(int on) { g_transitions = on ? 1 : 0; }

static void clip_drop(scene_clip_t *c) {
  if (c) scene_clip_free(c);
  free(c);
}

void streamer_set_scene(int slot, scene_clip_t *clip, scene_clip_t *in, scene_clip_t *clip_hi, scene_clip_t *in_hi,
                        int audio, const char *id) {
  if (slot < 0 || slot >= STREAMER_SLOTS) {
    clip_drop(clip);
    clip_drop(in);
    clip_drop(clip_hi);
    clip_drop(in_hi);
    return;
  }
  if (audio < SCENE_AUDIO_SILENT || audio > SCENE_AUDIO_MIC) audio = SCENE_AUDIO_SILENT;
  pthread_mutex_lock(&g_scene_mtx);
  scene_clip_t *old = g_slot[slot].clip, *old_in = g_slot[slot].in;
  scene_clip_t *old_hi = g_slot[slot].clip_hi, *old_in_hi = g_slot[slot].in_hi;
  g_slot[slot].clip = clip;
  g_slot[slot].in = in;
  g_slot[slot].clip_hi = clip_hi;
  g_slot[slot].in_hi = in_hi;
  g_slot[slot].audio = audio;
  snprintf(g_slot[slot].id, sizeof g_slot[slot].id, "%s", id ? id : "");
  g_slot[slot].gen++;
  pthread_mutex_unlock(&g_scene_mtx);
  clip_drop(old);
  clip_drop(old_in);
  clip_drop(old_hi);
  clip_drop(old_in_hi);
}

void streamer_set_scene_bgm(int slot, const char *pcm_path) {
  if (slot < 0 || slot >= STREAMER_SLOTS) return;
  pthread_mutex_lock(&g_scene_mtx);
  snprintf(g_slot[slot].bgm_path, sizeof g_slot[slot].bgm_path, "%s", pcm_path ? pcm_path : "");
  pthread_mutex_unlock(&g_scene_mtx);
}
