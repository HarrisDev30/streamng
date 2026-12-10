/* h264_fade: fade frames built from weighted prediction. See h264_fade.h. */
#include "h264_fade.h"

#include <string.h>

/* ---- bit reader over RBSP (emulation prevention removed on the fly) ---- */
typedef struct {
  const uint8_t *p;
  size_t len, pos; /* byte position in p */
  int bit;         /* next bit in current byte, 7..0 */
  int zeros;       /* consecutive zero bytes read, for 0x000003 */
  int err;
  uint8_t cur;
  int have;
} br_t;

static int br_byte(br_t *b) {
  for (;;) {
    if (b->pos >= b->len) {
      b->err = 1;
      return 0;
    }
    uint8_t c = b->p[b->pos++];
    if (b->zeros >= 2 && c == 3) { /* emulation prevention byte */
      b->zeros = 0;
      continue;
    }
    b->zeros = c == 0 ? b->zeros + 1 : 0;
    b->cur = c;
    b->have = 1;
    b->bit = 7;
    return 1;
  }
}
static unsigned br_u1(br_t *b) {
  if (!b->have || b->bit < 0) {
    if (!br_byte(b)) return 0;
  }
  unsigned v = (b->cur >> b->bit) & 1u;
  b->bit--;
  return v;
}
static unsigned br_u(br_t *b, int n) {
  unsigned v = 0;
  while (n--) v = (v << 1) | br_u1(b);
  return v;
}
static unsigned br_ue(br_t *b) {
  int z = 0;
  while (!br_u1(b)) {
    if (b->err || ++z > 31) {
      b->err = 1;
      return 0;
    }
  }
  return ((1u << z) - 1u) + br_u(b, z);
}

/* ---- bit writer producing RBSP, then escaped into a NAL ---- */
typedef struct {
  uint8_t buf[256];
  int nbits;
  int err;
} bw_t;

static void bw_u(bw_t *w, unsigned v, int n) {
  for (int i = n - 1; i >= 0; i--) {
    if (w->nbits >= (int)sizeof w->buf * 8) {
      w->err = 1;
      return;
    }
    if ((v >> i) & 1u) w->buf[w->nbits >> 3] |= (uint8_t)(0x80u >> (w->nbits & 7));
    w->nbits++;
  }
}
static void bw_ue(bw_t *w, unsigned v) {
  unsigned x = v + 1;
  int n = 0;
  while ((x >> n) > 1) n++;
  bw_u(w, 0, n);
  bw_u(w, x, n + 1);
}
static void bw_se(bw_t *w, int v) { bw_ue(w, v > 0 ? (unsigned)(2 * v - 1) : (unsigned)(-2 * v)); }
static void bw_trailing(bw_t *w) {
  bw_u(w, 1, 1);
  while (w->nbits & 7) bw_u(w, 0, 1);
}

/* start code + NAL header + escaped RBSP */
static size_t emit_nal(uint8_t hdr, const bw_t *w, uint8_t *out, size_t cap, size_t o) {
  static const uint8_t sc[4] = {0, 0, 0, 1};
  size_t n = (size_t)(w->nbits + 7) / 8;
  if (w->err || o + 5 + n * 3 / 2 + 2 > cap) return 0;
  memcpy(out + o, sc, 4);
  o += 4;
  out[o++] = hdr;
  int zeros = 0;
  for (size_t i = 0; i < n; i++) {
    uint8_t c = w->buf[i];
    if (zeros >= 2 && c <= 3) {
      out[o++] = 3;
      zeros = 0;
    }
    out[o++] = c;
    zeros = c == 0 ? zeros + 1 : 0;
  }
  return o;
}

