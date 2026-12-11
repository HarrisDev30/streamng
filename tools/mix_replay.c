/* Replays a MIX_DEBUG dump (p0.f32 mix feed, p5.f32 game feed, reads.csv from
 * /data/twitch-ng/mixdump) through common/mic_mix.c on a PC.
 *   mix_replay dumpdir out.f32
 * env: NS=1          noise removal on
 *      VOICE=v.f32   add a mono 48 kHz float voice recording to the mix feed
 *                    (VOICE_DB, default -8), as if it came from the mic
 *      NOISE_DB=-42  add synthetic room noise to the mix feed (fan hiss, hum, key clicks)
 *      DUCK_DB MIC_DB mixer settings (default -12 / +8)
 * Writes what viewers would hear (stereo float) and prints the mixer's stats.
 * Build from the repo root, after tools/fetch-deps.sh:
 *   R=third_party/rnnoise M=third_party/rnnoise-model
 *   cc -O2 -march=x86-64-v3 -w -DUSE_WEIGHTS_FILE -Icommon -I$R/include -I$R/src -I$M \
 *     -DRNNOISE_MODEL="\"$PWD/$M/rnnoise_small.bin\"" tools/mix_replay.c common/mic_mix.c common/rnnoise_model.c \
 *     $R/src/denoise.c $R/src/rnn.c $R/src/pitch.c $R/src/kiss_fft.c $R/src/celt_lpc.c $R/src/nnet.c \
 *     $R/src/nnet_default.c $R/src/parse_lpcnet_weights.c $R/src/rnnoise_tables.c $M/rnnoise_data.c \
 *     -lm -lpthread -o mix_replay */
#include "mic_mix.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


typedef struct { int prof; long long t; int frames; unsigned long long cnt; } rd_t;
static float *load(const char *p, long *frames) {
  FILE *f = fopen(p, "rb");
  if (!f) { perror(p); exit(1); }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  float *o = malloc(n);
  if (fread(o, 1, n, f) != (size_t)n) exit(1);
  fclose(f);
  *frames = n / 8;
  return o;
}
static double envf(const char *k, double d) { const char *v = getenv(k); return v ? atof(v) : d; }

/* synthetic room noise, added to the mix feed (what the mic would pick up) */
static unsigned rs = 12345;
static float urand(void) { rs = rs * 1664525u + 1013904223u; return (rs >> 8) / 8388608.0f - 1.0f; }
static void add_noise(float *pcm, long frames, float db) {
  float a = powf(10.0f, db / 20.0f);
  float b0 = 0, b1 = 0, b2 = 0; /* pink-ish fan hiss */
  long click_at = 4000, click_left = 0;
  for (long i = 0; i < frames; i++) {
    float w = urand();
    b0 = 0.99765f * b0 + w * 0.0990460f;
    b1 = 0.96300f * b1 + w * 0.2965164f;
    b2 = 0.57000f * b2 + w * 1.0526913f;
    float pink = (b0 + b1 + b2 + w * 0.1848f) * 0.25f;
    float hum = 0.5f * sinf(2 * (float)M_PI * 60.0f * i / 48000.0f) + 0.25f * sinf(2 * (float)M_PI * 180.0f * i / 48000.0f);
    float click = 0;
    if (i == click_at) { click_left = 240; click_at = i + 4800 + (long)(urand() * 2400 + 2400); }
    if (click_left > 0) { click = urand() * 6.0f * click_left / 240.0f; click_left--; }
    float n = a * (pink + 0.3f * hum + click);
    pcm[2 * i] += n;
    pcm[2 * i + 1] += n;
  }
}

int main(int argc, char **argv) {
  if (argc < 3) { fprintf(stderr, "usage: mix_replay dumpdir out.f32\n"); return 1; }
  const char *dir = argv[1];
  char p[512];
  long f0, f5;
  snprintf(p, sizeof p, "%s/p0.f32", dir);
  float *a = load(p, &f0);
  snprintf(p, sizeof p, "%s/p5.f32", dir);
  float *b = load(p, &f5);
  if (getenv("VOICE")) { /* add a recorded voice (mono f32) to the mix feed, as the PS5 would */
    long nv;
    FILE *fv = fopen(getenv("VOICE"), "rb");
    if (!fv) { perror("VOICE"); return 1; }
    fseek(fv, 0, SEEK_END); nv = ftell(fv) / 4; fseek(fv, 0, SEEK_SET);
    float *v = malloc(nv * 4);
    if (fread(v, 4, nv, fv) != (size_t)nv) return 1;
    fclose(fv);
    float g = powf(10.0f, (float)envf("VOICE_DB", -8) / 20.0f);
    for (long i = 0; i < f0 && i < nv; i++) { a[2 * i] += g * v[i]; a[2 * i + 1] += g * v[i]; }
  }
  if (getenv("NOISE_DB")) add_noise(a, f0, (float)envf("NOISE_DB", -50));
  snprintf(p, sizeof p, "%s/reads.csv", dir);
  FILE *c = fopen(p, "r");
  char line[256];
  if (!c || !fgets(line, sizeof line, c)) return 1;
  static rd_t r[20000];
  int nr = 0;
  while (nr < 20000 && fgets(line, sizeof line, c)) {
    int prof, fr;
    long long t;
    char hex[64];
    if (sscanf(line, "%d,%lld,%d,%63s", &prof, &t, &fr, hex) != 4) continue;
    unsigned long long v = 0;
    for (int i = 15; i >= 8; i--) { unsigned x; sscanf(hex + 2 * i, "%2x", &x); v = (v << 8) | x; }
    r[nr++] = (rd_t){prof, t, fr, v};
  }
  FILE *fmix = fopen(argv[2], "wb");
  if (!fmix) { perror(argv[2]); return 1; }
  mic_mix_t *m = mic_mix_new();
  mic_mix_set_noise_removal(m, (int)envf("NS", 0));
  mic_mix_set(m, (float)envf("DUCK_DB", -12), (float)envf("MIC_DB", 8), 0);
  long o0 = 0, o5 = 0;
  static float buf[8192];
  int fb = 0, voice_now = 0;
  long blocks = 0, voice_blocks = 0, voice_starts = 0;
  for (int i = 0; i < nr; i++) {
    if (r[i].prof == 0) {
      if (o0 + r[i].frames > f0) break;
      mic_mix_push_mix(m, r[i].cnt, a + 2 * o0, r[i].frames);
      o0 += r[i].frames;
    } else {
      if (o5 + r[i].frames > f5) break;
      mic_mix_push_game(m, r[i].cnt, b + 2 * o5, r[i].frames);
      o5 += r[i].frames;
    }
    int k;
    while ((k = mic_mix_pull(m, buf, 4096)) > 0) fwrite(buf, 8, (size_t)k, fmix);
    mic_mix_stats_t st;
    mic_mix_stats(m, &st);
    fb |= st.fallback;
    if (r[i].prof == 0) { /* once per mix block read (about 10 ms) */
      blocks++;
      if (st.voice) voice_blocks++;
      if (st.voice && !voice_now) voice_starts++;
      voice_now = st.voice;
    }
  }
  fclose(fmix);
  mic_mix_stats_t st;
  mic_mix_stats(m, &st);
  printf("noise removal %d (%.2f%% of a core) | lag %d cancel %.1f dB fallback %d | ducked %.0f%% of the time, %ld times\n",
         st.noise_removal, st.ns_load, st.lag, st.cancel_db, fb, blocks ? 100.0 * voice_blocks / blocks : 0.0, voice_starts);
  return 0;
}
