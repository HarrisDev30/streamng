/* scene_enc: still picture -> looping H.264 clip. See scene_enc.h. */
#define NDEBUG /* minih264 asserts off: keeps the payload free of a new __assert import */
#define MINIH264_IMPLEMENTATION
#define MINIH264_ASSUME_SSE2 1   /* skip the cpuid instruction (see third_party/minih264/SOURCE) */
#define MINIH264_VUI_BT709 1     /* colour info like the PS5's video (see SOURCE) */
#define H264E_SVC_API 0
#define H264E_MAX_THREADS 0
#define H264E_ENABLE_DENOISE 0
/* minih264 picks its bit-writer byte order with "#if __BYTE_ORDER ==
 * __BIG_ENDIAN". The PS5 SDK's FreeBSD headers define neither, so that reads
 * 0 == 0 and every word came out byte-swapped (found in the first console
 * test of v7.0). Give it the compiler's own values. */
#if !defined(__BYTE_ORDER) && !defined(__linux__) && defined(__BYTE_ORDER__)
#define __BYTE_ORDER __BYTE_ORDER__
#define __BIG_ENDIAN __ORDER_BIG_ENDIAN__
#endif
#include "../third_party/minih264/minih264e.h"
_Static_assert(__BYTE_ORDER != __BIG_ENDIAN, "minih264 would write a byte-swapped stream on this little-endian CPU");

#include "scene_enc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t AUD[6] = {0, 0, 0, 1, 0x09, 0xf0}; /* any slice type */

typedef struct {
  uint8_t *buf;
  size_t len, cap;
} grow_t;

static int put(grow_t *g, const void *p, size_t n) {
  if (g->len + n > g->cap) {
    size_t cap = g->cap ? g->cap : 65536;
    while (cap < g->len + n) cap *= 2;
    uint8_t *b = realloc(g->buf, cap);
    if (!b) return -1;
    g->buf = b;
    g->cap = cap;
  }
  memcpy(g->buf + g->len, p, n);
  g->len += n;
  return 0;
}

/* minih264 writes level 4.0 for 1080p; 1080p at 60 fps is level 4.2 (and
 * 1440p at 60 fps is 5.1, passed in as min_level). It
 * also says Constrained Baseline; the clip only uses tools Main allows, and
 * saying Main lets fade frames (weighted prediction, h264_fade.h) follow it.
 * Bytes 1-3 of the SPS NAL (after the start code): profile, constraint
 * flags, level. */
static void fix_sps(uint8_t *p, size_t n, int min_level) {
  for (size_t i = 0; i + 8 < n; i++) {
    if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && (p[i + 3] & 0x1f) == 7) {
      if (p[i + 4] == 66) {
        p[i + 4] = 77;   /* profile_idc: Main */
        p[i + 5] = 0x40; /* constraint_set1_flag: conforms to Main */
      }
      if (p[i + 6] < min_level) p[i + 6] = (uint8_t)min_level;
      return;
    }
  }
}

static void seterr(char *err, size_t errlen, const char *msg, int code) {
  if (err && errlen) snprintf(err, errlen, "%s (%d)", msg, code);
}

/* Scale a picture toward black: luma 16 + (y-16)*a, chroma 128 + (c-128)*a. */
static void dim(const uint8_t *src, uint8_t *dst, size_t ysz, size_t csz, double a) {
  int ka = (int)(a * 256 + 0.5);
  for (size_t i = 0; i < ysz; i++) dst[i] = (uint8_t)(16 + (((int)src[i] - 16) * ka + 128) / 256);
  for (size_t i = ysz; i < ysz + 2 * csz; i++) dst[i] = (uint8_t)(128 + (((int)src[i] - 128) * ka + (ka >= 0 ? 128 : -128)) / 256);
}

/* A clip of `frames` frames at a fixed quantizer (frames = 1: just the
 * keyframe, to try a quantizer cheaply). With fade_steps > 0 it is the
 * fade-in instead: fade_steps pictures from nearly black to full brightness,
 * each shown for 2 frames (frames is then 2 * fade_steps). Returns 0 or -1. */
