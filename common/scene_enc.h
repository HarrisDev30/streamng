/* scene_enc: turn one still picture into a looping H.264 clip shaped like the
 * built-in "Be right back" clip (common/placeholder.h): frame 0 is an IDR with
 * SPS/PPS, the rest are P frames that change nothing. Every frame starts with
 * an access unit delimiter. The streamer loops the clip, so each loop starts
 * on a keyframe (one every SCENE_CLIP_FRAMES frames = 2 s).
 *
 * Encoding uses minih264 (third_party/minih264, CC0), plain C + SSE2, one
 * thread, no system calls. */
#ifndef SCENE_ENC_H
#define SCENE_ENC_H

#include <stddef.h>
#include <stdint.h>

#define SCENE_CLIP_FRAMES 120            /* 2 s at 59.94 fps: one keyframe per loop */
#define SCENE_KEY_TARGET_BYTES (400 * 1024) /* keyframe budget: about 1.6 Mbps at one per 2 s */

typedef struct {
  uint8_t *data;   /* Annex-B bytes of all frames */
  size_t size;
  uint32_t *off;   /* frames + 1 offsets into data; frame i is [off[i], off[i+1]) */
  int frames;
  int qp;          /* quantizer the keyframe ended up with */
  int key_bytes;   /* size of frame 0 */
} scene_clip_t;

/* i420: planar Y (w*h), then U and V (w/2 * h/2 each), BT.709 limited range
 * (Y 16-235), which is what the clip says it is. w and h must be even.
 * Starts at quality qp (lower = sharper, 10..51) and raises it until the
 * keyframe fits SCENE_KEY_TARGET_BYTES (or qp reaches 40).
 * Returns 0, or -1 with a message in err. */
int scene_enc_clip(const uint8_t *i420, int w, int h, int qp, scene_clip_t *out, char *err, size_t errlen);
/* The scene's fade-in from black: SCENE_FADE_STEPS pictures, each shown for
 * 2 frames (0.4 s at 59.94 fps), starting with a keyframe. Played once before
 * the looping clip, which then starts on its own keyframe. qp: the clip's
 * quantizer is fine (the fade frames are brief). Same SPS as the clip. */
#define SCENE_FADE_STEPS 12
#define SCENE_FADE_TARGET_BYTES (320 * 1024) /* about what 6 Mbps carries in the fade's 0.4 s */
int scene_enc_fade_in(const uint8_t *i420, int w, int h, int qp, scene_clip_t *out, char *err, size_t errlen);

void scene_clip_free(scene_clip_t *c);

/* The clip as a file: "SCN1", u32 frames, u32 size, (frames+1) u32 offsets,
 * then the data, all little-endian. */
int scene_clip_save(const scene_clip_t *c, const char *path);
int scene_clip_load(scene_clip_t *c, const char *path, size_t max_size);

/* Bilinear resize of an I420 picture (sw x sh -> dw x dh, all even), e.g. a
 * scene's 1920x1080 picture to 2560x1440 for a 1440p stream. */
void scene_yuv_upscale(const uint8_t *src, int sw, int sh, uint8_t *dst, int dw, int dh);

/* Incremental multi-frame encoder for moving scenes (GIF / video fallback
 * when browser WebCodecs VideoEncoder is unavailable, e.g. over plain HTTP). */
typedef struct scene_stream_enc scene_stream_enc_t;
scene_stream_enc_t *scene_enc_begin(int w, int h, int qp, char *err, size_t errlen);
int scene_enc_push(scene_stream_enc_t *e, const uint8_t *i420, int is_key, int repeat, char *err, size_t errlen);
int scene_enc_finish(scene_stream_enc_t *e, scene_clip_t *out, char *err, size_t errlen);
void scene_enc_abort(scene_stream_enc_t *e);
int scene_enc_stream_frames(const scene_stream_enc_t *e);

#endif
