/* PC test for common/h264_fade: splices fade frames into a real PS5 capture
 * the way the streamer will, and writes the result as FLV (through av_mux,
 * like a stream) and as raw Annex-B:
 *   game (5 s) -> game fades to black (0.5 s) -> scene clip (2 s)
 *   -> scene fades to black (0.5 s) -> game again from its next keyframe (3 s)
 * Usage: fade_test capdir scene.scn out.flv out.h264
 * Check: ffmpeg decodes every frame, and the brightness ramps down smoothly. */
#include "av_mux.h"
#include "flv.h"
#include "h264_fade.h"
#include "scene_enc.h"
#include "stream_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void slog(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
}
void notify(const char *fmt, ...) { (void)fmt; }

static uint8_t *slurp(const char *p, long *len) {
  FILE *f = fopen(p, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  *len = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *b = malloc(*len);
  if (fread(b, 1, *len, f) != (size_t)*len) { free(b); b = NULL; }
  fclose(f);
  return b;
}

/* what the streamer will track: the SPS in effect and the last frame_num */
static h264_sps_t g_sps;
static int g_fn = -1, g_have_sps;
static av_mux_t g_m;
static FILE *g_raw;
static long g_t; /* ms of the next frame */
static int g_frames;
static int g_need_pps; /* raw file: put our PPS in front of the first fade frame */

static void track(const uint8_t *au, size_t n) {
  h264_sps_t s;
  if (h264_find_sps(au, n, &s) == 0) { g_sps = s; g_have_sps = 1; g_need_pps = 1; }
  int fn, ref, idr;
  if (g_have_sps && h264_slice_frame_num(au, n, &g_sps, &fn, &ref, &idr) == 0 && ref) g_fn = fn;
}

static void send(const uint8_t *au, size_t n) {
  track(au, n);
  av_mux_video(&g_m, g_t, au, n);
  fwrite(au, 1, n, g_raw);
  g_frames++;
  g_t = (long)((g_frames * 1001L) / 60);
}

/* fade the picture on screen to black over n frames (linear in brightness) */
static int fade_out(int n) {
  if (!g_have_sps || !g_sps.ok || g_fn < 0 || !g_m.flv.fade_ok) {
    printf("fade not possible here (sps ok %d, frame_num %d, fade pps %d)\n", g_sps.ok, g_fn, g_m.flv.fade_ok);
    return -1;
  }
  uint8_t buf[512];
  for (int k = 1; k <= n; k++) {
    double prev = 1.0 - (double)(k - 1) / n, cur = 1.0 - (double)k / n;
    double a = 1.0 - cur / prev; /* step toward black, relative to the previous picture */
    int fn = (g_fn + 1) & ((1 << g_sps.log2_max_frame_num) - 1);
    size_t len = h264_fade_frame(&g_sps, fn, a, buf, sizeof buf);
    if (!len) return -1;
    if (k == 1) { /* first fade frame: our PPS in-band too, as the streamer does */
      uint8_t au[640];
      size_t pl = h264_fade_pps(&g_sps, au, sizeof au);
      memmove(au + pl, buf, len);
      memcpy(au, buf, 6);                /* AUD first */
      size_t p2 = h264_fade_pps(&g_sps, au + 6, sizeof au - 6);
      memcpy(au + 6 + p2, buf + 6, len - 6);
      (void)pl;
      g_need_pps = 0;
      send(au, 6 + p2 + len - 6);
    } else {
      send(buf, len);
    }
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 5) { fprintf(stderr, "usage: fade_test capdir scene.scn out.flv out.h264\n"); return 2; }
  char p[1024];
  long vlen;
  snprintf(p, sizeof p, "%s/video.h264", argv[1]);
  uint8_t *v = slurp(p, &vlen);
  snprintf(p, sizeof p, "%s/video.csv", argv[1]);
  FILE *c = fopen(p, "r");
  if (!v || !c) { fprintf(stderr, "capdir\n"); return 1; }
  static long sz[200000], off[200000];
  int nv = 0;
  char line[256];
  long o = 0;
  if (!fgets(line, sizeof line, c)) return 1;
  while (fgets(line, sizeof line, c)) {
    long t, s;
    unsigned long long pts;
    if (sscanf(line, "%ld,%llu,%ld", &t, &pts, &s) == 3) { off[nv] = o; sz[nv++] = s; o += s; }
  }
  fclose(c);
  scene_clip_t sc;
  if (scene_clip_load(&sc, argv[2], 64u << 20)) { fprintf(stderr, "scene\n"); return 1; }

  if (getenv("NOPPS")) flv_fade_pps_enabled = 0;
  int fades = !getenv("NOFADE");
  FILE *fo = fopen(argv[3], "wb");
  g_raw = fopen(argv[4], "wb");
  flv_file_header(fo);
  if (av_mux_init(&g_m, flv_file_sink, fo, 1920, 1080, 60, 6000000, 160000)) return 1;

  int gi = 0;
  int ng = getenv("GAMEFR") ? atoi(getenv("GAMEFR")) : 300;
  for (; gi < ng; gi++) send(v + off[gi], sz[gi]); /* 5 s of game */
  printf("game: %d frames, last frame_num %d, fade pps in sequence header: %d\n", gi, g_fn, g_m.flv.fade_ok);
  if (fades && fade_out(30)) return 1;
  printf("game faded out: %d\n", fades);
  for (int k = 0; k < 120; k++) send(sc.data + sc.off[k], sc.off[k + 1] - sc.off[k]); /* scene, 2 s */
  printf("scene: 120 frames, last frame_num %d, fade pps: %d\n", g_fn, g_m.flv.fade_ok);
  if (fades && fade_out(30)) return 1;
  printf("scene faded out: %d\n", fades);
  /* back to the game on its next keyframe (the PS5 makes one on request) */
  gi += 150;
  while (gi < nv) {
    const uint8_t *f = v + off[gi];
    int idr = 0;
    for (long k = 0; k + 4 < sz[gi]; k++)
      if (f[k] == 0 && f[k + 1] == 0 && f[k + 2] == 1 && (f[k + 3] & 0x1f) == 5) { idr = 1; break; }
    if (idr) break;
    gi++;
  }
  int g0 = gi;
  for (int k = 0; k < 180 && gi < nv; k++, gi++) send(v + off[gi], sz[gi]);
  printf("game again from frame %d: %d frames\n", g0, gi - g0);
  av_mux_free(&g_m);
  fclose(fo);
  fclose(g_raw);
  printf("total %d frames\n", g_frames);
  return 0;
}