static int encode_at(const uint8_t *i420, int w, int h, int qp, int frames, int fade_steps, scene_clip_t *out,
                     char *err, size_t errlen) {
  H264E_create_param_t cp;
  memset(&cp, 0, sizeof cp);
  cp.width = w;
  cp.height = h;
  cp.gop = SCENE_CLIP_FRAMES;
  cp.const_input_flag = 1; /* the encoder must not scribble on our picture */

  int sz_persist = 0, sz_scratch = 0;
  int rc = H264E_sizeof(&cp, &sz_persist, &sz_scratch);
  if (rc) { seterr(err, errlen, "encoder rejected the picture size", rc); return -1; }

  H264E_persist_t *enc = malloc((size_t)sz_persist);
  H264E_scratch_t *scratch = malloc((size_t)sz_scratch);
  size_t ysz = (size_t)w * h, csz = ysz / 4;
  uint8_t *pic = malloc(ysz + 2 * csz); /* own copy: input planes are read-only to us */
  grow_t g = {0};
  uint32_t *off = calloc((size_t)frames + 1, sizeof *off);
  if (!enc || !scratch || !pic || !off) {
    seterr(err, errlen, "out of memory", 0);
    goto fail;
  }
  rc = H264E_init(enc, &cp);
  if (rc) { seterr(err, errlen, "encoder init failed", rc); goto fail; }
  memcpy(pic, i420, ysz + 2 * csz);

  H264E_io_yuv_t yuv;
  yuv.yuv[0] = pic;
  yuv.yuv[1] = pic + ysz;
  yuv.yuv[2] = pic + ysz + csz;
  yuv.stride[0] = w;
  yuv.stride[1] = w / 2;
  yuv.stride[2] = w / 2;

  for (int f = 0; f < frames; f++) {
    H264E_run_param_t rp;
    memset(&rp, 0, sizeof rp);
    rp.encode_speed = 5; /* balanced */
    rp.frame_type = f == 0 ? H264E_FRAME_TYPE_KEY : H264E_FRAME_TYPE_P;
    /* P frames at the coarsest quantizer: the picture doesn't change, so
     * they come out as "skip" frames instead of slowly refining the
     * keyframe (which costs bits and makes the quality pulse every loop). */
    rp.qp_min = rp.qp_max = f == 0 ? qp : 51;
    if (fade_steps > 0) { /* fade-in: a new, brighter picture every 2nd frame */
      int fresh = f % 2 == 0;
      if (fresh) dim(i420, pic, ysz, csz, (double)(f / 2 + 1) / fade_steps);
      rp.encode_speed = 9;
      rp.qp_min = rp.qp_max = fresh ? qp : 51;
    }
    rp.desired_frame_bytes = 4 * 1024 * 1024; /* fixed qp: no rate control */
    uint8_t *coded = NULL;
    int n = 0;
    rc = H264E_encode(enc, scratch, &rp, &yuv, &coded, &n);
    if (rc) { seterr(err, errlen, "encoding failed", rc); goto fail; }
    off[f] = (uint32_t)g.len;
    if (put(&g, AUD, sizeof AUD) || put(&g, coded, (size_t)n)) {
      seterr(err, errlen, "out of memory", 0);
      goto fail;
    }
  }
  off[frames] = (uint32_t)g.len;
  /* sanity: frame 0 must be AUD, then an SPS (NAL header 0x67); anything
   * else means the bitstream is garbled (e.g. wrong byte order) */
  if (g.len < sizeof AUD + 5 || memcmp(g.buf + sizeof AUD, "\0\0\0\1\x67", 5)) {
    seterr(err, errlen, "encoder produced a garbled stream", g.len >= sizeof AUD + 5 ? g.buf[sizeof AUD + 4] : -1);
    goto fail;
  }
  fix_sps(g.buf, off[1], (long)w * h > 1920L * 1088 ? 51 : 42);

  free(enc);
  free(scratch);
  free(pic);
  out->data = g.buf;
  out->size = g.len;
  out->off = off;
  out->frames = frames;
  out->qp = qp;
  out->key_bytes = (int)off[1];
  return 0;

fail:
  free(enc);
  free(scratch);
  free(pic);
  free(g.buf);
  free(off);
  return -1;
}

