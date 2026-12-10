/* h264_fade: fade the picture on screen to black (or back from a darkened
 * copy) without decoding or encoding any pixels.
 *
 * H.264 "explicit weighted prediction" lets a P frame say "the previous
 * picture, times w, plus o", per plane. A frame whose every macroblock is
 * P_Skip (no residual, no motion) and whose slice carries such weights is
 * a few dozen bytes, so a fade of the live game's last frame costs nothing
 * on the console. The frames continue the stream they follow: same SPS,
 * the next frame_num, plus our own PPS (CAVLC, weighted_pred_flag = 1) under
 * a PPS id the stream doesn't use.
 *
 * Works on Main-profile streams with pic_order_cnt_type 2 (the PS5's own
 * video and our scene clips once their SPS says Main), frame pictures only. */
#ifndef H264_FADE_H
#define H264_FADE_H

#include <stddef.h>
#include <stdint.h>

#define H264_FADE_PPS_ID 1

typedef struct {
  int ok;
  int profile_idc;
  int sps_id;
  int log2_max_frame_num;
  int poc_type;
  int mb_w, mb_h;
  int frame_mbs_only;
} h264_sps_t;

/* nal: one NAL unit without start code (first byte = NAL header 0x67...). */
int h264_parse_sps(const uint8_t *nal, size_t len, h264_sps_t *out);

/* Our PPS for the stream whose SPS is sps (Annex-B, with start code).
 * Returns bytes written to out, 0 if cap is too small. */
size_t h264_fade_pps(const h264_sps_t *sps, uint8_t *out, size_t cap);

/* From an Annex-B access unit: the SPS inside it (if any) and the slice's
 * frame_num / nal_ref_idc / whether it is an IDR. Needs the SPS in effect.
 * h264_find_sps: 0 = found and fades can follow it, -1 = no SPS in this
 * access unit, -2 = an SPS fades can't follow. h264_slice_frame_num: 0 if a
 * slice was found. */
int h264_find_sps(const uint8_t *au, size_t len, h264_sps_t *out);
int h264_slice_frame_num(const uint8_t *au, size_t len, const h264_sps_t *sps, int *frame_num, int *ref_idc,
                         int *idr);

/* One fade frame (Annex-B: AUD + P slice, every macroblock skipped) that
 * shows the previous picture with luma y' = y*a + 16*(1-a) and chroma
 * c' = c*a + 128*(1-a), i.e. a step a (0..1) of the way toward black,
 * relative to the previous picture. frame_num is the value for this frame
 * (previous reference frame_num + 1, wrapped). The frame is a reference
 * frame, so the next one fades from it. Returns bytes written, 0 on error. */
size_t h264_fade_frame(const h264_sps_t *sps, int frame_num, double a, uint8_t *out, size_t cap);

#endif