/* ---- SPS ---- */
int h264_parse_sps(const uint8_t *nal, size_t len, h264_sps_t *s) {
  memset(s, 0, sizeof *s);
  if (len < 4 || (nal[0] & 0x1f) != 7) return -1;
  br_t b = {nal + 1, len - 1, 0, 7, 0, 0, 0, 0};
  s->profile_idc = (int)br_u(&b, 8);
  br_u(&b, 8); /* constraint flags */
  br_u(&b, 8); /* level */
  s->sps_id = (int)br_ue(&b);
  int p = s->profile_idc;
  if (p == 100 || p == 110 || p == 122 || p == 244 || p == 44 || p == 83 || p == 86 || p == 118 || p == 128)
    return -1; /* High profiles: not used by the PS5 or our clips */
  s->log2_max_frame_num = (int)br_ue(&b) + 4;
  s->poc_type = (int)br_ue(&b);
  if (s->poc_type == 0) br_ue(&b);
  else if (s->poc_type == 1) return -1;
  br_ue(&b); /* max_num_ref_frames */
  br_u(&b, 1); /* gaps_in_frame_num_value_allowed_flag */
  s->mb_w = (int)br_ue(&b) + 1;
  s->mb_h = (int)br_ue(&b) + 1;
  s->frame_mbs_only = (int)br_u(&b, 1);
  if (b.err || s->log2_max_frame_num > 16 || s->mb_w > 512 || s->mb_h > 512) return -1;
  s->ok = s->frame_mbs_only && s->poc_type == 2 && (p == 77 || p == 66);
  return s->ok ? 0 : -1;
}

/* Walk the NAL units of an Annex-B access unit by their start codes, but
 * stop at the first slice: its header is all we need, and the slice is
 * nearly the whole frame, so it is never scanned. For non-slice NALs the
 * returned length runs to the next start code; for a slice it is capped at
 * 64 bytes (plenty for the header). */
static const uint8_t *next_nal(const uint8_t *d, size_t len, size_t *pos, size_t *nl) {
  size_t i = *pos;
  while (i + 3 < len && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)) i++;
  if (i + 3 >= len) return NULL;
  size_t s = i + 3;
  int t = d[s] & 0x1f;
  if (t == 1 || t == 5) {
    *nl = len - s < 64 ? len - s : 64;
    *pos = len; /* nothing after the slice header is looked at */
    return d + s;
  }
  size_t e = s;
  while (e + 3 <= len && !(d[e] == 0 && d[e + 1] == 0 && (d[e + 2] == 1 || (d[e + 2] == 0 && e + 3 < len && d[e + 3] == 1))))
    e++;
  if (e + 3 > len) e = len;
  *pos = e;
  *nl = e - s;
  return d + s;
}

int h264_find_sps(const uint8_t *au, size_t len, h264_sps_t *out) {
  size_t pos = 0, nl;
  const uint8_t *n;
  while ((n = next_nal(au, len, &pos, &nl)) != NULL)
    if (nl && (n[0] & 0x1f) == 7) return h264_parse_sps(n, nl, out) == 0 ? 0 : -2;
  return -1;
}

int h264_slice_frame_num(const uint8_t *au, size_t len, const h264_sps_t *sps, int *frame_num, int *ref_idc,
                         int *idr) {
  size_t pos = 0, nl;
  const uint8_t *n;
  while ((n = next_nal(au, len, &pos, &nl)) != NULL) {
    if (!nl) continue;
    int t = n[0] & 0x1f;
    if (t != 1 && t != 5) continue;
    br_t b = {n + 1, nl - 1, 0, 7, 0, 0, 0, 0};
    br_ue(&b); /* first_mb_in_slice */
    br_ue(&b); /* slice_type */
    br_ue(&b); /* pic_parameter_set_id */
    unsigned fn = br_u(&b, sps->log2_max_frame_num);
    if (b.err) return -1;
    *frame_num = (int)fn;
    *ref_idc = (n[0] >> 5) & 3;
    *idr = t == 5;
    return 0;
  }
  return -1;
}