int scene_enc_clip(const uint8_t *i420, int w, int h, int qp, scene_clip_t *out, char *err, size_t errlen) {
  memset(out, 0, sizeof *out);
  if (!i420 || w <= 0 || h <= 0 || (w & 1) || (h & 1) || w > 4096 || h > 2304) {
    seterr(err, errlen, "bad picture size", w);
    return -1;
  }
  if (qp < 10) qp = 10;
  if (qp > 40) qp = 40;
  /* find the quantizer on the keyframe alone, then encode the whole clip */
  for (;;) {
    scene_clip_t k;
    if (encode_at(i420, w, h, qp, 1, 0, &k, err, errlen) < 0) return -1;
    int fits = k.key_bytes <= SCENE_KEY_TARGET_BYTES;
    scene_clip_free(&k);
    if (fits || qp >= 40) break;
    qp += 3;
    if (qp > 40) qp = 40;
  }
  return encode_at(i420, w, h, qp, SCENE_CLIP_FRAMES, 0, out, err, errlen);
}

int scene_enc_fade_in(const uint8_t *i420, int w, int h, int qp, scene_clip_t *out, char *err, size_t errlen) {
  memset(out, 0, sizeof *out);
  if (!i420 || w <= 0 || h <= 0 || (w & 1) || (h & 1) || w > 4096 || h > 2304) {
    seterr(err, errlen, "bad picture size", w);
    return -1;
  }
  /* The fade goes out in 0.4 s: keep it near what the stream sends in that
   * time (SCENE_FADE_TARGET_BYTES), coarser if needed; nobody sees detail in
   * a fade's in-between frames. */
  if (qp < 26) qp = 26;
  for (;;) {
    if (qp > 46) qp = 46;
    if (encode_at(i420, w, h, qp, 2 * SCENE_FADE_STEPS, SCENE_FADE_STEPS, out, err, errlen) < 0) return -1;
    if (out->size <= SCENE_FADE_TARGET_BYTES || qp >= 46) return 0;
    scene_clip_free(out);
    qp += 4;
  }
}

void scene_clip_free(scene_clip_t *c) {
  if (!c) return;
  free(c->data);
  free(c->off);
  memset(c, 0, sizeof *c);
}

static void le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int scene_clip_save(const scene_clip_t *c, const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f) return -1;
  uint8_t hdr[12];
  memcpy(hdr, "SCN1", 4);
  le32(hdr + 4, (uint32_t)c->frames);
  le32(hdr + 8, (uint32_t)c->size);
  int ok = fwrite(hdr, 1, sizeof hdr, f) == sizeof hdr;
  for (int i = 0; ok && i <= c->frames; i++) {
    uint8_t b[4];
    le32(b, c->off[i]);
    ok = fwrite(b, 1, 4, f) == 4;
  }
  ok = ok && fwrite(c->data, 1, c->size, f) == c->size;
  if (fclose(f) != 0) ok = 0;
  return ok ? 0 : -1;
}

int scene_clip_load(scene_clip_t *c, const char *path, size_t max_size) {
  memset(c, 0, sizeof *c);
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
  uint8_t hdr[12];
  if (fread(hdr, 1, sizeof hdr, f) != sizeof hdr || memcmp(hdr, "SCN1", 4)) goto bad;
  uint32_t frames = rd32(hdr + 4), size = rd32(hdr + 8);
  if (frames < 1 || frames > 1000 || size < 16 || size > max_size) goto bad;
  c->off = calloc(frames + 1, sizeof *c->off);
  c->data = malloc(size);
  if (!c->off || !c->data) goto bad;
  for (uint32_t i = 0; i <= frames; i++) {
    uint8_t b[4];
    if (fread(b, 1, 4, f) != 4) goto bad;
    c->off[i] = rd32(b);
    if (c->off[i] > size || (i && c->off[i] < c->off[i - 1])) goto bad;
  }
  if (c->off[0] != 0 || c->off[frames] != size) goto bad;
  if (fread(c->data, 1, size, f) != size) goto bad;
  fclose(f);
  c->frames = (int)frames;
  c->size = size;
  c->key_bytes = (int)c->off[1];
  fix_sps(c->data, c->off[1], 42); /* clips saved by v7.0-v7.3 still say Baseline */
  return 0;
bad:
  fclose(f);
  scene_clip_free(c);
  return -1;
}

void scene_yuv_upscale(const uint8_t *src, int sw, int sh, uint8_t *dst, int dw, int dh) {
  for (int plane = 0; plane < 3; plane++) {
    int pw = plane ? sw / 2 : sw, ph = plane ? sh / 2 : sh, qw = plane ? dw / 2 : dw, qh = plane ? dh / 2 : dh;
    const uint8_t *s = src + (plane == 0 ? 0 : plane == 1 ? (size_t)sw * sh : (size_t)sw * sh * 5 / 4);
    uint8_t *d = dst + (plane == 0 ? 0 : plane == 1 ? (size_t)dw * dh : (size_t)dw * dh * 5 / 4);
    for (int y = 0; y < qh; y++) {
      /* sample centres line up: src = (dst + 0.5) * scale - 0.5, in 1/256ths */
      int fy = (int)(((2L * y + 1) * ph * 256) / (2L * qh)) - 128;
      if (fy < 0) fy = 0;
      int y0 = fy >> 8, ay = fy & 255, y1 = y0 + 1 < ph ? y0 + 1 : y0;
      const uint8_t *r0 = s + (size_t)y0 * pw, *r1 = s + (size_t)y1 * pw;
      for (int x = 0; x < qw; x++) {
        int fx = (int)(((2L * x + 1) * pw * 256) / (2L * qw)) - 128;
        if (fx < 0) fx = 0;
        int x0 = fx >> 8, ax = fx & 255, x1 = x0 + 1 < pw ? x0 + 1 : x0;
        int top = r0[x0] * (256 - ax) + r0[x1] * ax, bot = r1[x0] * (256 - ax) + r1[x1] * ax;
        d[(size_t)y * qw + x] = (uint8_t)((top * (256 - ay) + bot * ay + 32768) >> 16);
      }
    }
  }
}

struct scene_stream_enc {
  H264E_persist_t *enc;
  H264E_scratch_t *scratch;
  uint8_t *pic;
  size_t ysz, csz;
  int w, h, qp;
  grow_t g;
  uint32_t *off;
  int frames, off_cap;
};

scene_stream_enc_t *scene_enc_begin(int w, int h, int qp, char *err, size_t errlen) {
  if (w <= 0 || h <= 0 || (w & 1) || (h & 1) || w > 4096 || h > 2304) {
    seterr(err, errlen, "bad picture size", w);
    return NULL;
  }
  if (qp < 10) qp = 10;
  if (qp > 44) qp = 44;

  H264E_create_param_t cp;
  memset(&cp, 0, sizeof cp);
  cp.width = w;
  cp.height = h;
  cp.gop = SCENE_CLIP_FRAMES;
  cp.const_input_flag = 1;

  int sz_persist = 0, sz_scratch = 0;
  int rc = H264E_sizeof(&cp, &sz_persist, &sz_scratch);
  if (rc) { seterr(err, errlen, "encoder rejected the picture size", rc); return NULL; }

  scene_stream_enc_t *e = calloc(1, sizeof *e);
  if (!e) { seterr(err, errlen, "out of memory", 0); return NULL; }
  e->w = w;
  e->h = h;
  e->qp = qp;
  e->ysz = (size_t)w * h;
  e->csz = e->ysz / 4;
  e->off_cap = 256;
  e->enc = malloc((size_t)sz_persist);
  e->scratch = malloc((size_t)sz_scratch);
  e->pic = malloc(e->ysz + 2 * e->csz);
  e->off = calloc((size_t)e->off_cap, sizeof *e->off);
  if (!e->enc || !e->scratch || !e->pic || !e->off) {
    seterr(err, errlen, "out of memory", 0);
    scene_enc_abort(e);
    return NULL;
  }
  rc = H264E_init(e->enc, &cp);
  if (rc) {
    seterr(err, errlen, "encoder init failed", rc);
    scene_enc_abort(e);
    return NULL;
  }
  return e;
}