/* ---- our PPS and the fade frames ---- */
size_t h264_fade_pps(const h264_sps_t *sps, uint8_t *out, size_t cap) {
  bw_t w;
  memset(&w, 0, sizeof w);
  bw_ue(&w, H264_FADE_PPS_ID);
  bw_ue(&w, (unsigned)sps->sps_id);
  bw_u(&w, 0, 1); /* entropy_coding_mode_flag: CAVLC */
  bw_u(&w, 0, 1); /* bottom_field_pic_order_in_frame_present_flag */
  bw_ue(&w, 0);   /* num_slice_groups_minus1 */
  bw_ue(&w, 0);   /* num_ref_idx_l0_default_active_minus1 */
  bw_ue(&w, 0);   /* num_ref_idx_l1_default_active_minus1 */
  bw_u(&w, 1, 1); /* weighted_pred_flag */
  bw_u(&w, 0, 2); /* weighted_bipred_idc */
  bw_se(&w, 0);   /* pic_init_qp_minus26 */
  bw_se(&w, 0);   /* pic_init_qs_minus26 */
  bw_se(&w, 0);   /* chroma_qp_index_offset */
  bw_u(&w, 0, 1); /* deblocking_filter_control_present_flag */
  bw_u(&w, 0, 1); /* constrained_intra_pred_flag */
  bw_u(&w, 0, 1); /* redundant_pic_cnt_present_flag */
  bw_trailing(&w);
  return emit_nal(0x68, &w, out, cap, 0); /* nal_ref_idc 3, type 8 */
}

#define WDENOM 6 /* weights in 1/64 */

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

size_t h264_fade_frame(const h264_sps_t *sps, int frame_num, double a, uint8_t *out, size_t cap) {
  if (!sps->ok || cap < 16) return 0;
  if (a < 0) a = 0;
  if (a > 1) a = 1;
  double r = 1.0 - a; /* share of the previous picture that stays */
  int wl = (int)(r * (1 << WDENOM) + 0.5);
  int ol = clampi((int)(16.0 * a + 0.5), -128, 127);
  int wc = wl;
  int oc = clampi((int)(128.0 * a + 0.5), -128, 127);

  /* access unit delimiter: primary_pic_type 1 (I and P slices) */
  static const uint8_t aud[6] = {0, 0, 0, 1, 0x09, 0x30};
  memcpy(out, aud, sizeof aud);

  bw_t w;
  memset(&w, 0, sizeof w);
  bw_ue(&w, 0);                         /* first_mb_in_slice */
  bw_ue(&w, 5);                         /* slice_type: P (all slices) */
  bw_ue(&w, H264_FADE_PPS_ID);          /* pic_parameter_set_id */
  bw_u(&w, (unsigned)frame_num & ((1u << sps->log2_max_frame_num) - 1), sps->log2_max_frame_num);
  /* frame_mbs_only, not IDR, poc type 2: no more picture fields */
  bw_u(&w, 0, 1);                       /* num_ref_idx_active_override_flag */
  bw_u(&w, 0, 1);                       /* ref_pic_list_modification_flag_l0 */
  /* pred_weight_table */
  bw_ue(&w, WDENOM);                    /* luma_log2_weight_denom */
  bw_ue(&w, WDENOM);                    /* chroma_log2_weight_denom */
  bw_u(&w, 1, 1);                       /* luma_weight_l0_flag[0] */
  bw_se(&w, wl);
  bw_se(&w, ol);
  bw_u(&w, 1, 1);                       /* chroma_weight_l0_flag[0] */
  bw_se(&w, wc);                        /* Cb */
  bw_se(&w, oc);
  bw_se(&w, wc);                        /* Cr */
  bw_se(&w, oc);
  bw_u(&w, 0, 1);                       /* dec_ref_pic_marking: adaptive flag 0 (sliding window) */
  bw_se(&w, 0);                         /* slice_qp_delta */
  /* slice_data: every macroblock skipped */
  bw_ue(&w, (unsigned)(sps->mb_w * sps->mb_h));
  bw_trailing(&w);
  /* nal_ref_idc 2, type 1 (non-IDR slice) */
  return emit_nal(0x41, &w, out, cap, sizeof aud);
}