int scene_enc_push(scene_stream_enc_t *e, const uint8_t *i420, int is_key, int repeat, char *err, size_t errlen) {
  if (!e || !i420) return -1;
  if (repeat < 1) repeat = 1;
  if (e->frames + repeat > 960) repeat = 960 - e->frames;
  if (repeat <= 0) { seterr(err, errlen, "too many frames", e->frames); return -1; }

  if (e->frames + repeat + 1 > e->off_cap) {
    int cap = e->off_cap;
    while (cap < e->frames + repeat + 1) cap *= 2;
    uint32_t *no = realloc(e->off, (size_t)cap * sizeof *no);
    if (!no) { seterr(err, errlen, "out of memory", 0); return -1; }
    e->off = no;
    e->off_cap = cap;
  }

  memcpy(e->pic, i420, e->ysz + 2 * e->csz);
  H264E_io_yuv_t yuv;
  yuv.yuv[0] = e->pic;
  yuv.yuv[1] = e->pic + e->ysz;
  yuv.yuv[2] = e->pic + e->ysz + e->csz;
  yuv.stride[0] = e->w;
  yuv.stride[1] = e->w / 2;
  yuv.stride[2] = e->w / 2;

  for (int r = 0; r < repeat; r++) {
    H264E_run_param_t rp;
    memset(&rp, 0, sizeof rp);
    rp.encode_speed = 9;
    rp.frame_type = (r == 0 && (e->frames == 0 || is_key)) ? H264E_FRAME_TYPE_KEY : H264E_FRAME_TYPE_P;
    rp.qp_min = rp.qp_max = r == 0 ? e->qp : 51;
    rp.desired_frame_bytes = 4 * 1024 * 1024;
    uint8_t *coded = NULL;
    int n = 0;
    int rc = H264E_encode(e->enc, e->scratch, &rp, &yuv, &coded, &n);
    if (rc) { seterr(err, errlen, "encoding failed", rc); return -1; }
    if (e->g.len + sizeof AUD + (size_t)n > (15u << 20)) {
      seterr(err, errlen, "clip too large", 0);
      return -1;
    }
    e->off[e->frames++] = (uint32_t)e->g.len;
    if (put(&e->g, AUD, sizeof AUD) || put(&e->g, coded, (size_t)n)) {
      seterr(err, errlen, "out of memory", 0);
      return -1;
    }
  }
  return 0;
}

int scene_enc_finish(scene_stream_enc_t *e, scene_clip_t *out, char *err, size_t errlen) {
  if (!e || !out) return -1;
  memset(out, 0, sizeof *out);
  if (e->frames < 1 || e->g.len < sizeof AUD + 5 || memcmp(e->g.buf + sizeof AUD, "\0\0\0\1\x67", 5)) {
    seterr(err, errlen, "encoder produced no valid frames", e->frames);
    scene_enc_abort(e);
    return -1;
  }
  e->off[e->frames] = (uint32_t)e->g.len;
  fix_sps(e->g.buf, e->off[1], (long)e->w * e->h > 1920L * 1088 ? 51 : 42);
  out->data = e->g.buf;
  out->size = e->g.len;
  out->off = e->off;
  out->frames = e->frames;
  out->qp = e->qp;
  out->key_bytes = (int)e->off[1];
  e->g.buf = NULL;
  e->off = NULL;
  scene_enc_abort(e);
  return 0;
}

void scene_enc_abort(scene_stream_enc_t *e) {
  if (!e) return;
  free(e->enc);
  free(e->scratch);
  free(e->pic);
  free(e->g.buf);
  free(e->off);
  free(e);
}

int scene_enc_stream_frames(const scene_stream_enc_t *e) {
  return e ? e->frames : 0;
}
