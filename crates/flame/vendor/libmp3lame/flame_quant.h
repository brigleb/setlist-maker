/*
 * flame_quant.h -- rate-distortion optimized CBR quantization with lookahead.
 *
 * Included by quantize.c; replaces CBR_iteration_loop() when enabled with
 * lame_set_flame_option(gfp, "enabled", 1). MPEG-1 (32/44.1/48 kHz) only;
 * other sample rates use the stock loop.
 *
 * 1. For every granule and channel (a "unit") a table is built per
 *    scalefactor band: for each useful quantizer step, the distortion and the
 *    bits of the band, for a few ways of rounding it (normal, energy-preserving,
 *    wider dead zones).
 * 2. For a Lagrange multiplier lambda, a search picks the global gain,
 *    scalefac_scale, preflag, subblock gains, scalefactor lengths and
 *    scalefactors of a unit that minimize D + lambda * R. One lambda is shared
 *    by the units of a frame, which splits the bits between granules and
 *    channels.
 * 3. Frames wait in a queue with estimates of their rate-distortion curves:
 *    what the tables say each band would cost by itself, scaled to agree with
 *    one real quantization of the frame. A dynamic program over the bit
 *    reservoir works out, from the frames that follow, what every byte left
 *    in the reservoir after the oldest frame is worth.
 * 4. The oldest frame is then quantized at a few lambdas around the one the
 *    plan expects (with joint gr0/gr1 scalefactor sharing and optional
 *    exact-Huffman line-level RDOQ including 2D pair, 4-tuple count1, and
 *    Pass-4 cliff moves), and the quantization with the least distortion plus
 *    value of the reservoir it leaves is polished per band (with scalefactor
 *    length-drop search and a post-polish RDOQ pass) and written.
 *
 * In mid/side frames a side band that is 30 dB or more below its mid band
 * (35 dB below about 1.4 kHz) counts as masked by it. Optional high-frequency
 * masking rolloff (above ~8.3 kHz), smoothed stereo-passage adaptation,
 * piecewise sub/above-masking distortion exponents, temporal anti-birdie band
 * hysteresis, and an embedded bidirectional multi-scale 1D Bark convolutional
 * neural perceptual model with Squeeze-and-Excitation attention, a loudness-
 * invariant 2-frame lookahead universal residual model (zero added flush
 * latency, unifying 44.1/48 kHz and mono/stereo bit density across 32-96 kbps),
 * and a stereo-gated residual music specialist with per-band distortion
 * exponents, tonality-weighted hybrid waveform/envelope high-frequency
 * distortion, quad-clustered count1 air coding, and exact-Huffman HF air rescue
 * keep speech and stereo music crisp and airy at low CBR bitrates.
 *
 * The tables are built only as deep as the lambdas a frame is likely to see
 * need, and deepened when a frame turns out to want more.
 *
 * The stream stays plain CBR: every frame has the same bitrate and size, and
 * only where each frame's data sits in the reservoir changes.
 *
 * Part of the Forecast changes to LAME, under the same license as the library
 * (LGPL, see COPYING).
 */

#include <stdlib.h>
#include "tables.h"
#include <string.h>
#include <math.h>
#include <stdint.h>
#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(FQ_GENERIC_SIMD)
#include <arm_neon.h>
#define FQ_NEON 1
#ifdef __aarch64__
#define FQ_A64 1             /* the AArch64 forms of the vector code */
#endif
/* four table entries of 32 bits, looked up by four small integers: the bytes of the index */
typedef uint8x16_t fq_tbl_idx_t;
#define FQ_TBL_IDX(q, vdup, vadd) vorrq_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vshlq_n_u32((q), 2)), (vdup)), (vadd))
#define FQ_TBL_F32(t, idx) vreinterpretq_f32_u8(vqtbl4q_u8((t), (idx)))
#elif defined(__clang__) && defined(__LITTLE_ENDIAN__) && !defined(FQ_NO_SIMD)
/*
 * No NEON (Intel): the NEON operations that the vector code below uses, written with the
 * compiler's own vector types, which it turns into SSE. So every processor runs the same
 * code, lane for lane, and not a scalar version of it that rounds its sums in another order
 * and so chooses differently. Only what the code below uses is here, and only as much of
 * each operation as it uses.
 */
#define FQ_NEON 1
#define FQ_A64 1
#define FQV static inline __attribute__((always_inline, unused))
typedef float float32x4_t __attribute__((vector_size(16)));
typedef int32_t int32x4_t __attribute__((vector_size(16)));
typedef uint32_t uint32x4_t __attribute__((vector_size(16)));
typedef uint64_t uint64x2_t __attribute__((vector_size(16)));
typedef uint16_t uint16x8_t __attribute__((vector_size(16)));
typedef uint8_t uint8x16_t __attribute__((vector_size(16)));
typedef int32_t int32x2_t __attribute__((vector_size(8)));
typedef uint32_t uint32x2_t __attribute__((vector_size(8)));
typedef uint16_t uint16x4_t __attribute__((vector_size(8)));
typedef uint8_t uint8x8_t __attribute__((vector_size(8)));
typedef struct { uint64_t d[1]; } uint64x1_t;

#define FQV_LOAD(name, vt, et) FQV vt name(const et *p) { vt v; memcpy(&v, p, sizeof(v)); return v; }
#define FQV_STORE(name, vt, et) FQV void name(et *p, vt v) { memcpy(p, &v, sizeof(v)); }
FQV_LOAD(vld1q_f32, float32x4_t, float)
FQV_LOAD(vld1q_s32, int32x4_t, int32_t)
FQV_LOAD(vld1q_u32, uint32x4_t, uint32_t)
FQV_LOAD(vld1q_u8, uint8x16_t, uint8_t)
FQV_STORE(vst1q_f32, float32x4_t, float)
FQV_STORE(vst1q_s32, int32x4_t, int32_t)
FQV_STORE(vst1q_u32, uint32x4_t, uint32_t)
FQV_STORE(vst1q_u8, uint8x16_t, uint8_t)
FQV float32x4_t vdupq_n_f32(float x) { return (float32x4_t) { x, x, x, x }; }
FQV int32x4_t vdupq_n_s32(int32_t x) { return (int32x4_t) { x, x, x, x }; }
FQV uint32x4_t vdupq_n_u32(uint32_t x) { return (uint32x4_t) { x, x, x, x }; }
FQV uint8x16_t vdupq_n_u8(uint8_t x) { return (uint8x16_t) { x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x }; }
FQV uint32x2_t vdup_n_u32(uint32_t x) { return (uint32x2_t) { x, x }; }
FQV uint16x4_t vdup_n_u16(uint16_t x) { return (uint16x4_t) { x, x, x, x }; }
FQV uint8x8_t vdup_n_u8(uint8_t x) { return (uint8x8_t) { x, x, x, x, x, x, x, x }; }

#define FQV_BIN(name, vt, op) FQV vt name(vt a, vt b) { return a op b; }
FQV_BIN(vaddq_f32, float32x4_t, +)
FQV_BIN(vsubq_f32, float32x4_t, -)
FQV_BIN(vmulq_f32, float32x4_t, *)
FQV_BIN(vdivq_f32, float32x4_t, /)
FQV_BIN(vaddq_s32, int32x4_t, +)
FQV_BIN(vsubq_s32, int32x4_t, -)
FQV_BIN(vandq_s32, int32x4_t, &)
FQV_BIN(veorq_s32, int32x4_t, ^)
FQV_BIN(vaddq_u32, uint32x4_t, +)
FQV_BIN(vandq_u32, uint32x4_t, &)
FQV_BIN(vorrq_u32, uint32x4_t, |)
FQV_BIN(veorq_u32, uint32x4_t, ^)
FQV_BIN(vorrq_u8, uint8x16_t, |)
FQV_BIN(vadd_s32, int32x2_t, +)
FQV_BIN(vadd_u32, uint32x2_t, +)
FQV int32x4_t vnegq_s32(int32x4_t a) { return -a; }
FQV float32x4_t vmulq_n_f32(float32x4_t a, float b) { return a * vdupq_n_f32(b); }
FQV uint32x4_t vmulq_n_u32(uint32x4_t a, uint32_t b) { return a * vdupq_n_u32(b); }
/* a + b * c: one rounding where the processor has a fused multiply-add, two where it has not */
FQV float32x4_t vfmaq_f32(float32x4_t a, float32x4_t b, float32x4_t c) { return a + b * c; }
FQV float32x4_t vfmaq_n_f32(float32x4_t a, float32x4_t b, float c) { return a + b * vdupq_n_f32(c); }
#define vfmaq_laneq_f32(a, b, v, lane) vfmaq_n_f32((a), (b), (v)[lane])
#define vdupq_laneq_f32(v, lane) vdupq_n_f32((v)[lane])
#define vgetq_lane_f32(v, lane) ((v)[lane])
#define vgetq_lane_u64(v, lane) ((v)[lane])
#define vget_lane_u32(v, lane) ((v)[lane])
#define vget_lane_u64(a, lane) ((a).d[lane])
FQV float32x4_t fqv_setq_lane_f32(float x, float32x4_t v, int lane) { v[lane] = x; return v; }
#define vsetq_lane_f32(x, v, lane) fqv_setq_lane_f32((x), (v), (lane))
#define vshlq_n_u32(a, n) ((a) << (n))
#define vshrq_n_u32(a, n) ((a) >> (n))
#define vshlq_n_s32(a, n) ((int32x4_t) ((uint32x4_t) (a) << (n)))
#define vshl_n_s32(a, n) ((int32x2_t) ((uint32x2_t) (a) << (n)))
#define vshl_n_u32(a, n) ((a) << (n))

#define FQV_CMP(name, vt, op) FQV uint32x4_t name(vt a, vt b) { return (uint32x4_t) (a op b); }
FQV_CMP(vcgeq_f32, float32x4_t, >=)
FQV_CMP(vcgtq_f32, float32x4_t, >)
FQV_CMP(vcleq_f32, float32x4_t, <=)
FQV_CMP(vcltq_f32, float32x4_t, <)
FQV_CMP(vceqq_f32, float32x4_t, ==)
FQV_CMP(vcgeq_s32, int32x4_t, >=)
FQV_CMP(vcgtq_s32, int32x4_t, >)
FQV_CMP(vcltq_s32, int32x4_t, <)
FQV_CMP(vceqq_s32, int32x4_t, ==)
/* the bits of a where the mask is set and of b where it is clear */
FQV float32x4_t vbslq_f32(uint32x4_t m, float32x4_t a, float32x4_t b) { return (float32x4_t) (((uint32x4_t) a & m) | ((uint32x4_t) b & ~m)); }
FQV int32x4_t vbslq_s32(uint32x4_t m, int32x4_t a, int32x4_t b) { return (int32x4_t) (((uint32x4_t) a & m) | ((uint32x4_t) b & ~m)); }
FQV uint32x4_t vbslq_u32(uint32x4_t m, uint32x4_t a, uint32x4_t b) { return (a & m) | (b & ~m); }
FQV uint8x8_t vbsl_u8(uint8x8_t m, uint8x8_t a, uint8x8_t b) { return (a & m) | (b & ~m); }
FQV float32x4_t vminq_f32(float32x4_t a, float32x4_t b) { return vbslq_f32((uint32x4_t) (a < b), a, b); }
FQV float32x4_t vmaxq_f32(float32x4_t a, float32x4_t b) { return vbslq_f32((uint32x4_t) (a > b), a, b); }
FQV int32x4_t vminq_s32(int32x4_t a, int32x4_t b) { return vbslq_s32((uint32x4_t) (a < b), a, b); }
FQV int32x4_t vmaxq_s32(int32x4_t a, int32x4_t b) { return vbslq_s32((uint32x4_t) (a > b), a, b); }
FQV uint32x4_t vmaxq_u32(uint32x4_t a, uint32x4_t b) { return vbslq_u32((uint32x4_t) (a > b), a, b); }
FQV float32x4_t vabsq_f32(float32x4_t a) { return (float32x4_t) ((uint32x4_t) a & vdupq_n_u32(0x7fffffffu)); }
FQV float32x4_t vsqrtq_f32(float32x4_t a) { return (float32x4_t) { sqrtf(a[0]), sqrtf(a[1]), sqrtf(a[2]), sqrtf(a[3]) }; }

#define FQV_CAST(name, to, from) FQV to name(from a) { return (to) a; }
FQV_CAST(vreinterpretq_s32_u32, int32x4_t, uint32x4_t)
FQV_CAST(vreinterpretq_u32_s32, uint32x4_t, int32x4_t)
FQV_CAST(vreinterpretq_u32_f32, uint32x4_t, float32x4_t)
FQV_CAST(vreinterpretq_f32_u32, float32x4_t, uint32x4_t)
FQV_CAST(vreinterpretq_u64_u32, uint64x2_t, uint32x4_t)
FQV_CAST(vreinterpretq_u64_s32, uint64x2_t, int32x4_t)
FQV_CAST(vreinterpretq_u8_u32, uint8x16_t, uint32x4_t)
FQV_CAST(vreinterpretq_f32_u8, float32x4_t, uint8x16_t)
FQV_CAST(vreinterpret_u8_u32, uint8x8_t, uint32x2_t)
FQV_CAST(vreinterpret_u32_u8, uint32x2_t, uint8x8_t)
FQV uint64x1_t vreinterpret_u64_s32(int32x2_t a) { uint64x1_t r; memcpy(&r, &a, 8); return r; }
FQV uint64x1_t vreinterpret_u64_u32(uint32x2_t a) { uint64x1_t r; memcpy(&r, &a, 8); return r; }

FQV int32x2_t vget_low_s32(int32x4_t a) { return __builtin_shufflevector(a, a, 0, 1); }
FQV int32x2_t vget_high_s32(int32x4_t a) { return __builtin_shufflevector(a, a, 2, 3); }
FQV uint32x2_t vget_low_u32(uint32x4_t a) { return __builtin_shufflevector(a, a, 0, 1); }
FQV uint32x2_t vget_high_u32(uint32x4_t a) { return __builtin_shufflevector(a, a, 2, 3); }
FQV int32x2_t vuzp1_s32(int32x2_t a, int32x2_t b) { return __builtin_shufflevector(a, b, 0, 2); }
FQV int32x2_t vuzp2_s32(int32x2_t a, int32x2_t b) { return __builtin_shufflevector(a, b, 1, 3); }
FQV uint32x2_t vuzp1_u32(uint32x2_t a, uint32x2_t b) { return __builtin_shufflevector(a, b, 0, 2); }
FQV uint32x2_t vuzp2_u32(uint32x2_t a, uint32x2_t b) { return __builtin_shufflevector(a, b, 1, 3); }
FQV int32x4_t vuzp1q_s32(int32x4_t a, int32x4_t b) { return __builtin_shufflevector(a, b, 0, 2, 4, 6); }
FQV int32x4_t vuzp2q_s32(int32x4_t a, int32x4_t b) { return __builtin_shufflevector(a, b, 1, 3, 5, 7); }
FQV uint32x4_t vuzp1q_u32(uint32x4_t a, uint32x4_t b) { return __builtin_shufflevector(a, b, 0, 2, 4, 6); }
FQV uint32x4_t vuzp2q_u32(uint32x4_t a, uint32x4_t b) { return __builtin_shufflevector(a, b, 1, 3, 5, 7); }
FQV float32x4_t vpaddq_f32(float32x4_t a, float32x4_t b) { return __builtin_shufflevector(a, b, 0, 2, 4, 6) + __builtin_shufflevector(a, b, 1, 3, 5, 7); }
FQV uint32x4_t vpaddq_u32(uint32x4_t a, uint32x4_t b) { return __builtin_shufflevector(a, b, 0, 2, 4, 6) + __builtin_shufflevector(a, b, 1, 3, 5, 7); }
#define vextq_f32(a, b, n) __builtin_shufflevector((a), (b), (n), (n) + 1, (n) + 2, (n) + 3)
FQV uint16x4_t vmovn_u32(uint32x4_t a) { return __builtin_convertvector(a, uint16x4_t); }
FQV uint8x8_t vmovn_u16(uint16x8_t a) { return __builtin_convertvector(a, uint8x8_t); }
FQV uint16x8_t vcombine_u16(uint16x4_t a, uint16x4_t b) { return __builtin_shufflevector(a, b, 0, 1, 2, 3, 4, 5, 6, 7); }

FQV float vaddvq_f32(float32x4_t a) { return (a[0] + a[1]) + (a[2] + a[3]); }
FQV uint32_t vaddvq_u32(uint32x4_t a) { return (a[0] + a[1]) + (a[2] + a[3]); }
FQV int32_t vaddvq_s32(int32x4_t a) { return (int32_t) vaddvq_u32((uint32x4_t) a); }
FQV float vmaxvq_f32(float32x4_t a) { float const x = a[0] > a[1] ? a[0] : a[1], y = a[2] > a[3] ? a[2] : a[3]; return x > y ? x : y; }
FQV float vminvq_f32(float32x4_t a) { float const x = a[0] < a[1] ? a[0] : a[1], y = a[2] < a[3] ? a[2] : a[3]; return x < y ? x : y; }
FQV uint32_t vmaxvq_u32(uint32x4_t a) { uint32_t const x = a[0] > a[1] ? a[0] : a[1], y = a[2] > a[3] ? a[2] : a[3]; return x > y ? x : y; }
FQV int32_t vmaxvq_s32(int32x4_t a) { int32_t const x = a[0] > a[1] ? a[0] : a[1], y = a[2] > a[3] ? a[2] : a[3]; return x > y ? x : y; }

FQV float32x4_t vcvtq_f32_s32(int32x4_t a) { return __builtin_convertvector(a, float32x4_t); }
FQV float32x4_t vcvtq_f32_u32(uint32x4_t a) { return __builtin_convertvector(a, float32x4_t); }
/* To an integer, towards zero. NEON saturates what does not fit and C leaves it undefined, so
   the value is brought in range first; all the code below converts is far inside it. */
FQV int32x4_t vcvtq_s32_f32(float32x4_t a)
{
    float32x4_t const hi = vdupq_n_f32(2147483520.0f), lo = vdupq_n_f32(-2147483648.0f);
    int32x4_t const r = __builtin_convertvector(vmaxq_f32(vminq_f32(a, hi), lo), int32x4_t);
    return vbslq_s32((uint32x4_t) (a > hi), vdupq_n_s32(0x7fffffff), r);
}
FQV uint32x4_t vcvtq_u32_f32(float32x4_t a)
{
    float32x4_t const hi = vdupq_n_f32(2147483520.0f);
    int32x4_t const r = __builtin_convertvector(vmaxq_f32(vminq_f32(a, hi), vdupq_n_f32(0.0f)), int32x4_t);
    return vbslq_u32((uint32x4_t) (a > hi), vdupq_n_u32(0xffffffffu), (uint32x4_t) r);
}

/* four table entries of 32 bits, looked up by four small integers. NEON does it with byte
   lookups in the 64 bytes of the table that it holds in registers; here the table stays in
   memory. An index past the 16 entries gives 0, as the byte lookups do. */
typedef struct { const float *p; } uint8x16x4_t;
FQV uint8x16x4_t vld1q_u8_x4(const uint8_t *p) { uint8x16x4_t t; t.p = (const float *) (const void *) p; return t; }
typedef uint32x4_t fq_tbl_idx_t;
#define FQ_TBL_IDX(q, vdup, vadd) ((void) (vdup), (void) (vadd), ((q) << 2) & 0xffu)
FQV float fqv_tbl1(const float *p, uint32_t i) { return i < 64u ? p[i >> 2] : 0.0f; }
FQV float32x4_t fqv_tbl_f32(uint8x16x4_t t, uint32x4_t i) { return (float32x4_t) { fqv_tbl1(t.p, i[0]), fqv_tbl1(t.p, i[1]), fqv_tbl1(t.p, i[2]), fqv_tbl1(t.p, i[3]) }; }
#define FQ_TBL_F32(t, idx) fqv_tbl_f32((t), (idx))
#endif


#define FQ_NS 64             /* quantizer steps kept per band */
#define FQ_SOFF 130          /* step tables cover steps -FQ_SOFF .. 299 */
#define FQ_BIG 1e30f
#define FQ_NV 4              /* rounding variants: normal, energy-preserving, two dead zones */
#define FQ_NONE 0xffff
#define FQ_PTS 48            /* points kept of a frame's rate-distortion curve */
#define FQ_DENSE 6           /* points of the curve on each side of its start that are ptstep apart ... */
#define FQ_SPARSE 4          /* ... and the rest are this many times further apart */
#define FQ_DZMAX 2           /* largest value of a band that is also tried with wider dead zones */
#define FQ_SUB 2             /* the plan interpolates this many steps between points */
#define FQ_CLIMB 0.25        /* step, in log2(lambda), of the search for the quantization of a frame */
#define FQ_DEPTH 3.0         /* the tables first serve lambdas down to this far below where the last frame was ... */
#define FQ_DEEPER 2.0        /* ... and this much further each time that is not enough */
#define FQ_TOPBITS 1.25f     /* the sampled curve of a frame reaches at least this many times its own bits */
#define FQ_TAIL 1            /* table entries kept past the first that is not worth a bit at the floor */
#define FQ_SIDEMASK_LOW 0.316f /* the mid channel masks the side 5 dB less below about 1.4 kHz, where the ear tells the two apart better */
#define FQ_MOFF 60           /* largest scalefactor times largest multiplier */
#define FQ_GMAX 40 /* a multiple of 8 */          /* most global gains searched */
#define FQ_MW (FQ_GMAX + 56 + 2 * FQ_MOFF + 4)
#define FQ_MW_L 96           /* compact L1-resident stride for long blocks (GP<=16: max idx < 88) */

static float fq_istep[FQ_SOFF + 300], fq_step[FQ_SOFF + 300], fq_step34[FQ_SOFF + 300];
static float fq_qthr[4]; /* (m+1) - adj43[m] for branchless NEON quantization when x < 4 */
static int fq_tables_ready = 0;

/*
 * Embedded stereo-gated residual music specialist (1026 read-only floats).
 * Activated when mus_nn_scale > 0 and scaled by stereo_t_env so mono and
 * near-mono speech frames remain bit-for-bit unaffected.
 *   Direct input projection: [ConvNet out_h(24), raw band features(16)] -> 16 (tanh)
 *   Depthwise k=3 Bark conv over 16 channels + residual
 *   Per-band heads: dw[22], dm[22], dk[22], dplo[22], dphi[22], dsd[22], dsphi[22], env[8]
 *   Global heads: dfr, dmb, dhcap_db + 5 learned air-coding parameters
 */
#define FQ_MUS_NW 1026
#define FQ_MUS_SIDE_AIR_W 0.25f

static const float fq_nn_mus_w[FQ_MUS_NW] = {
    -0.110609762f, +0.0665241852f, +0.0944951549f, +0.148181155f, +0.0840738863f, -0.0665236115f, +0.0489335582f, +0.0437937789f,
    -0.13078101f, -0.0590421185f, +0.0582895465f, +0.0252446774f, -0.179743677f, +0.0172651466f, -0.123718813f, +0.0944357142f,
    -0.0987564847f, -0.132995889f, -0.242203251f, +0.0626676157f, -0.0248734504f, +0.0192302391f, -0.182266638f, -0.0671087652f,
    +0.00232110778f, -0.0783566833f, -0.0894319788f, +0.0375688039f, -0.0180305019f, -0.0885687768f, +0.137483522f, +0.125160336f,
    +0.0590877831f, -0.0511785671f, +0.0323068202f, -0.0635788292f, -0.0927884802f, -0.0374625139f, -0.0871842578f, -0.192056879f,
    +0.190445244f, -0.0901176482f, +0.25492397f, +0.0859114453f, +0.0903457925f, -0.0500092618f, -0.329781085f, -0.00703658629f,
    +0.323944479f, -0.00835296605f, -0.264040172f, -0.194123581f, -0.0313880369f, -0.133677408f, -0.0702683851f, +0.0106728962f,
    +0.026992701f, -0.0465692803f, +0.00630970439f, -0.221251726f, +0.0653174222f, -0.017056426f, -0.0159080494f, +0.146363869f,
    -0.00891762599f, -0.0234627258f, -0.0814657658f, -0.0735144094f, +0.09489014f, -0.0339617357f, +0.119920991f, +0.00235384004f,
    +0.180256695f, -0.0743892789f, -0.0473919325f, +0.246563494f, +0.18577145f, +0.0610657148f, +0.0421526246f, +0.0696679205f,
    +0.137955904f, +0.164524376f, -0.0710220113f, +0.16585882f, +0.0672693253f, -0.0267166384f, -0.117086984f, +0.391622335f,
    +0.167625248f, +0.187568471f, +0.123082943f, -0.137366697f, -0.207871661f, +0.0395781286f, +0.233532205f, +0.0699593872f,
    -0.264610589f, -0.061160285f, +0.0706255957f, -0.131849945f, -0.235417262f, -0.033179611f, -0.131663784f, +0.30108583f,
    +0.0397417471f, +0.00921257026f, +0.165094241f, +0.0662596598f, -0.0779344514f, +0.0859028623f, -0.0239036959f, -0.0629667714f,
    +0.0659647509f, -0.202278465f, +0.0949739888f, -0.123448782f, -0.140959576f, +0.0563087203f, +0.0607382953f, -0.0253680181f,
    +0.153793916f, -0.299950927f, +0.0827294886f, -0.342492163f, -0.136585772f, -0.0334395356f, +0.0428561382f, +0.0224428531f,
    -0.0264393464f, +0.0112513229f, +0.0340320356f, +0.0298957024f, +0.105283983f, -0.294297844f, -0.101408266f, -0.370002627f,
    -0.129169837f, -0.0480079465f, +0.172892436f, -0.30049473f, +0.0349424481f, -0.294507653f, -0.368804663f, -0.081021063f,
    +0.185294569f, +0.0904651508f, +0.0151427723f, -0.0374315083f, +0.00311439577f, +0.12611264f, -0.207231492f, +0.180401668f,
    +0.0971720442f, -0.271278054f, +0.0247470848f, +0.0930927545f, +0.0803341568f, +0.0537543036f, -0.157836437f, +0.0608893037f,
    -0.18512556f, +0.0782915205f, +0.230279833f, +0.481465787f, +0.0850478932f, +0.150126666f, -0.156837091f, -0.206021264f,
    +0.0786452144f, +0.23068583f, +0.00265971874f, -0.104026727f, -0.221898317f, -0.12877214f, -0.0270363037f, -0.468151808f,
    +0.155244008f, +0.274193555f, +0.0682454929f, +0.233390063f, +0.314094663f, -0.0871381611f, +0.0923760384f, -0.338558197f,
    +0.0731469542f, +0.0501648672f, -0.0128315315f, -0.0835684985f, +0.187882006f, +0.260184616f, -0.187463522f, -0.101350777f,
    -0.138245821f, +0.0211398508f, -0.03086886f, -0.0461612716f, +0.0480424091f, +0.106675558f, -0.0347898677f, -0.13909997f,
    +0.24200429f, -0.115335368f, -0.238377601f, +0.0751278773f, -0.0237360597f, +0.0114456676f, -0.115949959f, +0.344384462f,
    +0.28801766f, +0.0340853706f, -0.033156462f, -0.136969477f, -0.20706363f, +0.12408784f, +0.0119084558f, -0.372030377f,
    +0.0592712164f, -0.170730412f, -0.00075468584f, +0.283260137f, +0.00646267459f, -0.0529083945f, -0.0115807047f, -0.125698209f,
    -0.0468504354f, -0.184554353f, -0.0638980865f, +0.0237114243f, +0.112259954f, +0.0606449097f, +0.118526772f, +0.0169758387f,
    -0.0669362471f, +0.0371454097f, +0.0425988622f, -0.136803374f, +0.170479655f, +0.130339384f, +0.0668237433f, -0.0437633209f,
    +0.220427394f, -0.197192997f, -0.335868567f, +0.0856712461f, -0.222073704f, -0.166183338f, -0.091507569f, -0.174613252f,
    -0.0249054432f, +0.0954500511f, +0.0142118009f, -0.165746629f, -0.264315903f, +0.109532267f, -0.027554743f, +0.148379415f,
    +0.165667638f, +0.00556396227f, -0.25729087f, +0.0819224492f, -0.0596494116f, +0.12550737f, +0.0357291885f, -0.178921297f,
    +0.057863418f, -0.0130527131f, +0.308146417f, +0.0778966546f, -0.0185733344f, -0.147819817f, +0.124821149f, +0.227534428f,
    +0.134142414f, +0.105047613f, +0.164438739f, +0.0362807959f, +0.192195192f, -0.0620339997f, +0.092009671f, -0.15005976f,
    +0.108347684f, -0.269579709f, +0.0589053556f, -0.225257665f, -0.127526939f, -0.00255701551f, -0.0389214382f, -0.0457505919f,
    +0.155441195f, -0.149068356f, +0.260336518f, +0.0431019552f, +0.00464592176f, -0.0122761354f, +0.135977909f, +0.0145377405f,
    -0.213957369f, -0.091925621f, +0.0625879914f, +0.0334747992f, -0.0151457544f, +0.108774789f, +0.0438627936f, +0.135791659f,
    -0.042200733f, +0.201954275f, -0.264180899f, -0.142517909f, -0.03939908f, +0.043333292f, +0.00217038393f, +0.0440344848f,
    +0.0909445807f, -0.014152091f, -0.0995262712f, -0.0927078351f, +0.0971192271f, +0.141034603f, -0.0405485295f, -0.14530842f,
    -0.0367940702f, +0.0333750807f, -0.104096733f, -0.040936552f, -0.396323621f, -0.251690954f, +0.229196474f, +0.146056801f,
    +0.247649282f, +0.0713690072f, -0.0956851393f, -0.00326370983f, -0.359119862f, -0.279019922f, +0.0529785454f, -0.0960018113f,
    -0.18286112f, -0.0913884565f, +0.084844999f, +0.143681735f, -0.0903815776f, +0.137715116f, +0.085448198f, -0.0132165859f,
    -0.0525208637f, +0.00761113549f, -0.0259363577f, -0.0889494494f, -0.197255805f, -0.139656842f, +0.149313107f, +0.122868411f,
    +0.0381963365f, +0.0153375436f, -0.0491062477f, -0.112444937f, -0.0282423086f, +0.126592293f, -0.228371173f, +0.101039477f,
    -0.214685842f, +0.0232998095f, +0.214505136f, +0.0566444993f, +0.289464176f, -0.201022193f, -0.3384206f, -0.093937479f,
    -0.0736662894f, +0.00934981368f, +0.099278003f, +0.0956157073f, +0.172800407f, +0.121645801f, -0.0457439087f, -0.176501572f,
    -0.149526671f, -0.173562899f, +0.234564126f, -0.0975670889f, -0.268367887f, +0.129737929f, -0.0595065244f, -0.19841978f,
    +0.0284024049f, +0.135134742f, -0.021227954f, +0.105671115f, +0.132086799f, -0.0431188866f, +0.107635394f, +0.169982731f,
    -0.107007802f, -0.145820588f, +0.126803845f, +0.12590538f, -0.112139814f, -0.0242600683f, -0.0114421966f, -0.0100851562f,
    -0.040246211f, +0.0626394823f, +0.280881107f, -0.265676439f, -0.26083982f, -0.227019921f, +0.173042685f, -0.402714849f,
    -0.252314568f, +0.187746048f, +0.0623862036f, -0.214791507f, -0.0479234196f, -0.134440362f, +0.0436429828f, +0.0722583458f,
    -0.0231142901f, -0.303249389f, -0.107601494f, -0.113202706f, +0.221794546f, +0.164769828f, +0.116209492f, -0.18550241f,
    -0.13393119f, -0.065276742f, +0.076065138f, +0.059713766f, -0.0500403903f, +0.102982119f, -0.0834074691f, -0.010083871f,
    -0.039849516f, -0.21800369f, -0.0636654049f, +0.0225021988f, -0.0879854783f, +0.145688176f, -0.102934636f, +0.0692042634f,
    -0.0441671535f, -0.0776043758f, -0.0814367533f, -0.305732638f, -0.0417825803f, +0.0345173441f, -0.0672894344f, -0.313795537f,
    +0.16832456f, -0.110226624f, +0.0695410371f, +0.161030784f, -0.0176476035f, +0.0865709037f, -0.00656510377f, -0.159174532f,
    -0.0393361114f, -0.179335505f, +0.0724758059f, +0.118688047f, -0.0204426367f, -0.136491388f, +0.0847096369f, -0.0422121286f,
    +0.104093589f, +0.0245955288f, +0.019111f, -0.113231562f, -0.04487646f, +0.105213851f, -0.0481684282f, +0.0897916704f,
    +0.111503415f, +0.0629793182f, -0.0163563117f, +0.0266552512f, -0.0922388956f, +0.00734695978f, -0.0417938456f, -0.0736290067f,
    -0.0299156606f, +0.123537652f, -0.292694628f, +0.174607858f, -0.0813691169f, +0.113195971f, -0.104890354f, -0.0940990299f,
    +0.037685167f, +0.0241405629f, +0.0215799157f, -0.0331785306f, -0.0535185337f, -0.0293543246f, -0.0760593563f, -0.0494739637f,
    -0.000531492115f, -0.103218973f, -0.152792007f, +0.123593211f, -0.157431543f, -0.0354630575f, +0.149887741f, -0.0780377164f,
    +0.0586366802f, -0.0663947985f, +0.111398265f, +0.227946252f, +0.186716273f, +0.0853447318f, +0.130524352f, -0.110121489f,
    -0.1227061f, +0.118639253f, -0.0402425937f, +0.030746704f, +0.130601376f, +0.0993980169f, -0.0200968739f, +0.138280079f,
    +0.134787902f, -0.0998847857f, +0.0467739142f, +0.186818078f, +0.183312714f, +0.0569298044f, +0.0959396958f, +0.166171804f,
    +0.0352749452f, +0.0668714195f, +0.0609725676f, -0.0584067367f, -0.0686937869f, +0.0458964109f, +0.166888073f, +0.0591851138f,
    +0.201652393f, +0.0725719556f, +0.00411738083f, -0.0253421701f, -0.146215737f, +0.20151031f, +0.0382130779f, +0.220449284f,
    -0.00640061544f, +0.166373193f, -0.0200453363f, -0.131151274f, +0.0425241366f, -0.0821299776f, +0.0457721166f, +0.0321912393f,
    +0.0671379417f, +0.0712799579f, -0.16938588f, +0.0998262018f, -0.113813385f, +0.0373503119f, -0.0676269457f, +0.193558216f,
    +0.00727455178f, -0.0192399248f, +0.254287302f, +0.0327515602f, -0.0984852165f, -0.0775250793f, +0.118617401f, +0.18095465f,
    +0.106852904f, -0.108057819f, +0.0930003449f, +0.0530064106f, -0.000190691571f, -0.177907154f, +0.269749552f, +0.0729690641f,
    +0.00190089131f, +0.12588957f, +0.100424953f, +0.134039819f, -0.0980572179f, -0.11803402f, +0.133517012f, -0.000779014546f,
    -0.0959492624f, -0.0665633455f, -0.0497375764f, -0.0901386365f, +0.026376171f, +0.0541410707f, -0.168205306f, +0.0894635469f,
    -0.120689809f, -0.0136077655f, -0.0148653388f, +0.00610494986f, -0.0333534032f, +0.263114661f, -0.0952367187f, -0.119278699f,
    -0.166138142f, +0.0753006786f, +0.0488844998f, -0.162032828f, +0.0332758762f, +0.222866371f, +0.15899232f, +0.0349244699f,
    +0.134298176f, +0.123988509f, -0.0149138961f, -0.00532584125f, +0.0480095334f, +0.14957577f, -0.188352928f, -0.0441666394f,
    +0.102919072f, -0.0692531765f, -0.0266161505f, -0.163545176f, +0.0271891747f, -0.117557213f, -0.07435821f, -0.154218867f,
    -0.0405374616f, +0.00707172928f, -0.0841780007f, +0.00291018747f, -0.100766234f, -0.00791823119f, -0.190998465f, +0.0310720056f,
    -0.0193725582f, +0.00236420683f, +0.059227895f, -0.0363102406f, -0.0107423551f, -0.0117977802f, -0.0943615362f, +0.132046714f,
    +0.19902283f, -0.0351541899f, -0.0078308247f, -0.187599227f, +0.182187065f, -0.103124417f, +0.0832050592f, -0.0724241212f,
    +0.0832498819f, +0.0830895826f, -0.146148384f, -0.0821577907f, -0.0683309436f, -0.0290333461f, +0.0520221293f, +0.121933974f,
    +0.147390708f, +0.176118776f, -0.0436914936f, +0.231834218f, +0.217449218f, -0.154938206f, +0.0652160496f, -0.0101665556f,
    +0.210939169f, +0.114747301f, -0.0177473314f, +0.169579029f, +0.282500863f, -0.0133702643f, -0.102951415f, +0.122593753f,
    +0.19828859f, +0.188984379f, -0.272552967f, -0.187354967f, -0.0299190395f, -0.0717590824f, -0.0790869296f, +0.161608711f,
    +0.0532113276f, -0.187650144f, -0.347027093f, -0.0453014262f, -0.102821492f, -0.157103091f, -0.1748171f, -0.089679271f,
    +0.141181603f, -0.261123449f, -0.182099715f, -0.266055137f, +0.0362553336f, -0.105161957f, -0.0630822033f, -0.0427173898f,
    +0.0835430175f, +0.0397993512f, +0.0970597491f, +0.129065931f, +0.115810521f, +0.0623694323f, +0.00610213773f, -0.0844710395f,
    -0.134184897f, -0.0259453971f, -0.219558001f, -0.191488117f, +0.0942006782f, -0.17708458f, +0.0588508099f, -0.0530742183f,
    -0.0575172454f, +0.194957584f, -0.0508734174f, +0.119376615f, -0.166427091f, +0.155923247f, +0.181552455f, +0.0958158299f,
    -0.0363844149f, -0.158914149f, -0.252049536f, -0.24837099f, -0.419130743f, -0.494109094f, -0.454877228f, -0.42525202f,
    -0.131110251f, -0.270440817f, +0.128793284f, -0.0828409269f, +0.176756218f, +0.0814085752f, +0.237948447f, +0.238265038f,
    +0.242917627f, +0.231903657f, +0.19450219f, +0.112232022f, -0.00555992685f, +0.258840919f, -0.21321404f, +0.355026543f,
    -0.0558647737f, +0.096867606f, -0.211381555f, -0.114377052f, +0.169208571f, -0.000837635424f, -0.125239372f, +0.28848505f,
    -0.0118494648f, -0.0822977722f, +0.534327984f, +0.219959348f, -0.142023638f, +0.062411651f, -0.352438122f, -0.134631202f,
    -0.139186859f, -0.048083242f, -0.0804002509f, -0.102154471f, +0.235680684f, +0.123519056f, +0.529137135f, +0.481223434f,
    +0.089469716f, -0.100299239f, +0.273576409f, -0.0158454087f, +0.100635082f, +0.147664487f, -0.0397934839f, -0.271797329f,
    -0.315625548f, +0.209506899f, -0.0320894159f, +0.301550239f, +0.218937293f, +0.0859064534f, -0.0699625611f, -0.649243772f,
    -0.0506185964f, -0.21495226f, +0.39318347f, -0.0656978786f, +0.0324322022f, +0.065349564f, -0.133144766f, +0.200949699f,
    -0.387698144f, -0.0376577489f, +0.101898953f, +0.165165991f, -0.259375125f, -0.0252402499f, +0.0929384157f, -0.161381394f,
    +0.00141116849f, +0.270847857f, -0.239231199f, +0.0537023954f, -0.398997754f, +0.326151967f, -0.0363823511f, -0.221564949f,
    -0.448183f, +0.0833475292f, -0.142212942f, -0.224014834f, +0.0808503628f, +0.374991298f, -0.368972242f, -0.388873488f,
    -0.197169378f, +0.469985247f, +0.00750873378f, +0.0481606014f, +0.0717134029f, -0.276157111f, +0.0178693049f, -0.0410084054f,
    -0.0221714489f, -0.219261855f, +0.22656773f, -0.186589628f, +0.0143743223f, -0.486659229f, +0.0500705913f, -0.22937353f,
    +0.0668883398f, -0.0572316125f, +0.870398223f, +0.328941345f, +0.422438264f, +0.515771687f, +0.51491946f, +0.533378303f,
    +0.278022289f, +0.550697148f, -0.169309586f, +0.187474579f, -0.15746069f, -0.109258458f, -0.144971758f, -0.346082151f,
    -0.385628968f, -0.313817739f, -0.212492228f, -0.0570081621f, +0.0935602486f, -0.054029569f, -0.321153969f, -0.309949279f,
    +0.228624701f, +0.0053336299f, -0.2157709f, +0.0739017501f, -0.197728142f, +0.402882278f, +0.139358431f, -0.143085986f,
    +0.29978928f, -0.237841964f, -0.0227318387f, +0.467179537f, +0.0101817641f, +0.201935858f, +0.0495892763f, +0.169884309f,
    +0.0878552943f, -0.157696709f, +0.28312394f, +0.214348778f, -0.085531339f, +0.315982103f, +0.321661085f, +0.0116223432f,
    -0.00227684528f, +0.513010204f, +0.924074769f, +0.359150231f, +0.628299654f, +0.386558264f, +0.482537478f, +0.790286064f,
    +0.472229719f, +0.10493549f, -0.186041176f, -0.110231712f, +0.108649537f, +0.35601908f, +0.181772694f, +0.0320381075f,
    -0.225669548f, -0.173695877f, +0.358966738f, -0.196594477f, +0.255119443f, -0.0271369871f, -0.100300685f, +0.546517611f,
    -0.0472222641f, -0.0820227563f, +0.107027642f, +0.0891921371f, -0.0208047703f, -0.254000396f, -0.0606568456f, -0.605563581f,
    +0.0132078277f, +0.635756969f, -0.13372311f, +0.170057535f, +0.121513568f, +0.419767559f, +0.0930617973f, +0.0209067911f,
    -0.373995215f, +0.105099589f, +0.184765577f, -0.170148581f, +0.0588389263f, -0.0881723017f, -0.251436591f, -0.0283248592f,
    -0.0374595448f, +0.276828706f, -0.0436724126f, -0.096790038f, +0.0148317432f, -0.294544995f, +0.223097533f, -0.00160589942f,
    +0.146622032f, +0.11005047f, -0.0321955644f, -0.0622740984f, +0.204026178f, +0.0369069912f, +0.32966876f, +0.275686234f,
    -0.0185735524f, -0.313503772f, +0.115901597f, +0.213277981f, +0.0564028732f, -0.32844615f, -0.0218918454f, +0.25522849f,
    -0.275137275f, +0.239755824f, +0.0168155637f, -0.383954048f, -0.212085307f, -0.193144754f, -0.0128957946f, -0.00330414367f,
    +0.199937448f, +0.30886361f, +0.0249939952f, +0.208439991f, +0.230873927f, -0.00297656329f, +0.177626222f, +0.14414151f,
    +0.109828196f, -0.150502145f, +0.0694075301f, +0.0718202665f, -0.105189949f, -0.352180272f, -0.220225558f, -0.0545437746f,
    -0.29707256f, +0.0225940086f, +0.103353627f, -0.143398166f, -0.326005816f, -0.00600056443f, -0.273538619f, +0.376560509f,
    +0.193423271f, -0.217672542f, -3.4970572f, -2.16760921f, -0.0344395414f, +0.374485821f, +0.62497586f, +1.07144547f,
    +0.678679526f, +1.16483867f, -0.412254363f, -0.131251976f, +0.178264275f, -0.0633572713f, +0.0245600194f, +0.190368071f,
    +0.456736386f, +0.147951245f, -0.00938255526f, +0.147750407f, +0.383296043f, -0.143826023f, +0.175447226f, -0.170419365f,
    +0.0708442926f, +0.0157214645f, -0.295651644f, +0.0868943557f, -0.166858777f, -0.0411513075f, -0.115696624f, +0.134338796f,
    +0.123833485f, -0.188451871f, -0.134294048f, -0.353527218f, -0.0680986345f, +0.855264366f, +0.267921269f, +0.893699229f,
    +0.391584367f, +0.532609761f
};

static inline float
fq_dot16(const float *a, const float *b)
{
#ifdef FQ_NEON
    float32x4_t s0 = vmulq_f32(vld1q_f32(a),      vld1q_f32(b));
    float32x4_t s1 = vmulq_f32(vld1q_f32(a + 4),  vld1q_f32(b + 4));
    float32x4_t s2 = vmulq_f32(vld1q_f32(a + 8),  vld1q_f32(b + 8));
    float32x4_t s3 = vmulq_f32(vld1q_f32(a + 12), vld1q_f32(b + 12));
    return vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3)));
#else
    float s = 0.0f;
    int i;
    for (i = 0; i < 16; i++) s += a[i] * b[i];
    return s;
#endif
}

static inline float
fq_dot40(const float *a, const float *b)
{
    float s = fq_dot16(a, b) + fq_dot16(a + 16, b + 16);
#ifdef FQ_NEON
    float32x4_t s0 = vmulq_f32(vld1q_f32(a + 32), vld1q_f32(b + 32));
    float32x4_t s1 = vmulq_f32(vld1q_f32(a + 36), vld1q_f32(b + 36));
    return s + vaddvq_f32(vaddq_f32(s0, s1));
#else
    int i;
    for (i = 32; i < 40; i++) s += a[i] * b[i];
    return s;
#endif
}

/* High profile for 44.1 and 48 kHz stereo CBR. Respect explicit stereo_air opt-out. */
static inline int
fq_high_profile(const lame_internal_flags *gfc)
{
    const SessionConfig_t *cfg = &gfc->cfg;
    return cfg->flame.stereo_air && cfg->channels_out == 2 && cfg->vbr == vbr_off
        && (cfg->samplerate_out == 44100 || cfg->samplerate_out == 48000)
        && (cfg->avg_bitrate == 64 || cfg->avg_bitrate == 80);
}

/* Tonality-weighted hybrid waveform + spectral-envelope distortion for diffuse HF bands */
static inline float
fq_eff_noise_m(const lame_internal_flags *gfc, float noise_l2, float eq, float en, float sqrt_en, float env_beta)
{
    if (env_beta <= 0.0f || en <= 0.0f)
        return noise_l2;
    {
        float const d = sqrt_en - sqrtf(Max(0.0f, eq));
        float const n_env = d * d * (eq > en ? 2.5f : 1.0f);
        /* A quadratic envelope penalty has almost no slope just below
           the target. Charge a linear amplitude deficit there, keeping
           the same cost for silence and the original overshoot penalty. */
        if (fq_high_profile(gfc) && d > 0.0f) {
            float const deficit = n_env + 0.72f * (d * sqrt_en - n_env);
            return (1.0f - env_beta) * noise_l2 + env_beta * deficit;
        }
        return (1.0f - env_beta) * noise_l2 + env_beta * n_env;
    }
}

typedef struct {
    float   dw[22];
    float   dm[22];
    float   dk[22];
    float   dplo[22];
    float   dphi[22];
    float   dsd[22];
    float   dsphi[22];
    float   env[22];
    float   dfr;
    float   dmb;
    float   dhcap_db;
} fq_mus_out;

/*
 * Embedded universal multi-producer residual perceptual model (1210 read-only floats).
 * Active whenever nn_scale > 0 across speech, mono, and stereo music (32-96 kbps,
 * 44.1 & 48 kHz) with 2-frame exact lookahead inside the existing queue (zero added
 * flush latency) and loudness-invariant relative frame energy.
 *   Input per band (48 floats): [ConvNet out_h(24), raw band features(16), u_ctx(8)]
 *   16 hidden -> 5-tap multi-scale depthwise Bark conv (bm2, bm, b, bp, bp2) + residual
 *   Per-band heads: dw[22], dm[22], dk[22], dplo[22], dphi[22], env[8], stereo dsd/dsphi
 *   Global heads: dfr, dmb, dhcap_db + 5 learned air/continuity parameters
 */
#define FQ_UNIV_NW 1210

static const float fq_nn_u_w[FQ_UNIV_NW] = {
    +0.237558469f, +0.104154281f, +0.0233757179f, +0.0197147969f, +0.184180126f, +0.280398756f, -0.256282121f, +0.28062731f,
    +0.25976494f, +0.0537972786f, +0.194722354f, -0.0143440431f, -0.222316951f, +0.141868144f, -0.0958508998f, -0.244475305f,
    -0.0866862833f, +0.0286681224f, +0.230635986f, +0.133198097f, -0.104889616f, -0.0517577678f, +0.0942130014f, +0.180344075f,
    -0.0385484099f, +0.0127148991f, +0.117898367f, +0.0696469545f, -0.115111798f, -0.112745896f, -0.165419891f, +0.00284718489f,
    -0.0387698524f, +0.0337324478f, -0.187555134f, -0.176514372f, +0.0092091281f, -0.0645591468f, -0.0305374246f, +0.0824274495f,
    +0.0513740443f, -0.361907035f, -0.07231953f, +0.185513899f, -0.204400569f, +0.178038239f, +0.222555339f, +0.0544870757f,
    -0.106293f, -0.0142961182f, +0.132257998f, +0.0328145549f, +0.120853215f, -0.177037269f, -0.228774443f, +0.13043797f,
    -0.0248803254f, -0.167731717f, -0.115148917f, +0.00980385859f, -0.053757336f, +0.127117813f, +0.0910997316f, -0.00618847832f,
    +0.119285062f, -0.197720021f, +0.201681674f, +0.0701892897f, +0.231304958f, -0.170992389f, +0.0125119844f, -0.423716992f,
    -0.121502437f, +0.216420829f, -0.0662632883f, -0.291594386f, +0.117603317f, -0.0453612022f, -0.146148175f, -0.175189033f,
    -0.0417805314f, -0.059786737f, +0.187192976f, +0.0954934806f, -0.160804987f, +0.0827040151f, +0.341754138f, +0.03316487f,
    +0.216168165f, +0.134838656f, +0.0394102f, +0.130673409f, +0.07810954f, -0.0758529007f, +0.131287187f, -0.213853985f,
    +0.498536736f, +0.0739423782f, -0.062873818f, +0.0979049355f, +0.0740907192f, -0.204936147f, +0.0205123182f, +0.151094094f,
    -0.173497513f, -0.361427367f, -0.256801277f, -0.169137046f, +0.193795547f, -0.0362577289f, -0.175580695f, -0.0904830694f,
    -0.0611413531f, +0.105832972f, -0.250186384f, +0.308704793f, +0.116503745f, -0.0614472218f, -0.241844296f, +0.305609465f,
    +0.117703319f, +0.159052491f, +0.214314833f, +0.152232707f, -0.065526545f, -0.0972126573f, +0.018301202f, +0.255938202f,
    -0.210877135f, -0.118898384f, +0.153535709f, -0.0039961068f, +0.0525200628f, -0.0218213312f, +0.138483331f, +0.113679089f,
    -0.00641299644f, -0.286410898f, -0.139161631f, +0.192529038f, -0.133544087f, +0.169735f, +0.0473066457f, -0.24247323f,
    -0.00592936808f, -0.109994866f, +0.205054075f, -0.229018137f, -0.0713198856f, -0.255297333f, -0.170836106f, +0.261178255f,
    -0.0415875204f, +0.0375836268f, -0.311094403f, +0.160650849f, -0.106481709f, -0.0785964951f, -0.102442592f, -0.235158294f,
    -0.118540742f, +0.119017236f, +0.295183748f, -0.197505653f, -0.0420462303f, +0.132810369f, -0.083502844f, +0.28602612f,
    +0.157406136f, +0.423523396f, +0.0766188875f, +0.288596302f, +0.163745657f, -0.149708331f, +0.125648946f, -0.155957237f,
    -0.048215799f, +0.0419283807f, -0.178123161f, -0.142913774f, -0.130518809f, +0.156784222f, +0.019952409f, -0.118445359f,
    -0.185095206f, -0.10992606f, -0.0527001731f, -0.265589774f, -0.0104366699f, -0.0282159224f, -0.0656711608f, -0.0155869313f,
    +0.0239537284f, +0.0688353255f, -0.135195225f, +0.289963543f, +0.325628221f, +0.0392401926f, -0.00140356109f, +0.0356009379f,
    +0.0752840638f, -0.0751981363f, +0.0950897262f, -0.216068745f, -0.114715107f, -0.177995637f, -0.0724431053f, +0.00749869086f,
    +0.102519996f, -0.0950865969f, +0.209316164f, -0.059300676f, +0.188544407f, -0.138004988f, +0.0922864527f, -0.180503622f,
    +0.287702978f, +0.238466352f, -0.174920693f, -0.231003881f, +0.127450213f, +0.153266877f, -0.0384678952f, +0.214448348f,
    -0.243662998f, +0.0642953217f, -0.199027643f, -0.0775775686f, -0.118534908f, -0.0472657569f, -0.240597859f, +0.273633212f,
    +0.00232229475f, -0.199195802f, +0.158088848f, -0.0888799131f, +0.203279987f, +0.342755049f, +0.147785529f, +0.0296948403f,
    +0.240019292f, -0.28220734f, -0.223737776f, -0.0710703507f, +0.16251041f, -0.131701544f, -0.249594271f, +0.175324157f,
    +0.0733310357f, +0.137843177f, +0.229906633f, +0.0980294719f, -0.0676536858f, +0.016806284f, -0.193042308f, +0.0604415722f,
    -0.0678892732f, +0.0592114367f, +0.104080088f, -0.223454908f, -0.00479758484f, -0.195115894f, +0.266388088f, +0.211850762f,
    -0.138146996f, -0.117301948f, -0.0456723161f, +0.0652802512f, +0.296535462f, -0.134368181f, +0.217322096f, -0.197483554f,
    +0.202653259f, +0.106626637f, -0.321683556f, -0.114155702f, -0.0829191059f, +0.405653447f, -0.0245821215f, +0.335453987f,
    +0.0565744713f, +0.0707087368f, -0.0581716634f, -0.102237806f, -0.00397083815f, -0.202129558f, +0.104171306f, -0.12313775f,
    -0.0755453333f, +0.222229704f, +0.087634407f, -0.212274879f, -0.130413264f, +0.248017326f, -0.231811747f, -0.328183353f,
    +0.0990693197f, -0.167385414f, -0.207241386f, -0.137314394f, -0.430751055f, -0.0253530294f, +0.0729653761f, -0.199923038f,
    -0.0552438758f, +0.0704967752f, +0.00886265654f, -0.0440319218f, -0.179651022f, -0.0546810701f, -0.262297124f, -0.1705008f,
    -0.213625386f, -0.0479168594f, +0.471583337f, +0.138080493f, -0.0684393942f, +0.0939081088f, -0.275828958f, -0.196891218f,
    +0.0915468335f, -0.164649054f, -0.090430066f, +0.1363208f, -0.303982794f, -0.00667102821f, -0.0229820237f, +0.319412261f,
    -0.0239745993f, -0.177742139f, -0.0223906022f, +0.253032714f, -0.307403564f, -0.179588571f, +0.0144913979f, +0.102985784f,
    +0.161469802f, -0.223841608f, +0.0403469428f, +0.180408642f, +0.0523155183f, +0.0156719014f, +0.0782586038f, -0.300998211f,
    -0.17459631f, +0.115533359f, +0.117721833f, +0.0766574442f, -0.0344995335f, -0.00909478683f, +0.207296535f, -0.0688858256f,
    +0.0596936606f, +0.180133447f, +0.0759027675f, -0.0921953842f, +0.0269917306f, +0.143805221f, +0.360380083f, +0.0375428647f,
    -0.0428684652f, -0.0898383185f, +0.00772912381f, +0.301424772f, -0.194352478f, +0.266636342f, +0.428420991f, -0.172205344f,
    +0.352542937f, -0.375464767f, -0.247095183f, +0.000714609108f, -0.161140367f, +0.115929723f, -0.222396508f, -0.0187409073f,
    +0.148324743f, +0.183206394f, +0.174522981f, +0.149967805f, +0.050653182f, -0.267077208f, -0.116006449f, +0.0215453207f,
    +0.207219765f, +0.123672172f, -0.149037793f, +0.226510048f, +0.11602398f, -0.0975534618f, +0.324678153f, -0.147360787f,
    +0.0711540058f, -0.0823331326f, -0.241742253f, +0.348954678f, +0.205911398f, -0.162078828f, -0.0318921544f, +0.13704443f,
    +0.26680246f, -0.0600289516f, -0.102347083f, +0.00898417179f, +0.00750338985f, +0.294018656f, -0.302040637f, -0.0521192476f,
    +0.180518448f, -0.0255944673f, -0.0986661613f, +0.281897664f, +0.254494607f, +0.105165616f, +0.158814117f, -0.113289595f,
    -0.2209699f, +0.0268586874f, +0.330238253f, +0.0939572826f, -0.213852718f, +0.159420833f, +0.304742724f, +0.0449425839f,
    -0.0466564558f, +0.118338473f, -0.142151073f, +0.0241623819f, -0.058622431f, +0.0552100167f, -0.243497059f, +0.0279036462f,
    -0.0786085948f, +0.193732247f, +0.349740863f, -0.284293175f, -0.0630294681f, -0.389410168f, -0.163602039f, -0.082879439f,
    +0.127127439f, -0.095329687f, +0.13547121f, -0.0453835316f, +0.204847142f, +0.091077134f, +0.065140985f, -0.284407496f,
    +0.122181736f, +0.0752805695f, +0.0237086266f, -0.0472625159f, +0.262302369f, -0.0644212365f, +0.0394510329f, -0.0762543678f,
    +0.115201749f, +0.111785166f, +0.0864901245f, -0.0714534819f, +0.0996144041f, +0.0499634482f, +0.100199386f, +0.186646372f,
    +0.0190478526f, -0.270169228f, +0.130978957f, +0.211378083f, +0.0818787962f, -0.131388932f, +0.0268532503f, +0.0729381219f,
    +0.0898487791f, -0.01502252f, -0.00326639344f, -0.00136153551f, -0.171417996f, +0.0358594283f, -0.211445913f, -0.210386917f,
    -0.320023596f, -0.115248606f, +0.287109137f, -0.0510422327f, -0.338405073f, -0.013628074f, +0.144818395f, +0.0467836447f,
    +0.259007812f, -0.00717989076f, -0.133876145f, -0.320919722f, -0.29077214f, +0.27438426f, -0.184018031f, -0.0326675624f,
    +0.0105254073f, -0.127268195f, -0.101574011f, -0.00718798675f, +0.0432819314f, +0.074093692f, -0.0129848877f, +0.0406662337f,
    -0.0465364419f, -0.100489944f, +0.164739162f, -0.07703273f, +0.303063154f, +0.0640019923f, -0.0836096555f, +0.19291614f,
    -0.310236722f, -0.0342404768f, -0.0441804454f, -0.238864765f, -0.32878682f, +0.399107754f, +0.0366782248f, +0.0875069499f,
    -0.145762444f, -0.334084392f, +0.147118583f, -0.107208945f, -0.16541864f, +0.0366493464f, -0.172503069f, -0.214242652f,
    +0.430763423f, -0.0907018259f, -0.172590539f, +0.114415593f, -0.0902462006f, +0.0494171754f, -0.255217463f, -0.0532250293f,
    -0.111586876f, -0.275030196f, +0.0304211322f, -0.0243470483f, +0.0896293446f, -0.0132553028f, +0.224668086f, -0.0654989108f,
    +0.10719122f, +0.0151092466f, +0.196428388f, +0.0110191507f, +0.182927608f, -0.321852446f, +0.0100296047f, +0.181505337f,
    -0.0988967344f, -0.203703716f, -0.192378163f, +0.205336809f, +0.318849772f, +0.130155966f, -0.204750985f, +0.0320382118f,
    +0.248167917f, -0.118277408f, +0.016803788f, +0.0810516924f, +0.0275975335f, +0.0203489717f, +0.268018216f, +0.0825199932f,
    +0.289147645f, +0.0414644592f, +0.157750204f, +0.00487526692f, +0.139506027f, -0.0758717433f, +0.215614811f, +0.164620295f,
    +0.11792098f, +0.0180117805f, +0.0983261615f, -0.261359602f, +0.280294359f, -0.23985213f, +0.00251646712f, +0.0910453349f,
    -0.1264451f, +0.081931591f, +0.0140485885f, -0.204802096f, +0.123935945f, +0.0234492496f, +0.0021430261f, -0.129953831f,
    +0.153468668f, +0.128409982f, -0.26605913f, -0.074753806f, +0.108543664f, -0.066428639f, +0.34630087f, +0.2355849f,
    +0.0941123292f, -0.114320941f, -0.143941343f, +0.0646583959f, +0.121149614f, +0.0507982373f, -0.146971747f, +0.265261114f,
    +0.0469181873f, -0.120423786f, -0.144505754f, +0.108175099f, +0.107961833f, -0.25040254f, +0.00958224945f, -0.142940357f,
    +0.231978267f, +0.0571627989f, -0.452861995f, -0.175338671f, +0.0858348757f, +0.272686571f, -0.288664818f, +0.0784058124f,
    -0.0308648441f, +0.286783069f, +0.00425979123f, -0.0899278522f, +0.0186482947f, -0.0852051675f, +0.169349745f, -0.254273981f,
    -0.073199451f, +0.157316372f, -0.0838400871f, +0.00594904646f, +0.151098505f, +0.0733587667f, -0.185297787f, -0.236584008f,
    -0.31127432f, -0.0690339431f, -0.0672248751f, +0.140255764f, +0.152008995f, +0.171218783f, +0.0931736529f, +0.240900174f,
    +0.121900134f, -0.0827607587f, +0.044503551f, +0.0938539132f, -0.145014092f, +0.223026887f, +0.212023914f, -0.0940098017f,
    +0.120275334f, +0.157655761f, -0.0656370893f, +0.223423719f, +0.0719131753f, +0.0687874481f, +0.0170239117f, +0.10680151f,
    +0.0133930827f, +0.0389538519f, -0.0753081292f, -0.041634351f, +0.100123897f, +0.350873977f, -0.154627532f, +0.138480708f,
    +0.0755891576f, +0.24500908f, -0.239775956f, -0.145848379f, -0.0303866398f, -0.344272107f, +0.0771334544f, +0.0845539495f,
    -0.423007876f, -0.00964284595f, +0.0179984756f, -0.175846666f, +0.178242356f, +0.0933149606f, +0.259723783f, +0.293551207f,
    -0.337968558f, +0.0494085513f, -0.302640706f, +0.246201098f, -0.166037738f, +0.0703062639f, +0.0827237815f, +0.0653195679f,
    -0.0606807321f, -0.096440576f, +0.0290931761f, +0.319175929f, +0.249448374f, -0.158163294f, -0.0392356925f, -0.0312237609f,
    -0.268762171f, -0.19775714f, +0.176843584f, -0.126630709f, -0.168955743f, -0.0428957269f, +0.391388446f, -0.218623966f,
    -0.266043156f, +0.0925176665f, +0.0864673555f, +0.0240863524f, +0.282600284f, +0.0666243359f, +0.151861995f, -0.238058254f,
    +0.166144252f, -0.206863716f, -0.045932591f, +0.167653278f, +0.21245344f, +0.159737825f, -0.0558683611f, +0.0662570372f,
    -0.0868637487f, -0.176548302f, -0.0593872704f, +0.0588045269f, -0.104553014f, +0.291366875f, -0.000565018388f, -0.0918652117f,
    +0.269566327f, +0.24064514f, +0.0503015965f, +0.0713204443f, -0.0384229124f, -0.27540803f, -0.20327726f, -0.109363168f,
    +0.233155638f, +0.0344531015f, +0.0912012011f, +0.0114572393f, +0.0951069295f, +0.124548241f, +0.0615194477f, +0.0684693009f,
    +0.177487805f, -0.0536260419f, -0.0402853712f, +0.148505658f, -0.0901671574f, -0.0317638777f, +0.0993893147f, -0.0685080141f,
    -0.0165096037f, +0.130349651f, +0.0217760336f, -0.0973467007f, +0.0761115551f, +0.150610834f, +0.164489105f, -0.193930149f,
    -0.167701498f, +0.0193027165f, -0.0142231397f, -0.0534935594f, -0.0218371525f, -0.366072774f, +0.237897888f, -0.0981593207f,
    +0.217613965f, +0.179869503f, +0.0296147708f, +0.20589374f, -0.148504391f, -0.117368191f, -0.123319954f, -0.240089655f,
    +0.464330226f, +0.0819931403f, +0.172114462f, +0.230499193f, -0.0245499332f, -0.00214828202f, -0.0376556143f, -0.0743135959f,
    -0.144527137f, +0.0626805872f, -0.00430100877f, +0.240149632f, +0.0374516807f, +0.115104802f, +0.132351547f, -0.196085334f,
    -0.0116971722f, -0.0725567117f, -0.106777988f, +0.0651783422f, +0.0187840946f, -0.129057035f, -0.185104936f, -0.0249007419f,
    +0.150576577f, +0.0275244787f, -0.167919233f, -0.0624801032f, +0.0494547002f, +0.00016319369f, -0.0556848608f, +0.138300493f,
    +0.157128304f, +0.232926354f, -0.136253178f, +0.00906475261f, +0.0737539902f, -0.00727725588f, -0.0819401667f, +0.284569114f,
    +0.0551858395f, +0.0276604593f, +0.010316547f, +0.0648516417f, +0.0551979877f, -0.108859137f, +0.293309093f, -0.0287151989f,
    -0.0392566696f, -0.115396932f, +0.14524506f, +0.00473973202f, -0.0534602925f, -0.0587414131f, -0.150622606f, +0.135815978f,
    +0.093975395f, -0.182891965f, -0.00478238147f, -0.0422739089f, +0.238582328f, -0.109481603f, -0.331009388f, -0.134533077f,
    -0.023743432f, -0.0370353758f, -0.03412975f, +0.192945197f, -0.289716542f, +0.138948366f, -0.0729996487f, +0.0758515522f,
    +0.0151726846f, +0.0975141227f, +0.0694926456f, -0.113483831f, -0.233080596f, +0.230807871f, +0.0541817285f, -0.0378101207f,
    -0.0779907554f, -0.0631422922f, -0.110267438f, -0.0392215066f, -0.0336241499f, -0.201838151f, +0.063507095f, -0.00150148512f,
    -0.183792382f, -0.0447012112f, +0.0990808904f, -0.339539647f, +0.0750551298f, -0.365588039f, -0.25930804f, -0.201858282f,
    +0.285800904f, +0.0199263562f, +0.163128868f, -0.192724794f, -0.120723262f, -0.170312136f, -0.217442438f, -0.13477838f,
    +0.0870571882f, +0.0499300063f, -0.00133180723f, -0.0539619215f, +0.0627295375f, +0.174766868f, -0.216556728f, -0.00635003019f,
    +0.0371444002f, -0.0877609476f, -0.154938012f, -0.018767409f, -0.139060095f, +0.106761895f, -0.092234619f, -0.190318272f,
    -0.0898924246f, +0.0585127398f, +0.043285843f, +0.0567761399f, +0.0099749025f, +0.0793555081f, -0.01649848f, +0.239182979f,
    -0.0759541541f, +0.0547828525f, +0.0562578887f, +0.20817852f, -0.284398079f, -0.0949088186f, +0.0139995646f, -0.107486032f,
    +0.327174306f, -0.0689740553f, +0.0533925369f, +0.2999129f, +0.0465147384f, +0.193548635f, +0.132751182f, -0.00616034446f,
    -0.00337109272f, -0.0184406191f, +0.0437351577f, -0.0192114953f, -0.166859806f, +0.113533154f, +0.041672904f, +0.252188951f,
    -0.132810578f, -0.138174877f, -0.0164403785f, +0.0240775701f, +0.0771947727f, +0.0394953787f, -0.114215836f, -0.0948030651f,
    -0.0624762811f, -0.141334876f, +0.134267256f, +0.00050705811f, -0.120328344f, +0.140161529f, +0.0749527365f, -0.0539684147f,
    -0.0661174208f, -0.179750875f, -0.0586678609f, +0.0447617732f, +0.0981082916f, -0.00883860327f, +0.26029247f, +0.200597554f,
    +0.151358083f, +0.146980956f, -0.0765706077f, +0.134907201f, +0.127173826f, -0.0772123635f, +0.163160101f, -0.151410148f,
    -0.0729471445f, -0.0088358717f, -0.0327354595f, +0.26404345f, -0.167538151f, -0.146183923f, -0.258696467f, -0.275541633f,
    -0.0421117134f, -0.113605835f, +0.0801019371f, -0.218751684f, -0.190449372f, +0.0448341519f, +0.0229196884f, +0.0165758841f,
    +0.308413148f, +0.0474945754f, +0.0700904652f, +0.220625654f, -0.0469879135f, -0.0501540229f, -0.139785662f, -0.0659471229f,
    -0.00831528287f, +0.0894416571f, +0.00140091148f, -0.0964865088f, +0.130926773f, +0.150052369f, -0.143412918f, -0.26806289f,
    -0.093745701f, -0.0617533848f, +0.138197407f, -0.0646553114f, -0.0563085116f, +0.00775365392f, -0.0671304017f, -0.0178897958f,
    +0.216144979f, +0.164071217f, -0.0674521327f, +0.111964636f, +0.0227059685f, -0.0786090642f, -0.0873887092f, -0.0857271254f,
    -0.111253701f, -0.0895010158f, +0.0183895193f, -0.228763357f, +0.0227157343f, +0.170459285f, +0.175006181f, -0.0688771158f,
    -0.155718103f, -0.102151155f, +0.0292529315f, +0.176811993f, -0.296810776f, -0.0351957381f, +0.0605159625f, -0.0436503738f,
    -0.111321464f, +0.0788240135f, +0.0787366331f, +0.00110063562f, -0.274868757f, -0.0780785605f, +0.122204639f, -0.0668580383f,
    -0.00248279981f, -0.102699809f, -0.0274344888f, +0.101183653f, -0.155674681f, +0.0496632345f, -0.217312321f, -0.104947209f,
    +0.164321527f, -0.00429173419f, -0.0428505763f, +0.0498151295f, -0.150045797f, -0.136409283f, -0.0615465306f, -0.133808494f,
    +0.193443194f, -0.369460225f, +0.0900375098f, +0.202058136f, +0.0600909814f, +0.133803099f, -0.169654042f, +0.155218273f,
    +0.0296934117f, -0.231713504f, -0.243693203f, +0.0544189252f, +0.0689170361f, +0.0242063999f, -0.0250504017f, -0.132175043f,
    -0.134362191f, +0.201402485f, -0.0829791278f, +0.0476287492f, -0.101731867f, -0.0313149989f, +0.154089019f, -0.204781771f,
    +0.164370418f, -0.0880422071f, -0.0170246009f, +0.0226145256f, +0.171340898f, -0.278686255f, -0.0485908501f, +0.0755565315f,
    -0.107484661f, -0.0351008363f, -0.278151661f, +0.265857637f, -0.299394608f, +0.171337306f, +0.0522763282f, -0.101217702f,
    +0.379323423f, -0.074137263f, +0.0760309547f, -0.156264991f, -0.0383755043f, +0.119097248f, +0.000676242227f, -0.220518485f,
    -0.140973732f, -0.0328122415f, -0.0347035192f, +0.18754676f, -0.0779535398f, +0.276038855f, -0.145844758f, +0.0898483917f,
    -0.0778747797f, -0.156542808f, -0.0967660174f, +0.0905601829f, +0.0939038843f, +0.113235429f, -0.155031607f, -0.294021547f,
    +0.307762414f, +0.306316465f, +0.184544548f, -0.0305104963f, -0.202430233f, -0.182691231f, -0.10554038f, -0.228983909f,
    +0.0600389652f, -0.0696030259f, -0.0989776105f, -0.00658843806f, +0.0907170251f, -0.0153835639f, +0.0470462069f, +0.28688997f,
    +0.134161159f, +0.0924607292f, +0.159678936f, +0.136832327f, -0.209361136f, -0.0248328689f, +0.0854746252f, +0.0898119584f,
    -0.201928884f, -0.0965794772f, -0.128878698f, +0.0108611379f, +0.0981902704f, -0.137802213f, -0.350213051f, -0.164676875f,
    +0.126449183f, +0.242312282f, +0.0614751838f, +0.000858770276f, +0.0802454129f, +0.105662256f, +0.0480696857f, -0.0881398991f,
    -0.0429243594f, -0.222200036f, +0.193073764f, +0.125857607f, +0.133542866f, -0.0869537964f, +0.119735196f, -0.00673513021f,
    -0.177072123f, -0.0270967782f, -0.100395478f, -0.213386565f, +0.0295290481f, -0.0575940534f, +0.158203676f, +0.199936554f,
    -0.1395147f, -0.108586267f, -0.0286766067f, -0.0498987101f, +0.0930463448f, -0.0541064292f, +0.0314414054f, +0.0711749718f,
    -0.272986889f, -0.0155516295f, -0.159612641f, -0.0109621463f, -0.420841902f, -0.0666722134f, -0.106131747f, -0.100356698f,
    -0.262329668f, -0.0760374889f, +0.192942604f, -0.0395491458f, +0.0527445413f, +0.152848572f, -0.213857353f, -0.0728592873f,
    +0.0245631263f, -0.0766471848f, -0.00745503837f, +0.00106124626f, +0.00410972023f, -0.128439754f, +0.0462559685f, +0.0748807117f,
    -0.0396351181f, -0.154384762f
};

static inline float
fq_dot48(const float *a, const float *b)
{
    return fq_dot16(a, b) + fq_dot16(a + 16, b + 16) + fq_dot16(a + 32, b + 32);
}

typedef struct {
    float   dw[22];
    float   dm[22];
    float   dk[22];
    float   dplo[22];
    float   dphi[22];
    float   dsd[22];
    float   dsphi[22];
    float   env[22];
    float   dfr;
    float   dmb;
    float   dhcap_db;
    float   air_target;
    float   air_thr;
    float   hf_cont;
    float   hfr_sub;
    int     active;
} fq_univ_out;
#define FQ_W3_NW 1851
static const float fq_w3_w[FQ_W3_NW] = {
    -0.119908825f, -0.127317548f, +0.112139009f, +0.012067182f, +0.261747748f, +0.0725565776f, +0.433405727f, +0.0370165184f,
    +0.164381564f, +0.0667910427f, +0.35294053f, +0.260872334f, -0.216652021f, +0.0779461339f, -0.226232722f, +0.113915056f,
    +0.120653756f, +0.141684026f, -0.195848092f, -0.0087051345f, -0.253486216f, -0.0213515945f, +0.000894063618f, -0.196030334f,
    -0.032689292f, -0.121787168f, -0.0620146394f, +0.157574937f, +0.10154558f, +0.250209808f, +0.321242809f, -0.0752419606f,
    -0.0456466526f, -0.0436637364f, +0.231373653f, +0.0657292455f, -0.165315941f, +0.306145072f, +0.0405255072f, -0.0641940609f,
    +0.480633318f, +0.301962852f, -0.0360009633f, -0.164593279f, -0.101402275f, +0.0873141885f, +0.0416663699f, +0.153760359f,
    -0.0318753421f, +0.11652974f, +0.0131337252f, -0.227415949f, +0.341968149f, +0.019332733f, -0.0230045449f, +0.181873217f,
    +0.194621429f, +0.32065168f, -0.023842046f, -0.00819999166f, +0.25742051f, +0.201942265f, +0.0158747062f, +0.18087858f,
    +0.107535794f, +0.184314102f, -0.0774836391f, -0.411783665f, -0.189670056f, -0.092221126f, -0.135704681f, -0.255217075f,
    +0.320249885f, +0.343142509f, -0.0179529879f, +0.0736187696f, +0.0457586609f, +0.290569633f, +0.0131033715f, -0.0869636014f,
    -0.38347289f, -0.135933846f, -0.0777176619f, +0.14313668f, +0.00749894325f, -0.115406759f, +0.0721828863f, -0.416850895f,
    -0.27230534f, -0.0803413242f, +0.252000958f, -0.183551177f, +0.0564827137f, +0.253252f, +0.108390987f, +0.0206143837f,
    +0.050933551f, +0.381987721f, +0.0612625554f, +0.301154613f, -0.0944156721f, +0.192408562f, +0.00248904526f, +0.324256569f,
    -0.132269725f, +0.0557605177f, -0.059264645f, +0.289315641f, -0.102271669f, -0.0884512961f, -0.21055907f, +0.159865603f,
    +0.298710734f, +0.205496237f, +0.0433301441f, +0.183346421f, -0.277842253f, -0.0504438542f, +0.343665361f, +0.119671255f,
    +0.0325162821f, +0.0851391107f, -0.0124527505f, +0.143862262f, -0.192744419f, -0.212219447f, +0.23175399f, +0.212834269f,
    +0.280486643f, -0.00633912068f, -0.173744246f, +0.0889801458f, +0.0601616837f, +0.281109363f, +0.019636929f, -0.128120884f,
    -0.0543798096f, -0.176433951f, +0.0598922819f, +0.225867063f, -0.185671255f, -0.188226402f, +0.0279352739f, -0.205344543f,
    +0.56857866f, -0.0269590598f, +0.224229723f, +0.0504539348f, +0.0349265933f, -0.0823269039f, +0.357215703f, +0.0118172001f,
    +0.210776314f, -0.0980568752f, +0.150960878f, -0.100389831f, -0.146049216f, +0.104734302f, -0.199351713f, +0.0654468387f,
    -0.0300884191f, +0.158032462f, -0.216291413f, -0.000658899662f, +0.24283728f, +0.0994000137f, -0.199909523f, +0.336014152f,
    +0.277442992f, -0.0479881577f, -0.0124826878f, -0.389653623f, -0.0962403715f, +0.00149479462f, +0.0185364727f, +0.343340725f,
    +0.0225378349f, -0.0773774311f, -0.301638246f, +0.23076278f, +0.0483786911f, +0.0114438236f, -0.0733366236f, -0.0418546833f,
    +0.0030631905f, -0.0578804091f, -0.0497367792f, +0.00176837354f, -0.0145743713f, -0.122785121f, -0.086489886f, +0.0745693594f,
    -0.33762002f, +0.0218254589f, +0.0989040211f, +0.142371222f, -0.270659536f, +0.192929432f, +0.109004118f, +0.204074785f,
    -0.0210234448f, -0.105295457f, +0.218298554f, -0.164756f, +0.16630806f, +0.0385929681f, -0.288752109f, -0.0913517401f,
    +0.143621236f, -0.129600182f, -0.105724573f, -0.0638378188f, -0.027601609f, +0.0326624624f, -0.0559147969f, +0.246160924f,
    -0.167313144f, -0.172897071f, +0.0203515645f, +0.126307979f, -0.40606311f, -0.0619521365f, -0.0751283616f, +0.347548217f,
    -0.209316418f, -0.117536731f, -0.425009817f, +0.066136308f, +0.0469121002f, +0.253873199f, +0.0415813662f, +0.184607223f,
    -0.221665025f, -0.0552089438f, -0.165760577f, +0.121772461f, -0.286742985f, -0.517084479f, -0.0511435568f, +0.306041688f,
    +0.221133292f, +0.0245996434f, -0.158584699f, +0.273076475f, +0.103140153f, +0.118086621f, -0.179952204f, +0.200435638f,
    -0.0288593452f, +0.280033529f, +0.174697235f, +0.117358275f, +0.229471192f, +0.10856279f, -0.258290499f, +0.0770251825f,
    +0.110904098f, +0.195048928f, +0.191074058f, +0.217562661f, +0.316558063f, -0.141334876f, -0.08745078f, +0.213572413f,
    -0.00774280448f, +0.0622479469f, -0.237820253f, -0.287725329f, -0.28280279f, +0.0912225619f, +0.010547081f, +0.0821833313f,
    +0.0684707314f, -0.0740726963f, -0.310257077f, -0.334428251f, -0.203037351f, -0.0267308652f, +0.0893301964f, +0.297960579f,
    +0.156522036f, +0.0715699419f, +0.0518155843f, +0.0416175351f, +0.144099638f, +0.299195439f, +0.0894861445f, +0.145233005f,
    +0.161228016f, +0.139476001f, +0.0862681419f, -0.0160810482f, -0.0650075302f, +0.0493029132f, +0.0426911265f, +0.0656955019f,
    -0.236559257f, -0.0415955484f, +0.305116773f, -0.114204414f, +0.140826389f, -0.225118339f, -0.0421001129f, -0.0346065722f,
    -0.169142351f, -0.0508836731f, -0.0828392357f, -0.0758782104f, +0.228761598f, +0.0304819476f, +0.192130685f, -0.175213918f,
    +0.171401843f, +0.0923341289f, -0.210921839f, -0.258449942f, +0.176540703f, +0.24811095f, -0.137886062f, -0.0882488117f,
    -0.123905323f, -0.0424330533f, +0.10471978f, -0.379185915f, -0.283096969f, +0.0593690649f, +0.136349082f, -0.282569706f,
    -0.176259279f, +0.122867383f, -0.239238173f, +0.0808404535f, +0.101402611f, +0.0100565366f, -0.19633387f, +0.0762704536f,
    +0.074227564f, +0.458514541f, +0.00158903527f, -0.235658914f, -0.191310316f, +0.248179629f, +0.178173527f, +0.220833555f,
    -0.281398445f, +0.380180568f, +0.00076049444f, +0.0111480802f, -0.0786829516f, -0.237529218f, -0.379917264f, -0.0184080265f,
    +0.168528035f, -0.0176462196f, +0.0210352708f, +0.0713089108f, +0.313162267f, -0.201273412f, +0.110595375f, +0.420963854f,
    +0.0354810245f, -0.154982045f, -0.08489234f, +0.182007387f, +0.10192541f, +0.0864081457f, +0.102299832f, +0.284873068f,
    -0.0699572861f, +0.204432964f, -0.0707418546f, +0.330163926f, +0.170832679f, -0.0784761012f, -0.0181850046f, -0.0249842275f,
    +0.0514114611f, +0.0120834233f, -0.291912913f, +0.0302199516f, +0.485501796f, -0.0912451446f, -0.057960894f, +0.0659963787f,
    -0.258135438f, +0.157587498f, -0.268544734f, -0.286169231f, -0.0924624652f, +0.24289833f, -0.0631764084f, -0.516127229f,
    -0.249729007f, -0.139333799f, +0.0933869928f, +0.126271874f, +0.142404929f, +0.0197325721f, -0.320190698f, +0.0183607861f,
    -0.32816723f, -0.104905389f, -0.0196934771f, +0.145421788f, -0.206294909f, +0.0397165604f, +0.0359614156f, -0.19418624f,
    +0.0627115518f, +0.138754338f, +0.365675539f, +0.0968098342f, +0.0455469228f, +0.0214267727f, +0.134713426f, -0.251292765f,
    +0.224970311f, +0.116249114f, -0.0556055158f, +0.368882388f, +0.108137704f, -0.294333786f, +0.0351104029f, +0.244254202f,
    -0.200828239f, -0.245036379f, +0.199548423f, -0.367368311f, +0.0190193113f, +0.354830712f, +0.200394735f, -0.103576802f,
    -0.0199320447f, -0.00867454987f, -0.257547289f, -0.310656995f, +0.049905397f, -0.247977659f, -0.280911416f, +0.000950971851f,
    +0.0845434666f, -0.389262259f, +0.26566723f, -0.237497896f, +0.327762187f, +0.0138052031f, -0.674427092f, +0.31935221f,
    -0.172297612f, +0.123132728f, +0.359876692f, -0.0268002301f, -0.0411021858f, -0.183768958f, -0.166836277f, +0.0719913766f,
    +0.152413577f, -0.201460078f, -0.223903462f, -0.121267714f, -0.279659092f, +0.114330456f, -0.249031112f, -0.0752127022f,
    -0.0109014828f, -0.133185446f, -0.173982918f, -0.0715055168f, -0.256365776f, +0.170516372f, +0.241845667f, +0.0851351097f,
    -0.0964250118f, +0.00328551955f, +0.00900578965f, +0.115963027f, +0.219933659f, +0.0728734881f, +0.190048724f, -0.0560037903f,
    -0.299005926f, +0.0123985531f, +0.277841806f, -0.433037668f, +0.298735857f, -0.165984616f, -0.126118571f, +0.00941501558f,
    +0.165890217f, -0.240180224f, +0.0533330403f, -0.198117897f, +0.352652758f, -0.271430522f, +0.00270746718f, +0.0268860087f,
    +0.190842792f, -0.149093166f, -0.0762657449f, +0.0134514663f, -0.417305052f, -0.0524171405f, +0.132354751f, -0.285633236f,
    -0.144849524f, -0.215214789f, -0.0868756175f, -0.0323124751f, -0.077193521f, +0.00498156482f, +0.105890639f, -0.102991365f,
    -0.14627029f, +0.303273708f, -0.390093803f, -0.273150444f, +0.0385350436f, +0.0822286457f, +0.313887566f, -0.0399548598f,
    +0.0901349634f, -0.063558422f, +0.125780597f, -0.33233434f, -7.91690836e-05f, -0.185697153f, -0.100957245f, -0.0774573162f,
    -0.13240926f, +0.0373618156f, -0.0460369475f, -0.241445154f, -0.023049701f, -0.0161242839f, +0.0478426144f, +0.19935073f,
    +0.0412541255f, -0.194914177f, +0.142071724f, -0.0593029037f, -0.0112036448f, +0.178442374f, -0.32704553f, +0.0255332366f,
    -0.236384138f, +0.0541685149f, -0.436860144f, +0.0550394915f, -0.174864978f, +0.363765925f, -0.211942598f, +0.016550051f,
    -0.223881796f, +0.0316150598f, +0.183973372f, +0.193390548f, +0.308988184f, -0.103555702f, +0.0151623264f, -0.000679482531f,
    -0.142809197f, +0.106790736f, +0.0997451767f, -0.204557553f, -0.0477713607f, -0.136073232f, +0.0442253016f, -0.199155256f,
    -0.114015333f, +0.178596243f, -0.160255402f, -0.391793579f, -0.102478601f, +0.108455218f, -0.118100226f, -0.262706012f,
    -0.0766680911f, +0.365912557f, +0.0398506261f, +0.00330730597f, -0.0754763037f, -0.340509623f, +0.0174344499f, -0.205755517f,
    -0.139564291f, -0.189986736f, +0.0518846363f, -0.0771299377f, +0.0944960862f, +0.211833388f, +0.0997690633f, +0.269892961f,
    +0.202817112f, -0.386143953f, -0.0113446787f, +0.152439177f, -0.00843716506f, -0.223310456f, -0.225011826f, -0.193368137f,
    +0.111816704f, +0.255894899f, +0.332984388f, +0.132121056f, +0.247708082f, -0.26666075f, +0.0250310693f, -0.543996394f,
    +0.21094957f, -0.153397009f, +0.371044397f, -0.39586252f, -0.127234384f, +0.433873862f, +0.155468211f, -0.0605434254f,
    +0.228595838f, -0.0768611133f, -0.0663899779f, -0.0992387608f, +0.347834319f, -0.00655181706f, -0.378288716f, +0.0524619408f,
    -0.146951392f, -0.265845925f, -0.0265565924f, +0.136728615f, +0.178447247f, +0.423376411f, +0.337203026f, +0.137177572f,
    -0.199665874f, -0.0494482182f, +0.224241585f, -0.301518947f, +0.0533833914f, +0.222559795f, -0.289732277f, -0.198733181f,
    -0.388564557f, +0.0460029133f, -0.219455063f, +0.01267034f, +0.0529265665f, +0.241170585f, +0.106734805f, -0.261035532f,
    +0.0456038006f, +0.202008292f, -0.157670051f, -0.267441541f, -0.0883975178f, -0.186968595f, +0.199769646f, +0.0196095984f,
    -0.0280804783f, -0.205228969f, +0.325645238f, -0.0830827653f, -0.257377565f, -0.19901523f, +0.0190846175f, -0.426634073f,
    -0.00639921334f, +0.000795856875f, -0.208727807f, +0.291259766f, -0.0571264178f, -0.17862846f, +0.117423907f, +0.187657833f,
    -0.348066062f, +0.134585306f, -0.0482197702f, +0.0569345206f, -0.129900083f, +0.0787482858f, -0.0359904543f, +0.0414111502f,
    +0.198104396f, -0.122837514f, -0.229480982f, -0.283241987f, +0.213994995f, +0.114596985f, -0.0605778061f, +0.168647096f,
    -0.0860764161f, -0.0610001385f, -0.111037657f, -0.0427803174f, -0.401927143f, -0.202887401f, -0.0813021734f, -0.0531293936f,
    -0.202076405f, -0.155477807f, -0.124102242f, -0.0475845225f, -0.219692707f, +0.170737758f, -0.0972354263f, +0.222730979f,
    +0.238188341f, +0.322383523f, +0.189461574f, +0.238072321f, +0.129533827f, -0.07391496f, +0.0982908607f, +0.0776892453f,
    -0.0188004673f, +0.39319244f, -0.0658103675f, -0.129504949f, -0.317836016f, +0.0894227028f, -0.273569047f, +0.00547160767f,
    +0.0588449016f, -0.275601953f, +0.403745204f, +0.0792185664f, +0.169760391f, +0.28595081f, +0.0406976864f, -0.0658754557f,
    -0.0825229064f, +0.168367967f, -0.296062499f, +0.0225633457f, +0.184847251f, +0.0175361f, +0.415992796f, +0.237860754f,
    +0.192394495f, -0.112474263f, +0.179896325f, +0.112457909f, +0.0198181532f, +0.0829962566f, -0.203596845f, -0.181225762f,
    +0.18940118f, -0.0731035173f, +0.0661848634f, +0.044599466f, -0.0322237946f, -0.112162165f, +0.00646759104f, +0.256395161f,
    +0.152378157f, -0.252119184f, -0.302901953f, -0.206468225f, -0.210449502f, -0.217535689f, -0.00278122583f, -0.0217047948f,
    -0.0139463982f, -0.0165959802f, +0.00533549208f, +0.0306272116f, +0.0251629297f, +0.00763712265f, -0.337789953f, +0.0806404576f,
    +0.112996951f, -0.0859663635f, +0.0463338904f, +0.0173624232f, -0.267051011f, +0.153912783f, +0.158940911f, +0.0558495112f,
    -0.229077488f, -0.0196664594f, +0.333527923f, -0.0587504506f, -0.250995398f, -0.115938678f, +0.0566156581f, +0.214764342f,
    +0.15963392f, +0.170329675f, -0.0786810592f, -0.0876438618f, -0.278600037f, -0.0702314377f, +0.104576267f, -0.0167835765f,
    -0.161401302f, +0.182981417f, -0.0195220131f, -0.364478379f, +0.0190756191f, +0.0522645451f, -0.298665553f, -0.067561008f,
    -0.0225241072f, +0.0607926324f, +0.0573391095f, +0.0829841197f, +0.0976523161f, +0.0235381871f, -0.0203998685f, +0.21206902f,
    -0.0831638053f, +0.13239941f, -0.0901710838f, -0.0050325403f, +0.141525507f, -0.174706042f, -0.0190329645f, -0.136212498f,
    -0.0406892747f, -0.329130143f, -0.0606983975f, -0.0229501296f, +0.291674674f, +0.0683863983f, -0.214686573f, -0.258665413f,
    -0.400677562f, +0.0105682155f, -0.000238081921f, +0.106497698f, +0.37977919f, -0.124531247f, +0.390955418f, +0.296477079f,
    -0.228094399f, +0.108816072f, +0.114626676f, +0.248673484f, +0.0630091578f, +0.0695345774f, +0.0212548245f, -0.126162723f,
    +0.0828074738f, -0.106909543f, +0.234677255f, -0.0555114634f, +0.0108356737f, -0.226799786f, -0.0849609002f, -0.138004795f,
    -0.0306426138f, +0.0837697834f, -0.190190122f, -0.403022468f, +0.292712152f, +0.195157602f, +0.199575409f, -0.21339561f,
    +0.267162055f, -0.00423824601f, -0.0256020688f, +0.132478073f, +0.0504108109f, +0.00210776157f, +0.117363758f, -0.253738523f,
    +0.225000709f, -0.12944141f, +0.196244895f, +0.192711622f, +0.296929836f, -0.285191357f, -0.138490945f, +0.00988065079f,
    -0.0104664657f, -0.0225208495f, +0.11220672f, -0.0748011768f, -0.0871418789f, +0.220613241f, +0.0216421485f, -0.00128677243f,
    +0.329509974f, +0.137135506f, +0.16501078f, -0.103987768f, -0.289976805f, +0.11221312f, +0.0974711031f, +0.341380537f,
    -0.100296013f, +0.180272534f, -0.1375283f, -0.471969277f, -0.273754597f, -0.178545222f, +0.123151228f, -0.0208987277f,
    +0.011897739f, -0.160328805f, -0.0891050026f, -0.0685628727f, -0.144568145f, +0.0639987439f, -0.194275603f, +0.275896907f,
    -0.135282099f, -0.14883402f, +0.0117098968f, -0.0150845516f, -0.131140471f, -0.170211717f, +0.163663551f, +0.0675244406f,
    -0.0630702153f, -0.0871774331f, +0.159690186f, +0.24910979f, -0.165576831f, +0.104631431f, -0.207839862f, +0.040283706f,
    -0.278629154f, -0.0055256281f, -0.0354961641f, -0.0839156359f, +0.0834179595f, +0.0602271743f, +0.115022905f, +0.0796246305f,
    -0.300787657f, +0.106835872f, -0.0347408727f, +0.0800878406f, +0.149022087f, -0.0970615596f, +0.351458788f, -0.343814701f,
    -0.147698924f, -0.0509667099f, +0.326495379f, +0.355304956f, +0.422027677f, -0.283108056f, +0.0643878728f, +0.168460011f,
    -0.0243736543f, +0.00180210278f, +0.114563957f, +0.394492328f, -0.148795769f, -0.158310115f, +0.308809161f, +0.040190883f,
    -0.0269822609f, +0.126788735f, +0.294351965f, +0.0415152982f, -0.0309856087f, +0.465533286f, -0.139205918f, -0.0829615667f,
    +0.0991236418f, +0.0150477272f, +0.299422503f, -0.0633349717f, +0.0484822802f, -0.0151636526f, -0.0252268389f, +0.00942139234f,
    -0.0809569955f, -0.12733534f, +0.00658897636f, +0.338219792f, +0.132609844f, -0.0289163291f, +0.219492242f, +0.335973561f,
    +0.060798265f, -0.0766350925f, +0.0675599948f, +0.0057854047f, +0.457326442f, -0.3525967f, -0.172060773f, -0.0150829181f,
    +0.257196218f, -0.0138041675f, -0.216048613f, +0.0811620504f, +0.17511861f, -0.249138147f, +0.209648356f, -0.309719324f,
    -0.210788414f, -0.114662208f, +0.0390768498f, -0.26189518f, -0.081692256f, -0.0444547087f, +0.237185985f, -0.0192167647f,
    +0.258912027f, +0.112532429f, +0.236856133f, +0.097811237f, +0.173641384f, +0.0766815543f, +0.192878202f, -0.105678193f,
    -0.225840986f, -0.0976688638f, -0.138480902f, -0.312428147f, +0.222375721f, +0.218085229f, -0.167071804f, -0.018573096f,
    +0.107394442f, -0.111224547f, -0.171212897f, -0.173927426f, -0.00924601033f, -0.142993584f, -0.297744989f, +0.0409208648f,
    +0.218502551f, -0.0432531014f, -0.289022148f, -0.0276506077f, -0.397982985f, -0.119756356f, +0.239064559f, -0.0408626087f,
    -0.105383836f, +0.0342734046f, +0.0381593443f, -0.222144663f, -0.143890947f, -0.0891097561f, -0.141607404f, +0.100887172f,
    -0.0689999387f, +0.27618733f, +0.00203178963f, +0.0769474283f, -0.233740255f, +0.21368964f, -0.0138219325f, -0.0834720433f,
    -0.108694084f, -0.0951534733f, -0.171466604f, -0.133347124f, -0.0499213859f, +0.022101f, -0.187882572f, +0.0897961259f,
    +0.162375659f, +0.0679714531f, +0.350625992f, -0.0342577808f, +0.0630754977f, +0.154220179f, -0.336457461f, -0.187264502f,
    -0.161896288f, +0.00209616357f, +0.212860301f, +0.0850315318f, +0.110061772f, -0.313822418f, +0.100470193f, +0.0674937144f,
    +0.0454963334f, +0.0431142971f, -0.122652166f, -0.0718815699f, -0.0981459767f, -0.0918180794f, -0.0130092567f, +0.126613453f,
    -0.11624366f, +0.319499135f, -0.142294437f, +0.0203319471f, -0.0915110558f, +0.0849528462f, -0.0591358803f, -0.072725825f,
    +0.401073813f, -0.0716812387f, -0.193238258f, +0.00805092137f, -0.0232581366f, +0.201266572f, +0.0815797448f, -0.258279532f,
    -0.136929736f, -0.559868157f, +0.0477758385f, +0.426831245f, -0.0396462344f, +0.115940042f, +0.096504949f, -0.17606613f,
    -0.117100306f, -0.129926056f, -0.024617536f, +0.00473185582f, +0.0111659206f, -0.0430961065f, +0.127882585f, -0.127906904f,
    -0.0953514725f, +0.0810167044f, -0.22027722f, +0.2896595f, +0.0183832459f, -0.398623198f, +0.282935202f, -0.121898241f,
    -0.226308167f, +0.128183544f, +0.0377648883f, -0.133908525f, -0.022541577f, +0.200823992f, +0.0507760793f, +0.0480674095f,
    +0.0627526715f, +0.130821735f, +0.00709351432f, -0.0268395878f, +0.18483822f, +0.0337771289f, +0.0934719369f, +0.056702923f,
    +0.0343062393f, +0.101511709f, +0.0199212451f, -0.0252845772f, -0.13007395f, -0.00119670096f, -0.17174612f, +0.0595496632f,
    +0.135860831f, +0.00299229636f, +0.00959117338f, -0.0689145848f, +0.10837578f, +0.0381703265f, -0.106146201f, +0.0103457505f,
    +0.0250080936f, +0.220387191f, -0.183279634f, -0.0858334675f, -0.018117154f, +0.109360337f, -0.107526116f, -0.00973474979f,
    +0.0359453075f, -0.0269453693f, -0.0299137756f, -0.0158866327f, -0.0775080696f, +0.0567936935f, +0.0085601341f, -0.0938099325f,
    -0.0130354138f, -0.0784739032f, +0.119846106f, +0.0645444468f, +0.0647603422f, -0.0105711669f, +0.0243923105f, +0.0217757057f,
    +0.0107665444f, +0.155812025f, -0.0910946429f, -0.00620785123f, +0.00620440301f, -0.0317835324f, +0.04365585f, -0.11657045f,
    +0.103226408f, -0.0226858854f, -0.119251348f, -0.00509666186f, -0.10190393f, -0.0644116104f, +0.0786821693f, +0.0251715146f,
    -0.0264040995f, +0.000471859472f, -0.0771249235f, -0.0133129274f, +0.00844377559f, -0.154930905f, +0.0714275166f, -0.0941189826f,
    -0.0682216138f, +0.103163406f, +0.0517174937f, -0.107579023f, -0.0499501117f, +0.233514771f, -0.0183047708f, -0.0745875537f,
    -0.134944841f, -0.103563949f, +0.0386635736f, -0.0316938981f, +0.161436811f, +0.0799467191f, +0.0319185928f, -0.0887191668f,
    +0.101310641f, +0.133127183f, +0.0231753327f, -0.0749296546f, +0.0689179376f, -0.0418220274f, -0.110808529f, -0.0322431065f,
    +0.158171535f, +0.109891906f, -0.024549827f, -0.125911549f, -0.189860299f, +0.0181760378f, +0.0971488655f, -0.0728499889f,
    -0.00320399622f, -0.105296053f, +0.0667985082f, +0.0379461087f, -0.174834192f, -0.0333034247f, +0.119902216f, +0.0250525158f,
    +0.118747361f, +0.0392066613f, -0.0902688429f, +0.0760190189f, -0.0317691676f, +0.00956096128f, +0.00907355361f, +0.105396681f,
    +0.0625727251f, +0.125220731f, +0.182619318f, +0.0209959187f, -0.0745802373f, -0.00887171738f, -0.0330357738f, -0.0105219139f,
    -0.0225128625f, +0.101937145f, -0.0284008048f, +0.101354264f, -0.0314805433f, +0.0289218668f, -0.0282232277f, +0.069839336f,
    -0.0373433679f, -0.0189206339f, -0.150965363f, +0.0421159752f, +0.0722324699f, +0.0441587381f, +0.039299909f, +0.0640103817f,
    -0.171839267f, +0.105633214f, +0.107004546f, +0.132659793f, +0.0331939161f, +0.100155361f, -0.137280926f, +0.0390037037f,
    +0.0777275339f, +0.11950013f, -0.0503492057f, +0.0234400779f, +0.0302942917f, +0.0725639835f, -0.0460855626f, +0.0135398023f,
    -0.0839224607f, +0.105389796f, -0.0379264206f, +0.0406389311f, -0.0337659344f, +0.0124731064f, -0.0698865727f, +0.0306726377f,
    -0.0263139792f, +2.32885486e-05f, +0.132631689f, +0.0540333912f, +0.0537504479f, -0.135196343f, +0.00131375575f, +0.0603582487f,
    +0.120678417f, -0.0384252556f, -0.0217614546f, -0.0392949134f, +0.00325727905f, +0.193712547f, -0.0860992074f, -0.0930381045f,
    -0.0451679826f, -0.0515577905f, +0.115038894f, +0.00583645515f, -0.11375808f, +0.00390292588f, +0.0256145708f, -0.0856958553f,
    +0.105641827f, -0.0131210741f, +0.066767469f, +0.121096797f, -0.0670588911f, -0.049261082f, +0.0325032771f, +0.0179749392f,
    -0.134037584f, -0.0166790374f, -0.0155821806f, +0.061546836f, -0.10503906f, +0.0828861967f, +0.112850942f, +0.0938371718f,
    -0.0487883314f, -0.0356917605f, +0.00867549609f, +0.0321921669f, +0.0963201225f, -0.070643656f, +0.0270955823f, +0.0112304743f,
    -0.0650543943f, -0.000365196174f, +0.0634996966f, -0.167082816f, +0.0510503612f, -0.0182506964f, -0.0389160775f, +0.0591192991f,
    -0.0186131988f, -0.031884864f, +0.0211494453f, +0.0300042089f, -0.0358130597f, +0.0819123313f, +0.146390632f, -0.00838576723f,
    +0.0795631707f, +0.0501657836f, +0.0834047943f, -0.0141871376f, +0.116860017f, -0.041280441f, +0.0524577312f, +0.0914363787f,
    -0.0141426846f, +0.0880259946f, -0.0451273881f, -0.110415615f, +0.0489330515f, -0.0500061214f, +0.0517763197f, -0.0617201924f,
    -0.0448653586f, -0.0321799554f, -0.0872362107f, -0.0103706801f, +0.0749114156f, -0.0369384438f, +0.105325662f, +0.0415320098f,
    +0.0267461631f, +0.11717537f, -0.0264932886f, -0.00155590719f, -0.0300486144f, +0.0911364257f, +0.02745446f, +0.063241668f,
    -0.00949079916f, +0.0664313063f, -0.00837698299f, -0.0292550605f, -0.0505961105f, -0.140503898f, +0.12194816f, +0.0665326342f,
    -0.046914611f, +0.0659303069f, -0.106125906f, +0.0372999348f, -0.104966201f, +0.151078105f, -0.149385363f, +0.00246380968f,
    +0.03484945f, -0.107628793f, -0.0301374439f, -0.119499937f, +0.0723349452f, +0.0782179907f, +0.0381007679f, +0.0660498068f,
    -0.0942672193f, -0.105001181f, -0.0893231854f, +0.109068312f, -0.0546948947f, -0.100875378f, +0.00150555058f, -0.0144277345f,
    -0.0280375779f, -0.0593113042f, -0.00553403981f, -0.0202347953f, -0.0211942699f, +0.15212518f, -0.0693454593f, +0.0637736395f,
    +0.0323655717f, -0.060134314f, -0.0990362987f, -0.0329931602f, -0.105074249f, -0.0856865644f, +0.166442752f, -0.128816664f,
    -0.0264497604f, -0.0934408531f, +0.127681658f, -0.0798435956f, -0.170601785f, +0.00628248136f, -0.0865211114f, -0.0923855454f,
    -0.0410750024f, +0.0630643144f, -0.0550283715f, +0.187981471f, -0.0510649569f, +0.00426561991f, +0.0356595479f, -0.0619785376f,
    +0.0322123468f, +0.0129339453f, -0.142294422f, -0.00890352298f, +0.0369510651f, -0.0394789614f, -0.0404721051f, -0.0090744039f,
    -0.111866303f, +0.119923294f, +0.110135622f, +0.114264801f, -0.0831772909f, +0.1090644f, -0.0682208464f, +0.00937736128f,
    -0.0253476556f, +0.00310942624f, +0.125872359f, +0.112021424f, +0.0934053063f, -0.0731955692f, +0.104096957f, -0.154791191f,
    +0.0589849725f, +0.0372639f, +0.0973275602f, -0.112032019f, +0.0570798628f, +0.0329310894f, -0.0363633484f, -0.364644438f,
    +0.173326179f, -0.0912704766f, -0.211932093f, -0.116084158f, +0.204024047f, -0.0388416573f, -0.0879074559f, -0.0309217405f,
    -0.0870098099f, -0.0313037448f, +0.102360405f, +0.184995398f, -0.390409797f, -0.0163627118f, +0.165460885f, -0.0857981518f,
    +0.22875984f, -0.328236222f, +0.356925339f, +0.129040062f, +0.199819952f, +0.390473276f, +0.250132143f, -0.0106088137f,
    -0.410170555f, +0.215617582f, +0.00105231651f, +0.140000209f, -0.117502429f, +0.00267462526f, -0.397201091f, +0.11171253f,
    +0.179592669f, -0.184060648f, +0.346521586f, +0.00504718255f, +0.0105174826f, +0.0994304791f, -0.0169576965f, -0.00722846715f,
    -0.106656551f, +0.210275277f, -0.037770994f, -0.273908824f, -0.17335692f, +0.253870875f, +0.185482949f, +0.0170432627f,
    +0.0587332882f, +0.177700683f, +0.250282645f, -0.0306490976f, -0.134390876f, +0.0767799541f, -0.35058412f, +0.201101273f,
    +0.146110266f, -0.0707477033f, -0.299637586f, +0.106748007f, -0.103114173f, +0.257297486f, -0.0907285661f, -0.295284659f,
    +0.0910768136f, +0.171535984f, +0.0205826983f, +0.38155672f, +0.280235112f, +0.150917768f, +0.100104675f, +0.060292609f,
    +0.186248586f, +0.276837736f, -0.130581722f, +0.307799667f, +0.0856005028f, -0.120421134f, -0.0138916532f, +0.168705389f,
    -0.11776673f, +0.271563113f, -0.0466919281f, -0.327706993f, -0.0603646971f, +0.321767926f, +0.12812379f, -0.204544559f,
    -0.141896293f, +0.307767749f, -0.219589368f, +0.0792742819f, -0.250678331f, +0.02701273f, +0.151848957f, +0.350374788f,
    +0.0477363542f, -0.303119749f, +0.170467541f, -0.0222320873f, -0.281816125f, +0.437294394f, +0.154805809f, -0.348479241f,
    -0.00215090648f, +0.445345998f, +0.217908844f, +0.0969764739f, -0.299058855f, +0.0321725644f, -0.258570671f, -0.104224883f,
    +0.13723439f, +0.521307468f, +0.0164067782f, +0.0789271072f, +0.00195749523f, -0.108657673f, -0.0119504537f, -0.255923986f,
    +0.0137228342f, -0.168901175f, -0.0804344863f, +0.133042455f, -0.0449973643f, -0.0834380165f, -0.272306234f, -0.0112399533f,
    +0.0819286034f, -0.182595745f, -0.488917232f, -0.145031333f, -0.182031795f, +0.0012709297f, -0.0453752168f, +0.0793437064f,
    +0.19318454f, -0.117532752f, -0.0434148088f, -0.0982618555f, +0.168913513f, -0.0277949627f, +0.0296283104f, -0.0111095617f,
    +0.348733842f, +0.0954396054f, -0.0321627595f, +0.0697504878f, +0.0712094009f, -0.114745945f, +0.040265087f, +0.312429458f,
    +0.0756116509f, +0.132600918f, +0.0653492659f, +0.211706221f, -0.147154048f, +0.000543381786f, +0.14619872f, +0.0841954425f,
    -0.131069347f, +0.310657412f, -0.0389076471f, +0.321936816f, +0.454442203f, +0.499052376f, -0.200368926f, +0.103911288f,
    +0.145982444f, +0.0434438922f, +0.0713171065f, -0.205328777f, +0.107973203f, -0.071074985f, +0.164517656f, -0.274205804f,
    -0.202445358f, +0.0524933748f, +0.142175093f, -0.131339982f, -0.349421799f, -0.0998620018f, -0.150639087f, +0.228404954f,
    +0.104304969f, -0.0928739384f, +0.143895715f, +0.138011411f, +0.232009143f, -0.0203849133f, +0.250560403f, -0.0130809993f,
    +0.00149985182f, +0.13148053f, -0.170355663f, +0.062087357f, +0.125697613f, +0.229997024f, -0.150500819f, +0.0688303113f,
    -0.118395135f, -0.0414132886f, +0.50544101f, -0.189267293f, -0.456691265f, +0.459245712f, -0.25160861f, +0.373738527f,
    +0.125074714f, +0.0742693618f, -0.18733111f, +0.400006294f, -0.0541511774f, -0.276786178f, -0.0337262228f, -0.22510007f,
    -0.0419020094f, -0.100130625f, -0.283860654f, -0.239474773f, -0.0176096745f, +0.0142546566f, -0.203682244f, +0.227780312f,
    +0.213668942f, +0.00798977353f, +0.215267643f, -0.00173434615f, -0.167004526f, +0.157203674f, +0.00348293921f, +0.215021595f,
    +0.205562398f, +0.0650453717f, +0.017043421f, +0.062596187f, +0.0556772053f, +0.192413211f, -0.152106538f, -0.116647474f,
    -0.0403254405f, -0.22088486f, +0.0792425647f, +0.138277158f, +0.257349819f, -0.13672398f, -0.201976001f, -0.164807722f,
    +0.127236933f, -0.157460526f, -0.0823245272f, +0.00697244843f, +0.126232058f, +0.0628943741f, -0.323180288f, -0.257456869f,
    -0.102647126f, +0.178919762f, +0.0199137405f, +0.346926212f, -0.0798923746f, +0.0810194463f, -0.127260834f, -0.271056741f,
    -0.469826013f, +0.348338127f, +0.1353046f, +0.226197466f, -0.186617061f, -0.00557185896f, +0.135750234f, +0.202243358f,
    +0.205714852f, +0.104109257f, -0.00587838655f, -0.0391688719f, +0.159741506f, -0.159565344f, +0.0194208976f, +0.224134624f,
    -0.327756703f, +0.0410910659f, +0.00835943129f, -0.199329555f, +0.0327898525f, +0.0115722083f, -0.0496064611f, +0.0688099936f,
    -0.0517500117f, -0.252298623f, -0.10765598f, +0.064544782f, +0.155592129f, +0.0154753905f, -0.0472304672f, +0.161149293f,
    +0.122565255f, +0.0232221633f, +0.0956651941f, +0.0979878902f, -0.0922351554f, +0.237715706f, +0.0796573684f, +0.0204032082f,
    -0.101592839f, -0.0942819044f, +0.00258077821f, -0.0210682284f, -0.0310646798f, -0.0448306911f, -0.024920579f, +0.04679038f,
    -0.0516509749f, -0.0116230892f, -0.107858099f, +0.0177446119f, -0.0706870481f, -0.0245646443f, -0.175716564f, +0.00017980361f,
    -0.137906983f, +0.038002152f, +0.0568442345f, -0.0154264476f, +0.0605618618f, +0.0696379691f, -0.0587900504f, -0.15214552f,
    -0.0528725088f, +0.0148074375f, -0.0597832203f, -0.0170937628f, -0.123216718f, -0.0742027387f, +0.0240709092f, -0.0056026862f,
    +0.112461731f, -0.130994022f, +0.0805776715f, +0.0174769536f, +0.0903383046f, -0.102967247f, -0.0999119505f, +0.0276793391f,
    -0.0208117645f, -0.0512910001f, +0.0138399275f, -0.0098865116f, -0.0400131047f, -6.20516221e-05f, -0.0198347718f, +0.173150972f,
    +0.0356314369f, -0.0625575557f, +0.233539194f, -0.174234629f, +0.0508137718f, +0.106537849f, -0.0353268608f, +0.0211398173f,
    +0.0628246218f, +0.0513979234f, +0.113207899f
};
static const int fq_w3_w_loaded = 2;

static inline float
fq_dot64(const float *a, const float *b)
{
    return fq_dot16(a, b) + fq_dot16(a + 16, b + 16) + fq_dot16(a + 32, b + 32) + fq_dot16(a + 48, b + 48);
}

static inline float
fq_dot36(const float *a, const float *b)
{
    return fq_dot16(a, b) + fq_dot16(a + 16, b + 16)
         + a[32] * b[32] + a[33] * b[33] + a[34] * b[34] + a[35] * b[35];
}

static inline float
fq_dot8(const float *a, const float *b)
{
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2] + a[3]*b[3]
         + a[4]*b[4] + a[5]*b[5] + a[6]*b[6] + a[7]*b[7];
}

typedef struct {
    float   dw[22];
    float   dm[22];
    float   dk[22];
    float   dplo[22];
    float   dphi[22];
    float   dw_side[22];
    float   dm_side[22];
    float   dk_side[22];
    float   dsd[22];
    float   denv[22];
    float   dfr_resv;
    float   dfr_side;
    float   dmus_mul;
    float   dmb;
    float   dhcap_db;
    float   dair_target;
    float   dair_thr;
    float   hfr_sub;
    float   hf_cont;
    float   lr_air;
    float   lr_hfr;
    int     active;
} fq_w3_out;




/*
 * The code lengths of the Huffman tables that suit a largest value of 1 .. 15
 * (the same sets that choose_table() compares), packed so that one lookup per
 * pair of values counts up to three tables: 21 bits each, indexed by
 * x * 16 + y.
 */
static uint64_t fq_hpack[6][256];
static uint64_t fq_mx1_pack[16]; /* for mx==1: 4 lines -> (ht[1] bits) | (t32l<<21) | (t33l<<42) */
static uint32_t fq_c1_pair[16];  /* for count1 quad p: t32l[p] | (t33l[p] << 16) */
static const unsigned char fq_hclass[16] = { 0, 0, 1, 2, 3, 3, 4, 4, 5, 5, 5, 5, 5, 5, 5, 5 };
static const int fq_hcmax[6] = { 1, 2, 3, 5, 7, 15 }; /* largest value of each class */
/* the same for the two families of tables with escapes (values clipped to 15) */
static uint64_t fq_hesc[256];
static unsigned char fq_esc_t1[15], fq_esc_t2[15]; /* O(1) escape table lookup by bit-width of (mx - 15) */
#define FQ_HMASK 0x1fffff

static inline __attribute__((always_inline)) void
fq_esc_tables(int lin, int *t1_out, int *t2_out)
{
    int const nb = (lin <= 0) ? 0 : (32 - __builtin_clz((unsigned int) lin));
    int const idx = nb > 14 ? 14 : nb;
    *t1_out = fq_esc_t1[idx];
    *t2_out = fq_esc_t2[idx];
}

static void
fq_tables_init(void)
{
    int     s;
    if (fq_tables_ready)
        return;
    for (s = -FQ_SOFF; s < 300; s++) {
        fq_istep[s + FQ_SOFF] = (float) pow(2.0, -(s - 210) * 0.1875);
        fq_step34[s + FQ_SOFF] = (float) pow(2.0, (s - 210) * 0.1875);
        fq_step[s + FQ_SOFF] = (float) pow(2.0, (s - 210) * 0.25);
    }
    {
        static const int first[6] = { 1, 2, 5, 7, 10, 13 }, count[6] = { 1, 2, 2, 3, 3, 3 };
        int     c, t, x, y, p;
        for (c = 0; c < 6; c++) {
            int const xlen = (int) ht[first[c]].xlen;
            for (x = 0; x < 16; x++)
                for (y = 0; y < 16; y++) {
                    uint64_t v = 0;
                    for (t = 0; t < 3; t++) {
                        /* a class with fewer tables repeats its last one */
                        const uint8_t *const hlen = ht[first[c] + Min(t, count[c] - 1)].hlen;
                        uint64_t const len = (x < xlen && y < xlen) ? hlen[x * xlen + y] : 0;
                        v |= len << (21 * t);
                    }
                    fq_hpack[c][x * 16 + y] = v;
                }
        }
        for (x = 0; x < 16; x++)
            for (y = 0; y < 16; y++)
                fq_hesc[x * 16 + y] = (uint64_t) ht[16].hlen[x * 16 + y] | ((uint64_t) ht[24].hlen[x * 16 + y] << 21);
        for (p = 0; p < 16; p++) {
            int const x0 = (p >> 3) & 1, x1 = (p >> 2) & 1, x2 = (p >> 1) & 1, x3 = p & 1;
            uint64_t const b1 = (uint64_t) ht[1].hlen[x0 * 2 + x1] + (uint64_t) ht[1].hlen[x2 * 2 + x3];
            fq_mx1_pack[p] = b1 | ((uint64_t) t32l[p] << 21) | ((uint64_t) t33l[p] << 42);
            fq_c1_pair[p] = (uint32_t) t32l[p] | ((uint32_t) t33l[p] << 16);
        }
        for (p = 0; p < 4; p++)
            fq_qthr[p] = (float) (p + 1) - adj43[p];
        for (p = 0; p < 15; p++) {
            int const lin = (p == 0) ? 0 : ((1 << p) - 1);
            int     t1, t2;
            for (t2 = 24; t2 < 32; t2++)
                if ((int) ht[t2].linmax >= lin)
                    break;
            if (t2 > 31) t2 = 31;
            for (t1 = t2 - 8; t1 < 24; t1++)
                if ((int) ht[t1].linmax >= lin)
                    break;
            if (t1 > 23) t1 = 23;
            fq_esc_t1[p] = (unsigned char) t1;
            fq_esc_t2[p] = (unsigned char) t2;
        }
    }
    fq_tables_ready = 1;
}

typedef struct {
    int     active;
    unsigned int hyst_mask;  /* steady high long bands: their hole penalty follows what the granule before coded */
    int     nb, nsf;         /* bands; bands that have a scalefactor */
    int     is_short;
    int     is_mixed;        /* 1 if SHORT_TYPE with mixed_block_flag=1 */
    int     nl;              /* psy_lmax (0 for pure short, 8 for MPEG-1 mixed) */
    int     sfb_smin;        /* first short sfb (0 for pure short, 3 for mixed) */
    int     sfbdivide;       /* slen1/slen2 split (18 pure short, 17 MPEG-1 mixed) */
    int     start[SFBMAX + 1];
    int     n_eff[SFBMAX];   /* effective line count for hole penalty */
    float   kappa_u;         /* hole penalty kappa for this unit */
    float   p_lo_u;          /* sub-masking (x<=1) distortion exponent for this unit */
    float   p_hi_u;          /* unmasked (x>1) distortion exponent for this unit (0 = same as p) */
    float   hole_scale;      /* 3.0103 / hole_db */
    float   hole_floor;      /* 10^(-hole_db / 10): eq <= en * hole_floor saturates penalty */
    float   w[SFBMAX];
    float   xmin[SFBMAX], en[SFBMAX], xa[SFBMAX];
    float   inv_xmin[SFBMAX], inv_en[SFBMAX], wxa[SFBMAX], kn[SFBMAX];
    float   dz[SFBMAX], pz[SFBMAX]; /* distortion and hole penalty of the band when it is all zero */
    int     szero[SFBMAX];   /* smallest step that quantizes the band to zero */
    int     kmax[SFBMAX];    /* table entries; entry k is step szero - k */
    unsigned char trunc[SFBMAX]; /* the table stops where finer steps were not worth it at the floor */
    unsigned char has_v[SFBMAX]; /* bitmask of populated extra variants (bit 1=v1, 2=v2, 3=v3) */
    unsigned char vk_lo[FQ_NV][SFBMAX], vk_hi[FQ_NV][SFBMAX]; /* [lo, hi) populated k range per variant */
    float   mxp[SFBMAX];
    float   dist[FQ_NV][SFBMAX][FQ_NS];
    float   fb[FQ_NV][SFBMAX][FQ_NS]; /* bits as float; an unavailable variant has dist FQ_BIG and fb = fbp = 0 */
    float   fbp[FQ_NV][SFBMAX][FQ_NS]; /* fb + pen (so pen = fbp - fb; saves 240 KB/frame) */
    /* at the current lambda: */
    float   C[SFBMAX][FQ_NS];
    unsigned char var[SFBMAX][FQ_NS];
    float   ks;              /* scale of the hole penalty (1, or less if the frame can't afford it) */
    int     sbest;           /* largest unconstrained best step of a nonzero band */
    float   hcap_u;          /* effective hole_lam_cap */
    float   stereo_t_u;      /* stereo passage envelope in [0, 1] */
    int     is_side_u;       /* 1 if M/S side channel */
    float   env_beta[SFBMAX];/* per-band diffuse HF envelope distortion blend */
    float   sqrt_en[SFBMAX]; /* precomputed sqrt(en[b]) */
    float   p_lo_b[SFBMAX];  /* per-band sub-masking distortion exponent */
    float   p_hi_b[SFBMAX];  /* per-band unmasked distortion exponent */
    float   zb_u[SFBMAX];    /* Bark frequency per band */
    float   air_target_u;    /* target energy fraction for count1 HF air coding */
    float   air_thr_u;       /* min line magnitude threshold for count1 HF air coding */
    int     last_active_b;   /* highest non-zero band (for exact rzero trim) */
    unsigned int frame_seed_u;
    int     u_air_on;        /* 1 if universal or music HF air coding enabled */
} fq_unit;

typedef struct {
    int     g, scale, pre, comp;
    int     share;           /* scfsi classes that reuse the scalefactors of the first granule */
    int     sbg[3];
    int     sf[SFBMAX];
    int     k[SFBMAX];       /* table entry per band, 0 = zeroed */
    int     v[SFBMAX];       /* rounding variant per band */
    float   D;
    int     estbits;
} fq_choice;

typedef struct {
    gr_info tt[2][2];
    FLOAT   xrpow[2][2][SAMPLES_PER_GRANULE];
    fq_unit units[4];
    int     mode_ext, padding;
    int     share[2];        /* per channel: the scfsi classes shared by the last evaluation */
    int     mean_bits;       /* main data bits of the frame's own slot */
    unsigned int frame_seed_f;
    double  l2_floor;        /* the tables hold what lambdas from here up can want */
    int     npts;
    int     unsampled;       /* no point of the curve is real */
    float   pt_l2[FQ_PTS];   /* ascending log2(lambda), so bits descend */
    int     pt_bits[FQ_PTS];
    float   pt_D[FQ_PTS];
    int     nsub;            /* the curve as the plan sees it: the points and steps between them */
    int     sub_bits[FQ_PTS * FQ_SUB];
    float   sub_D[FQ_PTS * FQ_SUB];
    /* Precomputed deduplicated reservoir-DP shift/D tables for 16/8/4/2-byte grids */
    int     dp_R;
    int     np16, np8, np4, np2;
    int16_t p16_shift[FQ_PTS], p8_shift[FQ_PTS], p4_shift[FQ_PTS], p2_shift[FQ_PTS * FQ_SUB];
    float   p16_D[FQ_PTS], p8_D[FQ_PTS], p4_D[FQ_PTS], p2_D[FQ_PTS * FQ_SUB];
    /* Pre-analysis staging state for exact 1-frame bidirectional neural lookahead */
    int     built;
    int     hyst_done;       /* hyst_mask has been applied to the tables */
    int     resv_max_f;
    float   stereo_t_env_f;
    float   r_sm_f[2];
    FLOAT   saved_xmin[2][2][SFBMAX];
    float   cur_en_f[2][2][22];
    float   virt_side_f[2][22]; /* virtual (L-R)/sqrt2 band energy for LR-frame NN */
    int     virt_side_ok[2];
    float   tonal_f[2][2][22];
    float   ath_f[2][2][22];
    int     nb_f[2][2];
} fq_frame;

typedef struct {
    int     bigv, c1_end, r0_end, r1_end;
    int     r0c, r1c, c1bits;
    int     tbl[3], c1tbl;
} fq_hlayout;

typedef struct {
    int     bm[SBMAX_l];
    uint64_t bacc[7][SBMAX_l];
    int     have_cls;
} fq_hcache;

typedef struct {
    float   noise[SBMAX_l];
    float   eq[SBMAX_l];
    float   dist[SBMAX_l];
    float   pen[SBMAX_l];
    uint32_t valid_mask;
} fq_band_cache;

/* M_long / M_short: band-major layout so all 9 rows of a band sit contiguously
   in L1 cache (row 0 = level 0; rows 1..4 = mi=0, c=1..4; rows 5..8 = mi=1, c=1..4).
   M_long fits entirely inside L1D cache (22 * 9 * 96 * 4 = 76 KB). */
typedef struct {
    float   M_long[22][9][FQ_MW_L];
    float   M_short[SFBMAX][9][FQ_MW];
    int     use_long_m;
    double  est, real;       /* statistics: estimated and real bits of all evaluations */
    /* the choice that each unit of the frame under evaluation holds in its
       granule, and its size: the same choice again need not be written again */
    fq_choice last[4];
    int     last_bits[4], last_valid[4], last_rdoq[4];
    float   last_D[4];
    double  last_l2[4];
    fq_hcache last_hc[4];
    fq_hlayout last_lo[4];
    fq_band_cache last_bc[4];
    int     last_hc_valid[4];
    int     same;            /* the last evaluation changed no unit */
} fq_scratch;

/*
 * Embedded bidirectional multi-scale residual 1D Bark convolutional neural
 * perceptual model with Squeeze-and-Excitation attention (2852 floats).
 * Pure C99 with optional ARM NEON FMA acceleration, read-only weights,
 * zero external dependencies, thread-safe.
 *   Global encoder: 14 -> 16 -> 8 (tanh)
 *   Per-band projection: (16 + 8) -> 24 (tanh)
 *   Block 1: residual depthwise 1D Bark conv (k=3, d=1) + pointwise 24 -> 24
 *   Block 2: residual dilated depthwise Bark conv (k=3, d=2) + SE attention (24 -> 8 -> 24) + pointwise 24 -> 24
 *   Heads: dw_db[22], dm_db[22], dk_db[22], dfr_db, dp_lo, dp_hi, dsd_db[22]
 */
#define FQ_NN_NWEIGHTS 2852

static const float fq_nn_w[FQ_NN_NWEIGHTS] = {
    -0.377466142f, -0.240253106f, +0.00258854148f, -0.337203473f, -0.385745376f, -0.152630076f, +0.312916964f, -0.122179799f,
    -0.139101073f, -0.150279924f, +0.0353206098f, +0.092924431f, -0.00181094627f, -0.0131697897f, -0.145503879f, -0.0748605356f,
    +0.241126314f, +0.0924872831f, -0.0027381212f, +0.30360952f, -0.124742441f, +0.113522582f, +0.626635492f, +0.108354874f,
    -0.0616162606f, +0.0212967135f, +0.0238821413f, -0.0399716683f, +0.134735227f, -0.145467386f, +0.0700405985f, -0.251489908f,
    +0.049062632f, +0.031453032f, +0.284256637f, +0.00263929553f, +0.785987735f, -0.100034006f, +0.00634943461f, +0.0234691892f,
    -0.108404852f, +0.0100530814f, -0.0617464259f, +0.0282053109f, -0.0874755457f, -0.206602484f, +0.0090942122f, +0.265645266f,
    +0.106292948f, +0.16297318f, -0.562749326f, +0.206848353f, -0.0631601363f, +0.0415087901f, +0.00750573771f, +0.0701456144f,
    -0.231131807f, +0.0522023179f, +0.128145263f, +0.113330916f, -0.284177482f, +0.222526446f, +0.273400307f, -0.024012275f,
    -0.621095598f, +0.101768792f, +0.106439017f, -0.0294498764f, -0.0146571184f, +0.0636000857f, -0.454973072f, -0.101318151f,
    -0.27384603f, -0.0701428726f, -0.090146549f, -0.316935182f, -0.166110456f, +0.07633847f, +0.134581193f, -0.00631499477f,
    +0.0491171032f, +0.0152650755f, -0.0440781713f, -0.0517356619f, +0.236471981f, +0.314013511f, +0.20390144f, +0.0360594317f,
    -0.184790492f, -0.0774716139f, +0.0294519719f, -0.236198291f, -0.447120607f, -0.0386129506f, -0.062025018f, -0.0431586616f,
    +0.0843677595f, -0.0508959964f, -0.0452711321f, -0.24898766f, -0.0330306664f, -0.17199865f, +0.146519899f, +0.0412846543f,
    +0.0385546461f, +0.113839246f, -0.723246098f, -0.139522061f, +0.0879494548f, +0.0641246662f, +0.0379530191f, -0.069014959f,
    -0.037039835f, -0.119237825f, +0.027581716f, -0.269512683f, -0.0785025582f, +0.340709955f, -0.150697917f, -0.0958348438f,
    +0.186492994f, +0.13260439f, -0.0343846157f, -0.0756328031f, -0.00651106611f, -0.0110394442f, -0.00720747793f, -0.106996961f,
    -0.181470335f, +0.0572258346f, -0.285172552f, -0.409806937f, -0.032749787f, +0.0873724371f, -0.364347816f, +0.27649352f,
    +0.0262269396f, +0.0124829793f, -0.0185171124f, +0.0657183528f, -0.16896373f, -0.215063065f, +0.0424477942f, +0.00596598955f,
    -0.170501143f, -0.117921814f, +0.246132463f, -0.0840739012f, +0.432869762f, +0.208217487f, +0.018394284f, -0.0747605488f,
    +0.0256827306f, -0.0415701196f, +0.0666536167f, -0.0454225987f, +0.102190755f, -0.192488864f, +0.00865266565f, -0.0190130379f,
    -0.85927403f, +0.00385258556f, -0.800491095f, -0.0524964407f, +0.0225359555f, -0.00994087756f, -0.0742842183f, +0.000377636577f,
    -0.153586656f, +0.104552969f, -0.269429117f, -0.334805638f, -0.00847875513f, +0.00340199471f, -0.310937792f, +0.365869969f,
    +0.263478518f, +0.0276841372f, +0.0106539354f, -0.0552620701f, +0.0230616257f, -0.0108946608f, -0.0476491377f, -0.25177905f,
    -0.190655515f, -0.105802201f, +0.197726175f, -0.251474023f, +0.275247276f, +0.00332944957f, -0.26704967f, -0.0250080414f,
    -0.0202304013f, -0.0333409123f, +0.037585821f, +0.0245697256f, +0.0911981538f, +0.124574825f, +0.0910160169f, -0.136056408f,
    -0.0142437946f, +0.255322695f, +0.103933334f, +0.0244587883f, +0.38687852f, -0.031468749f, -0.0298011042f, -0.0247523766f,
    -0.0653682351f, +0.0199963469f, +0.0493305624f, -0.0680124238f, -0.0524469577f, -0.0678853467f, +0.0353839993f, +0.059660133f,
    +0.462390095f, -0.117516287f, -0.936117053f, -0.0848466158f, -4.36764385e-05f, +0.0418256968f, -0.0736067891f, -0.00449255295f,
    +0.131713569f, +0.0416471586f, +0.0066000307f, +0.00521628f, +0.0667824671f, +0.145395458f, -0.0180760995f, +0.0965848267f,
    -0.0726909488f, +0.0747222751f, +0.0616025366f, -0.0147583745f, +0.105838642f, +0.0702046901f, -0.0475492962f, -0.00744523946f,
    +0.349783331f, -0.163578242f, -0.0570600294f, -0.0507749096f, -0.0959667936f, +0.378418386f, -0.00592640135f, +0.0732649267f,
    -0.448269546f, +0.340556294f, +0.114454873f, -0.024476856f, -0.0728958622f, -0.0361673161f, -0.324274242f, -0.156889364f,
    +0.0521390736f, +0.378320366f, +0.807005942f, -0.539421856f, -0.193582579f, +0.0926173255f, -0.418998778f, -0.731855154f,
    -0.128240511f, -0.247804999f, +0.228573993f, -0.211093411f, +0.00714192586f, +0.12656787f, +0.285394192f, -0.40274474f,
    -0.120814092f, +0.38789475f, +0.158288941f, +0.263886124f, +0.264207631f, -0.221169353f, +0.144713536f, -0.0411957316f,
    +0.166172519f, +0.231330991f, +0.048624929f, -0.499986351f, +0.114273623f, +0.0803163424f, +0.246582404f, +0.0507557914f,
    -0.171596304f, -0.138795301f, -0.101293586f, +0.0401217528f, +0.33606565f, -0.119357243f, -0.0650308803f, +0.158832282f,
    -0.427030504f, -0.083485797f, +0.320595562f, -0.320182055f, -0.165742502f, -0.0709589273f, +0.198935956f, +0.536445141f,
    +0.148247719f, +0.313069075f, +0.377163738f, +0.625727892f, +0.121648856f, -0.197249547f, +0.0540094897f, +0.143730164f,
    -0.0386757329f, -0.121878259f, -0.159328148f, +0.209595084f, -0.525041699f, -0.293842763f, +0.157594725f, +0.574565709f,
    -0.0681516081f, -0.237574786f, +0.0204554331f, +0.21394062f, +0.203811288f, -0.312085479f, +0.0460345335f, +0.243191332f,
    +0.0123088984f, -0.364066243f, -0.346798301f, -0.23311305f, -0.0816502944f, -0.178613484f, +0.395611733f, +0.940432727f,
    +0.155554369f, -0.436169893f, -0.0493128374f, +0.419789046f, +0.296109974f, +0.124547638f, +0.263958722f, +0.194211975f,
    -0.420480788f, +0.10130468f, -0.193137825f, +0.45450297f, -0.096076414f, +0.462720126f, -0.191684067f, +0.480241179f,
    +0.300674856f, +0.116765402f, -0.103920393f, -0.501725733f, -0.00186546601f, +0.149483696f, -0.127754942f, +0.181626007f,
    -0.444529921f, +0.192035124f, +0.157725006f, +0.326920748f, +0.393592328f, +0.0166474842f, -0.0347498544f, -0.661459386f,
    +0.0849186182f, -0.0954755917f, +0.0176316872f, +0.062577717f, -0.0803631395f, -0.0996629819f, +0.0197574273f, +0.068764098f,
    -0.119015984f, +0.361440122f, -0.00902992673f, -0.0861357674f, +0.0217349622f, +0.178359747f, +0.0162436012f, -0.0901598558f,
    -0.106813982f, -0.0169565901f, +0.0319399536f, +0.0264045447f, +0.07221172f, +0.0401735492f, +0.00957147591f, +0.00460534636f,
    +0.166080236f, +0.245429009f, +0.0850168616f, -0.0379071161f, +0.15913865f, +0.0114785619f, -0.271723568f, -0.0392001569f,
    +0.155552357f, -0.174954802f, +0.0982169807f, -0.0991630256f, +0.0396252312f, -0.0918973461f, +0.0784689635f, +0.142934665f,
    -0.0331353471f, +0.0587886795f, +0.096149236f, +0.109233491f, -0.0807272568f, -0.0193890966f, -0.0522418618f, +0.0457565375f,
    +0.232439458f, -0.238246486f, -0.2043356f, +0.40247488f, +0.237980172f, +0.0419812761f, +0.246362031f, -0.169127375f,
    -0.0972940698f, +0.0306622479f, -0.380791366f, +0.0673719049f, -0.0175372418f, +0.0494903363f, -0.230672196f, -0.0308674071f,
    +0.416944861f, +0.0602200925f, +0.0609535426f, -0.136550099f, +0.0181927774f, +0.0726929083f, +0.0804307684f, +0.0684196725f,
    -0.122675486f, -0.156976953f, -0.103370704f, -0.207671598f, +0.171231657f, -0.108831726f, +0.130716369f, +0.0166425966f,
    +0.198417947f, +0.233028755f, -0.00625967328f, +0.0928884f, +0.0310941543f, +0.0064806249f, +0.0292279795f, -0.404490709f,
    +0.0192569811f, +0.0180232525f, -0.0296887755f, +0.0891125649f, -0.0160080213f, +0.0447714925f, -0.0123730544f, +0.0749766454f,
    -0.039097622f, -0.40162763f, +0.0257709473f, -0.00880245492f, -0.00924779009f, +0.164220884f, +0.189118788f, +0.239238054f,
    -0.1974058f, -0.307971895f, -0.108854905f, +0.0987128317f, +0.0536645874f, +0.0546297953f, -0.0331906304f, -0.304660261f,
    -0.102506131f, -0.0861045867f, +0.00353724672f, -0.0994312987f, +0.0174374972f, +0.0231731758f, +0.0198645554f, +0.063249886f,
    -0.215562448f, +0.323866129f, +0.065820232f, +0.0321148112f, -0.175111234f, -0.182409391f, -0.153314099f, +0.020305207f,
    -0.209731713f, -0.281925291f, -0.0979305431f, +0.0535466336f, +0.0378492139f, -0.129885763f, -0.0696785077f, +0.268453926f,
    +0.0677637681f, -0.0102457087f, +0.0695921332f, +0.0709310472f, +0.00682261959f, -0.0761372522f, -0.0359233916f, +0.0137220649f,
    +0.106117487f, +0.217227966f, -0.154241666f, +0.174377412f, -0.382887363f, -0.0947400406f, -0.0250961948f, +0.0829807371f,
    -0.156089023f, -0.221983403f, -0.111109644f, -0.201724708f, +0.16040206f, -0.165570974f, +0.0858703107f, +0.0768560022f,
    -0.0418707952f, +0.0403488912f, +0.0324613228f, +0.0285197273f, -0.0381121263f, -0.00563227665f, +0.0352783017f, -0.000149321568f,
    -0.125157669f, -0.129540026f, +0.251710147f, +0.0917163119f, +0.134652615f, +0.209267437f, +0.108103141f, -0.371117681f,
    -0.102844901f, +0.0774956718f, +0.0332787037f, -0.0334729925f, +0.0936846063f, -0.213664457f, -0.302659512f, -1.03881025f,
    +0.0852409527f, +0.00303657725f, +0.0499297082f, +0.00747230556f, -0.0570186339f, -0.0145373885f, +0.0295374393f, +0.000366258173f,
    -0.104804642f, +0.15734446f, +0.230085716f, -0.200417116f, -0.03797777f, +0.209499374f, +0.093255505f, -0.293264359f,
    +0.257866114f, +0.102725618f, +0.0369587578f, -0.00724166026f, -0.169415593f, +0.106182955f, -0.278745383f, -0.174212918f,
    -0.0953867063f, +0.123748951f, -0.152179614f, +0.0251277573f, -0.0527096316f, +0.000660093909f, -0.0500571728f, +0.0285400283f,
    +0.140357241f, +0.150533229f, -0.0430770777f, -0.0469915234f, +0.288708955f, +0.124880746f, -0.234613508f, -0.0652300715f,
    -0.164633751f, -0.626801312f, -0.0677608326f, +0.0737718642f, +0.0955361426f, +0.0864547342f, -0.0148667805f, -0.00981861725f,
    +0.128500551f, +0.0270067845f, +0.0335515328f, -0.0954576209f, -0.0894513801f, +0.00122529606f, +0.0136980396f, -0.0623685569f,
    -0.120786637f, +0.0950913727f, +0.195047051f, -0.0266049914f, -0.132655039f, -0.211680874f, +0.0111169918f, -0.148976788f,
    -0.214398816f, +0.227372885f, +0.150436282f, -0.119905971f, -0.0319016539f, -0.0781881064f, -0.00933319516f, -0.225769639f,
    -0.21219562f, +0.120961159f, -0.1247385f, +0.0479336157f, -0.0340218097f, -0.0227699745f, -0.0507862978f, +0.0293611344f,
    -0.255007029f, +0.0601345636f, +0.202397227f, -0.198584765f, +0.296065241f, +0.14192979f, +0.232374668f, +0.00532836467f,
    +0.173845872f, -0.328585118f, -0.135423616f, -0.0860299394f, -0.182126328f, +0.257399976f, -0.176561981f, -0.177424103f,
    +0.0277251638f, -0.0988364145f, -0.0810200647f, +0.0788778439f, -0.0116066076f, -0.0660910681f, +0.0679325387f, +0.0251029339f,
    +0.090433754f, +0.213302642f, +0.0229213256f, -0.0290013142f, +0.0447298586f, +0.0185498483f, +0.269357353f, -0.0580653585f,
    -0.123978049f, +0.0779644772f, -0.0691787377f, +0.0450080931f, -0.0585484542f, +0.13122113f, +0.113245204f, -0.555921137f,
    +0.177347898f, +0.068819128f, -0.0219429787f, +0.0386664234f, +0.0251725186f, +0.0423959643f, -0.0483467951f, -0.0569273904f,
    -0.0314812884f, -0.273701757f, -0.0188105181f, +0.108373769f, +0.155025542f, +0.0518966615f, -0.157305881f, +0.237383619f,
    +0.142590255f, -0.0511522777f, -0.165576667f, -0.0947091207f, -0.117064066f, +0.0536689647f, -0.144614965f, -0.129350156f,
    -0.10157419f, +0.0785013884f, -0.17348519f, -0.0627926663f, -0.0125016533f, -0.0157187898f, +0.0242369603f, +0.00933377165f,
    +0.194305047f, +0.0655859709f, -0.214090213f, -0.234632507f, -0.0913065225f, -0.027535757f, +0.228245884f, -0.120850764f,
    -0.204801634f, -0.195201173f, +0.192363486f, -0.162203178f, -0.170263901f, -0.225019708f, +0.158634424f, -0.0919386521f,
    -0.155224696f, -0.0274216793f, -0.170745552f, +0.0625842437f, +0.0144851971f, -0.00753998058f, -0.051043082f, +0.0449767672f,
    +0.0160565805f, +0.265329391f, +0.0429168493f, +0.0561976545f, +0.195599243f, +0.0569778979f, -0.0546292104f, -0.0012692688f,
    +0.132249594f, +0.249072522f, -0.308721125f, +0.0122210998f, -0.0842475593f, +0.205894932f, +0.257775307f, +0.0367957056f,
    +0.122275665f, -0.0610086061f, +0.0372802466f, -0.00766869169f, -0.0378567278f, +0.0317625143f, +0.0671998858f, -0.012299506f,
    +0.281669825f, -0.0532210022f, -0.108351953f, -0.25751844f, -0.13068454f, -0.332745522f, -0.109167501f, +0.295244575f,
    -0.0827995986f, -0.0407092758f, -0.0430283099f, -0.0205795672f, -0.0263126828f, -0.0801155046f, +0.190405279f, +0.42006442f,
    -0.11710646f, -0.0907662362f, -0.00494440598f, -0.0614730902f, -0.0521015264f, +0.0615917481f, -0.00620513177f, -0.0325474553f,
    +0.239887089f, +0.312140226f, +0.268844634f, -0.0974103063f, +0.133909106f, -0.0270544365f, +0.136362135f, +0.19599624f,
    -0.0608547479f, +0.262158185f, -0.0540612042f, -0.0489639007f, +0.0848714709f, -0.0641902611f, -0.120221876f, +0.123109832f,
    -0.137755632f, +0.079222478f, -0.00543227326f, -0.0503413752f, +0.0409627929f, -0.0397174023f, +0.0552276894f, -0.0371368639f,
    +0.213468447f, +0.101801448f, -0.238328055f, -0.142784104f, +0.185904279f, +0.23728846f, +0.0255177971f, +0.0321593024f,
    +0.0916536152f, -0.0499614514f, +0.172929913f, +0.0700496733f, -0.0122816516f, +0.204941794f, -0.0829368383f, -0.208114728f,
    -0.0252622981f, +0.113064788f, +0.0718483925f, -0.12970005f, -0.0751135051f, +0.00661731837f, -0.0468124412f, +0.027053928f,
    +0.115063034f, +0.29993993f, -0.168913692f, -0.158314824f, -0.0876823589f, -0.271336854f, +0.0220231861f, +0.367968053f,
    -0.323527634f, -0.530831099f, +0.0596890599f, -0.114992484f, -0.128258541f, -0.0781061426f, +0.193904355f, -0.0250814967f,
    +0.0208927393f, +0.0234068818f, -0.00864939205f, +0.201061577f, +0.0348332636f, -0.0505585223f, +0.00795550086f, +0.047111921f,
    +0.0790156499f, -0.32280612f, +0.0542049296f, -0.101804428f, +0.0202414077f, -0.236085609f, +0.103036597f, +0.2079034f,
    -0.230734244f, +0.229553163f, +0.199756309f, -0.0495955981f, -0.178136393f, +0.103311114f, +0.243862301f, -0.126126349f,
    +0.0816263556f, +0.0296901818f, -0.0540845804f, +0.169227868f, -0.0422787182f, +0.0108732879f, +0.0096322475f, -0.0323201753f,
    +0.212089971f, +0.232803866f, +0.108094104f, +0.185677007f, +0.0617873073f, +0.125843838f, -0.0953418091f, +0.0948317572f,
    +0.0561515093f, -0.01564366f, +0.0465673245f, -0.0371422917f, +0.12160711f, +0.0309897624f, +0.263480783f, +0.0780033618f,
    +0.0815532729f, -0.0964901f, -0.0240627714f, +0.0205261484f, -0.0869036093f, -0.0593885854f, +0.0321157239f, -0.0552157164f,
    +0.102556609f, -0.358075231f, -0.239126191f, +0.184054837f, +0.0791374221f, +0.185238659f, +0.201339662f, +0.224668935f,
    +0.0952379405f, -0.173252776f, +0.0519130602f, -0.0537971221f, -0.111657992f, -0.203414276f, -0.291506141f, -0.0985715836f,
    -0.2055507f, -0.0951808095f, -0.0472532623f, +0.0112624373f, -0.062512435f, +0.00143835577f, -0.0457485393f, +0.0148979928f,
    +0.118197292f, +0.136407718f, +0.0066472129f, +0.120774873f, +0.0431379825f, -0.149436682f, +0.0616860874f, +0.0212592017f,
    -0.0798354447f, +0.131625533f, +0.038123291f, +0.271691114f, -0.12846078f, -0.0232325625f, -0.00250285794f, -0.185287908f,
    -0.0132213272f, -0.116703615f, -0.225054845f, -0.114374496f, +0.109338149f, +0.047939308f, -0.0629816428f, -0.0219406523f,
    +0.0694147497f, +0.102084249f, -0.138414606f, -0.159384817f, -0.0572099797f, -0.100577883f, -0.179253936f, -0.0160723701f,
    -0.101426676f, -0.0019756644f, +0.0234497581f, +0.0426051095f, +0.018181026f, +0.0313343294f, -0.0493945777f, -0.0659622476f,
    -0.0371170305f, -0.0317740142f, -0.109792829f, +0.0164892599f, -0.0486529693f, +0.0512717105f, -0.0380062312f, +0.0559145324f,
    +0.012347091f, +0.0686260834f, +0.0764064267f, -0.0427595824f, +0.0368013717f, +0.0441127755f, +0.0105999159f, -0.0449400805f,
    +0.38419342f, -0.0508955047f, +0.191773206f, -0.30026722f, -0.0258706883f, -0.0543462746f, -0.0929099917f, +0.0329307131f,
    -0.0864384994f, +0.280442208f, -0.185738027f, +0.747103572f, +0.175484747f, +0.0478214175f, +0.0102942185f, +0.0960718021f,
    +0.165826455f, +0.106208153f, -0.0166860111f, +0.0754003972f, -0.0492155738f, +0.244240418f, +0.0422100984f, -0.044036027f,
    +0.117260411f, -0.0605898947f, +0.186203092f, +0.172691464f, +0.306956381f, +0.397825062f, -0.00183551607f, -0.133929864f,
    +0.0609163418f, -0.261311173f, +0.462700337f, +0.160705298f, +0.070559524f, +0.0939529166f, -0.270540059f, +0.131539539f,
    +0.136882499f, +0.109781086f, +0.0139512094f, -0.00637364294f, +0.024592042f, +0.0748044401f, +0.0577364452f, +0.128836751f,
    -0.340353876f, +0.093949303f, +0.0859220177f, +0.0705989376f, +0.154813007f, -0.0909547582f, -0.013768618f, -0.0645158961f,
    +0.237552434f, +0.241764829f, +0.193838134f, +0.298730463f, +0.150882974f, +0.455120206f, +0.156479657f, -0.0103703756f,
    -0.199014381f, -0.284889668f, +0.312724233f, -0.224557161f, -0.0593742132f, -0.475866258f, -0.305227876f, -0.542761505f,
    -0.0420517512f, +0.0237779915f, -0.111260138f, +0.364570886f, +0.113619499f, -0.135551244f, -0.115177497f, -0.114080705f,
    +0.152248934f, +0.357972324f, +0.301575571f, +0.15134199f, +0.245719522f, +0.0881734192f, -0.133863106f, -0.202185586f,
    +0.0450036339f, -0.163069472f, -0.100524709f, +0.224359289f, +0.0890916735f, +0.059191905f, +0.200058743f, +0.146743f,
    -0.51917851f, +0.461577237f, -0.0673009902f, +0.286890328f, -0.0254400559f, -0.171215817f, +0.380381137f, -0.197003305f,
    +0.112452552f, -0.166563362f, -0.0596328825f, +0.422692329f, +0.256852597f, +0.0820011422f, -0.102363363f, -0.187602744f,
    +0.341816604f, -0.310102493f, -0.041076418f, +0.265321612f, -0.286665767f, -0.205485269f, +0.170155063f, -0.0115956496f,
    -0.035569001f, +0.0255685039f, +0.0338367485f, -0.229383484f, +0.0744999275f, +0.20295395f, +0.266922593f, +0.146390393f,
    -0.00250002299f, -0.254728287f, -0.0849980712f, -0.0395768359f, +0.098523587f, -0.340130508f, +0.064958401f, +0.0645006597f,
    +0.0775328055f, -0.0297296457f, -0.0167719778f, +0.398658007f, -0.143446088f, -0.153652057f, -0.04966655f, +0.158619419f,
    +0.121653251f, +0.175620377f, +0.020836547f, +0.0786640793f, +0.0115388203f, +0.164009541f, +0.135185808f, +0.0318142511f,
    +0.101139396f, -0.190466881f, +0.0284444615f, -0.0568489358f, +0.240262643f, -0.129804328f, -0.303296f, +0.132414579f,
    +0.177378908f, -0.0854062065f, -0.130492389f, +0.264332622f, -0.205159336f, +0.115051739f, +0.156151772f, -0.111972071f,
    +0.233644947f, +0.199083433f, -0.166455224f, +0.189389035f, +0.0472449437f, +0.339021474f, -0.269592822f, +0.0109183192f,
    +0.106246866f, +0.225245193f, -0.00837180484f, -0.0101973685f, +0.0229338817f, +0.0944032893f, +0.009476793f, -0.125266567f,
    +0.140708849f, -0.0272807125f, -0.0733671114f, +0.377812624f, +0.418054134f, +0.0902633145f, -0.137519956f, +0.11343091f,
    +0.00828436948f, -0.112588048f, -0.0308042187f, -0.124934323f, +0.59834969f, +0.0136795146f, -0.360872209f, +0.111421905f,
    -0.041501414f, +0.360905558f, +0.0463594012f, +0.461271226f, -0.0948115438f, +0.0935228616f, +0.158713415f, +0.108929634f,
    +0.227266192f, -0.0451140441f, +0.204577655f, +0.896306276f, -0.377514035f, -0.0635838732f, +0.0576586798f, -0.00032250394f,
    +0.0152775748f, +0.239199609f, -0.210695863f, +0.0329166241f, +0.136859834f, -0.34684369f, -0.0557042249f, +0.116371028f,
    +0.19174467f, -0.0128769288f, +0.122714967f, -0.200653031f, +0.230267122f, +0.0680770203f, +0.148902372f, -0.170894086f,
    +0.138683811f, -0.0715582594f, +0.043920435f, -0.0143699236f, -0.041046679f, -0.0969849527f, -0.0575740971f, -0.142664775f,
    +0.13984926f, -0.069170557f, +0.077953957f, +0.256862909f, +0.0712051317f, -0.132477164f, +0.0186718721f, +0.176121578f,
    -0.0338366702f, +0.0795041323f, -0.1680471f, +0.0990628302f, -0.140326008f, +0.119891144f, +0.0307456162f, -0.215838015f,
    -0.0931688994f, +0.0930930972f, +0.198226467f, +0.113627657f, -0.0421376526f, +0.0741063282f, -0.207788676f, -0.0561316386f,
    +0.139088184f, +0.0456680767f, -0.0664507598f, -0.0513256602f, -0.184303671f, +0.0775272548f, -0.155637592f, +0.30387187f,
    -0.0716130137f, +0.193616077f, -0.183946013f, -0.0885728374f, -0.175777599f, +0.105519429f, -0.189902872f, +0.0113620497f,
    +0.116441667f, -0.0170371756f, +0.1921736f, -0.298805535f, +0.282507122f, +0.23747316f, +0.0262351688f, -0.199423432f,
    -0.175155133f, +0.130041271f, -0.0416766815f, -0.15547429f, -0.168780461f, -0.0766437575f, -0.0384790078f, +0.0661608279f,
    -0.276085496f, -0.134510279f, +0.0933940187f, +0.0213275291f, -0.0754659772f, +0.184386849f, -0.166845158f, -0.0390701145f,
    +0.0296513848f, +0.0490244143f, +0.0316912867f, +0.327674896f, +0.0156593602f, -0.0953240395f, -0.183324948f, +0.101482846f,
    -0.0170280896f, -0.156755909f, +0.166875854f, -0.0377548635f, -0.116958514f, -0.00333021954f, -0.0457846448f, +0.0861474723f,
    +0.268894911f, +0.199323222f, +0.0544595718f, +0.0954449996f, +0.151733145f, -0.411493987f, -0.0941139758f, -0.0826428235f,
    +0.127844557f, +0.159654066f, -0.281579435f, -0.0366529673f, +0.261018634f, -0.189612016f, +0.271542698f, +0.129099831f,
    -0.00183901761f, +0.0344292149f, +0.0402827673f, -0.450495839f, -0.101011589f, -0.197155207f, +0.0119705368f, -0.0744828805f,
    +0.0429816023f, +0.0626403242f, +0.128878266f, +0.0393887833f, -0.317651361f, -0.0892188624f, -0.188875034f, -0.0471828952f,
    +0.124702789f, +0.0424876474f, +0.0684190243f, +0.373290956f, -0.494960576f, -0.0166535117f, -0.101331733f, +0.0394577943f,
    +0.161535472f, +0.294624627f, +0.0875785649f, +0.0992469862f, +0.184586018f, +0.0395066477f, +0.194269851f, +0.0105489409f,
    -0.164870873f, +0.262747645f, +0.0340701491f, +0.102577515f, -0.0351651087f, +0.0663598925f, +0.105053551f, -0.0501987897f,
    +0.0011250861f, +0.250663668f, -0.123706438f, +0.223432437f, -0.112817042f, +0.0640927702f, -0.038827762f, -0.00555701181f,
    +0.123364106f, +0.179394603f, +0.183851376f, +0.342908084f, +0.18065612f, -0.063680172f, +0.13563171f, -0.19076778f,
    -0.0408303812f, -0.100350678f, +0.0435113795f, -0.255886018f, +0.0598074831f, -0.0749212354f, -0.179447174f, +0.128963634f,
    -0.107074715f, +0.116638109f, -0.146711603f, +0.0832941011f, -0.175863072f, -0.0873613134f, +0.129658699f, -0.0194900874f,
    -0.0432250947f, +0.000124164391f, -0.143642813f, -0.0843146369f, -0.0289585553f, -0.155522063f, +0.0205552764f, +0.0335951895f,
    +0.0482541397f, +0.222691268f, +0.106451683f, -0.0913997144f, -0.074825719f, -0.00604978995f, -0.237618715f, -0.235023901f,
    -0.180907577f, -0.188335285f, +0.0896407738f, +0.0203033946f, +0.00822438579f, -0.0528722517f, +0.0120950723f, -0.0724171177f,
    -0.0103493175f, -0.105110452f, +0.049531389f, -0.0181886293f, +0.117485061f, +0.105062872f, -0.217299059f, -0.141113222f,
    +0.382567078f, -0.115608528f, +0.175086349f, -0.102697879f, -0.120504566f, +0.192778349f, +0.119838662f, +0.186977699f,
    +0.299678773f, -0.183984473f, +0.114623658f, +0.141984031f, -0.293829858f, +0.0652726963f, -0.12356054f, +0.219929636f,
    -0.0830687508f, -0.0606313273f, -0.202829674f, -0.266542107f, +0.26525107f, -0.216383472f, +0.0471104421f, +0.270038426f,
    +0.169571176f, -0.141862959f, +0.274563402f, -0.197582617f, +0.45490244f, +0.0200776551f, +0.0581756532f, +0.0255261771f,
    -0.198528498f, +0.241071925f, -0.165331349f, -0.102291428f, +0.228565156f, -0.0250093285f, +0.211433947f, +0.137370005f,
    -0.197298989f, -0.0374159627f, -0.153605163f, +0.203763992f, +0.0205486286f, -0.131943539f, -0.0176383704f, +0.0527847707f,
    -0.00399464741f, -0.10885369f, -0.143611506f, +0.105230734f, +0.0105125522f, +0.162151143f, -0.0273354501f, +0.0710019395f,
    -0.000770822167f, -0.218155891f, -0.271285057f, +0.0889365152f, -0.2272266f, +0.161983445f, -0.0768859088f, +0.301503628f,
    -0.186242074f, +0.257873684f, -0.120039538f, -0.0293735173f, +0.312716216f, +0.212669685f, -0.0458667018f, +0.0749046504f,
    -0.292941749f, +0.218349561f, -0.273756713f, -0.229846656f, +0.316474944f, -0.10452836f, +0.00819015317f, +0.176918298f,
    -0.0551112965f, -0.180934548f, +0.196960345f, -0.0255712997f, +0.323364466f, -0.176512539f, -0.0623421483f, -0.0909068584f,
    -0.0982733667f, +0.0232285634f, +0.19577314f, +0.243842438f, +0.139816791f, -0.157460153f, -0.00562142162f, -0.0104092779f,
    +0.0445180647f, +0.213919759f, -0.0815206841f, -0.000549248245f, +0.147478268f, +0.210620984f, +0.0502073616f, +0.115246229f,
    -0.172804967f, -0.0141466446f, +0.0189586431f, -0.135931343f, -0.107761681f, -0.184531763f, +0.034378197f, +0.145517558f,
    +0.304347336f, +0.0376101509f, -0.148180768f, -0.150594592f, -0.229815736f, -0.0278140306f, -0.263832062f, -0.019482255f,
    -0.137399301f, -0.198067188f, +0.202658281f, +0.20676285f, +0.105794169f, +0.0632096604f, +0.033111278f, -0.0563411228f,
    -0.100094572f, +0.102126226f, +0.0195971932f, +0.0689824745f, -0.285817802f, -0.149728745f, -0.184025496f, +0.0729684532f,
    +0.0939703807f, +0.186929852f, -0.151085749f, +0.362771958f, -0.0325811356f, -0.109167233f, +0.189488724f, -0.288649082f,
    +0.0832645595f, -0.21119982f, +0.119179726f, -0.366420239f, +0.18925254f, -0.10164088f, -0.154653877f, -0.0810681358f,
    +0.234601736f, -0.246741906f, -0.122808702f, +0.260643959f, +0.226865739f, -0.151914135f, +0.0954126194f, -0.0138385659f,
    +0.105368055f, +0.308048218f, -0.0731866807f, -0.147842243f, +0.0454623178f, +0.208647728f, -0.12084277f, -0.336839199f,
    +0.187459588f, -0.00955688301f, -0.331181347f, +0.0925902873f, -0.00496739428f, -0.187310413f, -0.258533925f, -0.051652655f,
    +0.204050541f, +0.212540776f, -0.102052085f, +0.333032519f, -0.0764064789f, -0.123011336f, +0.159438789f, +0.0844723955f,
    -0.0838639513f, -0.38351205f, +0.120363794f, -0.0901826099f, -0.162757605f, +0.0127939591f, +0.0408088714f, +0.150735065f,
    +0.231195062f, +0.00125163863f, -0.211927727f, +0.722753465f, +0.0995578915f, -0.118638992f, +0.115012735f, +0.183008552f,
    -0.234335408f, +0.0101480884f, +0.0145452619f, -0.229321644f, +0.0851087794f, +0.0454487093f, -0.180481136f, +0.221540481f,
    -0.0600119084f, -0.0841119438f, +0.0213782638f, +0.050898768f, +0.0365248807f, +0.162413105f, +0.00226834952f, -0.0783148557f,
    -0.0599088371f, +0.0862113386f, -0.0559757501f, +0.0883122683f, +0.00705426512f, +0.0478307493f, -0.0576084889f, +0.0831830949f,
    -0.0455735512f, +0.0308481082f, +0.0471331887f, -0.0892261118f, +0.0651461035f, +0.0617437884f, +0.0874440446f, -0.0441465154f,
    -0.0715399235f, +0.0445117988f, -0.275369167f, +0.223296553f, +0.520980239f, +0.337937564f, +0.0871014819f, +0.087313965f,
    +0.0397111215f, +0.0911667347f, +0.117417827f, -0.0187044051f, +0.30812642f, +0.0509548821f, +0.568479896f, +0.0864124f,
    +0.114450388f, +0.225310236f, +0.0417939797f, +0.0330309197f, -0.137198374f, -0.0774499476f, -0.0734121576f, +0.0539909862f,
    +0.0431228913f, +0.231048331f, -0.218632206f, +0.0254572574f, +0.193607867f, -0.0376267433f, -0.206696451f, +0.129852802f,
    +0.301170647f, +0.189068094f, +0.239698619f, +0.0232847221f, +0.0843040869f, +0.211390644f, -0.0530726351f, -0.0731204823f,
    -0.0916972831f, -0.0789383426f, -0.123319514f, -0.0865236074f, +0.116072074f, +0.115804903f, +0.100721478f, +0.140937984f,
    -0.0688858181f, +0.172334462f, -0.152952909f, +0.768774927f, +0.0831558183f, +0.168150276f, +0.0169817917f, +0.109757386f,
    +0.110257529f, +0.0535846427f, +0.0233097523f, +0.409511179f, +0.0198560469f, -0.0748755485f, +0.0948755071f, -0.120953247f,
    -0.0641007498f, -0.081856288f, -0.0818251446f, +0.0881007984f, +0.123368919f, -0.0991340429f, +0.0807128996f, +0.0178498197f,
    +0.259851336f, -0.682982206f, -0.528743446f, -0.34036833f, -0.0459184647f, -0.195780158f, +0.027108863f, +0.166122749f,
    +0.610120833f, +0.0794788525f, -0.255717993f, -0.422729999f, -0.276380867f, +0.0840972438f, -0.140099868f, -0.176148191f,
    -0.287233144f, +0.333593607f, -0.0402970761f, -0.0942327455f, +0.342846662f, -0.374110222f, +0.168429524f, +0.216025651f,
    +0.342219532f, -0.652095556f, +0.18306002f, -0.610069454f, +0.496073186f, -0.345396668f, +0.226700827f, -0.247785911f,
    +0.43045184f, +0.258313239f, +0.240643427f, -0.532536328f, +0.163099632f, -0.254606992f, +0.0592244714f, +0.150078163f,
    +0.0308829807f, -0.581357419f, +0.157581076f, -0.528526127f, +0.512303889f, -0.672946036f, +0.0517563187f, -0.94738239f,
    -0.12704663f, +0.762295663f, +1.3850913f, +0.246667191f, -0.307927579f, +0.381703377f, +0.548580587f, +0.0816511214f,
    -0.0772739351f, +0.821923733f, +0.00794751942f, +0.730515659f, +0.739375532f, +0.0423480533f, +0.379404545f, -0.106374286f,
    -0.0315843448f, -0.319982171f, -0.376093835f, -0.0210342593f, -0.0719757751f, +0.0549677014f, -0.646106899f, -0.05069758f,
    -0.0656786561f, +0.888915598f, +0.067156285f, +0.433337301f, +0.0637857243f, +0.0962883309f, +0.0674070641f, -0.189659372f,
    -0.700959504f, +0.0200648643f, -0.324523211f, -0.0665949509f, -0.132110938f, -0.0496671423f, -0.0824453235f, +0.213357449f,
    -0.207718447f, +0.514947534f, -0.196568251f, +0.382107705f, -0.0878288224f, +0.0230745561f, -0.137649417f, +0.318085313f,
    +0.292758375f, -0.247634321f, -0.575593412f, -0.209340751f, +0.110254124f, -0.242292315f, +0.340337217f, -0.254566312f,
    +0.161939785f, +0.281334519f, +0.304188609f, -0.021817971f, +0.189648718f, -0.4106659f, -0.0602070391f, +0.0384739563f,
    +0.0835341141f, -0.843592346f, -0.140690386f, -0.303857714f, -0.306074262f, -0.133779928f, +0.0593213961f, -0.1692494f,
    -0.288481951f, +0.0489665307f, +0.00291654724f, -0.0934041515f, -0.16462186f, +0.606568396f, -0.196372733f, +0.0165160615f,
    -0.750802517f, +0.152938232f, -0.113631345f, +0.190152407f, +0.100669466f, +0.131628752f, -0.417411029f, +0.260355771f,
    -0.324371606f, +0.207170203f, -0.00647743139f, +0.0141479513f, -0.167884365f, +0.13236627f, -0.241088599f, +0.107360147f,
    +0.174364448f, +1.13521528f, +0.0471413806f, -0.000625190674f, +0.13238202f, -0.260018378f, -0.0935771316f, -0.364354521f,
    +0.33155632f, +0.0270055253f, -0.131735519f, +0.290064335f, +0.521599591f, +0.0827123299f, +0.0801767111f, -0.302922785f,
    +0.0906521082f, -0.0549236797f, -0.195489869f, +0.16076386f, +0.221231341f, +0.0367023461f, -0.111919768f, +0.136302963f,
    -0.411319703f, -0.0025516008f, +0.316633642f, -0.464278966f, +0.0388346314f, +0.182197616f, -0.118281037f, +0.236554056f,
    -0.181557685f, +0.0768395811f, -0.0311684925f, +0.415685803f, +0.0397698358f, +0.114888921f, +0.0479649864f, +0.0566226989f,
    +0.0664795488f, -0.146760896f, +0.0519236699f, +0.157946244f, -0.0280500669f, -0.226111099f, -0.519643784f, +0.191511869f,
    -0.0955254659f, -0.0239360239f, -0.120788537f, +0.0466747992f, -0.0660956427f, +0.014179674f, +0.0098273484f, -0.053229399f,
    -0.114568233f, +0.0213832632f, +0.751657665f, +0.19496657f, -0.123476654f, -0.370882869f, +0.654568374f, +0.265958995f,
    -0.0293775294f, -0.874215007f, -0.208910927f, +0.67585814f, -0.572794199f, +0.9648242f, -0.0859546438f, +0.408867002f,
    -0.405960351f, -0.461617231f, +0.371126384f, +0.319319427f, -0.280401379f, +0.188101217f, +0.0993285403f, -0.234689429f,
    +0.070324719f, +0.328284115f, -0.0295141544f, +0.144713387f, +0.263717473f, +0.0864393488f, -0.336266667f, +0.168060362f,
    -0.573629618f, -0.470353544f, +0.526081264f, +0.451277137f, -0.101626553f, +0.836871803f, +0.0347416028f, +0.589499712f,
    -0.0830974132f, +0.135230571f, -1.11835897f, +0.227467194f, -0.684680164f, +0.350086272f, -0.482091606f, -0.188433513f,
    +0.500932038f, +0.0122584756f, -0.0168294646f, -0.231021315f, +0.125293508f, -0.0493668914f, -0.109702826f, +0.1608392f,
    +0.124507464f, +0.129652172f, -0.379135698f, -0.158738464f, -0.111364365f, -0.0504328199f, -0.372665554f, +0.0760746002f,
    +0.0209248718f, +0.928672314f, +0.0517029166f, -0.744811952f, +0.138818398f, -0.532378733f, +0.311264783f, +0.965350449f,
    +0.656658649f, +0.194962427f, -0.51398313f, -0.442144394f, +0.192270026f, -0.324555218f, -0.512119174f, -0.0450181328f,
    -0.163640961f, -0.602410316f, -0.725771427f, +0.0758096501f, +0.0812095702f, +0.020216899f, +0.0442172214f, -0.358050138f,
    -0.479402006f, -0.339013726f, +0.521314621f, +0.163141251f, -0.76916343f, +0.690505683f, +0.493173331f, +0.0907989815f,
    +0.407357007f, +0.290116847f, -0.433239877f, +0.123133495f, -0.195726007f, +0.191665933f, -0.173869386f, -0.219914123f,
    +0.0655531213f, +0.123007774f, -0.281000912f, +0.158147052f, +0.0864919052f, -0.284595996f, -0.128332049f, -0.00480063865f,
    -0.723935425f, -0.0550135784f, +0.445401222f, +0.22586292f, -0.227419823f, +0.101304658f, +0.586424708f, +0.00280358689f,
    +0.0107963877f, -0.0246735103f, +0.0726395547f, +0.243853748f, +0.266171247f, -0.30757606f, +0.247347191f, -0.251482368f,
    -0.10522335f, +0.199783504f, +0.41457352f, +0.269930452f, +0.238648415f, +0.254902571f, -0.15531522f, +0.035889063f,
    +0.705438137f, -0.306187898f, -0.0259474441f, +0.217283592f, -0.560390413f, +0.871432483f, -0.123567432f, +1.0255053f,
    +0.817927539f, +0.239455238f, -0.925983965f, -0.327036023f, -0.282261133f, -0.350856215f, -0.337134629f, -1.00288498f,
    -0.527333558f, -0.228545859f, +0.207542479f, +0.66859889f, -0.510514498f, +0.39648518f, +0.532739818f, +0.363081425f,
    -0.467951268f, -0.393623114f, +0.874355316f, +0.27670294f, -0.257259309f, +0.762257755f, -0.353901237f, +0.735845506f,
    +0.0834594667f, +0.063073121f, -0.208717108f, -0.298487723f, -0.268228382f, -0.00287682563f, -0.0545144081f, +0.00198878348f,
    +0.0358604826f, -0.201893315f, -0.163610369f, +0.230049402f, +0.343694299f, -0.171499372f, -0.480229974f, +0.419766784f,
    +0.077016212f, -0.0840605795f, +0.237737074f, +0.165044621f, -0.361800432f, +0.350873411f, -0.166399002f, -0.235208765f,
    -0.0840673372f, +0.354019344f, +0.0392411873f, +0.159649163f, -0.0174259581f, +0.130210355f, -0.13354367f, +0.0562712215f,
    -0.0595985651f, +0.0116570862f, -0.0933365375f, +0.158827558f, +0.206820235f, -0.103994787f, -0.109926991f, -0.0156696383f,
    +0.0884619877f, +0.0749594867f, +0.0418219902f, +0.0836874843f, -0.0134883178f, -0.110458165f, -0.173686087f, +0.0222851429f,
    +0.160928547f, +0.275009155f, -0.0883439258f, +0.166375443f, +0.0632465407f, -0.0556041561f, +0.260346889f, -0.0751407668f,
    +0.0459035411f, +0.0742793083f, +0.103789181f, +0.248844579f, -0.121081144f, -0.249210835f, -0.112942629f, -0.145895168f,
    -0.189302683f, +0.278636217f, -0.311354667f, -0.0334886499f, +0.0746507272f, -0.214707285f, +0.0698221698f, -0.0538389757f,
    -0.160990357f, -0.00846826751f, +0.248238593f, +0.212699622f, -0.117487609f, -0.331069261f, +0.0507157817f, -0.212229535f,
    +0.212818548f, -0.193134591f, +0.042064961f, -0.155366629f, -0.0767691657f, +0.0249721445f, -0.0990203097f, +0.0412558839f,
    -0.0431467034f, -0.0111221513f, +0.288619936f, -0.210605845f, +0.00210124208f, +0.126605839f, -0.166207463f, -0.0583619289f,
    +0.0287310649f, +0.272713989f, -0.199035928f, +0.227752507f, -0.0239570197f, -0.0422448963f, -0.25903666f, -0.289514363f,
    +0.290023506f, -0.135529757f, -0.112425976f, -0.0651932508f, -0.304255158f, -0.0344265662f, +0.0305568017f, +0.160665557f,
    +0.16886355f, -0.292372793f, +0.0724302381f, -0.199145868f, +0.134792611f, -0.0321487151f, -0.0980850756f, -0.116957843f,
    +0.105387673f, +0.265226573f, -0.243261486f, -0.210601941f, +0.0995669365f, +0.289476842f, -0.0127936732f, -0.393287808f,
    -0.100198641f, -0.223465964f, -0.0568650104f, +0.2294579f, +0.158852577f, +0.122360758f, -0.0405505821f, +0.110156618f,
    +0.142871916f, -0.127173945f, -0.141025648f, +0.0135815917f, +0.0314612649f, -0.209224269f, -0.0050096428f, -0.163299814f,
    -0.238632277f, -0.0578400604f, -0.279817015f, -0.108804025f, +0.0720728785f, -0.0156182526f, -0.0705417246f, -0.0767857432f,
    -0.308237612f, -0.107304707f, +0.0787525102f, +0.149918705f, +0.107391596f, +0.134317383f, +0.113573194f, +0.0256957356f,
    -0.221509114f, +0.0298310649f, -0.213070557f, +0.336841851f, +0.188130379f, -0.200790852f, +0.131758228f, -0.227170125f,
    -0.207762584f, -0.238678768f, +0.317319214f, -0.230269611f, +0.270769656f, +0.316260695f, -0.163655683f, +0.254079878f,
    -0.0984577686f, +0.490169466f, -0.237668484f, +0.675122201f, -0.0121607622f, +0.038934581f, +0.0829049498f, -0.0160295404f,
    +0.0723269731f, +0.114131972f, +0.261741668f, +0.310319602f, -0.269550055f, -0.0542076267f, +0.101745479f, +0.126553565f,
    +0.177623391f, -0.292867392f, -0.0421244018f, -0.0527094379f, +0.0511905253f, -0.448889822f, -0.012454099f, -0.0673566014f,
    +0.232516974f, -0.22263059f, -0.0201096404f, -0.104861118f, +0.0277013816f, -0.148024172f, -0.0153460996f, +0.150448143f,
    -0.106872134f, +0.0817153156f, +0.138733372f, +0.179810777f, -0.0303072128f, +0.198822692f, +0.199478596f, -0.158575177f,
    +0.205787882f, +0.0523761846f, -0.27004981f, -0.0335750729f, +0.0679223686f, -0.315825135f, -0.127634197f, +0.0560063012f,
    -0.26593551f, +0.0649939775f, +0.0840245187f, +0.0937517732f, -0.11781922f, -0.150707155f, +0.0784547254f, -0.205144897f,
    -0.121543229f, +0.0948429257f, +0.182713032f, +0.0205997713f, -0.118521102f, +0.0455360226f, +0.055536557f, +0.0822736174f,
    +0.101960383f, -0.904427886f, -0.332867563f, -0.0160698034f, -0.344547391f, -0.270984113f, -0.0258510541f, -0.0258656647f,
    -0.333026141f, +0.0925026312f, +0.062926963f, -0.286978334f, -0.172144219f, -0.123707138f, -0.0629171655f, -0.320487678f,
    -0.0325147435f, +0.16581285f, -0.086695604f, -0.441852093f, +0.306950718f, +0.0816746205f, +0.117953263f, -0.145663977f,
    +0.0819479972f, +0.17020382f, +0.0905002952f, -0.145890132f, +0.159071267f, +0.334123939f, +0.00836298987f, -0.238322109f,
    +0.325769633f, +0.0598402657f, -0.206537589f, +0.112482205f, +0.00232372782f, +0.0117136817f, +0.0811291784f, +0.184282467f,
    -0.105097473f, -0.0597595461f, +0.126193702f, -0.00156742579f, -0.0389028899f, -0.0582339913f, +0.115863234f, -0.127628759f,
    +0.0113918446f, -0.199527323f, +0.331176609f, -0.0367540307f, +0.0925399363f, -0.122748263f, +0.0408704393f, -0.0903711021f,
    -0.360383451f, +0.124471217f, +0.200532258f, +0.255116165f, -0.184931248f, -0.12686421f, +0.263891518f, +0.14996852f,
    -0.0312049203f, +0.209387198f, +0.170387149f, +0.181847572f, +0.199819565f, -0.0620852374f, +0.178140342f, -0.250657231f,
    +0.131267339f, -0.34885934f, +0.0177192818f, +0.00342680095f, +0.0320729613f, -0.153242916f, +0.232567295f, +0.0667613521f,
    +0.0369835198f, -0.152952984f, -0.0995666683f, +0.0952716097f, +0.0528391302f, +0.00245541963f, -0.044170633f, -0.219141662f,
    +0.145252645f, +0.0856697932f, -0.250175118f, -0.130521521f, -0.1986541f, +0.140695974f, +0.186846152f, +0.275563359f,
    +0.137220353f, -0.00298489491f, +0.364412159f, +0.120757632f, +0.0220945757f, -0.0711687431f, -0.192217305f, -0.0966862589f,
    -0.312558889f, +0.236064658f, +0.115889512f, -0.0166405309f, -0.0781168416f, +0.215149224f, +0.0669591874f, +0.197320312f,
    -0.0162074212f, -0.0816148967f, -0.105546512f, -0.180740744f, +0.251773179f, -0.0875466987f, +0.167623013f, -0.202090874f,
    -0.0822189152f, -0.000697935582f, +0.0820863247f, +0.277089238f, +0.120471284f, +0.0778818503f, -0.216662601f, -0.120515488f,
    -0.166316733f, -0.129882634f, +0.110566676f, +0.0691363513f, -0.0199568514f, -0.167628378f, -0.0308307186f, +0.275461316f,
    +0.132548988f, -0.268349886f, +0.110956408f, -0.00384023669f, +0.026822187f, -0.196122795f, -0.0803683698f, +0.211865902f,
    -0.262534171f, -0.279701293f, +0.20529519f, -0.095198229f, -0.0458210632f, -0.0277073067f, +0.239118934f, +0.0384109467f,
    -0.0231802315f, +0.0463859439f, -0.19113709f, +0.210977837f, +0.0590813756f, -0.0667703301f, +0.218377322f, -0.233919382f,
    +0.192046598f, -0.195054635f, +0.169005483f, -0.0625172779f, +0.0234376155f, +0.0657797009f, +0.0156086041f, +0.0348729044f,
    +0.224663839f, +0.326627135f, -0.0713619292f, -0.15782769f, -0.147533253f, +0.305754066f, -0.285148233f, -0.0487865619f,
    -0.0364350826f, -0.0594113581f, +0.191422537f, -0.0610280447f, -0.379569024f, -0.0641494766f, +0.0485173725f, -0.0921888128f,
    +0.206537247f, +0.0374439396f, -0.166161969f, +0.0376201235f, +0.0743048564f, -0.156621262f, +0.212688074f, -0.102328278f,
    -0.0195580814f, -0.405033916f, +0.188025087f, -0.211305603f, +0.10286098f, -0.20770961f, -0.00343774329f, -0.00211727456f,
    +0.0165355746f, -0.131250948f, +0.0918710232f, -0.233923703f, -0.165740058f, -0.0477986932f, -0.0739839375f, -0.299146861f,
    -0.247378677f, +0.017507581f, -0.0905826613f, +0.229178414f, +0.100864537f, -0.107398681f, -0.0791972652f, -0.114105605f,
    +0.0698843524f, +0.611129463f, -0.216374069f, +0.297047973f, -0.155561373f, +0.306473255f, +0.113633946f, -0.124614701f,
    +0.0496374741f, +0.0592647642f, +0.153114602f, +0.207205772f, +0.026950052f, -0.145130545f, +0.0141315954f, +0.150003254f,
    -0.106522799f, -0.215163946f, +0.111212783f, +0.172070622f, -0.0801521242f, +0.0125222551f, +0.0436453968f, +0.249718443f,
    +0.224457324f, +0.0102835903f, +0.232319936f, +0.0379730165f, -0.121526584f, +0.0739221722f, -0.289807498f, -0.000807786593f,
    -0.21082966f, -0.28091687f, +0.112460114f, -0.0145233963f, +0.204666063f, +0.19775632f, -0.228494525f, +0.0336376056f,
    -0.191558659f, -0.0908164382f, -0.049311284f, +0.287251532f, -0.175696135f, +0.234157979f, +0.129934788f, -0.158372f,
    +0.1628986f, +0.0757312551f, +0.224904269f, -0.163815811f, +0.202609971f, -0.143760547f, -0.0937959328f, -0.0824905932f,
    +0.00665527256f, -0.00511353742f, -0.231782034f, -0.0452342965f, +0.235096157f, +0.245344013f, -0.108928129f, -0.00962123834f,
    -0.222977847f, +0.111243166f, -0.100280344f, +0.0863819048f, +0.075724408f, +0.0590363927f, +0.0485204235f, -0.0396255665f,
    +0.077925019f, +0.0504476205f, -0.105440341f, +0.302951396f, +0.12924023f, +0.0989510641f, +0.0769974366f, +0.0820620731f,
    -0.038666863f, -0.249737859f, -0.157140329f, +0.184507549f, -0.140758246f, +0.251030892f, -0.192635506f, -0.113822475f,
    -0.0155273918f, +0.0493655764f, -0.259464771f, +0.0627658442f, -0.16956678f, -0.15114364f, +0.296477288f, +0.150896102f,
    -0.0785734653f, +0.316348195f, +0.144233286f, +0.0983918756f, +0.213875294f, +0.163859457f, +0.121890128f, -0.236614332f,
    +0.162127659f, +0.0501841903f, -0.0867325589f, -0.0767195299f, -0.0750877932f, +0.160314843f, -0.0297950562f, -0.0842937529f,
    -0.0686246604f, -0.158722013f, -0.0896186233f, -0.183385238f, -0.031988956f, -0.12928845f, -0.134540066f, -0.0046439711f,
    +0.107293971f, +0.265405566f, -0.252428263f, -0.0578219295f, +0.143058166f, +0.22303842f, +0.1676552f, +0.121690162f,
    +0.258572221f, +0.147505283f, +0.133074835f, +0.314314902f, +0.0595365316f, +0.105749927f, +0.097102724f, +0.168468863f,
    -0.0201650709f, -0.29284972f, +0.155749634f, +0.0946312547f, -0.100452386f, +0.185787797f, +0.0158446394f, -0.230722994f,
    +0.0883879736f, -0.184073731f, -0.122834906f, +0.123459406f, +0.0282841623f, -0.0893995017f, -0.264351875f, -0.107724629f,
    -0.16954039f, +0.162590832f, -0.191329435f, -0.21937944f, +0.208633333f, -0.267859608f, +0.17305167f, +0.0681407154f,
    +0.0931969956f, +0.265395582f, -0.0735215247f, +0.0292954929f, +0.306634456f, +0.139632568f, +0.165939331f, +0.040977478f,
    -0.088656947f, -0.0958077833f, +0.152245492f, +0.0535185933f, +0.0472789481f, -0.101721562f, +0.0253418535f, +0.0207919627f,
    -0.0337818414f, -0.0506436788f, +0.0285989456f, -0.0594595857f, -0.0367852412f, +0.0693729296f, -0.0520142354f, +0.016043907f,
    -0.0673288628f, +0.0300575867f, +0.00590260653f, +0.0405538119f, +0.0698348507f, -0.00287408847f, +0.00540633779f, +0.0441615358f,
    +0.0510656834f, +0.0918218866f, +0.223712072f, +0.106045134f, -0.0259102415f, +0.128341898f, -0.453392237f, -0.307944626f,
    -0.417292058f, +0.386184543f, -0.225281373f, +0.0157859921f, -0.150190488f, +0.305997312f, -0.375861883f, +0.387733549f,
    -0.232551917f, +0.316487074f, +0.0717325211f, -0.251187563f, +0.279987991f, +0.316987813f, +0.162382171f, -0.201012865f,
    +0.0106514506f, +0.299401134f, +0.0162992291f, +0.136177748f, +0.299024403f, -0.293470174f, +0.181126848f, +0.139271751f,
    +0.362274081f, -0.272199482f, +0.208748177f, -0.469922423f, +0.159932137f, +0.355908036f, -0.167030171f, +0.189541668f,
    +0.0817278251f, -0.240400389f, +0.102072068f, -0.136222154f, -0.17400679f, +0.284963608f, +0.0489314348f, -0.294695497f,
    -0.143540844f, +0.29487446f, +0.211211786f, +0.207643777f, -0.362966359f, +0.313818246f, +0.237044826f, -0.154301196f,
    -0.473751187f, +0.531801283f, -0.15223451f, -0.216527045f, -0.249685228f, -0.0262909047f, -0.0422622673f, +0.269514769f,
    +0.331587434f, -0.176955089f, -0.12453454f, +0.15829201f, -0.0366412587f, +0.0455975607f, -0.0860534608f, -0.235555857f,
    +0.131010368f, +0.00969283096f, -0.0562759303f, -0.136480674f, +0.067542091f, +0.121623538f, +0.23922585f, +0.30229339f,
    +0.24523896f, -0.11263746f, -0.427877545f, -0.242462501f, -0.218991354f, +0.464615136f, +0.529959798f, +0.390284717f,
    -0.520115495f, +0.274917334f, -0.472326785f, -0.00135595945f, +0.0195912812f, -0.750025392f, -0.182437629f, +0.0504990816f,
    +0.101215929f, +0.270344108f, -0.0247637667f, +0.393406153f, +0.135290921f, -0.000122723024f, +0.200041741f, -0.358403325f,
    -0.159842268f, +0.0970154256f, -0.188379869f, -0.111177638f, +0.259368628f, +0.170966685f, +0.332950443f, +0.430114806f,
    +0.125861511f, +0.313819855f, +0.0299415346f, -0.050259579f,
};

static inline float
fq_dot24(const float *a, const float *b)
{
#ifdef FQ_NEON
    float32x4_t s0 = vmulq_f32(vld1q_f32(a),      vld1q_f32(b));
    float32x4_t s1 = vmulq_f32(vld1q_f32(a + 4),  vld1q_f32(b + 4));
    s0 = vfmaq_f32(s0, vld1q_f32(a + 8),  vld1q_f32(b + 8));
    s1 = vfmaq_f32(s1, vld1q_f32(a + 12), vld1q_f32(b + 12));
    s0 = vfmaq_f32(s0, vld1q_f32(a + 16), vld1q_f32(b + 16));
    s1 = vfmaq_f32(s1, vld1q_f32(a + 20), vld1q_f32(b + 20));
    return vaddvq_f32(vaddq_f32(s0, s1));
#else
    float   s = 0.0f;
    int     j;
    for (j = 0; j < 24; j++)
        s += a[j] * b[j];
    return s;
#endif
}

static inline float
fq_tanhf(float x)
{
    float const xc = x > 7.5f ? 7.5f : (x < -7.5f ? -7.5f : x);
    float const x2 = xc * xc;
    float const num = xc * (1.0f + x2 * (1.3725490e-1f + x2 * (3.9215686e-3f + x2 * (2.8729439e-5f + x2 * 2.9019637e-8f))));
    float const den = 1.0f + x2 * (4.7058824e-1f + x2 * (2.7450980e-2f + x2 * (4.0221217e-4f + x2 * 1.3058837e-6f)));
    float const y = num / den;
    return y > 1.0f ? 1.0f : (y < -1.0f ? -1.0f : y);
}

static inline float
fq_sigmoidf(float x)
{
    return 0.5f + 0.5f * fq_tanhf(0.5f * x);
}

static inline float
fq_db10(float db)
{
    /* Fast 10^(0.1 * db) = 2^(db * log2(10)/10); max rel err < 5e-7 */
    float const t = db * 0.33219280948873623f;
    float const tc = t > 120.0f ? 120.0f : (t < -120.0f ? -120.0f : t);
    int const ki = (int) floorf(tc + 0.5f);
    float const f = tc - (float) ki;
    float const p = 1.0f + f * (0.69314718f + f * (0.24022651f + f * (0.05550411f + f * (0.00961813f + f * 0.00133336f))));
    union { uint32_t u; float f; } sc;
    sc.u = (uint32_t) (ki + 127) << 23;
    return p * sc.f;
}

#ifdef FQ_NEON
static inline float32x4_t
fq_tanh4_neon(float32x4_t x)
{
    float32x4_t const xc = vminq_f32(vmaxq_f32(x, vdupq_n_f32(-7.5f)), vdupq_n_f32(7.5f));
    float32x4_t const x2 = vmulq_f32(xc, xc);
    float32x4_t num = vfmaq_f32(vdupq_n_f32(2.8729439e-5f), x2, vdupq_n_f32(2.9019637e-8f));
    float32x4_t den = vfmaq_f32(vdupq_n_f32(4.0221217e-4f), x2, vdupq_n_f32(1.3058837e-6f));
    num = vfmaq_f32(vdupq_n_f32(3.9215686e-3f), x2, num);
    den = vfmaq_f32(vdupq_n_f32(2.7450980e-2f), x2, den);
    num = vfmaq_f32(vdupq_n_f32(1.3725490e-1f), x2, num);
    den = vfmaq_f32(vdupq_n_f32(4.7058824e-1f), x2, den);
    num = vmulq_f32(xc, vfmaq_f32(vdupq_n_f32(1.0f), x2, num));
    den = vfmaq_f32(vdupq_n_f32(1.0f), x2, den);
#ifdef FQ_A64
    return vminq_f32(vmaxq_f32(vdivq_f32(num, den), vdupq_n_f32(-1.0f)), vdupq_n_f32(1.0f));
#else
    {
        float32x4_t inv = vrecpeq_f32(den);
        inv = vmulq_f32(vrecpsq_f32(den, inv), inv);
        inv = vmulq_f32(vrecpsq_f32(den, inv), inv);
        return vminq_f32(vmaxq_f32(vmulq_f32(num, inv), vdupq_n_f32(-1.0f)), vdupq_n_f32(1.0f));
    }
#endif
}

static inline float32x4_t
fq_hsum4_neon(float32x4_t s0, float32x4_t s1, float32x4_t s2, float32x4_t s3)
{
#ifdef FQ_A64
    float32x4_t const p01 = vpaddq_f32(s0, s1);
    float32x4_t const p23 = vpaddq_f32(s2, s3);
    return vpaddq_f32(p01, p23);
#else
    float tmp[4];
    tmp[0] = vaddvq_f32(s0); tmp[1] = vaddvq_f32(s1);
    tmp[2] = vaddvq_f32(s2); tmp[3] = vaddvq_f32(s3);
    return vld1q_f32(tmp);
#endif
}

/* 4-row-at-a-time NEON GEMV + bias + optional residual + tanh (M%4==0, K%4==0) */
static inline void
fq_gemv_tanh_neon(const float * restrict W, const float * restrict bias,
                  const float * restrict x, const float * restrict res,
                  float * restrict y, int M, int K)
{
    int i, k;
    for (i = 0; i < M; i += 4) {
        const float *w0 = W + (i + 0) * K;
        const float *w1 = W + (i + 1) * K;
        const float *w2 = W + (i + 2) * K;
        const float *w3 = W + (i + 3) * K;
        float32x4_t s0 = vdupq_n_f32(0.0f), s1 = s0, s2 = s0, s3 = s0;
        float32x4_t sum;
        for (k = 0; k < K; k += 4) {
            float32x4_t const vx = vld1q_f32(x + k);
            s0 = vfmaq_f32(s0, vld1q_f32(w0 + k), vx);
            s1 = vfmaq_f32(s1, vld1q_f32(w1 + k), vx);
            s2 = vfmaq_f32(s2, vld1q_f32(w2 + k), vx);
            s3 = vfmaq_f32(s3, vld1q_f32(w3 + k), vx);
        }
        sum = vaddq_f32(fq_hsum4_neon(s0, s1, s2, s3), vld1q_f32(bias + i));
        if (res)
            sum = vaddq_f32(sum, vld1q_f32(res + i));
        vst1q_f32(y + i, fq_tanh4_neon(sum));
    }
}

/* 4-head x 16-dim dot product in one vector */
static inline float32x4_t
fq_dot4x16_neon(const float *w0, const float *w1, const float *w2, const float *w3, const float *x)
{
    float32x4_t const x0 = vld1q_f32(x);
    float32x4_t const x1 = vld1q_f32(x + 4);
    float32x4_t const x2 = vld1q_f32(x + 8);
    float32x4_t const x3 = vld1q_f32(x + 12);
    float32x4_t s0 = vfmaq_f32(vfmaq_f32(vfmaq_f32(vmulq_f32(vld1q_f32(w0), x0), vld1q_f32(w0 + 4), x1), vld1q_f32(w0 + 8), x2), vld1q_f32(w0 + 12), x3);
    float32x4_t s1 = vfmaq_f32(vfmaq_f32(vfmaq_f32(vmulq_f32(vld1q_f32(w1), x0), vld1q_f32(w1 + 4), x1), vld1q_f32(w1 + 8), x2), vld1q_f32(w1 + 12), x3);
    float32x4_t s2 = vfmaq_f32(vfmaq_f32(vfmaq_f32(vmulq_f32(vld1q_f32(w2), x0), vld1q_f32(w2 + 4), x1), vld1q_f32(w2 + 8), x2), vld1q_f32(w2 + 12), x3);
    float32x4_t s3 = vfmaq_f32(vfmaq_f32(vfmaq_f32(vmulq_f32(vld1q_f32(w3), x0), vld1q_f32(w3 + 4), x1), vld1q_f32(w3 + 8), x2), vld1q_f32(w3 + 12), x3);
    return fq_hsum4_neon(s0, s1, s2, s3);
}
#endif

static void
fq_nn_eval(const float g_in[14], const float x_band[22][16], int nb, float stereo_t_env, float sc, float mus_sc,
           const float u_ctx[8], const float zb[22],
           const float w3_ctx[12], const float x_w3[22][4], float w3_sc,
           float *dw_db_out, float *dm_db_out, float *dk_db_out, float *dfr_db_out,
           float *dsd_db_out, float *dp_lo_out, float *dp_hi_out,
           fq_mus_out *mo_out, fq_univ_out *uo_out, fq_w3_out *w3_out)
{
    const float *p = fq_nn_w;
    const float *Wg1  = p; p += 224;  /* 16 x 14 */
    const float *bg1  = p; p += 16;
    const float *Wg2  = p; p += 128;  /* 8 x 16 */
    const float *bg2  = p; p += 8;
    const float *Wbin = p; p += 576;  /* 24 x 24 */
    const float *bbin = p; p += 24;
    const float *Wdw1 = p; p += 72;   /* 24 x 3 (d=1) */
    const float *Wpw1 = p; p += 576;  /* 24 x 24 */
    const float *bpw1 = p; p += 24;
    const float *Wdw2 = p; p += 72;   /* 24 x 3 (d=2) */
    const float *Wse1 = p; p += 192;  /* 8 x 24 */
    const float *bse1 = p; p += 8;
    const float *Wse2 = p; p += 192;  /* 24 x 8 */
    const float *bse2 = p; p += 24;
    const float *Wpw2 = p; p += 576;  /* 24 x 24 */
    const float *bpw2 = p; p += 24;
    const float *Wout = p; p += 72;   /* 3 x 24 */
    const float *bout = p; p += 3;
    const float *Wfr  = p; p += 8;
    float const  bfr  = *p++;
    const float *Wpp  = p; p += 16;   /* 2 x 8 */
    const float *bpp  = p; p += 2;
    const float *Wsd  = p; p += 13;   /* ctx[8], zn, stereo_t_env, s2m, ath_m, side_fut */
    float const  bsd  = *p++;

    float   hg[16], ctx[8];
    float   h0[22][24], h1[22][24], h2[22][24];
    float   se_mean[24], se_h[8], se_g[24];
    int     i, j, b;
    int const nbc = Min(nb, 22);
    float const inv_nb = 1.0f / (float) Max(nbc, 1);

    /* Global encoder: 14 -> 16 -> 8 */
    for (i = 0; i < 16; i++) {
        float   s = bg1[i];
        const float *row = Wg1 + i * 14;
        for (j = 0; j < 14; j++) s += row[j] * g_in[j];
        hg[i] = fq_tanhf(s);
    }
#ifdef FQ_NEON
    fq_gemv_tanh_neon(Wg2, bg2, hg, NULL, ctx, 8, 16);
#else
    for (i = 0; i < 8; i++) {
        float   s = bg2[i];
        const float *row = Wg2 + i * 16;
        for (j = 0; j < 16; j++) s += row[j] * hg[j];
        ctx[i] = fq_tanhf(s);
    }
#endif
    {
        float   s = bfr;
        for (j = 0; j < 8; j++) s += Wfr[j] * ctx[j];
        *dfr_db_out = 4.0f * sc * fq_tanhf(s);
    }
    if (dp_lo_out && dp_hi_out) {
        float   s0 = bpp[0], s1 = bpp[1];
        for (j = 0; j < 8; j++) { s0 += Wpp[j] * ctx[j]; s1 += Wpp[8 + j] * ctx[j]; }
        *dp_lo_out = 0.15f * sc * fq_tanhf(s0);
        *dp_hi_out = 0.20f * sc * fq_tanhf(s1);
    }

    /* Per-band input projection: 24 -> 24 */
    for (b = 0; b < nbc; b++) {
        float   xin[24];
        memcpy(xin, x_band[b], 16 * sizeof(float));
        memcpy(xin + 16, ctx, 8 * sizeof(float));
#ifdef FQ_NEON
        fq_gemv_tanh_neon(Wbin, bbin, xin, NULL, h0[b], 24, 24);
#else
        for (i = 0; i < 24; i++)
            h0[b][i] = fq_tanhf(bbin[i] + fq_dot24(Wbin + i * 24, xin));
#endif
    }

    /* Block 1: depthwise k=3 (d=1) + pointwise 24->24 + residual */
    {
        float   k1_0[24], k1_1[24], k1_2[24];
        for (i = 0; i < 24; i++) {
            k1_0[i] = Wdw1[i * 3 + 0];
            k1_1[i] = Wdw1[i * 3 + 1] + 1.0f;
            k1_2[i] = Wdw1[i * 3 + 2];
        }
        for (b = 0; b < nbc; b++) {
            int const bm = (b > 0) ? (b - 1) : 0;
            int const bp = (b + 1 < nbc) ? (b + 1) : (nbc - 1);
            float   dw[24];
#ifdef FQ_NEON
            for (i = 0; i < 24; i += 4) {
                float32x4_t v = vmulq_f32(vld1q_f32(k1_1 + i), vld1q_f32(h0[b] + i));
                v = vfmaq_f32(v, vld1q_f32(k1_0 + i), vld1q_f32(h0[bm] + i));
                v = vfmaq_f32(v, vld1q_f32(k1_2 + i), vld1q_f32(h0[bp] + i));
                vst1q_f32(dw + i, fq_tanh4_neon(v));
            }
            fq_gemv_tanh_neon(Wpw1, bpw1, dw, h0[b], h1[b], 24, 24);
#else
            for (i = 0; i < 24; i++)
                dw[i] = fq_tanhf(k1_0[i] * h0[bm][i] + k1_1[i] * h0[b][i] + k1_2[i] * h0[bp][i]);
            for (i = 0; i < 24; i++)
                h1[b][i] = fq_tanhf(h0[b][i] + bpw1[i] + fq_dot24(Wpw1 + i * 24, dw));
#endif
        }
    }

    /* Block 2: dilated depthwise k=3 (d=2) + SE global Bark attention + pointwise 24->24 + residual */
    memset(se_mean, 0, sizeof(se_mean));
    {
        float   k2_0[24], k2_1[24], k2_2[24];
        for (i = 0; i < 24; i++) {
            k2_0[i] = Wdw2[i * 3 + 0];
            k2_1[i] = Wdw2[i * 3 + 1] + 1.0f;
            k2_2[i] = Wdw2[i * 3 + 2];
        }
        for (b = 0; b < nbc; b++) {
            int const bm = (b >= 2) ? (b - 2) : 0;
            int const bp = (b + 2 < nbc) ? (b + 2) : (nbc - 1);
#ifdef FQ_NEON
            for (i = 0; i < 24; i += 4) {
                float32x4_t v = vmulq_f32(vld1q_f32(k2_1 + i), vld1q_f32(h1[b] + i));
                v = vfmaq_f32(v, vld1q_f32(k2_0 + i), vld1q_f32(h1[bm] + i));
                v = vfmaq_f32(v, vld1q_f32(k2_2 + i), vld1q_f32(h1[bp] + i));
                v = fq_tanh4_neon(v);
                vst1q_f32(h2[b] + i, v);
                vst1q_f32(se_mean + i, vaddq_f32(vld1q_f32(se_mean + i), v));
            }
#else
            for (i = 0; i < 24; i++) {
                float const v = fq_tanhf(k2_0[i] * h1[bm][i] + k2_1[i] * h1[b][i] + k2_2[i] * h1[bp][i]);
                h2[b][i] = v;
                se_mean[i] += v;
            }
#endif
        }
    }
    for (i = 0; i < 24; i++) se_mean[i] *= inv_nb;
#ifdef FQ_NEON
    fq_gemv_tanh_neon(Wse1, bse1, se_mean, NULL, se_h, 8, 24);
    {
        float32x4_t const vhalf = vdupq_n_f32(0.5f);
        float32x4_t const h0v = vld1q_f32(se_h), h1v = vld1q_f32(se_h + 4);
        for (i = 0; i < 24; i += 4) {
            float32x4_t s0 = vfmaq_f32(vmulq_f32(vld1q_f32(Wse2 + (i + 0) * 8), h0v), vld1q_f32(Wse2 + (i + 0) * 8 + 4), h1v);
            float32x4_t s1 = vfmaq_f32(vmulq_f32(vld1q_f32(Wse2 + (i + 1) * 8), h0v), vld1q_f32(Wse2 + (i + 1) * 8 + 4), h1v);
            float32x4_t s2 = vfmaq_f32(vmulq_f32(vld1q_f32(Wse2 + (i + 2) * 8), h0v), vld1q_f32(Wse2 + (i + 2) * 8 + 4), h1v);
            float32x4_t s3 = vfmaq_f32(vmulq_f32(vld1q_f32(Wse2 + (i + 3) * 8), h0v), vld1q_f32(Wse2 + (i + 3) * 8 + 4), h1v);
            float32x4_t sum = vaddq_f32(fq_hsum4_neon(s0, s1, s2, s3), vld1q_f32(bse2 + i));
            vst1q_f32(se_g + i, vfmaq_f32(vhalf, vhalf, fq_tanh4_neon(vmulq_f32(vhalf, sum))));
        }
    }
#else
    for (i = 0; i < 8; i++)
        se_h[i] = fq_tanhf(bse1[i] + fq_dot24(Wse1 + i * 24, se_mean));
    for (i = 0; i < 24; i++) {
        float   s = bse2[i];
        const float *row = Wse2 + i * 8;
        for (j = 0; j < 8; j++) s += row[j] * se_h[j];
        se_g[i] = fq_sigmoidf(s);
    }
#endif
    {
        float   out_all[22][40];
        float   sd_ctx_dot = bsd + Wsd[9] * stereo_t_env;
        for (j = 0; j < 8; j++) sd_ctx_dot += Wsd[j] * ctx[j];
        for (b = 0; b < nbc; b++) {
            float   gated[24];
#ifdef FQ_NEON
            for (i = 0; i < 24; i += 4)
                vst1q_f32(gated + i, vmulq_f32(vld1q_f32(h2[b] + i), vld1q_f32(se_g + i)));
            fq_gemv_tanh_neon(Wpw2, bpw2, gated, h1[b], out_all[b], 24, 24);
#else
            for (i = 0; i < 24; i++) gated[i] = h2[b][i] * se_g[i];
            for (i = 0; i < 24; i++)
                out_all[b][i] = fq_tanhf(h1[b][i] + bpw2[i] + fq_dot24(Wpw2 + i * 24, gated));
#endif
            memcpy(out_all[b] + 24, x_band[b], 16 * sizeof(float));
#ifdef FQ_NEON
            {
                float   ot[4];
                float32x4_t vo;
                ot[0] = bout[0] + fq_dot24(Wout,      out_all[b]);
                ot[1] = bout[1] + fq_dot24(Wout + 24, out_all[b]);
                ot[2] = bout[2] + fq_dot24(Wout + 48, out_all[b]);
                ot[3] = dsd_db_out ? (sd_ctx_dot + Wsd[8] * x_band[b][0] + Wsd[10] * x_band[b][9]
                                    + Wsd[11] * x_band[b][8] + Wsd[12] * x_band[b][15]) : 0.0f;
                vo = fq_tanh4_neon(vld1q_f32(ot));
                vst1q_f32(ot, vo);
                dw_db_out[b] = 6.0f * sc * ot[0];
                dm_db_out[b] = 4.0f * sc * ot[1];
                dk_db_out[b] = 5.0f * sc * ot[2];
                if (dsd_db_out) dsd_db_out[b] = 10.0f * sc * ot[3];
            }
#else
            dw_db_out[b] = 6.0f * sc * fq_tanhf(bout[0] + fq_dot24(Wout,      out_all[b]));
            dm_db_out[b] = 4.0f * sc * fq_tanhf(bout[1] + fq_dot24(Wout + 24, out_all[b]));
            dk_db_out[b] = 5.0f * sc * fq_tanhf(bout[2] + fq_dot24(Wout + 48, out_all[b]));
            if (dsd_db_out) {
                float   ss = sd_ctx_dot + Wsd[8] * x_band[b][0]
                           + Wsd[10] * x_band[b][9] + Wsd[11] * x_band[b][8] + Wsd[12] * x_band[b][15];
                dsd_db_out[b] = 10.0f * sc * fq_tanhf(ss);
            }
#endif
        }
        /* Zero-interference stereo-music residual specialist (gated by stereo_t_env * mus_sc) */
        if (mo_out) {
            memset(mo_out, 0, sizeof(*mo_out));
            if (mus_sc > 0.0f && stereo_t_env > 0.001f && sc > 0.0f) {
                const float *q = fq_nn_mus_w;
                const float *Wmh   = q; q += 640;
                const float *bmh   = q; q += 16;
                const float *Wdwm  = q; q += 48;
                const float *Wdw   = q; q += 16; const float *bdw   = q; q += 22;
                const float *Wdm   = q; q += 16; const float *bdm   = q; q += 22;
                const float *Wdk   = q; q += 16; const float *bdk   = q; q += 22;
                const float *Wplo  = q; q += 16; const float *bplo  = q; q += 22;
                const float *Wphi  = q; q += 16; const float *bphi  = q; q += 22;
                const float *Wsdm  = q; q += 16; const float *bsdm  = q; q += 22;
                const float *Wsphi = q; q += 16; const float *bsphi = q; q += 22;
                const float *Wenv  = q; q += 16; const float *benv  = q; q += 8;
                const float *Wfr   = q; q += 8;  float const bfr_m = *q++;
                const float *Wmb   = q; q += 8;  float const bmb_m = *q++;
                const float *Whc   = q; q += 8;  float const bhc_m = *q++;
                float const ste = stereo_t_env * sc * mus_sc;
                float   mh[22][16];
                float   km0[16], km1[16], km2[16];
                for (i = 0; i < 16; i++) {
                    km0[i] = Wdwm[i * 3 + 0];
                    km1[i] = Wdwm[i * 3 + 1] + 1.0f;
                    km2[i] = Wdwm[i * 3 + 2];
                }
                for (b = 0; b < nbc; b++) {
#ifdef FQ_NEON
                    fq_gemv_tanh_neon(Wmh, bmh, out_all[b], NULL, mh[b], 16, 40);
#else
                    for (i = 0; i < 16; i++)
                        mh[b][i] = fq_tanhf(bmh[i] + fq_dot40(Wmh + i * 40, out_all[b]));
#endif
                }
                for (b = 0; b < nbc; b++) {
                    int const bm = (b > 0) ? (b - 1) : 0;
                    int const bp = (b + 1 < nbc) ? (b + 1) : (nbc - 1);
                    float   mc[16];
#ifdef FQ_NEON
                    for (i = 0; i < 16; i += 4) {
                        float32x4_t v = vmulq_f32(vld1q_f32(km1 + i), vld1q_f32(mh[b] + i));
                        v = vfmaq_f32(v, vld1q_f32(km0 + i), vld1q_f32(mh[bm] + i));
                        v = vfmaq_f32(v, vld1q_f32(km2 + i), vld1q_f32(mh[bp] + i));
                        vst1q_f32(mc + i, fq_tanh4_neon(v));
                    }
                    {
                        float   t4[4], t4b[4];
                        float32x4_t b0 = { bdw[b], bdm[b], bdk[b], bplo[b] };
                        float32x4_t b1 = { bphi[b], bsdm[b], bsphi[b], (b >= 14 && b < 22) ? benv[b - 14] : 0.0f };
                        float32x4_t v0 = fq_tanh4_neon(vaddq_f32(b0, fq_dot4x16_neon(Wdw, Wdm, Wdk, Wplo, mc)));
                        float32x4_t raw1 = vaddq_f32(b1, fq_dot4x16_neon(Wphi, Wsdm, Wsphi, Wenv, mc));
                        float32x4_t v1 = fq_tanh4_neon(raw1);
                        vst1q_f32(t4, v0);
                        vst1q_f32(t4b, v1);
                        mo_out->dw[b]    = 9.0f  * ste * t4[0];
                        mo_out->dm[b]    = 5.5f  * ste * t4[1];
                        mo_out->dk[b]    = 5.5f  * ste * t4[2];
                        mo_out->dplo[b]  = 0.75f * ste * t4[3];
                        mo_out->dphi[b]  = 0.85f * ste * t4b[0];
                        mo_out->dsd[b]   = 6.5f  * ste * t4b[1];
                        mo_out->dsphi[b] = 0.65f * ste * t4b[2];
                        if (b >= 14 && b < 22) {
                            float const diff_w = Min(Max(1.0f - x_band[b][5], 0.0f), 1.0f);
                            mo_out->env[b] = 0.82f * ste * diff_w * fq_sigmoidf(vgetq_lane_f32(raw1, 3));
                        }
                    }
#else
                    for (i = 0; i < 16; i++)
                        mc[i] = fq_tanhf(km0[i] * mh[bm][i] + km1[i] * mh[b][i] + km2[i] * mh[bp][i]);
                    mo_out->dw[b]    = 9.0f  * ste * fq_tanhf(bdw[b]   + fq_dot16(Wdw,   mc));
                    mo_out->dm[b]    = 5.5f  * ste * fq_tanhf(bdm[b]   + fq_dot16(Wdm,   mc));
                    mo_out->dk[b]    = 5.5f  * ste * fq_tanhf(bdk[b]   + fq_dot16(Wdk,   mc));
                    mo_out->dplo[b]  = 0.75f * ste * fq_tanhf(bplo[b]  + fq_dot16(Wplo,  mc));
                    mo_out->dphi[b]  = 0.85f * ste * fq_tanhf(bphi[b]  + fq_dot16(Wphi,  mc));
                    mo_out->dsd[b]   = 6.5f  * ste * fq_tanhf(bsdm[b]  + fq_dot16(Wsdm,  mc));
                    mo_out->dsphi[b] = 0.65f * ste * fq_tanhf(bsphi[b] + fq_dot16(Wsphi, mc));
                    if (b >= 14 && b < 22) {
                        float const diff_w = Min(Max(1.0f - x_band[b][5], 0.0f), 1.0f);
                        mo_out->env[b] = 0.82f * ste * diff_w * fq_sigmoidf(benv[b - 14] + fq_dot16(Wenv, mc));
                    }
#endif
                }
                {
                    float sfr = bfr_m, smb = bmb_m, shc = bhc_m;
                    for (j = 0; j < 8; j++) {
                        sfr += Wfr[j] * ctx[j];
                        smb += Wmb[j] * ctx[j];
                        shc += Whc[j] * ctx[j];
                    }
                    mo_out->dfr      = 4.0f  * ste * fq_tanhf(sfr);
                    mo_out->dmb      = 0.40f * ste * fq_tanhf(smb);
                    mo_out->dhcap_db = 6.0f  * ste * fq_tanhf(shc);
                }
            }
        }
        /* Universal multi-producer residual perceptual model (1210 read-only floats) */
        if (uo_out) {
            memset(uo_out, 0, sizeof(*uo_out));
            if (u_ctx && zb && sc > 0.0f) {
                const float *q = fq_nn_u_w;
                const float *Wuh   = q; q += 768; /* 16 x 48 */
                const float *buh   = q; q += 16;
                const float *Wdwu  = q; q += 80;  /* 16 x 5 (bm2, bm, b, bp, bp2) */
                const float *Wdw   = q; q += 16; const float *bdw   = q; q += 22;
                const float *Wdm   = q; q += 16; const float *bdm   = q; q += 22;
                const float *Wdk   = q; q += 16; const float *bdk   = q; q += 22;
                const float *Wplo  = q; q += 16; const float *bplo  = q; q += 22;
                const float *Wphi  = q; q += 16; const float *bphi  = q; q += 22;
                const float *Wenv  = q; q += 16; const float *benv  = q; q += 8;
                const float *Wsd   = q; q += 16; const float *bsd_u = q; q += 22;
                const float *Wsphi = q; q += 16; const float *bsphi = q; q += 22;
                const float *Wfr   = q; q += 16; float const bfr_u = *q++;
                const float *Wmb   = q; q += 16; float const bmb_u = *q++;
                const float *Whc   = q; q += 16; float const bhc_u = *q++;
                float const hp_air_gate   = Max(0.0f, fq_tanhf(q[0]));
                float const hp_air_target = Min(Max(0.75f + 0.25f * fq_tanhf(q[1]), 0.45f), 0.95f);
                float const hp_air_thr    = Min(Max(0.26f + 0.14f * fq_tanhf(q[2]), 0.12f), 0.42f);
                float const hp_hf_cont    = 2.0f * fq_tanhf(q[3]);
                float const hp_hfr_sub    = 2.5f * fq_tanhf(q[4]);
                float   uh[22][16];
                float   in_u[48];
                float   g_u[16];
                float   ku0[16], ku1[16], ku2[16], ku3[16], ku4[16];
                for (i = 0; i < 16; i++) {
                    ku0[i] = Wdwu[i * 5 + 0];
                    ku1[i] = Wdwu[i * 5 + 1];
                    ku2[i] = Wdwu[i * 5 + 2] + 1.0f;
                    ku3[i] = Wdwu[i * 5 + 3];
                    ku4[i] = Wdwu[i * 5 + 4];
                }
                memcpy(in_u + 40, u_ctx, 8 * sizeof(float));
                for (b = 0; b < nbc; b++) {
                    memcpy(in_u, out_all[b], 40 * sizeof(float));
#ifdef FQ_NEON
                    fq_gemv_tanh_neon(Wuh, buh, in_u, NULL, uh[b], 16, 48);
#else
                    for (i = 0; i < 16; i++)
                        uh[b][i] = fq_tanhf(buh[i] + fq_dot48(Wuh + i * 48, in_u));
#endif
                }
                for (b = 0; b < nbc; b++) {
                    int const bm2 = (b >= 2) ? (b - 2) : 0;
                    int const bm  = (b > 0) ? (b - 1) : 0;
                    int const bp  = (b + 1 < nbc) ? (b + 1) : (nbc - 1);
                    int const bp2 = (b + 2 < nbc) ? (b + 2) : (nbc - 1);
                    float   uc[16];
#ifdef FQ_NEON
                    for (i = 0; i < 16; i += 4) {
                        float32x4_t v = vmulq_f32(vld1q_f32(ku2 + i), vld1q_f32(uh[b] + i));
                        v = vfmaq_f32(v, vld1q_f32(ku0 + i), vld1q_f32(uh[bm2] + i));
                        v = vfmaq_f32(v, vld1q_f32(ku1 + i), vld1q_f32(uh[bm] + i));
                        v = vfmaq_f32(v, vld1q_f32(ku3 + i), vld1q_f32(uh[bp] + i));
                        v = vfmaq_f32(v, vld1q_f32(ku4 + i), vld1q_f32(uh[bp2] + i));
                        vst1q_f32(uc + i, fq_tanh4_neon(v));
                    }
                    {
                        float   t4[4], t4b[4];
                        float32x4_t b0 = { bdw[b], bdm[b], bdk[b], bplo[b] };
                        float32x4_t v0 = fq_tanh4_neon(vaddq_f32(b0, fq_dot4x16_neon(Wdw, Wdm, Wdk, Wplo, uc)));
                        vst1q_f32(t4, v0);
                        uo_out->dw[b]   = 6.0f  * sc * t4[0];
                        uo_out->dm[b]   = 4.5f  * sc * t4[1];
                        uo_out->dk[b]   = 4.5f  * sc * t4[2];
                        uo_out->dplo[b] = 0.65f * sc * t4[3];
                        if (stereo_t_env > 0.001f) {
                            float const ste_u = stereo_t_env * sc;
                            float32x4_t b1 = { bphi[b], bsd_u[b], bsphi[b], (b >= 14 && b < 22) ? benv[b - 14] : 0.0f };
                            float32x4_t raw1 = vaddq_f32(b1, fq_dot4x16_neon(Wphi, Wsd, Wsphi, Wenv, uc));
                            vst1q_f32(t4b, fq_tanh4_neon(raw1));
                            uo_out->dphi[b]  = 0.65f * sc * t4b[0];
                            uo_out->dsd[b]   = 5.0f  * ste_u * t4b[1];
                            uo_out->dsphi[b] = 0.50f * ste_u * t4b[2];
                            if (hp_air_gate > 0.001f && b >= 14 && b < 22 && zb[b] >= 20.3f) {
                                float const diff_w = Min(Max(1.0f - x_band[b][5], 0.0f), 1.0f);
                                uo_out->env[b] = 0.65f * sc * hp_air_gate * diff_w * fq_sigmoidf(vgetq_lane_f32(raw1, 3));
                            }
                        }
                        else {
                            uo_out->dphi[b] = 0.65f * sc * fq_tanhf(bphi[b] + fq_dot16(Wphi, uc));
                            if (hp_air_gate > 0.001f && b >= 14 && b < 22 && zb[b] >= 20.3f) {
                                float const diff_w = Min(Max(1.0f - x_band[b][5], 0.0f), 1.0f);
                                uo_out->env[b] = 0.65f * sc * hp_air_gate * diff_w * fq_sigmoidf(benv[b - 14] + fq_dot16(Wenv, uc));
                            }
                        }
                    }
#else
                    for (i = 0; i < 16; i++)
                        uc[i] = fq_tanhf(ku0[i] * uh[bm2][i] + ku1[i] * uh[bm][i]
                                       + ku2[i] * uh[b][i] + ku3[i] * uh[bp][i] + ku4[i] * uh[bp2][i]);
                    uo_out->dw[b]    = 6.0f  * sc * fq_tanhf(bdw[b]   + fq_dot16(Wdw,   uc));
                    uo_out->dm[b]    = 4.5f  * sc * fq_tanhf(bdm[b]   + fq_dot16(Wdm,   uc));
                    uo_out->dk[b]    = 4.5f  * sc * fq_tanhf(bdk[b]   + fq_dot16(Wdk,   uc));
                    uo_out->dplo[b]  = 0.65f * sc * fq_tanhf(bplo[b]  + fq_dot16(Wplo,  uc));
                    uo_out->dphi[b]  = 0.65f * sc * fq_tanhf(bphi[b]  + fq_dot16(Wphi,  uc));
                    if (stereo_t_env > 0.001f) {
                        float const ste_u = stereo_t_env * sc;
                        uo_out->dsd[b]   = 5.0f  * ste_u * fq_tanhf(bsd_u[b] + fq_dot16(Wsd,   uc));
                        uo_out->dsphi[b] = 0.50f * ste_u * fq_tanhf(bsphi[b] + fq_dot16(Wsphi, uc));
                    }
                    if (hp_air_gate > 0.001f && b >= 14 && b < 22 && zb[b] >= 20.3f) {
                        float const diff_w = Min(Max(1.0f - x_band[b][5], 0.0f), 1.0f);
                        uo_out->env[b] = 0.65f * sc * hp_air_gate * diff_w * fq_sigmoidf(benv[b - 14] + fq_dot16(Wenv, uc));
                    }
#endif
                }
                memcpy(g_u, ctx, 8 * sizeof(float));
                memcpy(g_u + 8, u_ctx, 8 * sizeof(float));
                uo_out->dfr      = 4.0f  * sc * fq_tanhf(bfr_u + fq_dot16(Wfr, g_u));
                uo_out->dmb      = 0.50f * sc * Max(0.0f, fq_tanhf(bmb_u + fq_dot16(Wmb, g_u)));
                uo_out->dhcap_db = 5.0f  * sc * fq_tanhf(bhc_u + fq_dot16(Whc, g_u));
                uo_out->air_target = hp_air_target;
                uo_out->air_thr    = hp_air_thr;
                uo_out->hf_cont    = hp_hf_cont * sc;
                uo_out->hfr_sub    = hp_hfr_sub * sc;
                uo_out->active     = 1;
            }
        }
        /* Wave 3 Co-Trained Residual Perceptual, Side-Channel & 48-Frame Reservoir Controller (1851 floats) */
        if (w3_out) {
            memset(w3_out, 0, sizeof(*w3_out));
            w3_out->dmus_mul = 1.0f;
            if (fq_w3_w_loaded == 2 && w3_ctx && x_w3 && zb && w3_sc > 0.0f) {
                const float *q = fq_w3_w;
                const float *Wh     = q; q += 1024; /* 16 x 64 */
                const float *bh     = q; q += 16;
                const float *Wdw    = q; q += 80;   /* 16 x 5 */
                const float *Wdw_m  = q; q += 16; const float *bdw_m  = q; q += 22;
                const float *Wdm_m  = q; q += 16; const float *bdm_m  = q; q += 22;
                const float *Wdk_m  = q; q += 16; const float *bdk_m  = q; q += 22;
                const float *Wplo   = q; q += 16; const float *bplo   = q; q += 22;
                const float *Wphi   = q; q += 16; const float *bphi   = q; q += 22;
                const float *Wsd_w  = q; q += 16; const float *bsd_w  = q; q += 22;
                const float *Wsd_m  = q; q += 16; const float *bsd_m  = q; q += 22;
                const float *Wsd_k  = q; q += 16; const float *bsd_k  = q; q += 22;
                const float *Wsd_f  = q; q += 16; const float *bsd_f  = q; q += 22;
                const float *Wenv   = q; q += 16; const float *benv   = q; q += 8;
                const float *Wgr    = q; q += 288;  /* 8 x 36 */
                const float *bgr    = q; q += 8;
                const float *Wfr_r  = q; q += 8; float const bfr_r  = *q++;
                const float *Wfr_s  = q; q += 8; float const bfr_s  = *q++;
                const float *Wmus_m = q; q += 8; float const bmus_m = *q++;
                const float *Wmb    = q; q += 8; float const bmb    = *q++;
                const float *Whc    = q; q += 8; float const bhc    = *q++;
                const float *Wairt  = q; q += 8; float const bairt  = *q++;
                const float *Wairh  = q; q += 8; float const bairh  = *q++;
                float const hp_hfr_sub = 2.5f * fq_tanhf(q[0]);
                float const hp_hf_cont = 2.0f * fq_tanhf(q[1]);
                float const hp_lr_air  = 0.35f * fq_tanhf(q[2]);
                float const hp_lr_hfr  = 3.0f * fq_tanhf(q[5]);
                float   uh[22][16];
                float   in_w[64];
                float   uc_mean[16];
                float   g_resv[36];
                float   gr_h[8];
                float   kw0[16], kw1[16], kw2[16], kw3[16], kw4[16];
                int const is_lr_f = (w3_ctx[8] > 0.5f) ? 1 : 0;
                float const inv_nbc = (nbc > 0) ? (1.0f / (float) nbc) : 0.0f;
                memset(uc_mean, 0, sizeof(uc_mean));
                for (i = 0; i < 16; i++) {
                    kw0[i] = Wdw[i * 5 + 0];
                    kw1[i] = Wdw[i * 5 + 1];
                    kw2[i] = Wdw[i * 5 + 2] + 1.0f;
                    kw3[i] = Wdw[i * 5 + 3];
                    kw4[i] = Wdw[i * 5 + 4];
                }
                memcpy(in_w + 40, w3_ctx, 12 * sizeof(float));
                memcpy(in_w + 56, ctx, 8 * sizeof(float));
                for (b = 0; b < nbc; b++) {
                    memcpy(in_w, out_all[b], 40 * sizeof(float));
                    memcpy(in_w + 52, x_w3[b], 4 * sizeof(float));
#ifdef FQ_NEON
                    fq_gemv_tanh_neon(Wh, bh, in_w, NULL, uh[b], 16, 64);
#else
                    for (i = 0; i < 16; i++)
                        uh[b][i] = fq_tanhf(bh[i] + fq_dot64(Wh + i * 64, in_w));
#endif
                }
                for (b = 0; b < nbc; b++) {
                    int const bm2 = (b >= 2) ? (b - 2) : 0;
                    int const bm  = (b > 0) ? (b - 1) : 0;
                    int const bp  = (b + 1 < nbc) ? (b + 1) : (nbc - 1);
                    int const bp2 = (b + 2 < nbc) ? (b + 2) : (nbc - 1);
                    float   uc[16];
#ifdef FQ_NEON
                    for (i = 0; i < 16; i += 4) {
                        float32x4_t v = vmulq_f32(vld1q_f32(kw2 + i), vld1q_f32(uh[b] + i));
                        v = vfmaq_f32(v, vld1q_f32(kw0 + i), vld1q_f32(uh[bm2] + i));
                        v = vfmaq_f32(v, vld1q_f32(kw1 + i), vld1q_f32(uh[bm] + i));
                        v = vfmaq_f32(v, vld1q_f32(kw3 + i), vld1q_f32(uh[bp] + i));
                        v = vfmaq_f32(v, vld1q_f32(kw4 + i), vld1q_f32(uh[bp2] + i));
                        v = fq_tanh4_neon(v);
                        vst1q_f32(uc + i, v);
                        vst1q_f32(uc_mean + i, vaddq_f32(vld1q_f32(uc_mean + i), v));
                    }
                    {
                        float   t4[4];
                        float32x4_t b0 = { bdw_m[b], bdm_m[b], bdk_m[b], bplo[b] };
                        vst1q_f32(t4, fq_tanh4_neon(vaddq_f32(b0, fq_dot4x16_neon(Wdw_m, Wdm_m, Wdk_m, Wplo, uc))));
                        w3_out->dw[b]   = 6.0f  * w3_sc * t4[0];
                        w3_out->dm[b]   = 4.5f  * w3_sc * t4[1];
                        w3_out->dk[b]   = 4.5f  * w3_sc * t4[2];
                        w3_out->dplo[b] = 0.65f * w3_sc * t4[3];
                        w3_out->dphi[b] = 0.65f * w3_sc * fq_tanhf(bphi[b] + fq_dot16(Wphi, uc));
                        if (stereo_t_env > 0.001f && !is_lr_f) {
                            float const ste_w = stereo_t_env * w3_sc;
                            float   ts[4];
                            float32x4_t bs = { bsd_w[b], bsd_m[b], bsd_k[b], bsd_f[b] };
                            vst1q_f32(ts, fq_tanh4_neon(vaddq_f32(bs, fq_dot4x16_neon(Wsd_w, Wsd_m, Wsd_k, Wsd_f, uc))));
                            w3_out->dw_side[b] = 6.0f * ste_w * ts[0];
                            w3_out->dm_side[b] = 5.0f * ste_w * ts[1];
                            w3_out->dk_side[b] = 4.5f * ste_w * ts[2];
                            w3_out->dsd[b]     = 5.0f * ste_w * ts[3];
                        }
                        if (b >= 14 && b < 22 && zb[b] >= 20.0f) {
                            float const diff_w = Min(Max(1.0f - x_band[b][5], 0.0f), 1.0f);
                            w3_out->denv[b] = 0.50f * w3_sc * diff_w * fq_tanhf(benv[b - 14] + fq_dot16(Wenv, uc));
                        }
                    }
#else
                    for (i = 0; i < 16; i++) {
                        uc[i] = fq_tanhf(kw0[i] * uh[bm2][i] + kw1[i] * uh[bm][i]
                                       + kw2[i] * uh[b][i] + kw3[i] * uh[bp][i] + kw4[i] * uh[bp2][i]);
                        uc_mean[i] += uc[i];
                    }
                    w3_out->dw[b]   = 6.0f  * w3_sc * fq_tanhf(bdw_m[b] + fq_dot16(Wdw_m, uc));
                    w3_out->dm[b]   = 4.5f  * w3_sc * fq_tanhf(bdm_m[b] + fq_dot16(Wdm_m, uc));
                    w3_out->dk[b]   = 4.5f  * w3_sc * fq_tanhf(bdk_m[b] + fq_dot16(Wdk_m, uc));
                    w3_out->dplo[b] = 0.65f * w3_sc * fq_tanhf(bplo[b]  + fq_dot16(Wplo,  uc));
                    w3_out->dphi[b] = 0.65f * w3_sc * fq_tanhf(bphi[b]  + fq_dot16(Wphi,  uc));
                    if (stereo_t_env > 0.001f && !is_lr_f) {
                        float const ste_w = stereo_t_env * w3_sc;
                        w3_out->dw_side[b] = 6.0f * ste_w * fq_tanhf(bsd_w[b] + fq_dot16(Wsd_w, uc));
                        w3_out->dm_side[b] = 5.0f * ste_w * fq_tanhf(bsd_m[b] + fq_dot16(Wsd_m, uc));
                        w3_out->dk_side[b] = 4.5f * ste_w * fq_tanhf(bsd_k[b] + fq_dot16(Wsd_k, uc));
                        w3_out->dsd[b]     = 5.0f * ste_w * fq_tanhf(bsd_f[b] + fq_dot16(Wsd_f, uc));
                    }
                    if (b >= 14 && b < 22 && zb[b] >= 20.0f) {
                        float const diff_w = Min(Max(1.0f - x_band[b][5], 0.0f), 1.0f);
                        w3_out->denv[b] = 0.50f * w3_sc * diff_w * fq_tanhf(benv[b - 14] + fq_dot16(Wenv, uc));
                    }
#endif
                }
                memcpy(g_resv, ctx, 8 * sizeof(float));
                memcpy(g_resv + 8, w3_ctx, 12 * sizeof(float));
                for (j = 0; j < 16; j++) g_resv[20 + j] = uc_mean[j] * inv_nbc;
#ifdef FQ_NEON
                fq_gemv_tanh_neon(Wgr, bgr, g_resv, NULL, gr_h, 8, 36);
#else
                for (i = 0; i < 8; i++)
                    gr_h[i] = fq_tanhf(bgr[i] + fq_dot36(Wgr + i * 36, g_resv));
#endif
                w3_out->dfr_resv    = 5.0f  * w3_sc * fq_tanhf(bfr_r  + fq_dot8(Wfr_r,  gr_h));
                w3_out->dfr_side    = (stereo_t_env > 0.001f && !is_lr_f)
                                    ? (4.0f * stereo_t_env * w3_sc * fq_tanhf(bfr_s + fq_dot8(Wfr_s, gr_h))) : 0.0f;
                w3_out->dmus_mul    = 1.0f + w3_sc * fq_tanhf(bmus_m + fq_dot8(Wmus_m, gr_h));
                w3_out->dmb         = 0.35f * w3_sc * fq_tanhf(bmb    + fq_dot8(Wmb,    gr_h));
                w3_out->dhcap_db    = 5.0f  * w3_sc * fq_tanhf(bhc    + fq_dot8(Whc,    gr_h));
                w3_out->dair_target = 0.25f * w3_sc * fq_tanhf(bairt  + fq_dot8(Wairt,  gr_h));
                w3_out->dair_thr    = 0.12f * w3_sc * fq_tanhf(bairh  + fq_dot8(Wairh,  gr_h));
                w3_out->hfr_sub     = hp_hfr_sub * w3_sc;
                w3_out->hf_cont     = hp_hf_cont * w3_sc;
                w3_out->lr_air      = is_lr_f ? (hp_lr_air * w3_sc) : 0.0f;
                w3_out->lr_hfr      = is_lr_f ? (hp_lr_hfr * w3_sc) : 0.0f;
                w3_out->active      = 1;
            }
        }
    }
}

/* what the masking model needs to know of the bands of one block type */
typedef struct {
    int     ready, nb, nsf;
    float   zb[SFBMAX];      /* center frequency in Bark */
    float   wz[SFBMAX];      /* width in Bark */
    float   w_band[SFBMAX];  /* lowpass-clipped tilted band weight for fq_build */
    float   kap_mul[SFBMAX]; /* per-band hole-penalty multiplier (default 1.0) */
    float   dp_lo, dp_hi;    /* per-granule dynamic p_lo / p_hi offsets from fq_nn_eval */
    int     n_eff[SFBMAX];   /* effective line count for hole penalty */
    float   hf[SFBMAX];      /* factor on the threshold from the hf_offset option */
    float   sthf[SFBMAX];    /* 0..1 Bark ramp 21.4..24.2 (~8.3..15.5 kHz) for hf_rolloff/stereo_hf */
    float   S[SFBMAX][SFBMAX]; /* how much of the energy of band k masks in band b */
    float   mus_dplo[SFBMAX];
    float   mus_dphi[SFBMAX];
    float   mus_dsphi[SFBMAX];
    float   mus_env[SFBMAX];
    float   mus_hcap_mul;
    int     mus_active;
    float   air_target_g;
    float   air_thr_g;
    int     u_active;
} fq_geom;

typedef struct {
    flame_params_t p;
    fq_geom geom[2];         /* long, short */
    float   side_mask;       /* the side_mask option as a factor */
    fq_scratch sc;
    fq_frame *q;
    fq_frame *rdo_trial;
    int     cap, head, count;
    long    nout;            /* frames written */
    double  l2_center;       /* where the last analysed frame used about its own bits */
    float   stereo_env;      /* smooth ~1s IIR envelope of ms_ener_ratio (-1 = uninitialized) */
    float   prev_en[2][SFBMAX]; /* previous granule band energies for temporal features / hysteresis */
    int     prev_en_ok[2];
    float   ema_le;
    int     ema_le_ok;
    float   ema_le_fast;
    int     ema_le_fast_ok;
    unsigned char prev_coded[2][22]; /* whether band was coded nonzero in previous written granule */
    int     prev_coded_ok;
    float   rdoq_b_ratio;    /* running EMA of (rdoq bits / raw bits) for curve calibration */
    float   est_b_ratio;     /* running EMA of (rdoq bits / est bits) for search-only Stage 1 */
    float   rdoq_D_ratio;    /* running EMA of (rdoq D / raw D) for fast coarse search */
    float   proxy_b_ratio, proxy_D_ratio; /* running EMAs for pure-proxy lookahead curve calibration */
    double  l2_last;         /* lambda of the last frame written */
    float   V[2][512];
    const float *Vfut;       /* from the last plan: the value of the reservoir, in bytes, after the first frame */
    int     r0, rcap0;       /* the reservoir before that frame, and the most it may leave */
    float   Vp[3 * 512 + 16]; /* the values after a frame, padded below (cannot be afforded) and above (reservoir full) */
    double  sumD, sumBits, sumBudget, sumPart2, sumScfsi, sumShort, sumLR;
} fq_state;

void
flame_free(lame_internal_flags * gfc)
{
    fq_state *const st = (fq_state *) gfc->flame;
    if (st) {
        if (st->p.verbose)
            fprintf(stderr, "flame: frames=%ld D/frame=%.4f bits/budget=%.4f part2=%.4f scfsi=%.3f short=%.3f lr=%.3f\n", st->nout,
                    st->sumD / Max(1, st->nout), st->sumBits / Max(1.0, st->sumBudget),
                    st->sumPart2 / Max(1.0, st->sumBits), st->sumScfsi / Max(1, st->nout) / 8.0,
                    st->sumShort / Max(1, st->nout) / 4.0, st->sumLR / Max(1, st->nout));
        if (st->p.verbose)
            fprintf(stderr, "flame: real/estimated bits=%.4f\n", st->sc.real / Max(1.0, st->sc.est));
        free(st->rdo_trial);
        free(st->q);
        free(st);
        gfc->flame = NULL;
    }
}

/* frames analysed but not written yet */
int
flame_pending(const lame_internal_flags * gfc)
{
    fq_state const *const st = (fq_state const *) gfc->flame;
    return st ? st->count : 0;
}

/* Division-free inline IEEE-754 log2/exp2/pow (max rel error < 1e-5 across [1e-10, 1e10]) */
static inline __attribute__((always_inline)) float
fq_fast_log2f(float x)
{
    uint32_t u, u2, m_bits;
    int32_t e;
    float   m, f, f2, p0, p1, p2;
    memcpy(&u, &x, sizeof(u));
    u2 = u + 0x004afb0du;
    e = (int32_t) (u2 >> 23) - 127;
    m_bits = (u2 & 0x007fffffu) + 0x3f3504f3u;
    memcpy(&m, &m_bits, sizeof(m));
    f = m - 1.0f;
    f2 = f * f;
    /* Degree-6 minimax polynomial for log2(1+f)/f on [sqrt(0.5)-1, sqrt(2)-1], max err 3.8e-6 */
    p0 = 1.44270180f + f * -0.72120847f;
    p1 = 0.47979388f + f * -0.36641326f;
    p2 = 0.31840712f + f * -0.20685812f;
    return (float) e + f * (p0 + f2 * (p1 + f2 * p2));
}

static inline __attribute__((always_inline)) float
fq_fast_exp2f(float x)
{
    int32_t xi;
    float   xc, f, f2, p, scale;
    uint32_t scale_bits;
    if (x < -126.0f)
        return 0.0f;
    xc = x > 127.0f ? 127.0f : x;
    xi = (int32_t) (xc + 126.0f) - 126;
    f = xc - (float) xi;
    f2 = f * f;
    /* Degree-4 Chebyshev minimax for 2^f on [0, 1], max rel err 3.5e-6 */
    p = (1.00000349f + f * 0.69297292f) + f2 * ((0.24160436f + f * 0.05174500f) + f2 * 0.01367031f);
    scale_bits = (uint32_t) (xi + 127) << 23;
    memcpy(&scale, &scale_bits, sizeof(scale));
    return p * scale;
}

static inline __attribute__((always_inline)) float
fq_fast_powf(float x, float p)
{
    if (x <= 0.0f)
        return 0.0f;
    return fq_fast_exp2f(p * fq_fast_log2f(x));
}

/* Division-free band distortion: wxa * (noise * inv_xmin) ^ pe */
static inline __attribute__((always_inline)) float
fq_dist_fast(float p, float p_hi, float wxa, float noise, float inv_xmin)
{
    float   x, pe;
    if (noise <= 0.0f)
        return 0.0f;
    x = noise * inv_xmin;
    pe = (p_hi > 0.0f && x > 1.0f) ? p_hi : p;
    return wxa * ((pe == 1.0f) ? x : fq_fast_powf(x, pe));
}

/* Division-free hole penalty with exact saturation early-out (eq <= en * hole_floor -> kn) */
static inline __attribute__((always_inline)) float
fq_hole_pen_fast(float kn, float hole_p, float hole_scale, float hole_floor, float eq, float en, float inv_en)
{
    float   v;
    if (eq >= en)
        return 0.0f;
    if (eq <= en * hole_floor)
        return kn;
    v = -hole_scale * fq_fast_log2f(eq * inv_en);
    if (v >= 1.0f)
        return kn;
    if (v <= 0.0f)
        return 0.0f;
    if (hole_p != 1.0f) {
        if (hole_p == 1.5f)
            v = v * sqrtf(v);
        else if (hole_p == 2.0f)
            v = v * v;
        else
            v = fq_fast_powf(v, hole_p);
    }
    return kn * v;
}

#ifdef FQ_NEON
/* 4-wide pure-NEON IEEE-754 log2/exp2 (zero FPR<->GPR crossings, identical 3.8e-6 precision) */
static inline __attribute__((always_inline)) float32x4_t
fq_fast_log2f_v4(float32x4_t x)
{
    uint32x4_t const u = vreinterpretq_u32_f32(x);
    uint32x4_t const u2 = vaddq_u32(u, vdupq_n_u32(0x004afb0du));
    int32x4_t const e = vsubq_s32(vreinterpretq_s32_u32(vshrq_n_u32(u2, 23)), vdupq_n_s32(127));
    uint32x4_t const m_bits = vaddq_u32(vandq_u32(u2, vdupq_n_u32(0x007fffffu)), vdupq_n_u32(0x3f3504f3u));
    float32x4_t const f = vsubq_f32(vreinterpretq_f32_u32(m_bits), vdupq_n_f32(1.0f));
    float32x4_t const f2 = vmulq_f32(f, f);
    float32x4_t const p0 = vfmaq_f32(vdupq_n_f32(1.44270180f), f, vdupq_n_f32(-0.72120847f));
    float32x4_t const p1 = vfmaq_f32(vdupq_n_f32(0.47979388f), f, vdupq_n_f32(-0.36641326f));
    float32x4_t const p2 = vfmaq_f32(vdupq_n_f32(0.31840712f), f, vdupq_n_f32(-0.20685812f));
    return vfmaq_f32(vcvtq_f32_s32(e), f, vfmaq_f32(p0, f2, vfmaq_f32(p1, f2, p2)));
}

static inline __attribute__((always_inline)) float32x4_t
fq_fast_exp2f_v4(float32x4_t x)
{
    uint32x4_t const under = vcltq_f32(x, vdupq_n_f32(-126.0f));
    float32x4_t const xc = vminq_f32(vmaxq_f32(x, vdupq_n_f32(-126.0f)), vdupq_n_f32(127.0f));
    int32x4_t const xi = vsubq_s32(vcvtq_s32_f32(vaddq_f32(xc, vdupq_n_f32(126.0f))), vdupq_n_s32(126));
    float32x4_t const f = vsubq_f32(xc, vcvtq_f32_s32(xi));
    float32x4_t const f2 = vmulq_f32(f, f);
    float32x4_t const c0 = vfmaq_f32(vdupq_n_f32(1.00000349f), f, vdupq_n_f32(0.69297292f));
    float32x4_t const c1 = vfmaq_f32(vdupq_n_f32(0.24160436f), f, vdupq_n_f32(0.05174500f));
    float32x4_t const p = vfmaq_f32(c0, f2, vfmaq_f32(c1, f2, vdupq_n_f32(0.01367031f)));
    uint32x4_t const sbits = vshlq_n_u32(vreinterpretq_u32_s32(vaddq_s32(xi, vdupq_n_s32(127))), 23);
    float32x4_t const res = vmulq_f32(p, vreinterpretq_f32_u32(sbits));
    return vbslq_f32(under, vdupq_n_f32(0.0f), res);
}

/* Batch 4-wide NEON eff_noise + dist + hole_pen for cnt contiguous entries (caller arrays must have >= cnt+3 padding) */
static inline void
fq_batch_dist_pen(int cnt, const float *n_in, const float *eq_in,
                  float p_base, float p_hi_u, float wxa, float inv_xmin,
                  int has_pen, float kn_b, float hole_p, float h_scale, float h_floor,
                  float en, float inv_en, int high_prof, float sqrt_en, float env_beta,
                  float *d_out, float *p_out)
{
    int     j;
    float32x4_t const vzero = vdupq_n_f32(0.0f);
    float32x4_t const vone = vdupq_n_f32(1.0f);
    float32x4_t const veps = vdupq_n_f32(1e-30f);
    float32x4_t const vinv_xmin = vdupq_n_f32(inv_xmin);
    float32x4_t const vwxa = vdupq_n_f32(wxa);
    float32x4_t const vp_base = vdupq_n_f32(p_base);
    float32x4_t const vp_hi = vdupq_n_f32(p_hi_u);
    float32x4_t const ven = vdupq_n_f32(en);
    float32x4_t const vsqrt_en = vdupq_n_f32(sqrt_en);
    float32x4_t const vbeta = vdupq_n_f32(env_beta);
    float32x4_t const v1m_beta = vdupq_n_f32(1.0f - env_beta);
    float32x4_t const v2p5 = vdupq_n_f32(2.5f);
    float32x4_t const v0p72 = vdupq_n_f32(0.72f);
    int const use_env = (env_beta > 0.0f && en > 0.0f);
    int const lin_d = (p_base == 1.0f && p_hi_u <= 0.0f);
    int const has_phi = (p_hi_u > 0.0f);

    if (has_pen) {
        float32x4_t const vinv_en = vdupq_n_f32(inv_en);
        float32x4_t const vfloor_en = vdupq_n_f32(en * h_floor);
        float32x4_t const vneg_hscale = vdupq_n_f32(-h_scale);
        float32x4_t const vkn = vdupq_n_f32(kn_b);
        float32x4_t const vhp = vdupq_n_f32(hole_p);
        for (j = 0; j < cnt; j += 4) {
            float32x4_t vn = vld1q_f32(n_in + j);
            float32x4_t const veq = vld1q_f32(eq_in + j);
            if (use_env) {
#ifdef FQ_A64
                float32x4_t const vd_env = vsubq_f32(vsqrt_en, vsqrtq_f32(vmaxq_f32(veq, vzero)));
#else
                float   sq_a[4];
                sq_a[0] = sqrtf(Max(0.0f, eq_in[j]));
                sq_a[1] = sqrtf(Max(0.0f, eq_in[j + 1]));
                sq_a[2] = sqrtf(Max(0.0f, eq_in[j + 2]));
                sq_a[3] = sqrtf(Max(0.0f, eq_in[j + 3]));
                float32x4_t const vd_env = vsubq_f32(vsqrt_en, vld1q_f32(sq_a));
#endif
                float32x4_t const vmul_ov = vbslq_f32(vcgtq_f32(veq, ven), v2p5, vone);
                float32x4_t vn_env = vmulq_f32(vmulq_f32(vd_env, vd_env), vmul_ov);
                if (high_prof) {
                    float32x4_t const vdef = vaddq_f32(vn_env, vmulq_f32(v0p72, vsubq_f32(vmulq_f32(vd_env, vsqrt_en), vn_env)));
                    vn_env = vbslq_f32(vcgtq_f32(vd_env, vzero), vdef, vn_env);
                }
                vn = vaddq_f32(vmulq_f32(v1m_beta, vn), vmulq_f32(vbeta, vn_env));
            }
            {
                float32x4_t const vx = vmulq_f32(vn, vinv_xmin);
                uint32x4_t const m_pos = vcgtq_f32(vn, vzero);
                float32x4_t vd;
                if (lin_d)
                    vd = vmulq_f32(vwxa, vx);
                else {
                    float32x4_t const vpe = has_phi ? vbslq_f32(vcgtq_f32(vx, vone), vp_hi, vp_base) : vp_base;
                    vd = vmulq_f32(vwxa, fq_fast_exp2f_v4(vmulq_f32(vpe, fq_fast_log2f_v4(vmaxq_f32(vx, veps)))));
                }
                vst1q_f32(d_out + j, vbslq_f32(m_pos, vd, vzero));
            }
            {
                uint32x4_t const m_zero = vcgeq_f32(veq, ven);
                uint32x4_t const m_sat = vcleq_f32(veq, vfloor_en);
                float32x4_t const vratio = vmaxq_f32(vmulq_f32(veq, vinv_en), veps);
                float32x4_t vv = vminq_f32(vmaxq_f32(vmulq_f32(vneg_hscale, fq_fast_log2f_v4(vratio)), vzero), vone);
                if (hole_p == 1.5f) {
#ifdef FQ_A64
                    vv = vmulq_f32(vv, vsqrtq_f32(vv));
#else
                    vv = fq_fast_exp2f_v4(vmulq_f32(vhp, fq_fast_log2f_v4(vmaxq_f32(vv, veps))));
#endif
                }
                else if (hole_p == 2.0f)
                    vv = vmulq_f32(vv, vv);
                else if (hole_p != 1.0f)
                    vv = fq_fast_exp2f_v4(vmulq_f32(vhp, fq_fast_log2f_v4(vmaxq_f32(vv, veps))));
                {
                    float32x4_t vpen = vmulq_f32(vkn, vv);
                    vpen = vbslq_f32(m_sat, vkn, vpen);
                    vpen = vbslq_f32(m_zero, vzero, vpen);
                    vst1q_f32(p_out + j, vpen);
                }
            }
        }
    }
    else {
        for (j = 0; j < cnt; j += 4) {
            float32x4_t vn = vld1q_f32(n_in + j);
            if (use_env) {
                float32x4_t const veq = vld1q_f32(eq_in + j);
#ifdef FQ_A64
                float32x4_t const vd_env = vsubq_f32(vsqrt_en, vsqrtq_f32(vmaxq_f32(veq, vzero)));
#else
                float   sq_a[4];
                sq_a[0] = sqrtf(Max(0.0f, eq_in[j]));
                sq_a[1] = sqrtf(Max(0.0f, eq_in[j + 1]));
                sq_a[2] = sqrtf(Max(0.0f, eq_in[j + 2]));
                sq_a[3] = sqrtf(Max(0.0f, eq_in[j + 3]));
                float32x4_t const vd_env = vsubq_f32(vsqrt_en, vld1q_f32(sq_a));
#endif
                float32x4_t const vmul_ov = vbslq_f32(vcgtq_f32(veq, ven), v2p5, vone);
                float32x4_t vn_env = vmulq_f32(vmulq_f32(vd_env, vd_env), vmul_ov);
                if (high_prof) {
                    float32x4_t const vdef = vaddq_f32(vn_env, vmulq_f32(v0p72, vsubq_f32(vmulq_f32(vd_env, vsqrt_en), vn_env)));
                    vn_env = vbslq_f32(vcgtq_f32(vd_env, vzero), vdef, vn_env);
                }
                vn = vaddq_f32(vmulq_f32(v1m_beta, vn), vmulq_f32(vbeta, vn_env));
            }
            {
                float32x4_t const vx = vmulq_f32(vn, vinv_xmin);
                uint32x4_t const m_pos = vcgtq_f32(vn, vzero);
                float32x4_t vd;
                if (lin_d)
                    vd = vmulq_f32(vwxa, vx);
                else {
                    float32x4_t const vpe = has_phi ? vbslq_f32(vcgtq_f32(vx, vone), vp_hi, vp_base) : vp_base;
                    vd = vmulq_f32(vwxa, fq_fast_exp2f_v4(vmulq_f32(vpe, fq_fast_log2f_v4(vmaxq_f32(vx, veps)))));
                }
                vst1q_f32(d_out + j, vbslq_f32(m_pos, vd, vzero));
                vst1q_f32(p_out + j, vzero);
            }
        }
    }
}
#else
static inline void
fq_batch_dist_pen(int cnt, const float *n_in, const float *eq_in,
                  float p_base, float p_hi_u, float wxa, float inv_xmin,
                  int has_pen, float kn_b, float hole_p, float h_scale, float h_floor,
                  float en, float inv_en, int high_prof, float sqrt_en, float env_beta,
                  float *d_out, float *p_out)
{
    int     j;
    int const use_env = (env_beta > 0.0f && en > 0.0f);
    for (j = 0; j < cnt; j++) {
        float   nv = n_in[j];
        if (use_env) {
            float const eqv = eq_in[j];
            float const d = sqrt_en - sqrtf(Max(0.0f, eqv));
            float   n_env = d * d * (eqv > en ? 2.5f : 1.0f);
            if (high_prof && d > 0.0f)
                n_env = n_env + 0.72f * (d * sqrt_en - n_env);
            nv = (1.0f - env_beta) * nv + env_beta * n_env;
        }
        d_out[j] = fq_dist_fast(p_base, p_hi_u, wxa, nv, inv_xmin);
        p_out[j] = has_pen ? fq_hole_pen_fast(kn_b, hole_p, h_scale, h_floor, eq_in[j], en, inv_en) : 0.0f;
    }
}
#endif

/* distortion of a band with the given noise and masking threshold:
   (noise / xmin) ^ p, weighted by xmin ^ alpha */
static inline float
fq_dist_hi(const flame_params_t * fp, float p_hi, float noise, float xmin, float xmin_alpha)
{
    float   x, pe, d;
    if (noise <= 0.0f)
        return 0.0f;
    x = noise / xmin;
    pe = (p_hi > 0.0f && x > 1.0f) ? p_hi : fp->p;
    d = (pe == 1.0f) ? x : fq_fast_powf(x, pe);
    if (fp->alpha != 0.0f)
        d *= xmin_alpha;
    return d;
}

/* penalty, in bits, for a band of n lines whose quantized energy is eq instead of en */
static inline float
fq_hole_pen_k(const flame_params_t * fp, float kappa, float eq, float en, float xmin, int n)
{
    float   v;
    if (kappa <= 0 || n <= 0 || en <= xmin || eq >= en)
        return 0;
    if (eq <= en * 1e-3f)
        v = 1;
    else {
        v = (3.0102999566f / fp->hole_db) * fq_fast_log2f(en / eq);
        if (v > 1)
            v = 1;
    }
    if (fp->hole_p != 1.0f)
        v = fq_fast_powf(v, fp->hole_p);
    return kappa * n * v;
}

static inline float
fq_hole_pen(const flame_params_t * fp, float eq, float en, float xmin, int n)
{
    return fq_hole_pen_k(fp, fp->kappa, eq, en, xmin, n);
}

static inline float
fq_bark(float f)
{
    return 13.0f * atanf(0.00076f * f) + 3.5f * atanf((f / 7500.0f) * (f / 7500.0f));
}

static inline float
fq_erb_scaled(float f)
{
    /* Glasberg-Moore ERB rate scaled to match Bark range [0..24] over 0..22kHz */
    return 12.2f * log10f(1.0f + 0.00437f * f);
}

static inline float
fq_band_weight(const flame_params_t * fp, float lo, float hi_clip, int is_short)
{
    float const db = fq_bark(hi_clip) - fq_bark(lo);
    float   w = db;
    float const fc = 0.5f * (lo + hi_clip);
    if (fp->erb_mix != 0.0f) {
        float const de = fq_erb_scaled(hi_clip) - fq_erb_scaled(lo);
        w = (1.0f - fp->erb_mix) * db + fp->erb_mix * de;
    }
    if (is_short)
        w *= (1.0f / 3.0f);
    if (fp->tilt != 0.0f)
        w *= powf(Max(fq_bark(fc), 0.5f) * 0.1f, fp->tilt);
    if (fp->mid_boost != 0.0f && fc > 20.0f) {
        /* Smooth Gaussian dB boost centered at 2.5 kHz (sigma = 1.1 octaves -> 1-5 kHz) */
        float const oct = log2f(fc * (1.0f / 2500.0f));
        float const g = expf(-0.5f * (oct * oct) * (1.0f / (1.1f * 1.1f)));
        w *= powf(10.0f, 0.1f * fp->mid_boost * g);
    }
    return w;
}

/* quantizes one band at step s with the rounding offset scaled by rho;
   returns the largest value, or -1 on overflow */
static inline int
fq_quant_band(const FLOAT * xp, int n, int s, float rho, int *ix)
{
    float const istep = fq_istep[s + FQ_SOFF];
    int     i, mx = 0;
    for (i = 0; i < n; i++) {
        float const x = xp[i] * istep;
        int     q;
        if (x > 8190.0f)
            return -1;
        q = (int) x;
        q = (int) (x + rho * adj43[q]);
        ix[i] = q;
        if (q > mx)
            mx = q;
    }
    return mx;
}

/* the same for a band that is known not to overflow at this step */
static inline int
fq_quant_band_fits(const FLOAT * xp, int n, int s, int *ix)
{
    float const istep = fq_istep[s + FQ_SOFF];
    int     i, mx = 0;
    for (i = 0; i < n; i++) {
        float const x = xp[i] * istep;
        int     q = (int) x;
        q = (int) (x + 1.0f * adj43[q]);
        ix[i] = q;
        mx = q > mx ? q : mx;
    }
    return mx;
}

/* Fused quantize + noise + quantized energy for a band known not to overflow (v0).
   When mx_x = mxp * istep < 4.0, uses pure 4-wide NEON threshold comparisons with
   ZERO adj43/pow43 table lookups and ZERO SIMD<->GPR lane crossings (~70% of steps). */
static inline int
fq_quant_noise_fits(const FLOAT * restrict xp, const float * restrict ax, int n, int s, float mxp,
                    int * restrict ix, float *noise_out, float *eq_out)
{
    float const istep = fq_istep[s + FQ_SOFF];
    float const step = fq_step[s + FQ_SOFF];
    int     i = 0, mx = 0;
    float   noise0 = 0.0f, noise1 = 0.0f, eq0 = 0.0f, eq1 = 0.0f;
#ifdef FQ_NEON
    float const mx_x = mxp * istep;
    if (mx_x < 4.0f) {
        float32x4_t const vzero = vdupq_n_f32(0.0f);
        float32x4_t const vs1 = vdupq_n_f32(step);
        float32x4_t vnoise = vzero, vnoise1 = vzero, veq = vzero, veq1 = vzero;
        int32x4_t vmx = vdupq_n_s32(0), vmx1 = vdupq_n_s32(0);
        if (mx_x < 1.0f) {
            float32x4_t const vth_xp = vdupq_n_f32(fq_qthr[0] * fq_step34[s + FQ_SOFF]);
            for (; i + 8 <= n; i += 8) {
                uint32x4_t const m1a = vcgeq_f32(vld1q_f32(xp + i), vth_xp);
                uint32x4_t const m1b = vcgeq_f32(vld1q_f32(xp + i + 4), vth_xp);
                int32x4_t const q4a = vnegq_s32(vreinterpretq_s32_u32(m1a));
                int32x4_t const q4b = vnegq_s32(vreinterpretq_s32_u32(m1b));
                float32x4_t const qv4a = vbslq_f32(m1a, vs1, vzero);
                float32x4_t const qv4b = vbslq_f32(m1b, vs1, vzero);
                float32x4_t const err4a = vsubq_f32(vld1q_f32(ax + i), qv4a);
                float32x4_t const err4b = vsubq_f32(vld1q_f32(ax + i + 4), qv4b);
                vst1q_s32(ix + i, q4a);
                vst1q_s32(ix + i + 4, q4b);
                vmx = vmaxq_s32(vmx, q4a);
                vmx1 = vmaxq_s32(vmx1, q4b);
                vnoise = vfmaq_f32(vnoise, err4a, err4a);
                vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
                veq = vfmaq_f32(veq, qv4a, qv4a);
                veq1 = vfmaq_f32(veq1, qv4b, qv4b);
            }
            for (; i + 4 <= n; i += 4) {
                uint32x4_t const m1 = vcgeq_f32(vld1q_f32(xp + i), vth_xp);
                int32x4_t const q4 = vnegq_s32(vreinterpretq_s32_u32(m1));
                float32x4_t const qv4 = vbslq_f32(m1, vs1, vzero);
                float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                vst1q_s32(ix + i, q4);
                vmx = vmaxq_s32(vmx, q4);
                vnoise = vfmaq_f32(vnoise, err4, err4);
                veq = vfmaq_f32(veq, qv4, qv4);
            }
        }
        else if (mx_x < 2.0f) {
            float const s34 = fq_step34[s + FQ_SOFF];
            float32x4_t const vth0 = vdupq_n_f32(fq_qthr[0] * s34);
            float32x4_t const vth1 = vdupq_n_f32(fq_qthr[1] * s34);
            float32x4_t const vs2 = vdupq_n_f32(step * pow43[2]);
            for (; i + 8 <= n; i += 8) {
                float32x4_t const x4a = vld1q_f32(xp + i);
                float32x4_t const x4b = vld1q_f32(xp + i + 4);
                uint32x4_t const m1a = vcgeq_f32(x4a, vth0), m2a = vcgeq_f32(x4a, vth1);
                uint32x4_t const m1b = vcgeq_f32(x4b, vth0), m2b = vcgeq_f32(x4b, vth1);
                int32x4_t const q4a = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1a), vreinterpretq_s32_u32(m2a)));
                int32x4_t const q4b = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1b), vreinterpretq_s32_u32(m2b)));
                float32x4_t const qv4a = vbslq_f32(m2a, vs2, vbslq_f32(m1a, vs1, vzero));
                float32x4_t const qv4b = vbslq_f32(m2b, vs2, vbslq_f32(m1b, vs1, vzero));
                float32x4_t const err4a = vsubq_f32(vld1q_f32(ax + i), qv4a);
                float32x4_t const err4b = vsubq_f32(vld1q_f32(ax + i + 4), qv4b);
                vst1q_s32(ix + i, q4a);
                vst1q_s32(ix + i + 4, q4b);
                vmx = vmaxq_s32(vmx, q4a);
                vmx1 = vmaxq_s32(vmx1, q4b);
                vnoise = vfmaq_f32(vnoise, err4a, err4a);
                vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
                veq = vfmaq_f32(veq, qv4a, qv4a);
                veq1 = vfmaq_f32(veq1, qv4b, qv4b);
            }
            for (; i + 4 <= n; i += 4) {
                float32x4_t const x4 = vld1q_f32(xp + i);
                uint32x4_t const m1 = vcgeq_f32(x4, vth0);
                uint32x4_t const m2 = vcgeq_f32(x4, vth1);
                int32x4_t const q4 = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1), vreinterpretq_s32_u32(m2)));
                float32x4_t const qv4 = vbslq_f32(m2, vs2, vbslq_f32(m1, vs1, vzero));
                float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                vst1q_s32(ix + i, q4);
                vmx = vmaxq_s32(vmx, q4);
                vnoise = vfmaq_f32(vnoise, err4, err4);
                veq = vfmaq_f32(veq, qv4, qv4);
            }
        }
        else {
            float const s34 = fq_step34[s + FQ_SOFF];
            float32x4_t const vth0 = vdupq_n_f32(fq_qthr[0] * s34);
            float32x4_t const vth1 = vdupq_n_f32(fq_qthr[1] * s34);
            float32x4_t const vth2 = vdupq_n_f32(fq_qthr[2] * s34);
            float32x4_t const vth3 = vdupq_n_f32(fq_qthr[3] * s34);
            float32x4_t const vs2 = vdupq_n_f32(step * pow43[2]);
            float32x4_t const vs3 = vdupq_n_f32(step * pow43[3]);
            float32x4_t const vs4 = vdupq_n_f32(step * pow43[4]);
            for (; i + 8 <= n; i += 8) {
                float32x4_t const x4a = vld1q_f32(xp + i);
                float32x4_t const x4b = vld1q_f32(xp + i + 4);
                uint32x4_t const m1a = vcgeq_f32(x4a, vth0), m2a = vcgeq_f32(x4a, vth1);
                uint32x4_t const m3a = vcgeq_f32(x4a, vth2), m4a = vcgeq_f32(x4a, vth3);
                uint32x4_t const m1b = vcgeq_f32(x4b, vth0), m2b = vcgeq_f32(x4b, vth1);
                uint32x4_t const m3b = vcgeq_f32(x4b, vth2), m4b = vcgeq_f32(x4b, vth3);
                int32x4_t const q4a = vnegq_s32(vaddq_s32(
                    vaddq_s32(vreinterpretq_s32_u32(m1a), vreinterpretq_s32_u32(m2a)),
                    vaddq_s32(vreinterpretq_s32_u32(m3a), vreinterpretq_s32_u32(m4a))));
                int32x4_t const q4b = vnegq_s32(vaddq_s32(
                    vaddq_s32(vreinterpretq_s32_u32(m1b), vreinterpretq_s32_u32(m2b)),
                    vaddq_s32(vreinterpretq_s32_u32(m3b), vreinterpretq_s32_u32(m4b))));
                float32x4_t qv4a = vbslq_f32(m4a, vs4, vbslq_f32(m3a, vs3, vbslq_f32(m2a, vs2, vbslq_f32(m1a, vs1, vzero))));
                float32x4_t qv4b = vbslq_f32(m4b, vs4, vbslq_f32(m3b, vs3, vbslq_f32(m2b, vs2, vbslq_f32(m1b, vs1, vzero))));
                float32x4_t const err4a = vsubq_f32(vld1q_f32(ax + i), qv4a);
                float32x4_t const err4b = vsubq_f32(vld1q_f32(ax + i + 4), qv4b);
                vst1q_s32(ix + i, q4a);
                vst1q_s32(ix + i + 4, q4b);
                vmx = vmaxq_s32(vmx, q4a);
                vmx1 = vmaxq_s32(vmx1, q4b);
                vnoise = vfmaq_f32(vnoise, err4a, err4a);
                vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
                veq = vfmaq_f32(veq, qv4a, qv4a);
                veq1 = vfmaq_f32(veq1, qv4b, qv4b);
            }
            for (; i + 4 <= n; i += 4) {
                float32x4_t const x4 = vld1q_f32(xp + i);
                uint32x4_t const m1 = vcgeq_f32(x4, vth0);
                uint32x4_t const m2 = vcgeq_f32(x4, vth1);
                uint32x4_t const m3 = vcgeq_f32(x4, vth2);
                uint32x4_t const m4 = vcgeq_f32(x4, vth3);
                int32x4_t const q4 = vnegq_s32(vaddq_s32(
                    vaddq_s32(vreinterpretq_s32_u32(m1), vreinterpretq_s32_u32(m2)),
                    vaddq_s32(vreinterpretq_s32_u32(m3), vreinterpretq_s32_u32(m4))));
                float32x4_t qv4 = vbslq_f32(m1, vs1, vzero);
                qv4 = vbslq_f32(m2, vs2, qv4);
                qv4 = vbslq_f32(m3, vs3, qv4);
                qv4 = vbslq_f32(m4, vs4, qv4);
                float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                vst1q_s32(ix + i, q4);
                vmx = vmaxq_s32(vmx, q4);
                vnoise = vfmaq_f32(vnoise, err4, err4);
                veq = vfmaq_f32(veq, qv4, qv4);
            }
        }
        mx = vmaxvq_s32(vmaxq_s32(vmx, vmx1));
        noise0 = vaddvq_f32(vaddq_f32(vnoise, vnoise1));
        eq0 = vaddvq_f32(vaddq_f32(veq, veq1));
    }
#ifdef FQ_A64
    else if (mx_x < 15.0f) {
        static const uint8_t dup_idx[16] = { 0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12 };
        static const uint8_t add_idx[16] = { 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3 };
        uint8x16x4_t const t_adj = vld1q_u8_x4((const uint8_t *) adj43);
        uint8x16x4_t const t_pow = vld1q_u8_x4((const uint8_t *) pow43);
        uint8x16_t const vdup = vld1q_u8(dup_idx);
        uint8x16_t const vadd = vld1q_u8(add_idx);
        float32x4_t const vistep = vdupq_n_f32(istep);
        float32x4_t const vstep = vdupq_n_f32(step);
        float32x4_t vnoise = vdupq_n_f32(0.0f), vnoise1 = vdupq_n_f32(0.0f);
        float32x4_t veq = vdupq_n_f32(0.0f), veq1 = vdupq_n_f32(0.0f);
        uint32x4_t vmx = vdupq_n_u32(0), vmx1 = vdupq_n_u32(0);
        for (; i + 8 <= n; i += 8) {
            float32x4_t const x4a = vmulq_f32(vld1q_f32(xp + i), vistep);
            float32x4_t const x4b = vmulq_f32(vld1q_f32(xp + i + 4), vistep);
            uint32x4_t const q0a = vcvtq_u32_f32(x4a), q0b = vcvtq_u32_f32(x4b);
            fq_tbl_idx_t const bi0a = FQ_TBL_IDX(q0a, vdup, vadd);
            fq_tbl_idx_t const bi0b = FQ_TBL_IDX(q0b, vdup, vadd);
            float32x4_t const adj4a = FQ_TBL_F32(t_adj, bi0a);
            float32x4_t const adj4b = FQ_TBL_F32(t_adj, bi0b);
            uint32x4_t const qfa = vcvtq_u32_f32(vaddq_f32(x4a, adj4a));
            uint32x4_t const qfb = vcvtq_u32_f32(vaddq_f32(x4b, adj4b));
            fq_tbl_idx_t const bifa = FQ_TBL_IDX(qfa, vdup, vadd);
            fq_tbl_idx_t const bifb = FQ_TBL_IDX(qfb, vdup, vadd);
            float32x4_t const qv4a = vmulq_f32(FQ_TBL_F32(t_pow, bifa), vstep);
            float32x4_t const qv4b = vmulq_f32(FQ_TBL_F32(t_pow, bifb), vstep);
            float32x4_t const err4a = vsubq_f32(vld1q_f32(ax + i), qv4a);
            float32x4_t const err4b = vsubq_f32(vld1q_f32(ax + i + 4), qv4b);
            vst1q_s32(ix + i, vreinterpretq_s32_u32(qfa));
            vst1q_s32(ix + i + 4, vreinterpretq_s32_u32(qfb));
            vmx = vmaxq_u32(vmx, qfa);
            vmx1 = vmaxq_u32(vmx1, qfb);
            vnoise = vfmaq_f32(vnoise, err4a, err4a);
            vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
            veq = vfmaq_f32(veq, qv4a, qv4a);
            veq1 = vfmaq_f32(veq1, qv4b, qv4b);
        }
        for (; i + 4 <= n; i += 4) {
            float32x4_t const x4 = vmulq_f32(vld1q_f32(xp + i), vistep);
            uint32x4_t const q0 = vcvtq_u32_f32(x4);
            fq_tbl_idx_t const bi0 = FQ_TBL_IDX(q0, vdup, vadd);
            float32x4_t const adj4 = FQ_TBL_F32(t_adj, bi0);
            uint32x4_t const qf = vcvtq_u32_f32(vaddq_f32(x4, adj4));
            fq_tbl_idx_t const bif = FQ_TBL_IDX(qf, vdup, vadd);
            float32x4_t const qv4 = vmulq_f32(FQ_TBL_F32(t_pow, bif), vstep);
            float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
            vst1q_s32(ix + i, vreinterpretq_s32_u32(qf));
            vmx = vmaxq_u32(vmx, qf);
            vnoise = vfmaq_f32(vnoise, err4, err4);
            veq = vfmaq_f32(veq, qv4, qv4);
        }
        mx = (int) vmaxvq_u32(vmaxq_u32(vmx, vmx1));
        noise0 = vaddvq_f32(vaddq_f32(vnoise, vnoise1));
        eq0 = vaddvq_f32(vaddq_f32(veq, veq1));
    }
#endif
#else
    (void) mxp;
#endif
    for (; i + 3 < n; i += 4) {
        float const x0 = xp[i] * istep, x1 = xp[i + 1] * istep;
        float const x2 = xp[i + 2] * istep, x3 = xp[i + 3] * istep;
        int const q0 = (int) (x0 + adj43[(int) x0]), q1 = (int) (x1 + adj43[(int) x1]);
        int const q2 = (int) (x2 + adj43[(int) x2]), q3 = (int) (x3 + adj43[(int) x3]);
        float const qv0 = pow43[q0] * step, qv1 = pow43[q1] * step;
        float const qv2 = pow43[q2] * step, qv3 = pow43[q3] * step;
        float const t0 = ax[i] - qv0, t1 = ax[i + 1] - qv1;
        float const t2 = ax[i + 2] - qv2, t3 = ax[i + 3] - qv3;
        ix[i] = q0; ix[i + 1] = q1; ix[i + 2] = q2; ix[i + 3] = q3;
        mx = q0 > mx ? q0 : mx; mx = q1 > mx ? q1 : mx;
        mx = q2 > mx ? q2 : mx; mx = q3 > mx ? q3 : mx;
        noise0 += t0 * t0 + t2 * t2;
        noise1 += t1 * t1 + t3 * t3;
        eq0 += qv0 * qv0 + qv2 * qv2;
        eq1 += qv1 * qv1 + qv3 * qv3;
    }
    for (; i + 1 < n; i += 2) {
        float const x0 = xp[i] * istep;
        float const x1 = xp[i + 1] * istep;
        int const q0 = (int) (x0 + adj43[(int) x0]);
        int const q1 = (int) (x1 + adj43[(int) x1]);
        float const qv0 = pow43[q0] * step;
        float const qv1 = pow43[q1] * step;
        float const t0 = ax[i] - qv0;
        float const t1 = ax[i + 1] - qv1;
        ix[i] = q0;
        ix[i + 1] = q1;
        mx = q0 > mx ? q0 : mx;
        mx = q1 > mx ? q1 : mx;
        noise0 += t0 * t0;
        noise1 += t1 * t1;
        eq0 += qv0 * qv0;
        eq1 += qv1 * qv1;
    }
    if (i < n) {
        float const x0 = xp[i] * istep;
        int const q0 = (int) (x0 + adj43[(int) x0]);
        float const qv0 = pow43[q0] * step;
        float const t0 = ax[i] - qv0;
        ix[i] = q0;
        mx = q0 > mx ? q0 : mx;
        noise0 += t0 * t0;
        eq0 += qv0 * qv0;
    }
    *noise_out = noise0 + noise1;
    *eq_out = eq0 + eq1;
    return mx;
}

/* Fused single dead-zone quantization + noise + eq (NEON fast path when mxp*istep < 4) */
static inline int
fq_quant_noise_one(const FLOAT * restrict xp, const float * restrict ax, int n, int s, float mxp, float rhoa,
                   const int * restrict ix0, int * restrict ixa, int *mxa, int *same_out,
                   float *noise_out, float *eq_out)
{
    float const istep = fq_istep[s + FQ_SOFF];
    float const step = fq_step[s + FQ_SOFF];
    int     i = 0, ma = 0, d0a = 0;
    float   noise0 = 0.0f, noise1 = 0.0f, eq0 = 0.0f, eq1 = 0.0f;
#ifdef FQ_NEON
    float const mx_x = mxp * istep;
    if (mx_x < 4.0f) {
        float32x4_t const vistep = vdupq_n_f32(istep);
        float32x4_t const vzero = vdupq_n_f32(0.0f);
        float32x4_t const vt0 = vdupq_n_f32(1.0f - rhoa * adj43[0]);
        float32x4_t const vs1 = vdupq_n_f32(step);
        float32x4_t vnoise = vzero, veq = vzero;
        int32x4_t vma = vdupq_n_s32(0);
        uint32x4_t vd0 = vdupq_n_u32(0);
        if (mx_x < 1.0f && (n & 1) == 0) {
            static const uint32_t bw[4] = { 8u, 4u, 2u, 1u };
            float const th = (1.0f - rhoa * adj43[0]) * fq_step34[s + FQ_SOFF];
            float32x4_t const vth = vdupq_n_f32(th);
            uint32x4_t const vbw = vld1q_u32(bw);
            int32x4_t vnz = vdupq_n_s32(0);
            uint64_t acc = 0;
            int     cnt_ones, b0, a1, a2, mn;
            float   ns;
            for (; i + 4 <= n; i += 4) {
                uint32x4_t const m1 = vcgeq_f32(vld1q_f32(xp + i), vth);
                uint32_t const ma = vaddvq_u32(vandq_u32(m1, vbw));
                int32x4_t const a4 = vnegq_s32(vreinterpretq_s32_u32(m1));
                float32x4_t const qv4 = vbslq_f32(m1, vs1, vzero);
                float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                vnz = vaddq_s32(vnz, a4);
                vd0 = vorrq_u32(vd0, vreinterpretq_u32_s32(veorq_s32(a4, vld1q_s32(ix0 + i))));
                vnoise = vfmaq_f32(vnoise, err4, err4);
                acc += fq_mx1_pack[ma];
            }
            cnt_ones = vaddvq_s32(vnz);
            d0a = (vmaxvq_u32(vd0) != 0);
            ns = vaddvq_f32(vnoise);
            b0 = (int) (acc & FQ_HMASK);
            a1 = (int) ((acc >> 21) & FQ_HMASK);
            a2 = (int) (acc >> 42);
            if (i + 2 <= n) {
                int const q0 = xp[i] >= th ? 1 : 0;
                int const q1 = xp[i + 1] >= th ? 1 : 0;
                float const e0 = ax[i] - (q0 ? step : 0.0f);
                float const e1 = ax[i + 1] - (q1 ? step : 0.0f);
                int const p = (q0 * 2 + q1) * 4;
                cnt_ones += q0 + q1;
                d0a |= (q0 ^ ix0[i]) | (q1 ^ ix0[i + 1]);
                ns += e0 * e0 + e1 * e1;
                b0 += (int) ht[1].hlen[q0 * 2 + q1];
                a1 += (t32l[p] + 1) / 2;
                a2 += (t33l[p] + 1) / 2;
            }
            *mxa = (cnt_ones > 0) ? 1 : 0;
            *same_out = !d0a;
            *noise_out = ns;
            *eq_out = (float) cnt_ones * (step * step);
            if (cnt_ones == 0)
                return 0;
            mn = a2 < a1 ? a2 : a1;
            return mn < b0 ? mn : b0;
        }
        if (mx_x < 1.0f) {
            float32x4_t const vth = vdupq_n_f32((1.0f - rhoa * adj43[0]) * fq_step34[s + FQ_SOFF]);
            for (; i + 4 <= n; i += 4) {
                uint32x4_t const m1 = vcgeq_f32(vld1q_f32(xp + i), vth);
                int32x4_t const a4 = vnegq_s32(vreinterpretq_s32_u32(m1));
                float32x4_t const qv4 = vbslq_f32(m1, vs1, vzero);
                float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                vst1q_s32(ixa + i, a4);
                vma = vmaxq_s32(vma, a4);
                vd0 = vorrq_u32(vd0, vreinterpretq_u32_s32(veorq_s32(a4, vld1q_s32(ix0 + i))));
                vnoise = vfmaq_f32(vnoise, err4, err4);
                veq = vfmaq_f32(veq, qv4, qv4);
            }
        }
        else if (mx_x < 2.0f) {
#ifdef FQ_A64
            if ((n & 1) == 0) {
                float const t0_s = 1.0f - rhoa * adj43[0];
                float const t1_s = 2.0f - rhoa * adj43[1];
                float const s2 = step * pow43[2];
                float32x4_t const vt1 = vdupq_n_f32(t1_s);
                float32x4_t const vs2 = vdupq_n_f32(s2);
                int const mx_pred = (mx_x >= t1_s) ? 2 : ((mx_x >= t0_s) ? 1 : 0);
                if (mx_pred == 2) {
                    const uint64_t *const pack = fq_hpack[1];
                    uint64_t acc0 = 0, acc1 = 0;
                    float   ns, eqv;
                    for (; i + 4 <= n; i += 4) {
                        float32x4_t const x4 = vmulq_f32(vld1q_f32(xp + i), vistep);
                        uint32x4_t const m1 = vcgeq_f32(x4, vt0);
                        uint32x4_t const m2 = vcgeq_f32(x4, vt1);
                        int32x4_t const a4 = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1), vreinterpretq_s32_u32(m2)));
                        float32x4_t const qv4 = vbslq_f32(m2, vs2, vbslq_f32(m1, vs1, vzero));
                        float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                        vd0 = vorrq_u32(vd0, vreinterpretq_u32_s32(veorq_s32(a4, vld1q_s32(ix0 + i))));
                        vnoise = vfmaq_f32(vnoise, err4, err4);
                        veq = vfmaq_f32(veq, qv4, qv4);
                        {
                            int32x2_t const ev = vuzp1_s32(vget_low_s32(a4), vget_high_s32(a4));
                            int32x2_t const od = vuzp2_s32(vget_low_s32(a4), vget_high_s32(a4));
                            uint64_t const pk = vget_lane_u64(vreinterpret_u64_s32(vadd_s32(vshl_n_s32(ev, 4), od)), 0);
                            acc0 += pack[(uint32_t) pk];
                            acc1 += pack[pk >> 32];
                        }
                    }
                    d0a = (vmaxvq_u32(vd0) != 0);
                    ns = vaddvq_f32(vnoise);
                    eqv = vaddvq_f32(veq);
                    acc0 += acc1;
                    if (i + 2 <= n) {
                        float const x0 = xp[i] * istep, x1 = xp[i + 1] * istep;
                        int const a0 = (x0 >= t0_s) + (x0 >= t1_s);
                        int const a1 = (x1 >= t0_s) + (x1 >= t1_s);
                        float const qv0 = a0 == 2 ? s2 : (a0 ? step : 0.0f);
                        float const qv1 = a1 == 2 ? s2 : (a1 ? step : 0.0f);
                        float const e0 = ax[i] - qv0, e1 = ax[i + 1] - qv1;
                        d0a |= (a0 ^ ix0[i]) | (a1 ^ ix0[i + 1]);
                        ns += e0 * e0 + e1 * e1;
                        eqv += qv0 * qv0 + qv1 * qv1;
                        acc0 += pack[a0 * 16 + a1];
                    }
                    *mxa = 2;
                    *same_out = !d0a;
                    *noise_out = ns;
                    *eq_out = eqv;
                    {
                        int bits = (int) (acc0 & FQ_HMASK);
                        int const b1 = (int) ((acc0 >> 21) & FQ_HMASK);
                        int const b2 = (int) (acc0 >> 42);
                        if (b1 < bits) bits = b1;
                        if (b2 < bits) bits = b2;
                        return bits;
                    }
                }
                else if (mx_pred == 1) {
                    static const uint32_t bw[4] = { 8u, 4u, 2u, 1u };
                    uint32x4_t const vbw = vld1q_u32(bw);
                    int32x4_t vnz = vdupq_n_s32(0);
                    uint64_t acc = 0;
                    int     cnt_ones, b0, a1, a2, mn;
                    float   ns;
                    for (; i + 4 <= n; i += 4) {
                        float32x4_t const x4 = vmulq_f32(vld1q_f32(xp + i), vistep);
                        uint32x4_t const m1 = vcgeq_f32(x4, vt0);
                        uint32_t const ma = vaddvq_u32(vandq_u32(m1, vbw));
                        int32x4_t const a4 = vnegq_s32(vreinterpretq_s32_u32(m1));
                        float32x4_t const qv4 = vbslq_f32(m1, vs1, vzero);
                        float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                        vnz = vaddq_s32(vnz, a4);
                        vd0 = vorrq_u32(vd0, vreinterpretq_u32_s32(veorq_s32(a4, vld1q_s32(ix0 + i))));
                        vnoise = vfmaq_f32(vnoise, err4, err4);
                        acc += fq_mx1_pack[ma];
                    }
                    cnt_ones = vaddvq_s32(vnz);
                    d0a = (vmaxvq_u32(vd0) != 0);
                    ns = vaddvq_f32(vnoise);
                    b0 = (int) (acc & FQ_HMASK);
                    a1 = (int) ((acc >> 21) & FQ_HMASK);
                    a2 = (int) (acc >> 42);
                    if (i + 2 <= n) {
                        int const q0 = xp[i] * istep >= t0_s ? 1 : 0;
                        int const q1 = xp[i + 1] * istep >= t0_s ? 1 : 0;
                        float const e0 = ax[i] - (q0 ? step : 0.0f);
                        float const e1 = ax[i + 1] - (q1 ? step : 0.0f);
                        int const p = (q0 * 2 + q1) * 4;
                        cnt_ones += q0 + q1;
                        d0a |= (q0 ^ ix0[i]) | (q1 ^ ix0[i + 1]);
                        ns += e0 * e0 + e1 * e1;
                        b0 += (int) ht[1].hlen[q0 * 2 + q1];
                        a1 += (t32l[p] + 1) / 2;
                        a2 += (t33l[p] + 1) / 2;
                    }
                    *mxa = (cnt_ones > 0) ? 1 : 0;
                    *same_out = !d0a;
                    *noise_out = ns;
                    *eq_out = (float) cnt_ones * (step * step);
                    if (cnt_ones == 0)
                        return 0;
                    mn = a2 < a1 ? a2 : a1;
                    return mn < b0 ? mn : b0;
                }
            }
#endif
            float32x4_t const vt1 = vdupq_n_f32(2.0f - rhoa * adj43[1]);
            float32x4_t const vs2 = vdupq_n_f32(step * pow43[2]);
            for (; i + 4 <= n; i += 4) {
                float32x4_t const x4 = vmulq_f32(vld1q_f32(xp + i), vistep);
                uint32x4_t const m1 = vcgeq_f32(x4, vt0);
                uint32x4_t const m2 = vcgeq_f32(x4, vt1);
                int32x4_t const a4 = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1), vreinterpretq_s32_u32(m2)));
                float32x4_t const qv4 = vbslq_f32(m2, vs2, vbslq_f32(m1, vs1, vzero));
                float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                vst1q_s32(ixa + i, a4);
                vma = vmaxq_s32(vma, a4);
                vd0 = vorrq_u32(vd0, vreinterpretq_u32_s32(veorq_s32(a4, vld1q_s32(ix0 + i))));
                vnoise = vfmaq_f32(vnoise, err4, err4);
                veq = vfmaq_f32(veq, qv4, qv4);
            }
        }
        else {
            float32x4_t const vt1 = vdupq_n_f32(2.0f - rhoa * adj43[1]);
            float32x4_t const vt2 = vdupq_n_f32(3.0f - rhoa * adj43[2]);
            float32x4_t const vt3 = vdupq_n_f32(4.0f - rhoa * adj43[3]);
            float32x4_t const vs2 = vdupq_n_f32(step * pow43[2]);
            float32x4_t const vs3 = vdupq_n_f32(step * pow43[3]);
            float32x4_t const vs4 = vdupq_n_f32(step * pow43[4]);
            for (; i + 4 <= n; i += 4) {
                float32x4_t const x4 = vmulq_f32(vld1q_f32(xp + i), vistep);
                uint32x4_t const m1 = vcgeq_f32(x4, vt0);
                uint32x4_t const m2 = vcgeq_f32(x4, vt1);
                uint32x4_t const m3 = vcgeq_f32(x4, vt2);
                uint32x4_t const m4 = vcgeq_f32(x4, vt3);
                int32x4_t const a4 = vnegq_s32(vaddq_s32(
                    vaddq_s32(vreinterpretq_s32_u32(m1), vreinterpretq_s32_u32(m2)),
                    vaddq_s32(vreinterpretq_s32_u32(m3), vreinterpretq_s32_u32(m4))));
                float32x4_t qv4 = vbslq_f32(m1, vs1, vzero);
                qv4 = vbslq_f32(m2, vs2, qv4);
                qv4 = vbslq_f32(m3, vs3, qv4);
                qv4 = vbslq_f32(m4, vs4, qv4);
                float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                vst1q_s32(ixa + i, a4);
                vma = vmaxq_s32(vma, a4);
                vd0 = vorrq_u32(vd0, vreinterpretq_u32_s32(veorq_s32(a4, vld1q_s32(ix0 + i))));
                vnoise = vfmaq_f32(vnoise, err4, err4);
                veq = vfmaq_f32(veq, qv4, qv4);
            }
        }
        ma = vmaxvq_s32(vma);
        d0a = vmaxvq_u32(vd0) != 0;
        noise0 = vaddvq_f32(vnoise);
        eq0 = vaddvq_f32(veq);
    }
#else
    (void) mxp;
#endif
    for (; i + 1 < n; i += 2) {
        float const x0 = xp[i] * istep, x1 = xp[i + 1] * istep;
        int const a0 = (int) (x0 + rhoa * adj43[(int) x0]);
        int const a1 = (int) (x1 + rhoa * adj43[(int) x1]);
        float const qv0 = pow43[a0] * step, qv1 = pow43[a1] * step;
        float const t0 = ax[i] - qv0, t1 = ax[i + 1] - qv1;
        ixa[i] = a0; ixa[i + 1] = a1;
        ma = a0 > ma ? a0 : ma;
        ma = a1 > ma ? a1 : ma;
        d0a |= (a0 ^ ix0[i]) | (a1 ^ ix0[i + 1]);
        noise0 += t0 * t0; noise1 += t1 * t1;
        eq0 += qv0 * qv0; eq1 += qv1 * qv1;
    }
    if (i < n) {
        float const x0 = xp[i] * istep;
        int const a0 = (int) (x0 + rhoa * adj43[(int) x0]);
        float const qv0 = pow43[a0] * step;
        float const t0 = ax[i] - qv0;
        ixa[i] = a0;
        ma = a0 > ma ? a0 : ma;
        d0a |= a0 ^ ix0[i];
        noise0 += t0 * t0;
        eq0 += qv0 * qv0;
    }
    *mxa = ma;
    *same_out = !d0a;
    *noise_out = noise0 + noise1;
    *eq_out = eq0 + eq1;
    return -1;
}

/* Branchless dead-zone quantization for both rhoa and rhob (NEON fast path when mxp*istep < 4) */
static inline void
fq_quant_band_two(const FLOAT * restrict xp, int n, int s, float mxp, float rhoa, float rhob, const int * restrict ix0,
                  int * restrict ixa, int * restrict ixb, int *mxa, int *mxb, int *same)
{
    float const istep = fq_istep[s + FQ_SOFF];
    int     i = 0, ma = 0, mb = 0, d0a = 0, d0b = 0, dab = 0;
#ifdef FQ_NEON
    float const mx_x = mxp * istep;
    if (mx_x < 4.0f) {
        float32x4_t const vistep = vdupq_n_f32(istep);
        float32x4_t const va0 = vdupq_n_f32(1.0f - rhoa * adj43[0]);
        float32x4_t const vb0 = vdupq_n_f32(1.0f - rhob * adj43[0]);
        int32x4_t vma = vdupq_n_s32(0), vmb = vdupq_n_s32(0);
        uint32x4_t vd0a = vdupq_n_u32(0), vd0b = vdupq_n_u32(0), vdab = vdupq_n_u32(0);
        if (mx_x < 1.0f) {
            float32x4_t const vtha = vdupq_n_f32((1.0f - rhoa * adj43[0]) * fq_step34[s + FQ_SOFF]);
            float32x4_t const vthb = vdupq_n_f32((1.0f - rhob * adj43[0]) * fq_step34[s + FQ_SOFF]);
            for (; i + 4 <= n; i += 4) {
                float32x4_t const xp4 = vld1q_f32(xp + i);
                int32x4_t const q04 = vld1q_s32(ix0 + i);
                int32x4_t const a4 = vnegq_s32(vreinterpretq_s32_u32(vcgeq_f32(xp4, vtha)));
                int32x4_t const b4 = vnegq_s32(vreinterpretq_s32_u32(vcgeq_f32(xp4, vthb)));
                vst1q_s32(ixa + i, a4); vst1q_s32(ixb + i, b4);
                vma = vmaxq_s32(vma, a4); vmb = vmaxq_s32(vmb, b4);
                vd0a = vorrq_u32(vd0a, vreinterpretq_u32_s32(veorq_s32(a4, q04)));
                vd0b = vorrq_u32(vd0b, vreinterpretq_u32_s32(veorq_s32(b4, q04)));
                vdab = vorrq_u32(vdab, vreinterpretq_u32_s32(veorq_s32(a4, b4)));
            }
        }
        else if (mx_x < 2.0f) {
            float32x4_t const va1 = vdupq_n_f32(2.0f - rhoa * adj43[1]);
            float32x4_t const vb1 = vdupq_n_f32(2.0f - rhob * adj43[1]);
            for (; i + 4 <= n; i += 4) {
                float32x4_t const x4 = vmulq_f32(vld1q_f32(xp + i), vistep);
                int32x4_t const q04 = vld1q_s32(ix0 + i);
                int32x4_t const a4 = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(vcgeq_f32(x4, va0)), vreinterpretq_s32_u32(vcgeq_f32(x4, va1))));
                int32x4_t const b4 = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(vcgeq_f32(x4, vb0)), vreinterpretq_s32_u32(vcgeq_f32(x4, vb1))));
                vst1q_s32(ixa + i, a4); vst1q_s32(ixb + i, b4);
                vma = vmaxq_s32(vma, a4); vmb = vmaxq_s32(vmb, b4);
                vd0a = vorrq_u32(vd0a, vreinterpretq_u32_s32(veorq_s32(a4, q04)));
                vd0b = vorrq_u32(vd0b, vreinterpretq_u32_s32(veorq_s32(b4, q04)));
                vdab = vorrq_u32(vdab, vreinterpretq_u32_s32(veorq_s32(a4, b4)));
            }
        }
        else {
            float32x4_t const va1 = vdupq_n_f32(2.0f - rhoa * adj43[1]), va2 = vdupq_n_f32(3.0f - rhoa * adj43[2]), va3 = vdupq_n_f32(4.0f - rhoa * adj43[3]);
            float32x4_t const vb1 = vdupq_n_f32(2.0f - rhob * adj43[1]), vb2 = vdupq_n_f32(3.0f - rhob * adj43[2]), vb3 = vdupq_n_f32(4.0f - rhob * adj43[3]);
            for (; i + 4 <= n; i += 4) {
                float32x4_t const x4 = vmulq_f32(vld1q_f32(xp + i), vistep);
                int32x4_t const q04 = vld1q_s32(ix0 + i);
                int32x4_t const a4 = vnegq_s32(vaddq_s32(
                    vaddq_s32(vreinterpretq_s32_u32(vcgeq_f32(x4, va0)), vreinterpretq_s32_u32(vcgeq_f32(x4, va1))),
                    vaddq_s32(vreinterpretq_s32_u32(vcgeq_f32(x4, va2)), vreinterpretq_s32_u32(vcgeq_f32(x4, va3)))));
                int32x4_t const b4 = vnegq_s32(vaddq_s32(
                    vaddq_s32(vreinterpretq_s32_u32(vcgeq_f32(x4, vb0)), vreinterpretq_s32_u32(vcgeq_f32(x4, vb1))),
                    vaddq_s32(vreinterpretq_s32_u32(vcgeq_f32(x4, vb2)), vreinterpretq_s32_u32(vcgeq_f32(x4, vb3)))));
                vst1q_s32(ixa + i, a4); vst1q_s32(ixb + i, b4);
                vma = vmaxq_s32(vma, a4); vmb = vmaxq_s32(vmb, b4);
                vd0a = vorrq_u32(vd0a, vreinterpretq_u32_s32(veorq_s32(a4, q04)));
                vd0b = vorrq_u32(vd0b, vreinterpretq_u32_s32(veorq_s32(b4, q04)));
                vdab = vorrq_u32(vdab, vreinterpretq_u32_s32(veorq_s32(a4, b4)));
            }
        }
        ma = vmaxvq_s32(vma);
        mb = vmaxvq_s32(vmb);
        d0a = vmaxvq_u32(vd0a) != 0;
        d0b = vmaxvq_u32(vd0b) != 0;
        dab = vmaxvq_u32(vdab) != 0;
    }
#else
    (void) mxp;
#endif
    for (; i < n; i++) {
        float const x = xp[i] * istep;
        float const t = adj43[(int) x];
        int const a = (int) (x + rhoa * t);
        int const b = (int) (x + rhob * t);
        ixa[i] = a;
        ixb[i] = b;
        ma = a > ma ? a : ma;
        mb = b > mb ? b : mb;
        d0a |= a ^ ix0[i];
        d0b |= b ^ ix0[i];
        dab |= a ^ b;
    }
    *mxa = ma;
    *mxb = mb;
    same[0] = !d0a;
    same[1] = !d0b;
    same[2] = !dab;
}

/* noise of a quantized band using precomputed ax[i] = fabsf(xr[i]);
   pure 4-wide NEON when mx <= 4 (zero pow43 table lookups!) */
static inline float
fq_noise_band_ax_mx(const float * restrict ax, const int * restrict ix, int n, int s, int mx, float *eq)
{
    float const step = fq_step[s + FQ_SOFF];
    float   noise0 = 0.0f, noise1 = 0.0f, e0 = 0.0f, e1 = 0.0f;
    int     i = 0;
#ifdef FQ_NEON
    if (mx <= 4) {
        float32x4_t const vzero = vdupq_n_f32(0.0f);
        float32x4_t const vs1 = vdupq_n_f32(step);
        float32x4_t vnoise = vzero, veq = vzero;
        if (mx == 1) {
            int32x4_t const v1 = vdupq_n_s32(1);
            for (; i + 4 <= n; i += 4) {
                uint32x4_t const m1 = vceqq_s32(vld1q_s32(ix + i), v1);
                float32x4_t const q4 = vbslq_f32(m1, vs1, vzero);
                float32x4_t const t4 = vsubq_f32(vld1q_f32(ax + i), q4);
                vnoise = vfmaq_f32(vnoise, t4, t4);
                veq = vfmaq_f32(veq, q4, q4);
            }
        }
        else if (mx == 2) {
            int32x4_t const v1 = vdupq_n_s32(1), v2 = vdupq_n_s32(2);
            float32x4_t const vs2 = vdupq_n_f32(step * pow43[2]);
            for (; i + 4 <= n; i += 4) {
                int32x4_t const qi = vld1q_s32(ix + i);
                float32x4_t q4 = vbslq_f32(vceqq_s32(qi, v1), vs1, vzero);
                q4 = vbslq_f32(vceqq_s32(qi, v2), vs2, q4);
                float32x4_t const t4 = vsubq_f32(vld1q_f32(ax + i), q4);
                vnoise = vfmaq_f32(vnoise, t4, t4);
                veq = vfmaq_f32(veq, q4, q4);
            }
        }
        else {
            int32x4_t const v1 = vdupq_n_s32(1), v2 = vdupq_n_s32(2), v3 = vdupq_n_s32(3), v4 = vdupq_n_s32(4);
            float32x4_t const vs2 = vdupq_n_f32(step * pow43[2]);
            float32x4_t const vs3 = vdupq_n_f32(step * pow43[3]);
            float32x4_t const vs4 = vdupq_n_f32(step * pow43[4]);
            for (; i + 4 <= n; i += 4) {
                int32x4_t const qi = vld1q_s32(ix + i);
                float32x4_t q4 = vbslq_f32(vceqq_s32(qi, v1), vs1, vzero);
                q4 = vbslq_f32(vceqq_s32(qi, v2), vs2, q4);
                q4 = vbslq_f32(vceqq_s32(qi, v3), vs3, q4);
                q4 = vbslq_f32(vceqq_s32(qi, v4), vs4, q4);
                float32x4_t const t4 = vsubq_f32(vld1q_f32(ax + i), q4);
                vnoise = vfmaq_f32(vnoise, t4, t4);
                veq = vfmaq_f32(veq, q4, q4);
            }
        }
        noise0 = vaddvq_f32(vnoise);
        e0 = vaddvq_f32(veq);
    }
#ifdef FQ_A64
    else if (mx <= 15) {
        static const uint8_t dup_idx[16] = { 0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12 };
        static const uint8_t add_idx[16] = { 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3 };
        uint8x16x4_t const t_pow = vld1q_u8_x4((const uint8_t *) pow43);
        uint8x16_t const vdup = vld1q_u8(dup_idx);
        uint8x16_t const vadd = vld1q_u8(add_idx);
        float32x4_t const vstep = vdupq_n_f32(step);
        float32x4_t vnoise = vdupq_n_f32(0.0f), veq = vdupq_n_f32(0.0f);
        for (; i + 4 <= n; i += 4) {
            uint32x4_t const qf = vreinterpretq_u32_s32(vld1q_s32(ix + i));
            fq_tbl_idx_t const bif = FQ_TBL_IDX(qf, vdup, vadd);
            float32x4_t const q4 = vmulq_f32(FQ_TBL_F32(t_pow, bif), vstep);
            float32x4_t const t4 = vsubq_f32(vld1q_f32(ax + i), q4);
            vnoise = vfmaq_f32(vnoise, t4, t4);
            veq = vfmaq_f32(veq, q4, q4);
        }
        noise0 = vaddvq_f32(vnoise);
        e0 = vaddvq_f32(veq);
    }
#endif
#else
    (void) mx;
#endif
    for (; i + 1 < n; i += 2) {
        float const q0 = pow43[ix[i]] * step;
        float const q1 = pow43[ix[i + 1]] * step;
        float const t0 = ax[i] - q0;
        float const t1 = ax[i + 1] - q1;
        noise0 += t0 * t0;
        noise1 += t1 * t1;
        e0 += q0 * q0;
        e1 += q1 * q1;
    }
    if (i < n) {
        float const q0 = pow43[ix[i]] * step;
        float const t0 = ax[i] - q0;
        noise0 += t0 * t0;
        e0 += q0 * q0;
    }
    *eq = e0 + e1;
    return noise0 + noise1;
}

static inline float
fq_noise_band_ax(const float * restrict ax, const int * restrict ix, int n, int s, float *eq)
{
    return fq_noise_band_ax_mx(ax, ix, n, s, 99, eq);
}

/* noise of a quantized band; also returns the energy of the quantized band */
static inline float
fq_noise_band(const FLOAT * xr, const int *ix, int n, int s, float *eq)
{
    float const step = fq_step[s + FQ_SOFF];
    float   noise = 0, e = 0;
    int     i;
    for (i = 0; i < n; i++) {
        float const q = pow43[ix[i]] * step;
        float const t = fabsf(xr[i]) - q;
        noise += t * t;
        e += q * q;
    }
    *eq = e;
    return noise;
}

/*
 * Fast energy-preserving rounding: division-free threshold, O(n) single-pass
 * argmax when need == 1, zero-copy when no candidates exist, incremental noise/eq.
 */
static int
fq_preserve_energy_fast(const flame_params_t * fp, const FLOAT * xp, const float *ax, int n, int s,
                        float en, float eq, const int *ix0, int *ix_out, int *raised_out, float *noise_io, float *eq_io)
{
    float const step = fq_step[s + FQ_SOFF];
    float const step2 = step * step;
    int     need = (int) ((en - eq) / step2 + 0.5f);
    float const thresh = fp->tau * fq_step34[s + FQ_SOFF];
    int     cand_i[SAMPLES_PER_GRANULE], nc = 0, i, raised = 0;
    float   cand_x[SAMPLES_PER_GRANULE];
    if (need <= 0 || fp->tau <= 0)
        return 0;
    if (need == 1) {
        int     best_i = -1;
        float   best_v = thresh;
#ifdef FQ_NEON
        static const int32_t init_idx[4] = { 0, 1, 2, 3 };
        float32x4_t const vneg = vdupq_n_f32(-1.0f);
        float32x4_t const vthr = vdupq_n_f32(thresh);
        int32x4_t const v0 = vdupq_n_s32(0), vstep4 = vdupq_n_s32(4);
        float32x4_t vmax = vneg;
        int32x4_t vbi = vdupq_n_s32(-1), vci = vld1q_s32(init_idx);
        for (i = 0; i + 4 <= n; i += 4) {
            float32x4_t const xp4 = vld1q_f32(xp + i);
            uint32x4_t const m = vandq_u32(vceqq_s32(vld1q_s32(ix0 + i), v0), vcgeq_f32(xp4, vthr));
            float32x4_t const cand = vbslq_f32(m, xp4, vneg);
            uint32x4_t const gt = vcgtq_f32(cand, vmax);
            vmax = vbslq_f32(gt, cand, vmax);
            vbi = vbslq_s32(gt, vci, vbi);
            vci = vaddq_s32(vci, vstep4);
        }
        {
            float   vm_arr[4];
            int32_t bi_arr[4];
            int     lane;
            float   vm = -1.0f;
            vst1q_f32(vm_arr, vmax);
            vst1q_s32(bi_arr, vbi);
            for (lane = 0; lane < 4; lane++) {
                if (bi_arr[lane] >= 0 && (vm_arr[lane] > vm || (vm_arr[lane] == vm && (best_i < 0 || bi_arr[lane] < best_i)))) {
                    vm = vm_arr[lane];
                    best_i = bi_arr[lane];
                }
            }
            for (; i < n; i++)
                if (ix0[i] == 0 && xp[i] >= thresh && (best_i < 0 || xp[i] > vm)) {
                    vm = xp[i];
                    best_i = i;
                }
            best_v = vm;
        }
#else
        for (i = 0; i < n; i++) {
            if (ix0[i] == 0 && xp[i] >= best_v) {
                if (best_i < 0 || xp[i] > best_v) {
                    best_v = xp[i];
                    best_i = i;
                }
            }
        }
#endif
        (void) best_v;
        if (best_i < 0)
            return 0;
        if (ix_out) {
            if (ix_out != ix0)
                memcpy(ix_out, ix0, n * sizeof(int));
            ix_out[best_i] = 1;
        }
        if (raised_out)
            raised_out[0] = best_i;
        if (ax && noise_io && eq_io) {
            float const axi = ax[best_i];
            float const dn = (axi - step) * (axi - step) - axi * axi;
            *noise_io = Max(0.0f, *noise_io + dn);
            *eq_io = *eq_io + step2;
        }
        return 1;
    }
#ifdef FQ_NEON
    {
        static const uint32_t bweights0[4] = { 1u, 2u, 4u, 8u };
        static const uint32_t bweights1[4] = { 16u, 32u, 64u, 128u };
        uint32x4_t const vw0 = vld1q_u32(bweights0), vw1 = vld1q_u32(bweights1);
        float32x4_t const vthr = vdupq_n_f32(thresh);
        int32x4_t const v0 = vdupq_n_s32(0);
        for (i = 0; i + 8 <= n; i += 8) {
            uint32x4_t const m0 = vandq_u32(vceqq_s32(vld1q_s32(ix0 + i), v0), vcgeq_f32(vld1q_f32(xp + i), vthr));
            uint32x4_t const m1 = vandq_u32(vceqq_s32(vld1q_s32(ix0 + i + 4), v0), vcgeq_f32(vld1q_f32(xp + i + 4), vthr));
            uint32_t bits = vaddvq_u32(vorrq_u32(vandq_u32(m0, vw0), vandq_u32(m1, vw1)));
            while (bits) {
                int const bpos = __builtin_ctz(bits);
                cand_i[nc] = i + bpos;
                cand_x[nc] = xp[i + bpos];
                nc++;
                bits &= bits - 1;
            }
        }
        for (; i + 4 <= n; i += 4) {
            uint32x4_t const m0 = vandq_u32(vceqq_s32(vld1q_s32(ix0 + i), v0), vcgeq_f32(vld1q_f32(xp + i), vthr));
            uint32_t bits = vaddvq_u32(vandq_u32(m0, vw0));
            while (bits) {
                int const bpos = __builtin_ctz(bits);
                cand_i[nc] = i + bpos;
                cand_x[nc] = xp[i + bpos];
                nc++;
                bits &= bits - 1;
            }
        }
        for (; i < n; i++) {
            if (ix0[i] == 0 && xp[i] >= thresh) {
                cand_i[nc] = i;
                cand_x[nc] = xp[i];
                nc++;
            }
        }
    }
#else
    for (i = 0; i < n; i++) {
        if (ix0[i] == 0 && xp[i] >= thresh) {
            cand_i[nc] = i;
            cand_x[nc] = xp[i];
            nc++;
        }
    }
#endif
    if (nc == 0)
        return 0;
    if (ix_out && ix_out != ix0)
        memcpy(ix_out, ix0, n * sizeof(int));
    if (nc <= need) {
        float   dn = 0.0f;
        for (i = 0; i < nc; i++) {
            int const bi = cand_i[i];
            if (ix_out)
                ix_out[bi] = 1;
            if (raised_out)
                raised_out[i] = bi;
            if (ax) {
                float const axi = ax[bi];
                dn += (axi - step) * (axi - step) - axi * axi;
            }
        }
        if (noise_io && eq_io) {
            *noise_io = Max(0.0f, *noise_io + dn);
            *eq_io = *eq_io + (float) nc * step2;
        }
        return nc;
    }
    {
        float   dn = 0.0f;
        while (need > 0) {
            int     best_k = 0;
            float   best_v = cand_x[0];
            int     bi;
            for (i = 1; i < nc; i++) {
                if (cand_x[i] > best_v) {
                    best_v = cand_x[i];
                    best_k = i;
                }
            }
            bi = cand_i[best_k];
            if (ix_out)
                ix_out[bi] = 1;
            if (raised_out)
                raised_out[raised] = bi;
            if (ax) {
                float const axi = ax[bi];
                dn += (axi - step) * (axi - step) - axi * axi;
            }
            cand_i[best_k] = cand_i[nc - 1];
            cand_x[best_k] = cand_x[nc - 1];
            nc--;
            raised++;
            need--;
        }
        if (noise_io && eq_io) {
            *noise_io = Max(0.0f, *noise_io + dn);
            *eq_io = *eq_io + (float) raised * step2;
        }
        return raised;
    }
}

static int
fq_preserve_energy(const flame_params_t * fp, const FLOAT * xp, int n, int s, float en, float eq, int *ix)
{
    return fq_preserve_energy_fast(fp, xp, NULL, n, s, en, eq, ix, ix, NULL, NULL, NULL);
}

/* quantizes a band the way variant v does */

/* Quad-clustered smooth count1 HF airiness quantizer: clamps lines to |q| <= 1
   (keeping the band inside count1) and raises top zeroed lines weighted by MP3
   count1 4-tuple occupancy so diffuse high-frequency shimmer matches band energy
   without expanding big_values or introducing isolated q >= 2 birdie spikes. */
static inline float
fq_air_hash01(unsigned int seed, int idx)
{
    unsigned int x = seed ^ ((unsigned int) idx * 2654435761u);
    x ^= x >> 16;
    x *= 2246822519u;
    x ^= x >> 13;
    return (float) (x & 0xFFFFu) * (1.0f / 65536.0f);
}

typedef struct {
    int     nq;
    int     has_dith;
    unsigned char ord[SAMPLES_PER_GRANULE / 4 + 4];
    unsigned char len[SAMPLES_PER_GRANULE / 4 + 4];
    uint16_t idx[SAMPLES_PER_GRANULE / 4 + 4][4];
    float   xp[SAMPLES_PER_GRANULE / 4 + 4][4];
    float   dith[SAMPLES_PER_GRANULE / 4 + 4][4];
    float   xpd[SAMPLES_PER_GRANULE / 4 + 4][4];
} fq_air_quads;

static void
fq_air_quads_init(fq_air_quads * aq, const FLOAT * restrict xp, int n, int band_start,
                  unsigned int air_seed, float air_dith_amt, float min_xp_cut)
{
    int const off = band_start & 3;
    int const use_d = (air_dith_amt > 0.001f);
    int     ii = 0, nq = 0;
    float   max_xp[SAMPLES_PER_GRANULE / 4 + 4];
    aq->has_dith = use_d;
    while (ii < n) {
        int const cnt = (ii == 0 && off != 0) ? Min(4 - off, n) : Min(4, n - ii);
        int     m;
        float   vx[4];
        uint16_t vi[4];
        if (cnt == 4) {
#if defined(FQ_NEON) && defined(FQ_A64)
            if (vmaxvq_f32(vld1q_f32(xp + ii)) < min_xp_cut) {
                ii += 4;
                continue;
            }
#else
            if (xp[ii] < min_xp_cut && xp[ii + 1] < min_xp_cut
                && xp[ii + 2] < min_xp_cut && xp[ii + 3] < min_xp_cut) {
                ii += 4;
                continue;
            }
#endif
        }
        aq->len[nq] = (unsigned char) cnt;
        if (cnt == 4) {
            float   t;
            uint16_t ti;
            vx[0] = xp[ii];     vi[0] = (uint16_t) ii;
            vx[1] = xp[ii + 1]; vi[1] = (uint16_t) (ii + 1);
            vx[2] = xp[ii + 2]; vi[2] = (uint16_t) (ii + 2);
            vx[3] = xp[ii + 3]; vi[3] = (uint16_t) (ii + 3);
            /* 5-comparator branchless-friendly sorting network (descending) */
            if (vx[0] < vx[1]) { t = vx[0]; vx[0] = vx[1]; vx[1] = t; ti = vi[0]; vi[0] = vi[1]; vi[1] = ti; }
            if (vx[2] < vx[3]) { t = vx[2]; vx[2] = vx[3]; vx[3] = t; ti = vi[2]; vi[2] = vi[3]; vi[3] = ti; }
            if (vx[0] < vx[2]) { t = vx[0]; vx[0] = vx[2]; vx[2] = t; ti = vi[0]; vi[0] = vi[2]; vi[2] = ti; }
            if (vx[1] < vx[3]) { t = vx[1]; vx[1] = vx[3]; vx[3] = t; ti = vi[1]; vi[1] = vi[3]; vi[3] = ti; }
            if (vx[1] < vx[2]) { t = vx[1]; vx[1] = vx[2]; vx[2] = t; ti = vi[1]; vi[1] = vi[2]; vi[2] = ti; }
            aq->xp[nq][0] = vx[0]; aq->xp[nq][1] = vx[1]; aq->xp[nq][2] = vx[2]; aq->xp[nq][3] = vx[3];
            aq->idx[nq][0] = vi[0]; aq->idx[nq][1] = vi[1]; aq->idx[nq][2] = vi[2]; aq->idx[nq][3] = vi[3];
            if (use_d) {
#ifdef FQ_NEON
                uint32_t const idx4[4] = {
                    (uint32_t) (band_start + vi[0]), (uint32_t) (band_start + vi[1]),
                    (uint32_t) (band_start + vi[2]), (uint32_t) (band_start + vi[3])
                };
                uint32x4_t xh = veorq_u32(vdupq_n_u32(air_seed), vmulq_n_u32(vld1q_u32(idx4), 2654435761u));
                float32x4_t h01, dv, xv;
                xh = veorq_u32(xh, vshrq_n_u32(xh, 16));
                xh = vmulq_n_u32(xh, 2246822519u);
                xh = veorq_u32(xh, vshrq_n_u32(xh, 13));
                h01 = vmulq_n_f32(vcvtq_f32_u32(vandq_u32(xh, vdupq_n_u32(0xFFFFu))), 1.0f / 65536.0f);
                dv = vfmaq_n_f32(vdupq_n_f32(1.0f), vsubq_f32(h01, vdupq_n_f32(0.5f)), air_dith_amt);
                xv = vld1q_f32(vx);
                vst1q_f32(aq->dith[nq], dv);
                vst1q_f32(aq->xpd[nq], vmulq_f32(xv, dv));
#else
                float const d0 = 1.0f + air_dith_amt * (fq_air_hash01(air_seed, band_start + vi[0]) - 0.5f);
                float const d1 = 1.0f + air_dith_amt * (fq_air_hash01(air_seed, band_start + vi[1]) - 0.5f);
                float const d2 = 1.0f + air_dith_amt * (fq_air_hash01(air_seed, band_start + vi[2]) - 0.5f);
                float const d3 = 1.0f + air_dith_amt * (fq_air_hash01(air_seed, band_start + vi[3]) - 0.5f);
                aq->dith[nq][0] = d0; aq->dith[nq][1] = d1; aq->dith[nq][2] = d2; aq->dith[nq][3] = d3;
                aq->xpd[nq][0] = vx[0] * d0; aq->xpd[nq][1] = vx[1] * d1;
                aq->xpd[nq][2] = vx[2] * d2; aq->xpd[nq][3] = vx[3] * d3;
#endif
            }
        }
        else {
            for (m = 0; m < cnt; m++) {
                float const v = xp[ii + m];
                uint16_t const id = (uint16_t) (ii + m);
                int     j = m;
                while (j > 0 && aq->xp[nq][j - 1] < v) {
                    aq->xp[nq][j] = aq->xp[nq][j - 1];
                    aq->idx[nq][j] = aq->idx[nq][j - 1];
                    j--;
                }
                aq->xp[nq][j] = v;
                aq->idx[nq][j] = id;
            }
            for (m = cnt; m < 4; m++) {
                aq->xp[nq][m] = -1.0f;
                aq->idx[nq][m] = 0;
            }
            if (use_d) {
                for (m = 0; m < cnt; m++) {
                    float const dv = 1.0f + air_dith_amt * (fq_air_hash01(air_seed, band_start + aq->idx[nq][m]) - 0.5f);
                    aq->dith[nq][m] = dv;
                    aq->xpd[nq][m] = aq->xp[nq][m] * dv;
                }
                for (; m < 4; m++) {
                    aq->dith[nq][m] = 1.0f;
                    aq->xpd[nq][m] = -1.0f;
                }
            }
        }
        max_xp[nq] = aq->xp[nq][0];
        aq->ord[nq] = (unsigned char) nq;
        ii += cnt;
        nq++;
    }
    aq->nq = nq;
    /* Insertion-sort only (max_xp, ord) pairs (5 bytes vs 36-byte row copies!) */
    {
        int     qi;
        for (qi = 1; qi < nq; qi++) {
            float const k0 = max_xp[qi];
            if (max_xp[qi - 1] < k0) {
                unsigned char const ko = aq->ord[qi];
                int     j = qi;
                while (j > 0 && max_xp[j - 1] < k0) {
                    max_xp[j] = max_xp[j - 1];
                    aq->ord[j] = aq->ord[j - 1];
                    j--;
                }
                max_xp[j] = k0;
                aq->ord[j] = ko;
            }
        }
    }
}

static int
fq_quant_air_c1_fast(const FLOAT * restrict xp, const float * restrict ax,
                     const int * restrict ix0_in, int mx0_in, float noise0_in, float eq0_in,
                     const fq_air_quads * restrict aq_in,
                     const float * restrict dith_mult, const float * restrict inv_xp,
                     int n, int s, int band_start, float en,
                     float target_frac, float thr_f, float quad_bias, unsigned int dither_seed,
                     float dither_amt, int quad_dyn, int * restrict ix, float *noise_out, float *eq_out,
                     uint64_t acc0_in, int last_nz0_in, int trim_rzero, int *bits_out)
{
    float const istep = fq_istep[s + FQ_SOFF];
    float const step = fq_step[s + FQ_SOFF];
    (void) inv_xp;
    float const step2 = step * step;
    float const thr_min = thr_f * fq_step34[s + FQ_SOFF];
    float   eq = 0.0f, noise = 0.0f;
    int     i = 0, nz = 0;
    int const fast_bits = (bits_out != NULL && ix0_in != NULL && mx0_in <= 1 && (n & 1) == 0 && (!trim_rzero || (n & 3) == 0));
    int const restore_ix = (fast_bits && ix == ix0_in);
    int const n4_fb = n & ~3;
    uint64_t acc = fast_bits ? (mx0_in == 1 ? acc0_in : (uint64_t) (n4_fb >> 2) * fq_mx1_pack[0]) : 0;
    int     last_nz = fast_bits ? (mx0_in == 1 && last_nz0_in >= 0 ? last_nz0_in : 0) : 0;
    uint16_t raised_rec[SAMPLES_PER_GRANULE];
    int     n_raised_rec = 0;
    unsigned char q_nz[SAMPLES_PER_GRANULE / 4 + 4];
    unsigned char q_len[SAMPLES_PER_GRANULE / 4 + 4];
    unsigned char q_pos[SAMPLES_PER_GRANULE / 4 + 4];
    float   q_sum[SAMPLES_PER_GRANULE / 4 + 4];
    uint16_t q_idx[SAMPLES_PER_GRANULE / 4 + 4][4];
    float   q_sc[SAMPLES_PER_GRANULE / 4 + 4][4];
    float   q_dt[SAMPLES_PER_GRANULE / 4 + 4][4];
    int     n_zero = 0;

    /* Fast Pass 1: branchless NEON quantization, noise, eq, and candidate mask extraction */
    if (ix0_in && mx0_in <= 1) {
        if (ix != ix0_in)
            memcpy(ix, ix0_in, (size_t) n * sizeof(int));
        noise = noise0_in;
        eq = eq0_in;
        nz = (step2 > 0.0f) ? (int) (eq0_in / step2 + 0.5f) : 0;
    }
    else if (ix0_in) {
#ifdef FQ_NEON
        float32x4_t const vzero = vdupq_n_f32(0.0f);
        float32x4_t const vstep = vdupq_n_f32(step);
        int32x4_t const izero = vdupq_n_s32(0);
        float32x4_t vnoise = vzero;
        int32x4_t vnz = izero;
        for (; i + 4 <= n; i += 4) {
            uint32x4_t const m1 = vcgtq_s32(vld1q_s32(ix0_in + i), izero);
            int32x4_t const q4 = vnegq_s32(vreinterpretq_s32_u32(m1));
            float32x4_t const qv4 = vbslq_f32(m1, vstep, vzero);
            float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
            vst1q_s32(ix + i, q4);
            vnz = vaddq_s32(vnz, q4);
            vnoise = vfmaq_f32(vnoise, err4, err4);
        }
        nz = vaddvq_s32(vnz);
        noise = vaddvq_f32(vnoise);
#endif
        for (; i < n; i++) {
            int const q = ix0_in[i] != 0;
            float const qv = q ? step : 0.0f;
            float const d = ax[i] - qv;
            ix[i] = q;
            nz += q;
            noise += d * d;
        }
        eq = (float) nz * step2;
    }
    else {
        float const a0 = adj43[0];
        for (i = 0; i < n; i++) {
            float const x = xp[i] * istep;
            int     q;
            if (x > 8190.0f)
                return -1;
            q = (x + a0 >= 1.0f) ? 1 : 0;
            ix[i] = q;
            if (q) {
                float const d = ax[i] - step;
                noise += d * d;
                nz++;
            }
            else {
                noise += ax[i] * ax[i];
            }
        }
        eq = (float) nz * step2;
    }

    {
        float const target_e = target_frac * en;
        int const max_nz = (n * 3) / 4;
        int const need = (int) ((target_e - eq) / step2 + 0.5f);
        if (need == 1 && nz < max_nz && aq_in && ix0_in && mx0_in <= 1) {
            /* Exact O(top_quads) single-pick fast path: zero array copies, zero sorting, zero heap! */
            float const th_q1_xp = fq_qthr[0] * fq_step34[s + FQ_SOFF];
            int const nq = aq_in->nq;
            int const use_qb = (quad_bias > 0.001f);
            int const use_dith = (dither_amt > 0.001f);
            int const has_d = aq_in->has_dith;
            float const qb_35 = 0.35f * quad_bias;
            float const one_m_qb = 1.0f - qb_35;
            float const qb_1 = 1.0f + quad_bias;
            float const qb_2 = 1.0f + quad_bias * 1.25f;
            float const max_mul = (use_qb ? qb_2 : 1.0f) * (use_dith ? (1.0f + 0.5f * dither_amt) : 1.0f);
            int     oi, best_bi = -1;
            float   best_sc = -1.0f;
            for (oi = 0; oi < nq; oi++) {
                int const qi = (int) aq_in->ord[oi];
                const float *const qx = aq_in->xp[qi];
                const uint16_t *const qid = aq_in->idx[qi];
                int     cnz, cend, m;
                if (qx[0] < thr_min || (best_bi >= 0 && qx[0] * max_mul < best_sc))
                    break;
                cnz = (qx[0] < th_q1_xp) ? 0
                    : ((qx[0] >= th_q1_xp) + (qx[1] >= th_q1_xp) + (qx[2] >= th_q1_xp) + (qx[3] >= th_q1_xp));
                cend = 1 + (qx[1] >= thr_min) + (qx[2] >= thr_min) + (qx[3] >= thr_min);
                if (cend <= cnz)
                    continue;
                if (cnz > 0) {
                    float const qb_nz = use_qb ? ((cnz >= 2) ? qb_2 : qb_1) : 1.0f;
                    if (use_dith && has_d) {
                        const float *const qxd = aq_in->xpd[qi];
                        for (m = cnz; m < cend; m++) {
                            float const scv = qxd[m] * qb_nz;
                            if (scv > best_sc) { best_sc = scv; best_bi = (int) qid[m]; }
                        }
                    }
                    else {
                        float const scv = qx[cnz] * qb_nz;
                        if (scv > best_sc) { best_sc = scv; best_bi = (int) qid[cnz]; }
                    }
                }
                else {
                    float   qsum_w = 0.0f;
                    if (use_qb) {
                        float qs = qx[0];
                        if (cend >= 2) { qs += qx[1]; if (cend >= 3) { qs += qx[2]; if (cend == 4) qs += qx[3]; } }
                        qsum_w = qb_35 * qs;
                    }
                    if (use_dith && has_d) {
                        const float *const qdt = aq_in->dith[qi];
                        for (m = 0; m < cend; m++) {
                            float const base = use_qb ? (one_m_qb * qx[m] + qsum_w) : qx[m];
                            float const scv = base * qdt[m];
                            if (scv > best_sc) { best_sc = scv; best_bi = (int) qid[m]; }
                        }
                    }
                    else {
                        float const scv = use_qb ? (one_m_qb * qx[0] + qsum_w) : qx[0];
                        if (scv > best_sc) { best_sc = scv; best_bi = (int) qid[0]; }
                    }
                }
            }
            if (best_bi >= 0) {
                if (fast_bits) {
                    if (restore_ix) raised_rec[n_raised_rec++] = (uint16_t) best_bi;
                    if (best_bi < n4_fb) {
                        int const q0 = best_bi & ~3;
                        acc -= fq_mx1_pack[(ix[q0] << 3) | (ix[q0 + 1] << 2) | (ix[q0 + 2] << 1) | ix[q0 + 3]];
                        ix[best_bi] = 1;
                        acc += fq_mx1_pack[(ix[q0] << 3) | (ix[q0 + 1] << 2) | (ix[q0 + 2] << 1) | ix[q0 + 3]];
                        if (q0 + 4 > last_nz) last_nz = q0 + 4;
                    }
                    else {
                        ix[best_bi] = 1;
                        last_nz = n;
                    }
                }
                else
                    ix[best_bi] = 1;
                noise += step2 - (2.0f * step) * ax[best_bi];
                eq += step2;
                nz++;
            }
        }
        else if (need > 0 && nz < max_nz) {
            /* Pre-sorted band quads fast path: fused scoring + exact top-lim early break! */
            int     na = 0, a, p, pre_scored = 0;
            if (aq_in) {
                float const th_q1_xp = fq_qthr[0] * fq_step34[s + FQ_SOFF];
                int const nq = aq_in->nq;
                int const has_d = aq_in->has_dith;
                int const fast_cnz = (ix0_in != NULL && mx0_in <= 1);
                int const use_qb = (quad_bias > 0.001f);
                int const use_dith = (dither_amt > 0.001f);
                float const qb_35 = 0.35f * quad_bias;
                float const one_m_qb = 1.0f - qb_35;
                float const qb_1 = 1.0f + quad_bias;
                float const qb_2 = 1.0f + quad_bias * 1.25f;
                int const lim_cap = Min(need, max_nz - nz);
                int const use_eb = (lim_cap <= 16);
                float const max_mul = (use_qb ? qb_2 : 1.0f) * (use_dith ? (1.0f + 0.5f * dither_amt) : 1.0f);
                float   top_v[16];
                int     n_top = 0;
                int     oi;
                pre_scored = 1;
                for (oi = 0; oi < nq; oi++) {
                    int const qi = (int) aq_in->ord[oi];
                    const float *const qx = aq_in->xp[qi];
                    const uint16_t *const qid = aq_in->idx[qi];
                    int     cnz, cend, len, m;
                    float   qsum = 0.0f;
                    if (qx[0] < thr_min || (use_eb && n_top == lim_cap && qx[0] * max_mul < top_v[lim_cap - 1]))
                        break;
                    if (qx[0] < th_q1_xp)
                        cnz = 0;
                    else if (fast_cnz)
                        cnz = (qx[0] >= th_q1_xp) + (qx[1] >= th_q1_xp) + (qx[2] >= th_q1_xp) + (qx[3] >= th_q1_xp);
                    else {
                        cnz = (ix[qid[0]] != 0)
                            + (qx[1] >= th_q1_xp && ix[qid[1]] != 0)
                            + (qx[2] >= th_q1_xp && ix[qid[2]] != 0)
                            + (qx[3] >= th_q1_xp && ix[qid[3]] != 0);
                        while (cnz < (int) aq_in->len[qi] && ix[qid[cnz]] != 0)
                            cnz++;
                    }
                    cend = 1 + (qx[1] >= thr_min) + (qx[2] >= thr_min) + (qx[3] >= thr_min);
                    len = cend - cnz;
                    if (len <= 0)
                        continue;
                    {
                        uint16_t *const di = q_idx[na];
                        float  *const ds = q_sc[na];
                        if (cnz > 0) {
                            float const qb_nz = use_qb ? ((cnz >= 2) ? qb_2 : qb_1) : 1.0f;
                            if (use_dith && has_d) {
                                const float *const qxd = aq_in->xpd[qi];
                                for (m = 0; m < len; m++) {
                                    di[m] = qid[cnz + m];
                                    ds[m] = qxd[cnz + m] * qb_nz;
                                }
                            }
                            else {
                                for (m = 0; m < len; m++) {
                                    float scv = qx[cnz + m] * qb_nz;
                                    di[m] = qid[cnz + m];
                                    if (use_dith)
                                        scv *= dith_mult ? dith_mult[di[m]]
                                             : (1.0f + dither_amt * (fq_air_hash01(dither_seed, band_start + di[m]) - 0.5f));
                                    ds[m] = scv;
                                }
                            }
                        }
                        else {
                            float qsum_w = 0.0f;
                            if (use_qb) {
                                qsum = qx[0];
                                if (len >= 2) { qsum += qx[1]; if (len >= 3) { qsum += qx[2]; if (len == 4) qsum += qx[3]; } }
                                qsum_w = qb_35 * qsum;
                            }
                            if (use_dith && has_d) {
                                const float *const qdt = aq_in->dith[qi];
                                for (m = 0; m < len; m++) {
                                    float const base = use_qb ? (one_m_qb * qx[m] + qsum_w) : qx[m];
                                    di[m] = qid[m];
                                    ds[m] = base * qdt[m];
                                }
                            }
                            else {
                                for (m = 0; m < len; m++) {
                                    float scv = use_qb ? (one_m_qb * qx[m] + qsum_w) : qx[m];
                                    di[m] = qid[m];
                                    if (use_dith)
                                        scv *= dith_mult ? dith_mult[di[m]]
                                             : (1.0f + dither_amt * (fq_air_hash01(dither_seed, band_start + di[m]) - 0.5f));
                                    ds[m] = scv;
                                }
                            }
                        }
                        if (use_dith && len > 1) {
                            for (m = 1; m < len; m++) {
                                float const vs = ds[m];
                                uint16_t const vi = di[m];
                                int     j = m;
                                while (j > 0 && ds[j - 1] < vs) {
                                    ds[j] = ds[j - 1];
                                    di[j] = di[j - 1];
                                    j--;
                                }
                                ds[j] = vs;
                                di[j] = vi;
                            }
                        }
                        if (use_eb) {
                            float const v0 = ds[0];
                            if (n_top < lim_cap) {
                                int j = n_top++;
                                while (j > 0 && top_v[j - 1] < v0) { top_v[j] = top_v[j - 1]; j--; }
                                top_v[j] = v0;
                            }
                            else if (v0 > top_v[lim_cap - 1]) {
                                int j = lim_cap - 1;
                                while (j > 0 && top_v[j - 1] < v0) { top_v[j] = top_v[j - 1]; j--; }
                                top_v[j] = v0;
                            }
                            else if (v0 < top_v[lim_cap - 1] && n_zero >= lim_cap)
                                continue;
                        }
                    }
                    q_nz[na] = (unsigned char) cnz;
                    q_len[na] = (unsigned char) len;
                    q_pos[na] = 0;
                    na++;
                    n_zero += len;
                }
            }
            else {
            int const off = band_start & 3;
            int     ii = 0;
            if (off != 0) {
                int const e0 = Min(4 - off, n);
                int     cnz = 0, len = 0;
                float   qsum = 0.0f;
                for (; ii < e0; ii++) {
                    if (ix[ii]) cnz++;
                    else if (xp[ii] >= thr_min) {
                        q_idx[na][len] = ii;
                        q_sc[na][len] = xp[ii];
                        qsum += xp[ii];
                        len++;
                    }
                }
                if (len > 0) {
                    q_nz[na] = (unsigned char) cnz;
                    q_len[na] = (unsigned char) len;
                    q_pos[na] = 0;
                    q_sum[na] = qsum;
                    na++;
                    n_zero += len;
                }
            }
            for (; ii + 4 <= n; ii += 4) {
                int const q0v = ix[ii], q1v = ix[ii + 1], q2v = ix[ii + 2], q3v = ix[ii + 3];
                int const cnz = q0v + q1v + q2v + q3v;
                int     len = 0;
                float   qsum = 0.0f;
                if (cnz == 4) continue;
                if (!q0v && xp[ii]     >= thr_min) { q_idx[na][len] = ii;     q_sc[na][len] = xp[ii];     qsum += xp[ii];     len++; }
                if (!q1v && xp[ii + 1] >= thr_min) { q_idx[na][len] = ii + 1; q_sc[na][len] = xp[ii + 1]; qsum += xp[ii + 1]; len++; }
                if (!q2v && xp[ii + 2] >= thr_min) { q_idx[na][len] = ii + 2; q_sc[na][len] = xp[ii + 2]; qsum += xp[ii + 2]; len++; }
                if (!q3v && xp[ii + 3] >= thr_min) { q_idx[na][len] = ii + 3; q_sc[na][len] = xp[ii + 3]; qsum += xp[ii + 3]; len++; }
                if (len > 0) {
                    q_nz[na] = (unsigned char) cnz;
                    q_len[na] = (unsigned char) len;
                    q_pos[na] = 0;
                    q_sum[na] = qsum;
                    na++;
                    n_zero += len;
                }
            }
            if (ii < n) {
                int     cnz = 0, len = 0;
                float   qsum = 0.0f;
                for (; ii < n; ii++) {
                    if (ix[ii]) cnz++;
                    else if (xp[ii] >= thr_min) {
                        q_idx[na][len] = ii;
                        q_sc[na][len] = xp[ii];
                        qsum += xp[ii];
                        len++;
                    }
                }
                if (len > 0) {
                    q_nz[na] = (unsigned char) cnz;
                    q_len[na] = (unsigned char) len;
                    q_pos[na] = 0;
                    q_sum[na] = qsum;
                    na++;
                    n_zero += len;
                }
            }
            }

            if (n_zero > 0) {
                int const lim = Min(need, Min(n_zero, max_nz - nz));
                if (lim == n_zero) {
                    /* Raise ALL candidates directly: zero scoring, zero sorting, zero heap! */
                    float   sum_ax = 0.0f;
                    if (fast_bits) {
                        for (a = 0; a < na; a++) {
                            int     m;
                            int const len = q_len[a];
                            for (m = 0; m < len; m++) {
                                int const bi = q_idx[a][m];
                                if (restore_ix) raised_rec[n_raised_rec++] = (uint16_t) bi;
                                if (bi < n4_fb) {
                                    int const q0 = bi & ~3;
                                    acc -= fq_mx1_pack[(ix[q0] << 3) | (ix[q0 + 1] << 2) | (ix[q0 + 2] << 1) | ix[q0 + 3]];
                                    ix[bi] = 1;
                                    acc += fq_mx1_pack[(ix[q0] << 3) | (ix[q0 + 1] << 2) | (ix[q0 + 2] << 1) | ix[q0 + 3]];
                                    if (q0 + 4 > last_nz) last_nz = q0 + 4;
                                }
                                else {
                                    ix[bi] = 1;
                                    last_nz = n;
                                }
                                sum_ax += ax[bi];
                            }
                        }
                    }
                    else {
                        for (a = 0; a < na; a++) {
                            int     m;
                            int const len = q_len[a];
                            for (m = 0; m < len; m++) {
                                int const bi = q_idx[a][m];
                                ix[bi] = 1;
                                sum_ax += ax[bi];
                            }
                        }
                    }
                    noise += (float) n_zero * step2 - (2.0f * step) * sum_ax;
                    eq += (float) n_zero * step2;
                    nz += n_zero;
                }
                else {
                    int     hq[SAMPLES_PER_GRANULE / 4 + 4];
                    float   hv[SAMPLES_PER_GRANULE / 4 + 4];
                    int const use_qb = (quad_bias > 0.001f);
                    int const use_dith = (dither_amt > 0.001f);
                    float const boost = 1.0f + quad_bias;
                    float const qb_35 = 0.35f * quad_bias;
                    float const qb_1 = 1.0f + quad_bias;
                    float const qb_2 = 1.0f + quad_bias * 1.25f;
                    if (pre_scored) {
                        for (a = 0; a < na; a++) {
                            hq[a] = a;
                            hv[a] = q_sc[a][0];
                        }
                    }
                    else
                    for (a = 0; a < na; a++) {
                        int const len = q_len[a];
                        int     m;
                        if (use_qb || use_dith) {
                            int const cnz = q_nz[a];
                            float const qsum_w = qb_35 * q_sum[a];
                            float const qb_nz = (cnz >= 2) ? qb_2 : qb_1;
                            float const one_m_qb = 1.0f - qb_35;
                            for (m = 0; m < len; m++) {
                                float   scv = q_sc[a][m];
                                if (use_qb) {
                                    if (cnz > 0)
                                        scv *= qb_nz;
                                    else
                                        scv = one_m_qb * scv + qsum_w;
                                }
                                if (use_dith) {
                                    scv *= (aq_in && aq_in->has_dith) ? q_dt[a][m]
                                           : (dith_mult ? dith_mult[q_idx[a][m]]
                                                        : (1.0f + dither_amt * (fq_air_hash01(dither_seed, band_start + q_idx[a][m]) - 0.5f)));
                                }
                                q_sc[a][m] = scv;
                            }
                        }
                        if (use_dith || !aq_in) {
                            for (m = 1; m < len; m++) {
                                float const vs = q_sc[a][m];
                                int const vi = q_idx[a][m];
                                int     j = m;
                                while (j > 0 && q_sc[a][j - 1] < vs) {
                                    q_sc[a][j] = q_sc[a][j - 1];
                                    q_idx[a][j] = q_idx[a][j - 1];
                                    j--;
                                }
                                q_sc[a][j] = vs;
                                q_idx[a][j] = vi;
                            }
                        }
                        hq[a] = a;
                        hv[a] = q_sc[a][0];
                    }
                    /* Build binary max-heap in O(na) */
                    for (p = (na >> 1) - 1; p >= 0; p--) {
                        int     cur = p;
                        int const tq = hq[cur];
                        float const tv = hv[cur];
                        for (;;) {
                            int     ch = (cur << 1) + 1;
                            if (ch >= na) break;
                            if (ch + 1 < na && hv[ch + 1] > hv[ch]) ch++;
                            if (tv >= hv[ch]) break;
                            hq[cur] = hq[ch]; hv[cur] = hv[ch];
                            cur = ch;
                        }
                        hq[cur] = tq; hv[cur] = tv;
                    }
                    {
                    float   sum_ax_h = 0.0f;
                    for (p = 0; p < lim; p++) {
                        int const qid_b = hq[0];
                        int const pos = q_pos[qid_b]++;
                        int const bi = q_idx[qid_b][pos];
                        int const rem = q_len[qid_b] - (pos + 1);
                        if (fast_bits) {
                            if (restore_ix) raised_rec[n_raised_rec++] = (uint16_t) bi;
                            if (bi < n4_fb) {
                                int const q0 = bi & ~3;
                                acc -= fq_mx1_pack[(ix[q0] << 3) | (ix[q0 + 1] << 2) | (ix[q0 + 2] << 1) | ix[q0 + 3]];
                                ix[bi] = 1;
                                acc += fq_mx1_pack[(ix[q0] << 3) | (ix[q0 + 1] << 2) | (ix[q0 + 2] << 1) | ix[q0 + 3]];
                                if (q0 + 4 > last_nz) last_nz = q0 + 4;
                            }
                            else {
                                ix[bi] = 1;
                                last_nz = n;
                            }
                        }
                        else
                            ix[bi] = 1;
                        sum_ax_h += ax[bi];
                        if (rem == 0) {
                            na--;
                            if (na > 0) {
                                int const tq = hq[na];
                                float const tv = hv[na];
                                int     cur = 0;
                                for (;;) {
                                    int     ch = (cur << 1) + 1;
                                    if (ch >= na) break;
                                    if (ch + 1 < na && hv[ch + 1] > hv[ch]) ch++;
                                    if (tv >= hv[ch]) break;
                                    hq[cur] = hq[ch]; hv[cur] = hv[ch];
                                    cur = ch;
                                }
                                hq[cur] = tq; hv[cur] = tv;
                            }
                        }
                        else {
                            float   nv;
                            if (quad_dyn && use_qb) {
                                int const prev_nz = q_nz[qid_b]++;
                                if (prev_nz == 0) {
                                    int     m;
                                    for (m = pos + 1; m < q_len[qid_b]; m++)
                                        q_sc[qid_b][m] *= boost;
                                }
                            }
                            nv = q_sc[qid_b][pos + 1];
                            {
                                int     cur = 0;
                                for (;;) {
                                    int     ch = (cur << 1) + 1;
                                    if (ch >= na) break;
                                    if (ch + 1 < na && hv[ch + 1] > hv[ch]) ch++;
                                    if (nv >= hv[ch]) break;
                                    hq[cur] = hq[ch]; hv[cur] = hv[ch];
                                    cur = ch;
                                }
                                hq[cur] = qid_b; hv[cur] = nv;
                            }
                        }
                    }
                    noise += (float) lim * step2 - (2.0f * step) * sum_ax_h;
                    eq += (float) lim * step2;
                    nz += lim;
                    }
                }
            }
        }
    }
    if (noise < 0.0f)
        noise = 0.0f;
    if (noise_out)
        *noise_out = noise;
    if (eq_out)
        *eq_out = eq;
    if (bits_out) {
        if (nz == 0)
            *bits_out = 0;
        else if (fast_bits) {
            uint64_t const acc_t = (trim_rzero && last_nz < n)
                ? (acc - (uint64_t) ((n - last_nz) >> 2) * fq_mx1_pack[0]) : acc;
            int     b0 = (int) (acc_t & FQ_HMASK);
            int     a1 = (int) ((acc_t >> 21) & FQ_HMASK);
            int     a2 = (int) (acc_t >> 42);
            int     mn;
            if (n4_fb < n) {
                int const p = (ix[n4_fb] * 2 + ix[n4_fb + 1]) * 4;
                b0 += (int) ht[1].hlen[ix[n4_fb] * 2 + ix[n4_fb + 1]];
                a1 += (t32l[p] + 1) / 2;
                a2 += (t33l[p] + 1) / 2;
            }
            mn = a2 < a1 ? a2 : a1;
            *bits_out = mn < b0 ? mn : b0;
            if (restore_ix) {
                int     rr;
                for (rr = 0; rr < n_raised_rec; rr++)
                    ix[raised_rec[rr]] = 0;
            }
        }
        else
            *bits_out = -1;
    }
    return nz > 0 ? 1 : 0;
}

static int
fq_quant_air_c1(const FLOAT * xp, const float * ax, int n, int s, int band_start, float en,
                float target_frac, float thr_f, float quad_bias, unsigned int dither_seed,
                float dither_amt, int quad_dyn, int *ix, float *noise_out, float *eq_out)
{
    return fq_quant_air_c1_fast(xp, ax, NULL, 99, 0.0f, 0.0f, NULL, NULL, NULL, n, s, band_start, en,
                                target_frac, thr_f, quad_bias, dither_seed,
                                dither_amt, quad_dyn, ix, noise_out, eq_out,
                                0, -1, 0, NULL);
}

static int
fq_quant_variant(const flame_params_t * fp, const fq_unit * u, const gr_info * gi, const FLOAT * xrpow,
                 int b, int s, int v, int *ix)
{
    const FLOAT *const xp = xrpow + u->start[b];
    int const n = gi->granule.width[b];
    int     mx;
    if (v == 3 && fp->rho2 == 0.0f && u->u_air_on
        && ((!u->is_short && b >= 14) || (u->is_short && fp->short_air > 0.0f && b >= u->nl && (u->sfb_smin + (b - u->nl) / 3) >= 9))
        && u->env_beta[b] > 0.01f) {
        float ax_tmp[SAMPLES_PER_GRANULE];
        const FLOAT *const xr_b = gi->granule.xr + u->start[b];
        int ii;
        float const qb = (fp->quad_bias > 0.0f) ? fp->quad_bias : fq_nn_mus_w[1025];
        float const dith = (fp->air_mono > 0.0f || fp->short_air > 0.0f) ? 0.25f : 0.0f;
        int const qdyn = (fp->quad_bias > 0.0f) ? 1 : 0;
        for (ii = 0; ii < n; ii++)
            ax_tmp[ii] = fabsf(xr_b[ii]);
        return fq_quant_air_c1(xp, ax_tmp, n, s, u->start[b], u->en[b],
                               u->air_target_u, u->air_thr_u, qb,
                               u->frame_seed_u + (unsigned int) b * 131u, dith, qdyn, ix, NULL, NULL);
    }
    if (v >= 2)
        return fq_quant_band(xp, n, s, v == 2 ? fp->rho1 : fp->rho2, ix);
    mx = fq_quant_band(xp, n, s, 1.0f, ix);
    if (v == 1 && mx >= 0) {
        float   eq;
        (void) fq_noise_band(gi->granule.xr + u->start[b], ix, n, s, &eq);
        if (fq_preserve_energy(fp, xp, n, s, u->en[b], eq, ix) > 0 && mx < 1)
            mx = 1;
    }
    return mx;
}

/* bits of a band by itself, optionally returning packed table accumulator for O(raised) v1 updates */
static inline int
fq_band_bits_acc(const lame_internal_flags * gfc, const int *ix, int n, int mx, uint64_t *acc_out)
{
    (void) gfc;
    if (mx == 0) {
        if (acc_out) *acc_out = 0;
        return 0;
    }
    if (mx == 1) {
        uint64_t acc0 = 0, acc1 = 0, acc;
        int     i, b0, a1, a2;
        for (i = 0; i + 7 < n; i += 8) {
            acc0 += fq_mx1_pack[((ix[i] << 3) | (ix[i + 1] << 2) | (ix[i + 2] << 1) | ix[i + 3])];
            acc1 += fq_mx1_pack[((ix[i + 4] << 3) | (ix[i + 5] << 2) | (ix[i + 6] << 1) | ix[i + 7])];
        }
        acc = acc0 + acc1;
        for (; i + 3 < n; i += 4)
            acc += fq_mx1_pack[((ix[i] << 3) | (ix[i + 1] << 2) | (ix[i + 2] << 1) | ix[i + 3])];
        if (acc_out) *acc_out = acc;
        b0 = (int) (acc & FQ_HMASK);
        a1 = (int) ((acc >> 21) & FQ_HMASK);
        a2 = (int) (acc >> 42);
        if (i < n) {
            int const p = (ix[i] * 2 + ix[i + 1]) * 4;
            b0 += (int) ht[1].hlen[ix[i] * 2 + ix[i + 1]];
            a1 += (t32l[p] + 1) / 2;
            a2 += (t33l[p] + 1) / 2;
        }
        if (a2 < a1)
            a1 = a2;
        return a1 < b0 ? a1 : b0;
    }
    if (mx > 15) {
        uint64_t acc = 0;
        int     i, t1, t2, b1, b2, nesc;
        int const lin = mx - 15;
        for (i = 0; i < n; i += 2) {
            int     x = ix[i], y = ix[i + 1];
            uint64_t ne = 0;
            if (x >= 15) { x = 15; ne++; }
            if (y >= 15) { y = 15; ne++; }
            acc += fq_hesc[x * 16 + y] + (ne << 42);
        }
        if (acc_out) *acc_out = acc;
        nesc = (int) (acc >> 42);
        fq_esc_tables(lin, &t1, &t2);
        b1 = (int) (acc & FQ_HMASK) + nesc * (int) ht[t1].xlen;
        b2 = (int) ((acc >> 21) & FQ_HMASK) + nesc * (int) ht[t2].xlen;
        return b1 > b2 ? b2 : b1;
    }
    {
        const uint64_t *const pack = fq_hpack[fq_hclass[mx]];
        uint64_t acc0 = 0, acc1 = 0, acc2 = 0, acc3 = 0;
        int     i, bits, b1, b2;
        for (i = 0; i + 7 < n; i += 8) {
            acc0 += pack[ix[i] * 16 + ix[i + 1]];
            acc1 += pack[ix[i + 2] * 16 + ix[i + 3]];
            acc2 += pack[ix[i + 4] * 16 + ix[i + 5]];
            acc3 += pack[ix[i + 6] * 16 + ix[i + 7]];
        }
        acc0 += acc1 + acc2 + acc3;
        for (; i + 1 < n; i += 2)
            acc0 += pack[ix[i] * 16 + ix[i + 1]];
        if (acc_out) *acc_out = acc0;
        bits = (int) (acc0 & 0x1fffff);
        b1 = (int) ((acc0 >> 21) & 0x1fffff);
        b2 = (int) (acc0 >> 42);
        bits = b1 < bits ? b1 : bits;
        bits = b2 < bits ? b2 : bits;
        return bits;
    }
}

static inline int
fq_band_bits(const lame_internal_flags * gfc, const int *ix, int n, int mx)
{
    return fq_band_bits_acc(gfc, ix, n, mx, NULL);
}

/* Fused quantize + noise + eq + bit accumulator (bit-exact with fq_quant_noise_fits + fq_band_bits_acc).
 * Covers mx0 <= 1, mx0 == 2, mx0 in {3,4}, and mx0 in {5..15} on AArch64 NEON, and fuses the rho1
 * dead-zone variant directly into the same NEON pass for mx0 <= 2 (zero second scan, zero ix2 stores,
 * zero ix0 stores for mx0 == 2!). */
static inline int
fq_quant_noise_fits_fast(const lame_internal_flags * gfc, const FLOAT * restrict xp, const float * restrict ax,
                         int n, int s, float mxp, float rho1, int need_ix0, int * restrict ix, float *noise_out, float *eq_out,
                         uint64_t *acc_out, int *last_nz_out, int *b0_out,
                         int *dz_done_out, int *dz_mx_out, int *dz_same_out,
                         float *dz_noise_out, float *dz_eq_out, int *dz_b_out)
{
    *dz_done_out = 0;
#ifdef FQ_NEON
    float const istep = fq_istep[s + FQ_SOFF];
    float const mx_x = mxp * istep;
    if ((n & 1) == 0 && mx_x < 15.0f) {
        float const step = fq_step[s + FQ_SOFF];
        float const s34 = fq_step34[s + FQ_SOFF];
        if (mx_x < 2.0f && mxp < fq_qthr[1] * s34) {
            static const uint32_t bw[4] = { 8u, 4u, 2u, 1u };
            float const th_xp = fq_qthr[0] * s34;
            float const th_dz = (1.0f - rho1 * adj43[0]) * s34;
            int const do_dz_f = (rho1 > 0.0f && mxp >= th_dz);
            float32x4_t const vth_xp = vdupq_n_f32(th_xp);
            float32x4_t const vth_dz = vdupq_n_f32(th_dz);
            float32x4_t const vzero = vdupq_n_f32(0.0f);
            float32x4_t const vs1 = vdupq_n_f32(step);
            uint32x4_t const vbw = vld1q_u32(bw);
            float32x4_t vnoise0 = vzero, vnoise1 = vzero;
            float32x4_t vndz0 = vzero, vndz1 = vzero;
            int32x4_t vnz0 = vdupq_n_s32(0), vnz1 = vdupq_n_s32(0);
            int32x4_t vdz_nz0 = vdupq_n_s32(0), vdz_nz1 = vdupq_n_s32(0);
            uint32x4_t vdz0 = vdupq_n_u32(0), vdz1 = vdupq_n_u32(0);
            uint64_t acc0 = 0, acc1 = 0, acc;
            uint64_t acc_dz0 = 0, acc_dz1 = 0;
            int     i = 0, last_nz = 0, cnt_ones, cnt_dz = 0, dz_tail = 0;
            float   ns, ns_dz = 0.0f;
            for (; i + 8 <= n; i += 8) {
                float32x4_t const x4a = vld1q_f32(xp + i);
                float32x4_t const x4b = vld1q_f32(xp + i + 4);
                float32x4_t const ax4a = vld1q_f32(ax + i);
                float32x4_t const ax4b = vld1q_f32(ax + i + 4);
                uint32x4_t const m1a = vcgeq_f32(x4a, vth_xp);
                uint32x4_t const m1b = vcgeq_f32(x4b, vth_xp);
                float32x4_t const err4a = vsubq_f32(ax4a, vbslq_f32(m1a, vs1, vzero));
                float32x4_t const err4b = vsubq_f32(ax4b, vbslq_f32(m1b, vs1, vzero));
                uint32_t ma, mb;
                if (do_dz_f) {
                    uint32x4_t const d1a = vcgeq_f32(x4a, vth_dz);
                    uint32x4_t const d1b = vcgeq_f32(x4b, vth_dz);
#ifdef FQ_A64
                    uint32x4_t const t0 = vpaddq_u32(vandq_u32(m1a, vbw), vandq_u32(m1b, vbw));
                    uint32x4_t const t1 = vpaddq_u32(vandq_u32(d1a, vbw), vandq_u32(d1b, vbw));
                    uint64x2_t const mp = vreinterpretq_u64_u32(vpaddq_u32(t0, t1));
                    uint64_t const u0 = vgetq_lane_u64(mp, 0), u1 = vgetq_lane_u64(mp, 1);
                    uint32_t const dma = (uint32_t) u1, dmb = (uint32_t) (u1 >> 32);
                    ma = (uint32_t) u0; mb = (uint32_t) (u0 >> 32);
#else
                    uint32_t const dma = vaddvq_u32(vandq_u32(d1a, vbw));
                    uint32_t const dmb = vaddvq_u32(vandq_u32(d1b, vbw));
                    ma = vaddvq_u32(vandq_u32(m1a, vbw));
                    mb = vaddvq_u32(vandq_u32(m1b, vbw));
#endif
                    {
                        float32x4_t const de4a = vsubq_f32(ax4a, vbslq_f32(d1a, vs1, vzero));
                        float32x4_t const de4b = vsubq_f32(ax4b, vbslq_f32(d1b, vs1, vzero));
                        vdz0 = vorrq_u32(vdz0, veorq_u32(m1a, d1a));
                        vdz1 = vorrq_u32(vdz1, veorq_u32(m1b, d1b));
                        vdz_nz0 = vsubq_s32(vdz_nz0, vreinterpretq_s32_u32(d1a));
                        vdz_nz1 = vsubq_s32(vdz_nz1, vreinterpretq_s32_u32(d1b));
                        vndz0 = vfmaq_f32(vndz0, de4a, de4a);
                        vndz1 = vfmaq_f32(vndz1, de4b, de4b);
                        acc_dz0 += fq_mx1_pack[dma];
                        acc_dz1 += fq_mx1_pack[dmb];
                    }
                }
                else {
#ifdef FQ_A64
                    uint32x4_t const t0 = vpaddq_u32(vandq_u32(m1a, vbw), vandq_u32(m1b, vbw));
                    uint64_t const u0 = vgetq_lane_u64(vreinterpretq_u64_u32(vpaddq_u32(t0, t0)), 0);
                    ma = (uint32_t) u0; mb = (uint32_t) (u0 >> 32);
#else
                    ma = vaddvq_u32(vandq_u32(m1a, vbw));
                    mb = vaddvq_u32(vandq_u32(m1b, vbw));
#endif
                }
                if (need_ix0) {
                    vst1q_s32(ix + i, vnegq_s32(vreinterpretq_s32_u32(m1a)));
                    vst1q_s32(ix + i + 4, vnegq_s32(vreinterpretq_s32_u32(m1b)));
                }
                vnz0 = vsubq_s32(vnz0, vreinterpretq_s32_u32(m1a));
                vnz1 = vsubq_s32(vnz1, vreinterpretq_s32_u32(m1b));
                vnoise0 = vfmaq_f32(vnoise0, err4a, err4a);
                vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
                acc0 += fq_mx1_pack[ma];
                acc1 += fq_mx1_pack[mb];
                if (ma | mb)
                    last_nz = mb ? (i + 8) : (i + 4);
            }
            for (; i + 4 <= n; i += 4) {
                float32x4_t const x4 = vld1q_f32(xp + i);
                float32x4_t const ax4 = vld1q_f32(ax + i);
                uint32x4_t const m1 = vcgeq_f32(x4, vth_xp);
                uint32_t const ma = vaddvq_u32(vandq_u32(m1, vbw));
                float32x4_t const err4 = vsubq_f32(ax4, vbslq_f32(m1, vs1, vzero));
                if (do_dz_f) {
                    uint32x4_t const d1 = vcgeq_f32(x4, vth_dz);
                    uint32_t const dma = vaddvq_u32(vandq_u32(d1, vbw));
                    float32x4_t const de4 = vsubq_f32(ax4, vbslq_f32(d1, vs1, vzero));
                    vdz0 = vorrq_u32(vdz0, veorq_u32(m1, d1));
                    vdz_nz0 = vsubq_s32(vdz_nz0, vreinterpretq_s32_u32(d1));
                    vndz0 = vfmaq_f32(vndz0, de4, de4);
                    acc_dz0 += fq_mx1_pack[dma];
                }
                if (need_ix0)
                    vst1q_s32(ix + i, vnegq_s32(vreinterpretq_s32_u32(m1)));
                vnz0 = vsubq_s32(vnz0, vreinterpretq_s32_u32(m1));
                vnoise0 = vfmaq_f32(vnoise0, err4, err4);
                acc0 += fq_mx1_pack[ma];
                if (ma)
                    last_nz = i + 4;
            }
            cnt_ones = vaddvq_s32(vaddq_s32(vnz0, vnz1));
            ns = vaddvq_f32(vaddq_f32(vnoise0, vnoise1));
            acc = acc0 + acc1;
            if (do_dz_f) {
                cnt_dz = vaddvq_s32(vaddq_s32(vdz_nz0, vdz_nz1));
                ns_dz = vaddvq_f32(vaddq_f32(vndz0, vndz1));
                acc_dz0 += acc_dz1;
            }
            {
                int b0 = (int) (acc & FQ_HMASK);
                int a1 = (int) ((acc >> 21) & FQ_HMASK);
                int a2 = (int) (acc >> 42);
                int db0 = (int) (acc_dz0 & FQ_HMASK);
                int da1 = (int) ((acc_dz0 >> 21) & FQ_HMASK);
                int da2 = (int) (acc_dz0 >> 42);
                if (i + 2 <= n) {
                    int const q0 = xp[i] >= th_xp ? 1 : 0;
                    int const q1 = xp[i + 1] >= th_xp ? 1 : 0;
                    float const e0 = ax[i] - (q0 ? step : 0.0f);
                    float const e1 = ax[i + 1] - (q1 ? step : 0.0f);
                    int const p = (q0 * 2 + q1) * 4;
                    ix[i] = q0;
                    ix[i + 1] = q1;
                    cnt_ones += q0 + q1;
                    ns += e0 * e0 + e1 * e1;
                    b0 += (int) ht[1].hlen[q0 * 2 + q1];
                    a1 += (t32l[p] + 1) / 2;
                    a2 += (t33l[p] + 1) / 2;
                    if (do_dz_f) {
                        int const d0 = xp[i] >= th_dz ? 1 : 0;
                        int const d1 = xp[i + 1] >= th_dz ? 1 : 0;
                        float const de0 = ax[i] - (d0 ? step : 0.0f);
                        float const de1 = ax[i + 1] - (d1 ? step : 0.0f);
                        int const dp = (d0 * 2 + d1) * 4;
                        cnt_dz += d0 + d1;
                        ns_dz += de0 * de0 + de1 * de1;
                        dz_tail = (q0 ^ d0) | (q1 ^ d1);
                        db0 += (int) ht[1].hlen[d0 * 2 + d1];
                        da1 += (t32l[dp] + 1) / 2;
                        da2 += (t33l[dp] + 1) / 2;
                    }
                    last_nz = -1;
                }
                *noise_out = ns;
                *eq_out = (float) cnt_ones * (step * step);
                *last_nz_out = last_nz;
                if (rho1 > 0.0f) {
                    *dz_done_out = 1;
                    if (!do_dz_f || cnt_dz == 0) {
                        *dz_mx_out = 0;
                        *dz_same_out = (cnt_ones == 0);
                    }
                    else {
                        int const dmn = da2 < da1 ? da2 : da1;
                        *dz_mx_out = 1;
                        *dz_same_out = !(dz_tail || (vmaxvq_u32(vorrq_u32(vdz0, vdz1)) != 0));
                        *dz_noise_out = ns_dz;
                        *dz_eq_out = (float) cnt_dz * (step * step);
                        *dz_b_out = dmn < db0 ? dmn : db0;
                    }
                }
                if (cnt_ones == 0) {
                    *acc_out = 0;
                    *b0_out = 0;
                    return 0;
                }
                *acc_out = acc;
                {
                    int const mn = a2 < a1 ? a2 : a1;
                    *b0_out = mn < b0 ? mn : b0;
                }
                return 1;
            }
        }
#ifdef FQ_A64
        if (mx_x < 4.0f && mxp < fq_qthr[2] * s34) {
            /* mx0 == 2 guaranteed (fq_hclass[2] == 1); rho1 fused in same NEON pass -> ix0 never written! */
            const uint64_t *const pack = fq_hpack[1];
            float const th0 = fq_qthr[0] * s34, th1 = fq_qthr[1] * s34;
            float const th0_dz = (1.0f - rho1 * adj43[0]) * s34;
            float const th1_dz = (2.0f - rho1 * adj43[1]) * s34;
            int const mx_dz = (rho1 > 0.0f) ? ((mxp >= th1_dz) ? 2 : ((mxp >= th0_dz) ? 1 : 0)) : 0;
            float const s2 = step * pow43[2];
            float32x4_t const vzero = vdupq_n_f32(0.0f);
            float32x4_t const vs1 = vdupq_n_f32(step);
            float32x4_t const vs2 = vdupq_n_f32(s2);
            float32x4_t const vth0 = vdupq_n_f32(th0);
            float32x4_t const vth1 = vdupq_n_f32(th1);
            float32x4_t const vth0_dz = vdupq_n_f32(th0_dz);
            float32x4_t const vth1_dz = vdupq_n_f32(th1_dz);
            float32x4_t vnoise0 = vzero, vnoise1 = vzero, veq0 = vzero, veq1 = vzero;
            float32x4_t vndz0 = vzero, vndz1 = vzero, vedz0 = vzero, vedz1 = vzero;
            uint32x4_t vdz0 = vdupq_n_u32(0), vdz1 = vdupq_n_u32(0);
            uint64_t acc0 = 0, acc1 = 0, acc2 = 0, acc3 = 0;
            uint64_t dacc0 = 0, dacc1 = 0, dacc2 = 0, dacc3 = 0;
            int     i = 0, dz_tail = 0;
            float   ns, eqv, ns_dz = 0.0f, eq_dz = 0.0f;
            if (mx_dz == 2) {
                for (; i + 8 <= n; i += 8) {
                    float32x4_t const x4a = vld1q_f32(xp + i);
                    float32x4_t const x4b = vld1q_f32(xp + i + 4);
                    float32x4_t const ax4a = vld1q_f32(ax + i);
                    float32x4_t const ax4b = vld1q_f32(ax + i + 4);
                    uint32x4_t const m1a = vcgeq_f32(x4a, vth0), m2a = vcgeq_f32(x4a, vth1);
                    uint32x4_t const m1b = vcgeq_f32(x4b, vth0), m2b = vcgeq_f32(x4b, vth1);
                    int32x4_t const q4a = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1a), vreinterpretq_s32_u32(m2a)));
                    int32x4_t const q4b = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1b), vreinterpretq_s32_u32(m2b)));
                    float32x4_t const qv4a = vbslq_f32(m2a, vs2, vbslq_f32(m1a, vs1, vzero));
                    float32x4_t const qv4b = vbslq_f32(m2b, vs2, vbslq_f32(m1b, vs1, vzero));
                    float32x4_t const err4a = vsubq_f32(ax4a, qv4a);
                    float32x4_t const err4b = vsubq_f32(ax4b, qv4b);
                    uint32x4_t const d1a = vcgeq_f32(x4a, vth0_dz), d2a = vcgeq_f32(x4a, vth1_dz);
                    uint32x4_t const d1b = vcgeq_f32(x4b, vth0_dz), d2b = vcgeq_f32(x4b, vth1_dz);
                    int32x4_t const dq4a = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(d1a), vreinterpretq_s32_u32(d2a)));
                    int32x4_t const dq4b = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(d1b), vreinterpretq_s32_u32(d2b)));
                    float32x4_t const dqv4a = vbslq_f32(d2a, vs2, vbslq_f32(d1a, vs1, vzero));
                    float32x4_t const dqv4b = vbslq_f32(d2b, vs2, vbslq_f32(d1b, vs1, vzero));
                    float32x4_t const de4a = vsubq_f32(ax4a, dqv4a);
                    float32x4_t const de4b = vsubq_f32(ax4b, dqv4b);
                    vdz0 = vorrq_u32(vdz0, vreinterpretq_u32_s32(veorq_s32(q4a, dq4a)));
                    vdz1 = vorrq_u32(vdz1, vreinterpretq_u32_s32(veorq_s32(q4b, dq4b)));
                    vnoise0 = vfmaq_f32(vnoise0, err4a, err4a);
                    vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
                    veq0 = vfmaq_f32(veq0, qv4a, qv4a);
                    veq1 = vfmaq_f32(veq1, qv4b, qv4b);
                    vndz0 = vfmaq_f32(vndz0, de4a, de4a);
                    vndz1 = vfmaq_f32(vndz1, de4b, de4b);
                    vedz0 = vfmaq_f32(vedz0, dqv4a, dqv4a);
                    vedz1 = vfmaq_f32(vedz1, dqv4b, dqv4b);
                    {
                        int32x4_t const ev = vuzp1q_s32(q4a, q4b);
                        int32x4_t const od = vuzp2q_s32(q4a, q4b);
                        uint32x4_t const pi = vreinterpretq_u32_s32(vaddq_s32(vshlq_n_s32(ev, 4), od));
                        uint64_t const pk0 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 0);
                        uint64_t const pk1 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 1);
                        int32x4_t const dev = vuzp1q_s32(dq4a, dq4b);
                        int32x4_t const dod = vuzp2q_s32(dq4a, dq4b);
                        uint32x4_t const dpi = vreinterpretq_u32_s32(vaddq_s32(vshlq_n_s32(dev, 4), dod));
                        uint64_t const dpk0 = vgetq_lane_u64(vreinterpretq_u64_u32(dpi), 0);
                        uint64_t const dpk1 = vgetq_lane_u64(vreinterpretq_u64_u32(dpi), 1);
                        acc0 += pack[(uint32_t) pk0]; acc1 += pack[pk0 >> 32];
                        acc2 += pack[(uint32_t) pk1]; acc3 += pack[pk1 >> 32];
                        dacc0 += pack[(uint32_t) dpk0]; dacc1 += pack[dpk0 >> 32];
                        dacc2 += pack[(uint32_t) dpk1]; dacc3 += pack[dpk1 >> 32];
                    }
                }
                for (; i + 4 <= n; i += 4) {
                    float32x4_t const x4 = vld1q_f32(xp + i);
                    float32x4_t const ax4 = vld1q_f32(ax + i);
                    uint32x4_t const m1 = vcgeq_f32(x4, vth0), m2 = vcgeq_f32(x4, vth1);
                    int32x4_t const q4 = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1), vreinterpretq_s32_u32(m2)));
                    float32x4_t const qv4 = vbslq_f32(m2, vs2, vbslq_f32(m1, vs1, vzero));
                    float32x4_t const err4 = vsubq_f32(ax4, qv4);
                    uint32x4_t const d1 = vcgeq_f32(x4, vth0_dz), d2 = vcgeq_f32(x4, vth1_dz);
                    int32x4_t const dq4 = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(d1), vreinterpretq_s32_u32(d2)));
                    float32x4_t const dqv4 = vbslq_f32(d2, vs2, vbslq_f32(d1, vs1, vzero));
                    float32x4_t const de4 = vsubq_f32(ax4, dqv4);
                    vdz0 = vorrq_u32(vdz0, vreinterpretq_u32_s32(veorq_s32(q4, dq4)));
                    vnoise0 = vfmaq_f32(vnoise0, err4, err4);
                    veq0 = vfmaq_f32(veq0, qv4, qv4);
                    vndz0 = vfmaq_f32(vndz0, de4, de4);
                    vedz0 = vfmaq_f32(vedz0, dqv4, dqv4);
                    {
                        int32x2_t const ev = vuzp1_s32(vget_low_s32(q4), vget_high_s32(q4));
                        int32x2_t const od = vuzp2_s32(vget_low_s32(q4), vget_high_s32(q4));
                        uint64_t const pk = vget_lane_u64(vreinterpret_u64_s32(vadd_s32(vshl_n_s32(ev, 4), od)), 0);
                        int32x2_t const dev = vuzp1_s32(vget_low_s32(dq4), vget_high_s32(dq4));
                        int32x2_t const dod = vuzp2_s32(vget_low_s32(dq4), vget_high_s32(dq4));
                        uint64_t const dpk = vget_lane_u64(vreinterpret_u64_s32(vadd_s32(vshl_n_s32(dev, 4), dod)), 0);
                        acc0 += pack[(uint32_t) pk]; acc1 += pack[pk >> 32];
                        dacc0 += pack[(uint32_t) dpk]; dacc1 += pack[dpk >> 32];
                    }
                }
                ns = vaddvq_f32(vaddq_f32(vnoise0, vnoise1));
                eqv = vaddvq_f32(vaddq_f32(veq0, veq1));
                ns_dz = vaddvq_f32(vaddq_f32(vndz0, vndz1));
                eq_dz = vaddvq_f32(vaddq_f32(vedz0, vedz1));
                acc0 += acc1 + acc2 + acc3;
                dacc0 += dacc1 + dacc2 + dacc3;
                if (i + 2 <= n) {
                    int const q0 = (xp[i] >= th0) + (xp[i] >= th1);
                    int const q1 = (xp[i + 1] >= th0) + (xp[i + 1] >= th1);
                    int const d0 = (xp[i] >= th0_dz) + (xp[i] >= th1_dz);
                    int const d1 = (xp[i + 1] >= th0_dz) + (xp[i + 1] >= th1_dz);
                    float const qv0 = q0 == 2 ? s2 : (q0 ? step : 0.0f);
                    float const qv1 = q1 == 2 ? s2 : (q1 ? step : 0.0f);
                    float const dv0 = d0 == 2 ? s2 : (d0 ? step : 0.0f);
                    float const dv1 = d1 == 2 ? s2 : (d1 ? step : 0.0f);
                    float const e0 = ax[i] - qv0, e1 = ax[i + 1] - qv1;
                    float const de0 = ax[i] - dv0, de1 = ax[i + 1] - dv1;
                    ns += e0 * e0 + e1 * e1;
                    eqv += qv0 * qv0 + qv1 * qv1;
                    ns_dz += de0 * de0 + de1 * de1;
                    eq_dz += dv0 * dv0 + dv1 * dv1;
                    acc0 += pack[q0 * 16 + q1];
                    dacc0 += pack[d0 * 16 + d1];
                    dz_tail = (q0 ^ d0) | (q1 ^ d1);
                }
                *dz_done_out = 1;
                *dz_mx_out = 2;
                *dz_same_out = !(dz_tail || (vmaxvq_u32(vorrq_u32(vdz0, vdz1)) != 0));
                *dz_noise_out = ns_dz;
                *dz_eq_out = eq_dz;
                {
                    int db = (int) (dacc0 & FQ_HMASK);
                    int const db1 = (int) ((dacc0 >> 21) & FQ_HMASK);
                    int const db2 = (int) (dacc0 >> 42);
                    if (db1 < db) db = db1;
                    if (db2 < db) db = db2;
                    *dz_b_out = db;
                }
            }
            else if (mx_dz == 1) {
                static const uint32_t bw[4] = { 8u, 4u, 2u, 1u };
                uint32x4_t const vbw = vld1q_u32(bw);
                int32x4_t vdz_nz0 = vdupq_n_s32(0), vdz_nz1 = vdupq_n_s32(0);
                int     cnt_dz;
                for (; i + 8 <= n; i += 8) {
                    float32x4_t const x4a = vld1q_f32(xp + i);
                    float32x4_t const x4b = vld1q_f32(xp + i + 4);
                    float32x4_t const ax4a = vld1q_f32(ax + i);
                    float32x4_t const ax4b = vld1q_f32(ax + i + 4);
                    uint32x4_t const m1a = vcgeq_f32(x4a, vth0), m2a = vcgeq_f32(x4a, vth1);
                    uint32x4_t const m1b = vcgeq_f32(x4b, vth0), m2b = vcgeq_f32(x4b, vth1);
                    int32x4_t const q4a = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1a), vreinterpretq_s32_u32(m2a)));
                    int32x4_t const q4b = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1b), vreinterpretq_s32_u32(m2b)));
                    float32x4_t const qv4a = vbslq_f32(m2a, vs2, vbslq_f32(m1a, vs1, vzero));
                    float32x4_t const qv4b = vbslq_f32(m2b, vs2, vbslq_f32(m1b, vs1, vzero));
                    float32x4_t const err4a = vsubq_f32(ax4a, qv4a);
                    float32x4_t const err4b = vsubq_f32(ax4b, qv4b);
                    uint32x4_t const d1a = vcgeq_f32(x4a, vth0_dz), d1b = vcgeq_f32(x4b, vth0_dz);
                    uint32_t const dma = vaddvq_u32(vandq_u32(d1a, vbw));
                    uint32_t const dmb = vaddvq_u32(vandq_u32(d1b, vbw));
                    float32x4_t const de4a = vsubq_f32(ax4a, vbslq_f32(d1a, vs1, vzero));
                    float32x4_t const de4b = vsubq_f32(ax4b, vbslq_f32(d1b, vs1, vzero));
                    vdz_nz0 = vsubq_s32(vdz_nz0, vreinterpretq_s32_u32(d1a));
                    vdz_nz1 = vsubq_s32(vdz_nz1, vreinterpretq_s32_u32(d1b));
                    vnoise0 = vfmaq_f32(vnoise0, err4a, err4a);
                    vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
                    veq0 = vfmaq_f32(veq0, qv4a, qv4a);
                    veq1 = vfmaq_f32(veq1, qv4b, qv4b);
                    vndz0 = vfmaq_f32(vndz0, de4a, de4a);
                    vndz1 = vfmaq_f32(vndz1, de4b, de4b);
                    dacc0 += fq_mx1_pack[dma];
                    dacc1 += fq_mx1_pack[dmb];
                    {
                        int32x4_t const ev = vuzp1q_s32(q4a, q4b);
                        int32x4_t const od = vuzp2q_s32(q4a, q4b);
                        uint32x4_t const pi = vreinterpretq_u32_s32(vaddq_s32(vshlq_n_s32(ev, 4), od));
                        uint64_t const pk0 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 0);
                        uint64_t const pk1 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 1);
                        acc0 += pack[(uint32_t) pk0]; acc1 += pack[pk0 >> 32];
                        acc2 += pack[(uint32_t) pk1]; acc3 += pack[pk1 >> 32];
                    }
                }
                for (; i + 4 <= n; i += 4) {
                    float32x4_t const x4 = vld1q_f32(xp + i);
                    float32x4_t const ax4 = vld1q_f32(ax + i);
                    uint32x4_t const m1 = vcgeq_f32(x4, vth0), m2 = vcgeq_f32(x4, vth1);
                    int32x4_t const q4 = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1), vreinterpretq_s32_u32(m2)));
                    float32x4_t const qv4 = vbslq_f32(m2, vs2, vbslq_f32(m1, vs1, vzero));
                    float32x4_t const err4 = vsubq_f32(ax4, qv4);
                    uint32x4_t const d1 = vcgeq_f32(x4, vth0_dz);
                    uint32_t const dma = vaddvq_u32(vandq_u32(d1, vbw));
                    float32x4_t const de4 = vsubq_f32(ax4, vbslq_f32(d1, vs1, vzero));
                    vdz_nz0 = vsubq_s32(vdz_nz0, vreinterpretq_s32_u32(d1));
                    vnoise0 = vfmaq_f32(vnoise0, err4, err4);
                    veq0 = vfmaq_f32(veq0, qv4, qv4);
                    vndz0 = vfmaq_f32(vndz0, de4, de4);
                    dacc0 += fq_mx1_pack[dma];
                    {
                        int32x2_t const ev = vuzp1_s32(vget_low_s32(q4), vget_high_s32(q4));
                        int32x2_t const od = vuzp2_s32(vget_low_s32(q4), vget_high_s32(q4));
                        uint64_t const pk = vget_lane_u64(vreinterpret_u64_s32(vadd_s32(vshl_n_s32(ev, 4), od)), 0);
                        acc0 += pack[(uint32_t) pk]; acc1 += pack[pk >> 32];
                    }
                }
                ns = vaddvq_f32(vaddq_f32(vnoise0, vnoise1));
                eqv = vaddvq_f32(vaddq_f32(veq0, veq1));
                ns_dz = vaddvq_f32(vaddq_f32(vndz0, vndz1));
                cnt_dz = vaddvq_s32(vaddq_s32(vdz_nz0, vdz_nz1));
                acc0 += acc1 + acc2 + acc3;
                dacc0 += dacc1;
                {
                    int db0 = (int) (dacc0 & FQ_HMASK);
                    int da1 = (int) ((dacc0 >> 21) & FQ_HMASK);
                    int da2 = (int) (dacc0 >> 42);
                    int dmn;
                    if (i + 2 <= n) {
                        int const q0 = (xp[i] >= th0) + (xp[i] >= th1);
                        int const q1 = (xp[i + 1] >= th0) + (xp[i + 1] >= th1);
                        int const d0 = xp[i] >= th0_dz ? 1 : 0;
                        int const d1 = xp[i + 1] >= th0_dz ? 1 : 0;
                        float const qv0 = q0 == 2 ? s2 : (q0 ? step : 0.0f);
                        float const qv1 = q1 == 2 ? s2 : (q1 ? step : 0.0f);
                        float const e0 = ax[i] - qv0, e1 = ax[i + 1] - qv1;
                        float const de0 = ax[i] - (d0 ? step : 0.0f), de1 = ax[i + 1] - (d1 ? step : 0.0f);
                        int const dp = (d0 * 2 + d1) * 4;
                        ns += e0 * e0 + e1 * e1;
                        eqv += qv0 * qv0 + qv1 * qv1;
                        acc0 += pack[q0 * 16 + q1];
                        cnt_dz += d0 + d1;
                        ns_dz += de0 * de0 + de1 * de1;
                        db0 += (int) ht[1].hlen[d0 * 2 + d1];
                        da1 += (t32l[dp] + 1) / 2;
                        da2 += (t33l[dp] + 1) / 2;
                    }
                    dmn = da2 < da1 ? da2 : da1;
                    *dz_done_out = 1;
                    *dz_mx_out = 1;
                    *dz_same_out = 0; /* mx0==2 while mx_dz==1, guaranteed different! */
                    *dz_noise_out = ns_dz;
                    *dz_eq_out = (float) cnt_dz * (step * step);
                    *dz_b_out = dmn < db0 ? dmn : db0;
                }
            }
            else {
                for (; i + 8 <= n; i += 8) {
                    float32x4_t const x4a = vld1q_f32(xp + i);
                    float32x4_t const x4b = vld1q_f32(xp + i + 4);
                    uint32x4_t const m1a = vcgeq_f32(x4a, vth0), m2a = vcgeq_f32(x4a, vth1);
                    uint32x4_t const m1b = vcgeq_f32(x4b, vth0), m2b = vcgeq_f32(x4b, vth1);
                    int32x4_t const q4a = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1a), vreinterpretq_s32_u32(m2a)));
                    int32x4_t const q4b = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1b), vreinterpretq_s32_u32(m2b)));
                    float32x4_t const qv4a = vbslq_f32(m2a, vs2, vbslq_f32(m1a, vs1, vzero));
                    float32x4_t const qv4b = vbslq_f32(m2b, vs2, vbslq_f32(m1b, vs1, vzero));
                    float32x4_t const err4a = vsubq_f32(vld1q_f32(ax + i), qv4a);
                    float32x4_t const err4b = vsubq_f32(vld1q_f32(ax + i + 4), qv4b);
                    vnoise0 = vfmaq_f32(vnoise0, err4a, err4a);
                    vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
                    veq0 = vfmaq_f32(veq0, qv4a, qv4a);
                    veq1 = vfmaq_f32(veq1, qv4b, qv4b);
                    {
                        int32x4_t const ev = vuzp1q_s32(q4a, q4b);
                        int32x4_t const od = vuzp2q_s32(q4a, q4b);
                        uint32x4_t const pi = vreinterpretq_u32_s32(vaddq_s32(vshlq_n_s32(ev, 4), od));
                        uint64_t const pk0 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 0);
                        uint64_t const pk1 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 1);
                        acc0 += pack[(uint32_t) pk0]; acc1 += pack[pk0 >> 32];
                        acc2 += pack[(uint32_t) pk1]; acc3 += pack[pk1 >> 32];
                    }
                }
                for (; i + 4 <= n; i += 4) {
                    float32x4_t const x4 = vld1q_f32(xp + i);
                    uint32x4_t const m1 = vcgeq_f32(x4, vth0), m2 = vcgeq_f32(x4, vth1);
                    int32x4_t const q4 = vnegq_s32(vaddq_s32(vreinterpretq_s32_u32(m1), vreinterpretq_s32_u32(m2)));
                    float32x4_t const qv4 = vbslq_f32(m2, vs2, vbslq_f32(m1, vs1, vzero));
                    float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                    vnoise0 = vfmaq_f32(vnoise0, err4, err4);
                    veq0 = vfmaq_f32(veq0, qv4, qv4);
                    {
                        int32x2_t const ev = vuzp1_s32(vget_low_s32(q4), vget_high_s32(q4));
                        int32x2_t const od = vuzp2_s32(vget_low_s32(q4), vget_high_s32(q4));
                        uint64_t const pk = vget_lane_u64(vreinterpret_u64_s32(vadd_s32(vshl_n_s32(ev, 4), od)), 0);
                        acc0 += pack[(uint32_t) pk]; acc1 += pack[pk >> 32];
                    }
                }
                ns = vaddvq_f32(vaddq_f32(vnoise0, vnoise1));
                eqv = vaddvq_f32(vaddq_f32(veq0, veq1));
                acc0 += acc1 + acc2 + acc3;
                if (i + 2 <= n) {
                    int const q0 = (xp[i] >= th0) + (xp[i] >= th1);
                    int const q1 = (xp[i + 1] >= th0) + (xp[i + 1] >= th1);
                    float const qv0 = q0 == 2 ? s2 : (q0 ? step : 0.0f);
                    float const qv1 = q1 == 2 ? s2 : (q1 ? step : 0.0f);
                    float const e0 = ax[i] - qv0, e1 = ax[i + 1] - qv1;
                    ns += e0 * e0 + e1 * e1;
                    eqv += qv0 * qv0 + qv1 * qv1;
                    acc0 += pack[q0 * 16 + q1];
                }
                if (rho1 > 0.0f) {
                    *dz_done_out = 1;
                    *dz_mx_out = 0;
                    *dz_same_out = 0;
                }
            }
            *noise_out = ns;
            *eq_out = eqv;
            *last_nz_out = -1;
            *acc_out = acc0;
            {
                int bits = (int) (acc0 & FQ_HMASK);
                int const b1 = (int) ((acc0 >> 21) & FQ_HMASK);
                int const b2 = (int) (acc0 >> 42);
                if (b1 < bits) bits = b1;
                if (b2 < bits) bits = b2;
                *b0_out = bits;
            }
            return 2;
        }
        if (mx_x < 4.0f) {
            /* mx0 in {3, 4}: > FQ_DZMAX (2) and > 1, so ix0 is never read afterwards! */
            float const th0 = fq_qthr[0] * s34, th1 = fq_qthr[1] * s34;
            float const th2 = fq_qthr[2] * s34, th3 = fq_qthr[3] * s34;
            int const mx_pred = (mxp >= th3) ? 4 : 3;
            const uint64_t *const pack = fq_hpack[fq_hclass[mx_pred]];
            float32x4_t const vzero = vdupq_n_f32(0.0f);
            float32x4_t const vs1 = vdupq_n_f32(step);
            float32x4_t const vs2 = vdupq_n_f32(step * pow43[2]);
            float32x4_t const vs3 = vdupq_n_f32(step * pow43[3]);
            float32x4_t const vs4 = vdupq_n_f32(step * pow43[4]);
            float32x4_t const vth0 = vdupq_n_f32(th0);
            float32x4_t const vth1 = vdupq_n_f32(th1);
            float32x4_t const vth2 = vdupq_n_f32(th2);
            float32x4_t const vth3 = vdupq_n_f32(th3);
            float32x4_t vnoise0 = vzero, vnoise1 = vzero, veq0 = vzero, veq1 = vzero;
            uint64_t acc0 = 0, acc1 = 0, acc2 = 0, acc3 = 0;
            int     i = 0;
            float   ns, eqv;
            for (; i + 8 <= n; i += 8) {
                float32x4_t const x4a = vld1q_f32(xp + i);
                float32x4_t const x4b = vld1q_f32(xp + i + 4);
                uint32x4_t const m1a = vcgeq_f32(x4a, vth0), m2a = vcgeq_f32(x4a, vth1);
                uint32x4_t const m3a = vcgeq_f32(x4a, vth2), m4a = vcgeq_f32(x4a, vth3);
                uint32x4_t const m1b = vcgeq_f32(x4b, vth0), m2b = vcgeq_f32(x4b, vth1);
                uint32x4_t const m3b = vcgeq_f32(x4b, vth2), m4b = vcgeq_f32(x4b, vth3);
                int32x4_t const q4a = vnegq_s32(vaddq_s32(
                    vaddq_s32(vreinterpretq_s32_u32(m1a), vreinterpretq_s32_u32(m2a)),
                    vaddq_s32(vreinterpretq_s32_u32(m3a), vreinterpretq_s32_u32(m4a))));
                int32x4_t const q4b = vnegq_s32(vaddq_s32(
                    vaddq_s32(vreinterpretq_s32_u32(m1b), vreinterpretq_s32_u32(m2b)),
                    vaddq_s32(vreinterpretq_s32_u32(m3b), vreinterpretq_s32_u32(m4b))));
                float32x4_t const qv4a = vbslq_f32(m4a, vs4, vbslq_f32(m3a, vs3, vbslq_f32(m2a, vs2, vbslq_f32(m1a, vs1, vzero))));
                float32x4_t const qv4b = vbslq_f32(m4b, vs4, vbslq_f32(m3b, vs3, vbslq_f32(m2b, vs2, vbslq_f32(m1b, vs1, vzero))));
                float32x4_t const err4a = vsubq_f32(vld1q_f32(ax + i), qv4a);
                float32x4_t const err4b = vsubq_f32(vld1q_f32(ax + i + 4), qv4b);
                vnoise0 = vfmaq_f32(vnoise0, err4a, err4a);
                vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
                veq0 = vfmaq_f32(veq0, qv4a, qv4a);
                veq1 = vfmaq_f32(veq1, qv4b, qv4b);
                {
                    int32x4_t const ev = vuzp1q_s32(q4a, q4b);
                    int32x4_t const od = vuzp2q_s32(q4a, q4b);
                    uint32x4_t const pi = vreinterpretq_u32_s32(vaddq_s32(vshlq_n_s32(ev, 4), od));
                    uint64_t const pk0 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 0);
                    uint64_t const pk1 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 1);
                    acc0 += pack[(uint32_t) pk0];
                    acc1 += pack[pk0 >> 32];
                    acc2 += pack[(uint32_t) pk1];
                    acc3 += pack[pk1 >> 32];
                }
            }
            for (; i + 4 <= n; i += 4) {
                float32x4_t const x4 = vld1q_f32(xp + i);
                uint32x4_t const m1 = vcgeq_f32(x4, vth0), m2 = vcgeq_f32(x4, vth1);
                uint32x4_t const m3 = vcgeq_f32(x4, vth2), m4 = vcgeq_f32(x4, vth3);
                int32x4_t const q4 = vnegq_s32(vaddq_s32(
                    vaddq_s32(vreinterpretq_s32_u32(m1), vreinterpretq_s32_u32(m2)),
                    vaddq_s32(vreinterpretq_s32_u32(m3), vreinterpretq_s32_u32(m4))));
                float32x4_t const qv4 = vbslq_f32(m4, vs4, vbslq_f32(m3, vs3, vbslq_f32(m2, vs2, vbslq_f32(m1, vs1, vzero))));
                float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                vnoise0 = vfmaq_f32(vnoise0, err4, err4);
                veq0 = vfmaq_f32(veq0, qv4, qv4);
                {
                    int32x2_t const ev = vuzp1_s32(vget_low_s32(q4), vget_high_s32(q4));
                    int32x2_t const od = vuzp2_s32(vget_low_s32(q4), vget_high_s32(q4));
                    uint64_t const pk = vget_lane_u64(vreinterpret_u64_s32(vadd_s32(vshl_n_s32(ev, 4), od)), 0);
                    acc0 += pack[(uint32_t) pk];
                    acc1 += pack[pk >> 32];
                }
            }
            ns = vaddvq_f32(vaddq_f32(vnoise0, vnoise1));
            eqv = vaddvq_f32(vaddq_f32(veq0, veq1));
            acc0 += acc1 + acc2 + acc3;
            if (i + 2 <= n) {
                int const q0 = (xp[i] >= th0) + (xp[i] >= th1) + (xp[i] >= th2) + (xp[i] >= th3);
                int const q1 = (xp[i + 1] >= th0) + (xp[i + 1] >= th1) + (xp[i + 1] >= th2) + (xp[i + 1] >= th3);
                float const qv0 = pow43[q0] * step, qv1 = pow43[q1] * step;
                float const e0 = ax[i] - qv0, e1 = ax[i + 1] - qv1;
                ns += e0 * e0 + e1 * e1;
                eqv += qv0 * qv0 + qv1 * qv1;
                acc0 += pack[q0 * 16 + q1];
            }
            *noise_out = ns;
            *eq_out = eqv;
            *last_nz_out = -1;
            *acc_out = acc0;
            {
                int bits = (int) (acc0 & FQ_HMASK);
                int const b1 = (int) ((acc0 >> 21) & FQ_HMASK);
                int const b2 = (int) (acc0 >> 42);
                if (b1 < bits) bits = b1;
                if (b2 < bits) bits = b2;
                *b0_out = bits;
            }
            return mx_pred;
        }
        {
            /* 4.0f <= mx_x < 15.0f: mx0 in {4..15}, > FQ_DZMAX and > 1, ix0 never read afterwards! */
            static const uint8_t dup_idx[16] = { 0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12 };
            static const uint8_t add_idx[16] = { 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3 };
            int const mx_pred = (int) (mx_x + adj43[(int) mx_x]);
            const uint64_t *const pack = fq_hpack[fq_hclass[mx_pred]];
            uint8x16x4_t const t_adj = vld1q_u8_x4((const uint8_t *) adj43);
            uint8x16x4_t const t_pow = vld1q_u8_x4((const uint8_t *) pow43);
            uint8x16_t const vdup = vld1q_u8(dup_idx);
            uint8x16_t const vadd = vld1q_u8(add_idx);
            float32x4_t const vistep = vdupq_n_f32(istep);
            float32x4_t const vstep = vdupq_n_f32(step);
            float32x4_t vnoise0 = vdupq_n_f32(0.0f), vnoise1 = vdupq_n_f32(0.0f);
            float32x4_t veq0 = vdupq_n_f32(0.0f), veq1 = vdupq_n_f32(0.0f);
            uint64_t acc0 = 0, acc1 = 0, acc2 = 0, acc3 = 0;
            int     i = 0;
            float   ns, eqv;
            for (; i + 8 <= n; i += 8) {
                float32x4_t const x4a = vmulq_f32(vld1q_f32(xp + i), vistep);
                float32x4_t const x4b = vmulq_f32(vld1q_f32(xp + i + 4), vistep);
                uint32x4_t const q0a = vcvtq_u32_f32(x4a), q0b = vcvtq_u32_f32(x4b);
                fq_tbl_idx_t const bi0a = FQ_TBL_IDX(q0a, vdup, vadd);
                fq_tbl_idx_t const bi0b = FQ_TBL_IDX(q0b, vdup, vadd);
                float32x4_t const adj4a = FQ_TBL_F32(t_adj, bi0a);
                float32x4_t const adj4b = FQ_TBL_F32(t_adj, bi0b);
                uint32x4_t const qfa = vcvtq_u32_f32(vaddq_f32(x4a, adj4a));
                uint32x4_t const qfb = vcvtq_u32_f32(vaddq_f32(x4b, adj4b));
                fq_tbl_idx_t const bifa = FQ_TBL_IDX(qfa, vdup, vadd);
                fq_tbl_idx_t const bifb = FQ_TBL_IDX(qfb, vdup, vadd);
                float32x4_t const qv4a = vmulq_f32(FQ_TBL_F32(t_pow, bifa), vstep);
                float32x4_t const qv4b = vmulq_f32(FQ_TBL_F32(t_pow, bifb), vstep);
                float32x4_t const err4a = vsubq_f32(vld1q_f32(ax + i), qv4a);
                float32x4_t const err4b = vsubq_f32(vld1q_f32(ax + i + 4), qv4b);
                vnoise0 = vfmaq_f32(vnoise0, err4a, err4a);
                vnoise1 = vfmaq_f32(vnoise1, err4b, err4b);
                veq0 = vfmaq_f32(veq0, qv4a, qv4a);
                veq1 = vfmaq_f32(veq1, qv4b, qv4b);
                {
                    uint32x4_t const ev = vuzp1q_u32(qfa, qfb);
                    uint32x4_t const od = vuzp2q_u32(qfa, qfb);
                    uint32x4_t const pi = vaddq_u32(vshlq_n_u32(ev, 4), od);
                    uint64_t const pk0 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 0);
                    uint64_t const pk1 = vgetq_lane_u64(vreinterpretq_u64_u32(pi), 1);
                    acc0 += pack[(uint32_t) pk0];
                    acc1 += pack[pk0 >> 32];
                    acc2 += pack[(uint32_t) pk1];
                    acc3 += pack[pk1 >> 32];
                }
            }
            for (; i + 4 <= n; i += 4) {
                float32x4_t const x4 = vmulq_f32(vld1q_f32(xp + i), vistep);
                uint32x4_t const q0 = vcvtq_u32_f32(x4);
                fq_tbl_idx_t const bi0 = FQ_TBL_IDX(q0, vdup, vadd);
                float32x4_t const adj4 = FQ_TBL_F32(t_adj, bi0);
                uint32x4_t const qf = vcvtq_u32_f32(vaddq_f32(x4, adj4));
                fq_tbl_idx_t const bif = FQ_TBL_IDX(qf, vdup, vadd);
                float32x4_t const qv4 = vmulq_f32(FQ_TBL_F32(t_pow, bif), vstep);
                float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                vnoise0 = vfmaq_f32(vnoise0, err4, err4);
                veq0 = vfmaq_f32(veq0, qv4, qv4);
                {
                    uint32x2_t const ev = vuzp1_u32(vget_low_u32(qf), vget_high_u32(qf));
                    uint32x2_t const od = vuzp2_u32(vget_low_u32(qf), vget_high_u32(qf));
                    uint64_t const pk = vget_lane_u64(vreinterpret_u64_u32(vadd_u32(vshl_n_u32(ev, 4), od)), 0);
                    acc0 += pack[(uint32_t) pk];
                    acc1 += pack[pk >> 32];
                }
            }
            ns = vaddvq_f32(vaddq_f32(vnoise0, vnoise1));
            eqv = vaddvq_f32(vaddq_f32(veq0, veq1));
            acc0 += acc1 + acc2 + acc3;
            if (i + 2 <= n) {
                float const x0 = xp[i] * istep, x1 = xp[i + 1] * istep;
                int const q0 = (int) (x0 + adj43[(int) x0]);
                int const q1 = (int) (x1 + adj43[(int) x1]);
                float const qv0 = pow43[q0] * step, qv1 = pow43[q1] * step;
                float const e0 = ax[i] - qv0, e1 = ax[i + 1] - qv1;
                ns += e0 * e0 + e1 * e1;
                eqv += qv0 * qv0 + qv1 * qv1;
                acc0 += pack[q0 * 16 + q1];
            }
            *noise_out = ns;
            *eq_out = eqv;
            *last_nz_out = -1;
            *acc_out = acc0;
            {
                int bits = (int) (acc0 & FQ_HMASK);
                int const b1 = (int) ((acc0 >> 21) & FQ_HMASK);
                int const b2 = (int) (acc0 >> 42);
                if (b1 < bits) bits = b1;
                if (b2 < bits) bits = b2;
                *b0_out = bits;
            }
            return mx_pred;
        }
#endif
    }
#else
    (void) rho1;
    (void) need_ix0;
    (void) dz_mx_out;
    (void) dz_same_out;
    (void) dz_noise_out;
    (void) dz_eq_out;
    (void) dz_b_out;
#endif
    {
        float const istep_f = fq_istep[s + FQ_SOFF];
        float const step_f = fq_step[s + FQ_SOFF];
        float const mx_xf = mxp * istep_f;
        int const mx_pred = (mx_xf >= 15.0f && mx_xf <= 8190.0f) ? (int) (mx_xf + adj43[(int) mx_xf]) : 0;
        if (mx_pred > 15 && (n & 1) == 0) {
            /* Fused mx0 > 15 (escape-table) quantize + noise + eq + fq_hesc bit count (no ix0 stores!) */
            uint64_t acc0 = 0, acc1 = 0;
            float   noise0 = 0.0f, noise1 = 0.0f, eq0 = 0.0f, eq1 = 0.0f;
            int     i = 0, t1, t2, b1, b2, nesc;
#if defined(FQ_NEON) && defined(FQ_A64)
            {
                float32x4_t const vistep_v = vdupq_n_f32(istep_f);
                float32x4_t const vstep_v = vdupq_n_f32(step_f);
                int32x4_t const v15 = vdupq_n_s32(15);
                float32x4_t vn0 = vdupq_n_f32(0.0f), ve0 = vdupq_n_f32(0.0f);
                int32x4_t vnesc = vdupq_n_s32(0);
                for (; i + 3 < n; i += 4) {
                    float32x4_t const x4 = vmulq_f32(vld1q_f32(xp + i), vistep_v);
                    uint64x2_t const q0_u64 = vreinterpretq_u64_s32(vcvtq_s32_f32(x4));
                    uint64_t const q0_lo = vgetq_lane_u64(q0_u64, 0), q0_hi = vgetq_lane_u64(q0_u64, 1);
                    float32x4_t adj4_v = vdupq_n_f32(adj43[(uint32_t) q0_lo]);
                    adj4_v = vsetq_lane_f32(adj43[q0_lo >> 32], adj4_v, 1);
                    adj4_v = vsetq_lane_f32(adj43[(uint32_t) q0_hi], adj4_v, 2);
                    adj4_v = vsetq_lane_f32(adj43[q0_hi >> 32], adj4_v, 3);
                    {
                        int32x4_t const qfv = vcvtq_s32_f32(vaddq_f32(x4, adj4_v));
                        uint32x4_t const ge15 = vcgeq_s32(qfv, v15);
                        int32x4_t const cv = vminq_s32(qfv, v15);
                        uint64_t const qf_lo = vgetq_lane_u64(vreinterpretq_u64_s32(qfv), 0);
                        uint64_t const qf_hi = vgetq_lane_u64(vreinterpretq_u64_s32(qfv), 1);
                        uint64_t const c_lo = vgetq_lane_u64(vreinterpretq_u64_s32(cv), 0);
                        uint64_t const c_hi = vgetq_lane_u64(vreinterpretq_u64_s32(cv), 1);
                        float32x4_t p4_v = vdupq_n_f32(pow43[(uint32_t) qf_lo]);
                        p4_v = vsetq_lane_f32(pow43[qf_lo >> 32], p4_v, 1);
                        p4_v = vsetq_lane_f32(pow43[(uint32_t) qf_hi], p4_v, 2);
                        p4_v = vsetq_lane_f32(pow43[qf_hi >> 32], p4_v, 3);
                        {
                            float32x4_t const qv4 = vmulq_f32(p4_v, vstep_v);
                            float32x4_t const err4 = vsubq_f32(vld1q_f32(ax + i), qv4);
                            vn0 = vfmaq_f32(vn0, err4, err4);
                            ve0 = vfmaq_f32(ve0, qv4, qv4);
                        }
                        vnesc = vsubq_s32(vnesc, vreinterpretq_s32_u32(ge15));
                        acc0 += fq_hesc[((uint32_t) c_lo) * 16 + (c_lo >> 32)];
                        acc1 += fq_hesc[((uint32_t) c_hi) * 16 + (c_hi >> 32)];
                    }
                }
                noise0 = vaddvq_f32(vn0);
                eq0 = vaddvq_f32(ve0);
                acc0 += ((uint64_t) (uint32_t) vaddvq_s32(vnesc)) << 42;
            }
#else
            for (; i + 3 < n; i += 4) {
                float const x0 = xp[i] * istep_f, x1 = xp[i + 1] * istep_f;
                float const x2 = xp[i + 2] * istep_f, x3 = xp[i + 3] * istep_f;
                int const q0 = (int) (x0 + adj43[(int) x0]), q1 = (int) (x1 + adj43[(int) x1]);
                int const q2 = (int) (x2 + adj43[(int) x2]), q3 = (int) (x3 + adj43[(int) x3]);
                float const qv0 = pow43[q0] * step_f, qv1 = pow43[q1] * step_f;
                float const qv2 = pow43[q2] * step_f, qv3 = pow43[q3] * step_f;
                float const e0 = ax[i] - qv0, e1 = ax[i + 1] - qv1;
                float const e2 = ax[i + 2] - qv2, e3 = ax[i + 3] - qv3;
                int     c0 = q0, c1 = q1, c2 = q2, c3 = q3;
                uint64_t ne0 = 0, ne1 = 0;
                if (c0 >= 15) { c0 = 15; ne0++; }
                if (c1 >= 15) { c1 = 15; ne0++; }
                if (c2 >= 15) { c2 = 15; ne1++; }
                if (c3 >= 15) { c3 = 15; ne1++; }
                acc0 += fq_hesc[c0 * 16 + c1] + (ne0 << 42);
                acc1 += fq_hesc[c2 * 16 + c3] + (ne1 << 42);
                noise0 += e0 * e0 + e2 * e2;
                noise1 += e1 * e1 + e3 * e3;
                eq0 += qv0 * qv0 + qv2 * qv2;
                eq1 += qv1 * qv1 + qv3 * qv3;
            }
#endif
            for (; i + 1 < n; i += 2) {
                float const x0 = xp[i] * istep_f, x1 = xp[i + 1] * istep_f;
                int const q0 = (int) (x0 + adj43[(int) x0]), q1 = (int) (x1 + adj43[(int) x1]);
                float const qv0 = pow43[q0] * step_f, qv1 = pow43[q1] * step_f;
                float const e0 = ax[i] - qv0, e1 = ax[i + 1] - qv1;
                int     c0 = q0, c1 = q1;
                uint64_t ne0 = 0;
                if (c0 >= 15) { c0 = 15; ne0++; }
                if (c1 >= 15) { c1 = 15; ne0++; }
                acc0 += fq_hesc[c0 * 16 + c1] + (ne0 << 42);
                noise0 += e0 * e0; noise1 += e1 * e1;
                eq0 += qv0 * qv0; eq1 += qv1 * qv1;
            }
            acc0 += acc1;
            *noise_out = noise0 + noise1;
            *eq_out = eq0 + eq1;
            *acc_out = acc0;
            *last_nz_out = -1;
            nesc = (int) (acc0 >> 42);
            fq_esc_tables(mx_pred - 15, &t1, &t2);
            b1 = (int) (acc0 & FQ_HMASK) + nesc * (int) ht[t1].xlen;
            b2 = (int) ((acc0 >> 21) & FQ_HMASK) + nesc * (int) ht[t2].xlen;
            *b0_out = b1 > b2 ? b2 : b1;
            return mx_pred;
        }
        {
            int const mx0 = fq_quant_noise_fits(xp, ax, n, s, mxp, ix, noise_out, eq_out);
            *b0_out = fq_band_bits_acc(gfc, ix, n, mx0, acc_out);
            *last_nz_out = -1;
            return mx0;
        }
    }
}

/* Exact count1 bit count for the highest band (b == nb - 1): trailing zero quads are rzero (0 bits) */
static inline int
fq_band_bits_rzero(const lame_internal_flags * gfc, const int *ix, int n, int mx, int trim_rzero)
{
    if (!trim_rzero || mx != 1)
        return fq_band_bits(gfc, ix, n, mx);
    {
        int n_eff = n;
        while (n_eff >= 4 && (ix[n_eff - 1] | ix[n_eff - 2] | ix[n_eff - 3] | ix[n_eff - 4]) == 0)
            n_eff -= 4;
        if (n_eff <= 0)
            return 0;
        return fq_band_bits(gfc, ix, n_eff, 1);
    }
}

static void
fq_build(const lame_internal_flags * gfc, const flame_params_t * fp, const fq_geom * gm, const gr_info * gi,
         const FLOAT * l3_xmin, const FLOAT * xrpow, fq_unit * u, float dstop, int extend, int is_side, float stereo_t_env)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    int     b, j = 0, ix[SAMPLES_PER_GRANULE];
    float const hz_l = cfg->samplerate_out / 1152.0f, hz_s = cfg->samplerate_out / 384.0f;
    float const lp_hz = (cfg->lowpass2 > 0) ? (0.5f * cfg->lowpass2 * cfg->samplerate_out) : 0.0f;
    int const dzmax = FQ_DZMAX;
    int const use_gm = (gm != NULL && gm->ready && gm->nb == gi->granule.psymax && gm->nsf == gi->granule.sfbmax);

    if (!extend) {
    u->nb = gi->granule.psymax;
    u->nsf = gi->granule.sfbmax;
    u->is_short = (gi->granule.block_type == SHORT_TYPE);
    u->is_mixed = (u->is_short && gi->granule.mixed_block_flag) ? 1 : 0;
    u->nl = u->is_mixed ? gi->granule.psy_lmax : 0;
    u->sfb_smin = u->is_mixed ? gi->granule.sfb_smin : 0;
    u->sfbdivide = u->is_short ? gi->granule.sfbdivide : 11;
    u->kappa_u = (is_side && fp->side_kappa >= 0.0f) ? fp->side_kappa : fp->kappa;
    u->hcap_u = fp->hole_lam_cap * ((use_gm && (gm->mus_active || gm->u_active) && gm->mus_hcap_mul > 0.0f) ? gm->mus_hcap_mul : 1.0f);
    u->stereo_t_u = stereo_t_env;
    u->is_side_u = is_side;
    u->u_air_on = (fp->mus_nn_scale > 0.0f || fp->air_mono > 0.0f || fp->short_air > 0.0f || (use_gm && gm->u_active)) ? 1 : 0;
    u->air_target_u = (fp->air_target > 0.0f) ? fp->air_target
        : ((use_gm && gm->air_target_g > 0.0f) ? gm->air_target_g : fq_nn_mus_w[1021]);
    u->air_thr_u = (use_gm && gm->air_thr_g > 0.0f) ? gm->air_thr_g : fq_nn_mus_w[1022];
    u->last_active_b = u->nb - 1;
    if (use_gm && gm->u_active && !u->is_short) {
        int bb, lab = u->nb - 1;
        for (bb = 0; bb < u->nb; bb++) {
            int ii, st_ = gfc->scalefac_band.l[bb], en_ = gfc->scalefac_band.l[bb + 1];
            float m2 = 0.0f;
            u->zb_u[bb] = gm->zb[bb];
            for (ii = st_; ii < en_; ii++) { float v = fabsf(gi->granule.xr[ii]); if (v > m2) m2 = v; }
            if (m2 > 1e-12f) lab = bb;
        }
        u->last_active_b = lab;
    }
    u->p_lo_u = fp->p;
    u->p_hi_u = (fp->p_hi > 0.0f) ? fp->p_hi
        : ((fp->stereo_p_hi > 0.0f) ? (fp->p + stereo_t_env * (fp->stereo_p_hi - fp->p)) : 0.0f);
    if (gm != NULL && !is_side && !u->is_short && fp->nn_scale > 0.0f) {
        if (gm->dp_lo != 0.0f)
            u->p_lo_u = Min(Max(u->p_lo_u + gm->dp_lo, 0.72f), 1.35f);
        if (u->p_hi_u > 0.0f && gm->dp_hi != 0.0f)
            u->p_hi_u = Min(Max(u->p_hi_u + gm->dp_hi, 1.00f), 1.65f);
    }
    u->hole_scale = 3.0102999566f / fp->hole_db;
    u->hole_floor = powf(10.0f, -0.1f * fp->hole_db);
    for (b = 0; b < u->nb; b++) {
        u->start[b] = j;
        j += gi->granule.width[b];
    }
    u->start[u->nb] = j;
    }

    /* Optional decoupled inter-frame vs intra-frame alpha reference scale */
    float   xmin_ref_pow = 1.0f;
    if (!extend && fp->alpha_band >= 0.0f && fp->alpha != fp->alpha_band) {
        double  sw = 0.0, sl = 0.0;
        for (b = 0; b < u->nb; b++) {
            float const wb = use_gm ? gm->wz[b] : 1.0f;
            if (l3_xmin[b] > 1e-20f && wb > 0.0f) {
                sw += wb;
                sl += wb * log((double) l3_xmin[b]);
            }
        }
        if (sw > 0.0)
            xmin_ref_pow = (float) exp((fp->alpha - fp->alpha_band) * (sl / sw));
    }

    int const high_prof = fq_high_profile(gfc);
    for (b = 0; b < u->nb; b++) {
        const FLOAT *const xr = gi->granule.xr + u->start[b];
        const FLOAT *const xp = xrpow + u->start[b];
        int const n = gi->granule.width[b];
        int     n_eff;
        float   en = 0, mxp = 0, fc;
        float const xmin = extend ? u->xmin[b] : l3_xmin[b];
        float const xa = extend ? u->xa[b]
            : ((fp->alpha_band >= 0.0f)
                ? (xmin_ref_pow * ((fp->alpha_band != 0.0f) ? fq_fast_powf(xmin, fp->alpha_band) : 1.0f))
                : ((fp->alpha != 0.0f) ? fq_fast_powf(xmin, fp->alpha) : 1.0f));
        float   inv_xmin, inv_en, wxa, kn_b;
        float const p_base = (extend ? u->p_lo_b[b]
            : ((use_gm && (gm->mus_active || gm->u_active) && !u->is_short && !is_side)
               ? Min(Max(u->p_lo_u + gm->mus_dplo[b], 0.65f), 1.90f) : u->p_lo_u));
        float const p_hi_u = (extend ? u->p_hi_b[b]
            : ((use_gm && (gm->mus_active || gm->u_active) && !u->is_short && u->p_hi_u > 0.0f)
               ? Min(Max(u->p_hi_u + (is_side ? gm->mus_dsphi[b] : gm->mus_dphi[b]), 0.95f), 2.35f) : u->p_hi_u));
        float const hole_p = fp->hole_p;
        float   env_beta_b = 0.0f, sqrt_en_b = 0.0f;
        float const h_scale = u->hole_scale, h_floor = u->hole_floor;
        float   ax[SAMPLES_PER_GRANULE];
        int     i, k, s0, ix0[SAMPLES_PER_GRANULE], ix2[SAMPLES_PER_GRANULE], extra = 0;
        int     has_pen_b;

        if (extend) {
            if (!u->trunc[b])
                continue;
            en = u->en[b];
            mxp = u->mxp[b];
            s0 = u->szero[b];
            n_eff = u->n_eff[b];
            inv_xmin = u->inv_xmin[b];
            inv_en = u->inv_en[b];
            wxa = u->wxa[b];
            kn_b = u->kn[b];
            u->trunc[b] = 0;
            env_beta_b = u->env_beta[b];
            sqrt_en_b = u->sqrt_en[b];
            has_pen_b = (kn_b > 0.0f && en > xmin);
            if (!has_pen_b && u->kmax[b] == 1 && u->dz[b] < dstop) {
                u->trunc[b] = 1;
                continue;
            }
            if (u->kmax[b] == 1 && u->szero[b] == 0 && mxp >= 1e-12f) {
                s0 = (int) ceil(210.0 + (16.0 / 3.0) * log2(mxp / 0.5946));
                if (s0 > 298) s0 = 298;
                if (s0 < -FQ_SOFF + 1) s0 = -FQ_SOFF + 1;
                while (s0 > -FQ_SOFF + 1 && mxp * fq_istep[s0 - 1 + FQ_SOFF] < 0.5945f) s0--;
                while (s0 < 298 && mxp * fq_istep[s0 + FQ_SOFF] >= 0.5945f) s0++;
                u->szero[b] = s0;
            }
            for (i = 0; i < n; i++)
                ax[i] = fabsf(xr[i]);
            goto entries;
        }

        if (use_gm) {
            u->w[b] = gm->w_band[b];
            if (!u->is_short && b == 21 && fp->sfb21_w > 0.0f)
                u->w[b] *= fp->sfb21_w;
            n_eff = gm->n_eff[b];
            u->n_eff[b] = n_eff;
        }
        else {
        /* weight: the width of the band in Bark, and a third of it for each
           window of a short block */
        {
            float   lo, hi, hi_orig;
            int const b_is_short = (u->is_short && b >= u->nl);
            if (b_is_short) {
                int const sfb = u->sfb_smin + (b - u->nl) / 3;
                lo = gfc->scalefac_band.s[sfb] * hz_s;
                hi_orig = gfc->scalefac_band.s[sfb + 1] * hz_s;
            }
            else {
                lo = u->start[b] * hz_l;
                hi_orig = (u->start[b] + n) * hz_l;
            }
            hi = (lp_hz > 0.0f && hi_orig > lp_hz) ? Max(lo, lp_hz) : hi_orig;
            u->w[b] = fq_band_weight(fp, lo, hi, b_is_short);
            fc = 0.5f * (lo + hi); (void) fc;
            if (lp_hz > 0.0f && hi_orig > lp_hz) {
                if (hi <= lo)
                    n_eff = 0;
                else
                    n_eff = Max(1, (int) (n * (hi - lo) / (hi_orig - lo) + 0.5f));
            }
            else
                n_eff = n;
            if (b >= u->nsf)
                n_eff = 0;
            u->n_eff[b] = n_eff;
        }
        if (!u->is_short && b == 21 && fp->sfb21_w > 0.0f)
            u->w[b] *= fp->sfb21_w;
        }

        {
        float   mx_ax = 0.0f;
        for (i = 0; i < n; i++) {
            float const axi = fabsf(xr[i]);
            ax[i] = axi;
            en += axi * axi;
            if (axi > mx_ax)
                mx_ax = axi;
            if (xp[i] > mxp)
                mxp = xp[i];
        }
        sqrt_en_b = (en > 0.0f) ? sqrtf(en) : 0.0f;
        if (use_gm && (gm->mus_active || gm->u_active) && !u->is_short && en > 0.0f) {
            if (!is_side && b >= 14)
                env_beta_b = gm->mus_env[b];
            else if (is_side && gm->mus_active && b >= 16)
                env_beta_b = Min(FQ_MUS_SIDE_AIR_W * stereo_t_env * fp->mus_nn_scale, 0.75f);
        }
        if ((!is_side || fp->stereo_air) && en > 0.0f) {
            int const first_air_band = fp->stereo_air ? 14 : 17;
            if (fp->air_mono > 0.0f && !u->is_short && b >= first_air_band) {
                float const pk_a = mx_ax * mx_ax;
                float   ton_a = 0.0f;
                float const ramp_a = Min(1.0f, (float) (b - first_air_band + 1)
                                         * (fp->stereo_air ? 0.25f : 0.5f));
                if (n >= 4) {
                    float const rn = 0.58f + 0.69314718f * fq_fast_log2f((float) n);
                    float const rt = Max(0.7f * n, rn * 1.3f);
                    ton_a = Min(Max(fq_fast_log2f(pk_a * n / (en * rn)) / fq_fast_log2f(rt / rn), 0.0f), 1.0f);
                }
                {
                    float const eb_m = fp->air_mono * ramp_a * (1.0f - ton_a);
                    if (eb_m > env_beta_b) env_beta_b = eb_m;
                }
            }
            else if (fp->short_air > 0.0f && u->is_short && b >= u->nl && (u->sfb_smin + (b - u->nl) / 3) >= 9) {
                float const pk_a = mx_ax * mx_ax;
                float   ton_a = 0.0f;
                if (n >= 4) {
                    float const rn = 0.58f + 0.69314718f * fq_fast_log2f((float) n);
                    float const rt = Max(0.7f * n, rn * 1.3f);
                    ton_a = Min(Max(fq_fast_log2f(pk_a * n / (en * rn)) / fq_fast_log2f(rt / rn), 0.0f), 1.0f);
                }
                {
                    float const eb_s = fp->short_air * (1.0f - ton_a);
                    if (eb_s > env_beta_b) env_beta_b = eb_s;
                }
            }
        }
        if (fp->mid_env > 0.0f && !u->is_short && en > 0.0f && b >= 5 && b <= 16) {
            float eb_mid = fp->mid_env;
            if (fp->mid_env_mode != 0 && n >= 4) {
                float const pk_m = mx_ax * mx_ax;
                float const rn = 0.58f + 0.69314718f * fq_fast_log2f((float) n);
                float const rt = Max(0.7f * n, rn * 1.3f);
                float const ton_m = Min(Max(fq_fast_log2f(pk_m * n / (en * rn)) / fq_fast_log2f(rt / rn), 0.0f), 1.0f);
                eb_mid = (fp->mid_env_mode == 1) ? (fp->mid_env * (1.0f - 0.5f * ton_m)) : (fp->mid_env * ton_m);
            }
            if (eb_mid > env_beta_b) env_beta_b = eb_mid;
        }
        }
        if (fq_high_profile(gfc) && en > 1e-20f && n >= 4) {
            /* Use all lines to estimate occupancy. A single peak over a
               diffuse background should not turn off envelope coding. */
            float mass = 0.0f;
            float density, blend, start_hz, center_hz;
            int const short_band = u->is_short && b >= u->nl;
            for (i = 0; i < n; ++i)
                mass += ax[i];
            density = Min(1.0f, Max(0.0f, (mass * mass / (n * en) - 0.18f) * 2.2f));
            start_hz = short_band ? gfc->scalefac_band.s[u->sfb_smin + (b - u->nl) / 3] * hz_s
                                  : u->start[b] * hz_l;
            center_hz = start_hz + 0.5f * n * (short_band ? hz_s : hz_l);
            blend = (0.2f + (is_side ? 0.60f : 0.54f) * density) * Min(1.0f, center_hz / 5000.0f);
            /* Keep fine structure in the presence range. */
            float const presence = Min(1.0f, Max(0.0f, (center_hz - 1200.0f) / 2500.0f))
                * Min(1.0f, Max(0.0f, (8500.0f - center_hz) / 2700.0f));
            env_beta_b = Max(env_beta_b, blend) * (1.0f - 0.35f * presence);
            u->w[b] *= 1.0f + 0.38f * presence;
            /* Favor the last octave gradually, especially the side component.
               Keep the presence-band objective for voice and harmonics. */
            if (center_hz > 12000.0f) {
                float const edge = Min(1.0f, (center_hz - 12000.0f) / 3000.0f);
                env_beta_b = Max(env_beta_b, 0.65f);
                u->w[b] *= 1.0f + edge * (is_side ? 1.25f : 1.0f);
            }
            u->w[b] *= (is_side ? 1.10f : 1.0f)
                * (1.0f + 0.16f * Min(1.0f, Max(0.0f, (center_hz - 6500.0f) / 5000.0f)));
        }
        u->env_beta[b] = env_beta_b;
        u->sqrt_en[b] = sqrt_en_b;
        u->p_lo_b[b] = p_base;
        u->p_hi_b[b] = p_hi_u;
        inv_xmin = 1.0f / xmin;
        inv_en = (en > 0.0f) ? (1.0f / en) : 0.0f;
        wxa = u->w[b] * xa;
        kn_b = u->kappa_u * (float) n_eff * (use_gm ? gm->kap_mul[b] : 1.0f);
        if (is_side && !u->is_short && fp->side_kappa_mid > 0.0f && b >= 4 && b <= 14 && stereo_t_env > 0.25f) {
            kn_b += fp->side_kappa_mid * (float) n_eff;
        }
        has_pen_b = (kn_b > 0.0f && en > xmin);
        u->xmin[b] = xmin;
        u->xa[b] = xa;
        u->en[b] = en;
        u->inv_xmin[b] = inv_xmin;
        u->inv_en[b] = inv_en;
        u->wxa[b] = wxa;
        u->kn[b] = kn_b;
        u->dz[b] = fq_dist_fast(p_base, p_hi_u, wxa, en, inv_xmin);
        u->pz[b] = has_pen_b ? kn_b : 0.0f;
        u->kmax[b] = 1;
        u->szero[b] = 0;
        u->trunc[b] = 0;
        u->has_v[b] = 0;
        u->vk_lo[1][b] = FQ_NS; u->vk_hi[1][b] = 0;
        u->vk_lo[2][b] = FQ_NS; u->vk_hi[2][b] = 0;
        u->vk_lo[3][b] = FQ_NS; u->vk_hi[3][b] = 0;
        u->mxp[b] = mxp;
        if (mxp < 1e-12f)
            continue;
        /* Exact lossless skip: if zeroing a penalty-free band already costs < 1 bit at l2_floor,
           no nonzero step can win unless fq_extend() later deepens the floor. */
        if (!has_pen_b && u->dz[b] < dstop) {
            u->trunc[b] = 1;
            continue;
        }
        s0 = (int) ceil(210.0 + (16.0 / 3.0) * log2(mxp / 0.5946));
        if (s0 > 298)
            s0 = 298;
        if (s0 < -FQ_SOFF + 1)
            s0 = -FQ_SOFF + 1;
        while (s0 > -FQ_SOFF + 1 && mxp * fq_istep[s0 - 1 + FQ_SOFF] < 0.5945f)
            s0--;
        while (s0 < 298 && mxp * fq_istep[s0 + FQ_SOFF] >= 0.5945f)
            s0++;
        u->szero[b] = s0;
      entries:
        {
            int const k_start = extend ? u->kmax[b] : 1;
            unsigned char const old_hv = extend ? u->has_v[b] : 0;
            float   noise_stop;
            float   n0_buf[FQ_NS + 4], eq0_buf[FQ_NS + 4], fb0_buf[FQ_NS + 4];
            float   v_n[3][FQ_NS + 4], v_eq[3][FQ_NS + 4], v_fb[3][FQ_NS + 4];
            float   d_tmp[FQ_NS + 4], p_tmp[FQ_NS + 4];
            int     v_idx[3][FQ_NS], v_cnt[3] = { 0, 0, 0 };
            int     cnt0 = 0, k_end, vi, j;

            int const air_elig = (u->u_air_on && fp->rho2 == 0.0f
                && ((!u->is_short && b >= 14) || (u->is_short && fp->short_air > 0.0f && b >= u->nl && (u->sfb_smin + (b - u->nl) / 3) >= 9))
                && env_beta_b > 0.01f);
            float const air_qb = (fp->quad_bias > 0.0f) ? fp->quad_bias : fq_nn_mus_w[1025];
            float const air_dith_amt = (fp->air_mono > 0.0f || fp->short_air > 0.0f) ? 0.25f : 0.0f;
            int const air_qdyn = (fp->quad_bias > 0.0f) ? 1 : 0;
            unsigned int const air_seed = u->frame_seed_u + (unsigned int) b * 131u;
            fq_air_quads air_aq_buf;
            int     air_prepped = 0;
            if (dstop <= 0.0f)
                noise_stop = -1.0f;
            else if (wxa <= 0.0f)
                noise_stop = FQ_BIG;
            else {
                float const r_stop = dstop / wxa;
                float const pe_stop = (p_hi_u > 0.0f && r_stop > 1.0f) ? p_hi_u : p_base;
                noise_stop = xmin * ((pe_stop == 1.0f) ? r_stop : fq_fast_powf(r_stop, 1.0f / pe_stop));
            }
            int const k_loop_start = k_start;
            for (k = k_loop_start; k < FQ_NS; k++) {
                int const s = s0 - k;
                int     mx0, mxv[2], same[3], b0;
                float   noise0, eq0;
                uint64_t acc0 = 0;
                if (s < -FQ_SOFF)
                    break;
                if (mxp * fq_istep[s + FQ_SOFF] > 8190.0f)
                    break;
                int     last_nz_q = -1, dz_done = 0, dz_mx = 0, dz_same = 1, dz_b = 0;
                float   dz_noise = 0.0f, dz_eq = 0.0f;
                int const need_ix0_b = air_elig || (fp->rho2 > 0.0f)
                    || (b >= u->last_active_b && !u->is_short);
                mx0 = fq_quant_noise_fits_fast(gfc, xp, ax, n, s, mxp, (fp->rho2 == 0.0f ? fp->rho1 : 0.0f),
                                               need_ix0_b, ix0, &noise0, &eq0, &acc0, &last_nz_q, &b0,
                                               &dz_done, &dz_mx, &dz_same, &dz_noise, &dz_eq, &dz_b);
                /* the zeros at the end of the last band are past the end of the count1 region */
                if (b >= u->last_active_b && !u->is_short && mx0 == 1) {
                    int n_eff = (last_nz_q >= 0) ? last_nz_q : n;
                    if (last_nz_q < 0) {
                        while (n_eff >= 4 && (ix0[n_eff - 1] | ix0[n_eff - 2] | ix0[n_eff - 3] | ix0[n_eff - 4]) == 0)
                            n_eff -= 4;
                    }
                    last_nz_q = n_eff; /* for the air variant below, which trims from here too */
                    if (n_eff <= 0)
                        b0 = 0;
                    else if (n_eff < n && (n & 3) == 0) {
                        uint64_t const acc_t = acc0 - (uint64_t) ((n - n_eff) >> 2) * fq_mx1_pack[0];
                        int const t_b0 = (int) (acc_t & FQ_HMASK);
                        int const t_a1 = (int) ((acc_t >> 21) & FQ_HMASK);
                        int const t_a2 = (int) (acc_t >> 42);
                        int     t_mn = t_a2 < t_a1 ? t_a2 : t_a1;
                        b0 = t_b0 < t_mn ? t_b0 : t_mn;
                    }
                    else if (n_eff < n)
                        b0 = fq_band_bits(gfc, ix0, n_eff, 1);
                }
                if (b0 >= FQ_NONE)
                    break;
                n0_buf[cnt0] = noise0;
                eq0_buf[cnt0] = eq0;
                fb0_buf[cnt0] = (float) b0;
                cnt0++;
                /* Legacy v=1 energy-preserving rounding omitted: superseded by quad-aware count1 air_c1 (v=3). */
                /* wider dead zones provide better rate-distortion candidates for small-amplitude bands */
                if (mx0 <= dzmax && (fp->rho1 > 0 || fp->rho2 > 0)) {
                    if (fp->rho2 > 0) {
                        int     v2_ok = 0;
                        fq_quant_band_two(xp, n, s, mxp, fp->rho1, fp->rho2, ix0, ix2, ix, &mxv[0], &mxv[1], same);
                        if (fp->rho1 > 0 && mxv[0] > 0 && !same[0]) {
                            float   ea;
                            float const na = fq_noise_band_ax_mx(ax, ix2, n, s, mxv[0], &ea);
                            int const vc = v_cnt[1]++;
                            v_idx[1][vc] = k;
                            v_n[1][vc] = na;
                            v_eq[1][vc] = ea;
                            v_fb[1][vc] = (float) fq_band_bits(gfc, ix2, n, mxv[0]);
                            v2_ok = 1;
                        }
                        if (mxv[1] > 0 && !same[1] && !(v2_ok && same[2])) {
                            float   eb_v;
                            float const nb_v = fq_noise_band_ax_mx(ax, ix, n, s, mxv[1], &eb_v);
                            int const vc = v_cnt[2]++;
                            v_idx[2][vc] = k;
                            v_n[2][vc] = nb_v;
                            v_eq[2][vc] = eb_v;
                            v_fb[2][vc] = (float) fq_band_bits(gfc, ix, n, mxv[1]);
                        }
                    }
                    else if (dz_done) {
                        if (dz_mx > 0 && !dz_same) {
                            int const vc = v_cnt[1]++;
                            v_idx[1][vc] = k;
                            v_n[1][vc] = dz_noise;
                            v_eq[1][vc] = dz_eq;
                            v_fb[1][vc] = (float) dz_b;
                        }
                    }
                    else if (mxp * fq_istep[s + FQ_SOFF] >= 1.0f - fp->rho1 * adj43[0]) {
                        float   na, ea;
                        int const b_dz = fq_quant_noise_one(xp, ax, n, s, mxp, fp->rho1, ix0, ix2, &mxv[0], &same[0], &na, &ea);
                        if (mxv[0] > 0 && !same[0]) {
                            int const vc = v_cnt[1]++;
                            v_idx[1][vc] = k;
                            v_n[1][vc] = na;
                            v_eq[1][vc] = ea;
                            v_fb[1][vc] = (float) ((b_dz >= 0) ? b_dz : fq_band_bits(gfc, ix2, n, mxv[0]));
                        }
                    }
                }
                if (air_elig && mx0 <= 1 && eq0 < en * 0.90f) {
                    float const step_s = fq_step[s + FQ_SOFF];
                    float const step2_s = step_s * step_s;
                    int const skip_air = (mx0 == 1 && (!u->is_short || b < u->last_active_b)
                                          && (u->air_target_u * en - eq0) < 0.49f * step2_s);
                    if (!skip_air && mxp >= u->air_thr_u * fq_step34[s + FQ_SOFF]) {
                        float na_c1, ea_c1;
                        int     mx_c1, b_c1 = -1;
                        int const trim_rz = (b >= u->last_active_b);
                        if (!air_prepped) {
                            float const min_xp_cut = (u->air_thr_u / fq_qthr[1]) * mxp * 0.999f;
                            fq_air_quads_init(&air_aq_buf, xp, n, u->start[b], air_seed, air_dith_amt, min_xp_cut);
                            air_prepped = 1;
                        }
                        mx_c1 = fq_quant_air_c1_fast(xp, ax, ix0, mx0, noise0, eq0,
                                                     &air_aq_buf, NULL, NULL, n, s, u->start[b], en,
                                                     u->air_target_u, u->air_thr_u, air_qb,
                                                     air_seed, air_dith_amt, air_qdyn, ix0, &na_c1, &ea_c1,
                                                     acc0, last_nz_q, trim_rz, &b_c1);
                        if (mx_c1 == 1) {
                            int const vc = v_cnt[2]++;
                            v_idx[2][vc] = k;
                            v_n[2][vc] = na_c1;
                            v_eq[2][vc] = ea_c1;
                            v_fb[2][vc] = (float) ((b_c1 >= 0) ? b_c1 : fq_band_bits_rzero(gfc, ix0, n, 1, trim_rz));
                        }
                    }
                }
                u->kmax[b] = k + 1;
                if (noise0 < xmin * fp->fine)
                    break;
                if (noise0 < noise_stop && ++extra > FQ_TAIL) {
                    u->trunc[b] = 1;
                    break;
                }
            }
            k_end = u->kmax[b];
            /* Batch 4-wide NEON eff_noise + dist + hole_pen for v=0 */
            if (cnt0 > 0) {
                int const pad0 = (cnt0 + 3) & ~3;
                float  *restrict d0 = u->dist[0][b] + k_start;
                float  *restrict f0 = u->fb[0][b] + k_start;
                for (j = cnt0; j < pad0; j++) {
                    n0_buf[j] = 0.0f;
                    eq0_buf[j] = en;
                }
                fq_batch_dist_pen(cnt0, n0_buf, eq0_buf, p_base, p_hi_u, wxa, inv_xmin,
                                  has_pen_b, kn_b, hole_p, h_scale, h_floor, en, inv_en,
                                  high_prof, sqrt_en_b, env_beta_b, d_tmp, p_tmp);
                if (has_pen_b) {
                    float  *restrict q0 = u->fbp[0][b] + k_start;
                    for (j = 0; j < cnt0; j++) {
                        d0[j] = d_tmp[j];
                        f0[j] = fb0_buf[j];
                        q0[j] = fb0_buf[j] + p_tmp[j];
                    }
                }
                else {
                    for (j = 0; j < cnt0; j++) {
                        d0[j] = d_tmp[j];
                        f0[j] = fb0_buf[j];
                    }
                }
            }
            /* Deferred fill + batched NEON eff_noise + dist/pen for populated extra variants only */
            for (vi = 0; vi < 3; vi++) {
                int const v = vi + 1;
                int const vc = v_cnt[vi];
                int const had = (old_hv >> v) & 1;
                int     fill_lo;
                if (vc == 0 && !had)
                    continue;
                fill_lo = (extend && !had) ? 1 : k_start;
                {
                    float  *restrict dv = u->dist[v][b];
                    float  *restrict fv = u->fb[v][b];
                    if (has_pen_b) {
                        float  *restrict qv = u->fbp[v][b];
                        for (j = fill_lo; j < k_end; j++) {
                            dv[j] = FQ_BIG;
                            fv[j] = 0.0f;
                            qv[j] = 0.0f;
                        }
                    }
                    else {
                        for (j = fill_lo; j < k_end; j++) {
                            dv[j] = FQ_BIG;
                            fv[j] = 0.0f;
                        }
                    }
                    if (vc > 0) {
                        int const padv = (vc + 3) & ~3;
                        float const v_env_beta = (vi == 2 && fp->rho2 > 0.0f) ? 0.0f : env_beta_b;
                        for (j = vc; j < padv; j++) {
                            v_n[vi][j] = 0.0f;
                            v_eq[vi][j] = en;
                        }
                        fq_batch_dist_pen(vc, v_n[vi], v_eq[vi], p_base, p_hi_u, wxa, inv_xmin,
                                          has_pen_b, kn_b, hole_p, h_scale, h_floor, en, inv_en,
                                          high_prof, sqrt_en_b, v_env_beta, d_tmp, p_tmp);
                        if (has_pen_b) {
                            float  *restrict qv = u->fbp[v][b];
                            for (j = 0; j < vc; j++) {
                                int const kk = v_idx[vi][j];
                                dv[kk] = d_tmp[j];
                                fv[kk] = v_fb[vi][j];
                                qv[kk] = v_fb[vi][j] + p_tmp[j];
                            }
                        }
                        else {
                            for (j = 0; j < vc; j++) {
                                int const kk = v_idx[vi][j];
                                dv[kk] = d_tmp[j];
                                fv[kk] = v_fb[vi][j];
                            }
                        }
                        u->has_v[b] |= (unsigned char) (1 << v);
                        if (v_idx[vi][0] < (int) u->vk_lo[v][b])
                            u->vk_lo[v][b] = (unsigned char) v_idx[vi][0];
                        if (v_idx[vi][vc - 1] + 1 > (int) u->vk_hi[v][b])
                            u->vk_hi[v][b] = (unsigned char) (v_idx[vi][vc - 1] + 1);
                    }
                }
            }
            if (u->has_v[b] == 0 && k_end > k_start)
                memset(u->var[b] + k_start, 0, (size_t) (k_end - k_start));
        }
    }
}

static void
fq_set_lambda(const flame_params_t * fp, fq_unit * u, float lambda)
{
    int     b, k, sbest = -1000;
    float const lam_pen = (u->hcap_u > 0.0f && lambda > u->hcap_u) ? u->hcap_u : lambda;
    float const lpks = lam_pen * u->ks;
    float const dl = lambda - lpks;
    int const fast_p = (lpks == lambda);
    for (b = 0; b < u->nb; b++) {
        float const pz = u->pz[b];
        float const cz = u->dz[b] + lpks * pz;
        float   best = cz;
        int     kb = 0;
        int const km = u->kmax[b];
        unsigned char const hv = u->has_v[b];
        int const has_p = (pz > 0.0f);
        int const one_term = (!has_p || fast_p);
        float  *restrict C = u->C[b];
        unsigned char *restrict var = u->var[b];
        const float *restrict d0 = u->dist[0][b];
        C[0] = cz;
        var[0] = 0;
        if (km <= 1)
            continue;
        /* Unified v0 NEON pass over [1..km) + sparse [vk_lo, vk_hi) overlay for active variants only */
        {
            const float *restrict f0 = u->fb[0][b];
            const float *restrict q0 = has_p ? u->fbp[0][b] : f0;
            if (hv != 0) {
#ifdef FQ_NEON
                uint8x16_t const vz = vdupq_n_u8(0);
                int     zi = 0;
                for (; zi + 16 <= km; zi += 16)
                    vst1q_u8(var + zi, vz);
                for (; zi < km; zi++)
                    var[zi] = 0;
#else
                memset(var + 1, 0, (size_t) (km - 1));
#endif
            }
            if (one_term) {
#ifdef FQ_NEON
                static const int32_t init_k[4] = { 1, 2, 3, 4 };
                float32x4_t const vlam = vdupq_n_f32(lambda);
                float32x4_t const vcz = vdupq_n_f32(cz);
                int32x4_t const vk4 = vdupq_n_s32(4);
                float32x4_t vb = vcz;
                int32x4_t vbi = vdupq_n_s32(0), vck = vld1q_s32(init_k);
                for (k = 1; k + 4 <= km; k += 4) {
                    float32x4_t const c = vfmaq_f32(vld1q_f32(d0 + k), vlam, vld1q_f32(q0 + k));
                    uint32x4_t const lt = vcltq_f32(c, vb);
                    vst1q_f32(C + k, vminq_f32(c, vcz));
                    vb = vbslq_f32(lt, c, vb);
                    vbi = vbslq_s32(lt, vck, vbi);
                    vck = vaddq_s32(vck, vk4);
                }
                {
                    float   b_arr[4];
                    int32_t k_arr[4];
                    int     lane;
                    vst1q_f32(b_arr, vb);
                    vst1q_s32(k_arr, vbi);
                    for (lane = 0; lane < 4; lane++)
                        if (b_arr[lane] < best || (b_arr[lane] == best && k_arr[lane] < kb)) {
                            best = b_arr[lane];
                            kb = k_arr[lane];
                        }
                }
                for (; k < km; k++) {
                    float const c = d0[k] + lambda * q0[k];
                    C[k] = c < cz ? c : cz;
                    if (c < best) { best = c; kb = k; }
                }
#else
                for (k = 1; k < km; k++) {
                    float const c = d0[k] + lambda * q0[k];
                    C[k] = c < cz ? c : cz;
                    if (c < best) { best = c; kb = k; }
                }
#endif
                if (hv != 0) {
                    int     vx;
                    for (vx = 1; vx < FQ_NV; vx++) {
                        int     k_lo, k_hi;
                        const float *restrict dx, *restrict qx;
                        if (!((hv >> vx) & 1))
                            continue;
                        k_lo = (int) u->vk_lo[vx][b];
                        k_hi = (int) u->vk_hi[vx][b];
                        if (k_lo < 1) k_lo = 1;
                        if (k_hi > km) k_hi = km;
                        if (k_lo >= k_hi)
                            continue;
                        dx = u->dist[vx][b];
                        qx = has_p ? u->fbp[vx][b] : u->fb[vx][b];
                        k = k_lo;
#if defined(FQ_NEON) && defined(FQ_A64)
                        {
                            float32x4_t const vlam_v = vdupq_n_f32(lambda);
                            float32x4_t vb_v = vdupq_n_f32(best);
                            int32x4_t vbi_v = vdupq_n_s32(kb);
                            int32x4_t const vstep4 = vdupq_n_s32(4);
                            int32_t const kinit[4] = { k, k + 1, k + 2, k + 3 };
                            int32x4_t vck_v = vld1q_s32(kinit);
                            uint8x8_t const vvx = vdup_n_u8((uint8_t) vx);
                            for (; k + 4 <= k_hi; k += 4) {
                                float32x4_t const cx4 = vfmaq_f32(vld1q_f32(dx + k), vlam_v, vld1q_f32(qx + k));
                                float32x4_t const cc4 = vld1q_f32(C + k);
                                uint32x4_t const m_c = vcltq_f32(cx4, cc4);
                                if (vmaxvq_u32(m_c) != 0) {
                                    vst1q_f32(C + k, vbslq_f32(m_c, cx4, cc4));
                                    {
                                        uint32_t vcur_u;
                                        memcpy(&vcur_u, var + k, 4);
                                        {
                                            uint8x8_t const vcur = vreinterpret_u8_u32(vdup_n_u32(vcur_u));
                                            uint8x8_t const m8 = vmovn_u16(vcombine_u16(vmovn_u32(m_c), vdup_n_u16(0)));
                                            uint8x8_t const vnew = vbsl_u8(m8, vvx, vcur);
                                            uint32_t const vnew_u = vget_lane_u32(vreinterpret_u32_u8(vnew), 0);
                                            memcpy(var + k, &vnew_u, 4);
                                        }
                                    }
                                    {
                                        uint32x4_t const lt_b = vandq_u32(m_c, vcltq_f32(cx4, vb_v));
                                        uint32x4_t const eq_b = vandq_u32(m_c, vandq_u32(vceqq_f32(cx4, vb_v), vcltq_s32(vck_v, vbi_v)));
                                        uint32x4_t const upd_b = vorrq_u32(lt_b, eq_b);
                                        vb_v = vbslq_f32(upd_b, cx4, vb_v);
                                        vbi_v = vbslq_s32(upd_b, vck_v, vbi_v);
                                    }
                                }
                                vck_v = vaddq_s32(vck_v, vstep4);
                            }
                            if (vminvq_f32(vb_v) <= best) {
                                float   ba[4];
                                int32_t ka[4];
                                int     ln;
                                vst1q_f32(ba, vb_v);
                                vst1q_s32(ka, vbi_v);
                                for (ln = 0; ln < 4; ln++)
                                    if (ba[ln] < best || (ba[ln] == best && ka[ln] < kb)) {
                                        best = ba[ln];
                                        kb = ka[ln];
                                    }
                            }
                        }
#endif
                        for (; k < k_hi; k++) {
                            float const cx = dx[k] + lambda * qx[k];
                            if (cx < C[k]) {
                                C[k] = cx;
                                var[k] = (unsigned char) vx;
                                if (cx < best || (cx == best && k < kb)) {
                                    best = cx;
                                    kb = k;
                                }
                            }
                        }
                    }
                }
            }
            else {
#ifdef FQ_NEON
                static const int32_t init_k[4] = { 1, 2, 3, 4 };
                float32x4_t const vdl = vdupq_n_f32(dl);
                float32x4_t const vlp = vdupq_n_f32(lpks);
                float32x4_t const vcz = vdupq_n_f32(cz);
                int32x4_t const vk4 = vdupq_n_s32(4);
                float32x4_t vb = vcz;
                int32x4_t vbi = vdupq_n_s32(0), vck = vld1q_s32(init_k);
                for (k = 1; k + 4 <= km; k += 4) {
                    float32x4_t const c = vfmaq_f32(vfmaq_f32(vld1q_f32(d0 + k), vdl, vld1q_f32(f0 + k)), vlp, vld1q_f32(q0 + k));
                    uint32x4_t const lt = vcltq_f32(c, vb);
                    vst1q_f32(C + k, vminq_f32(c, vcz));
                    vb = vbslq_f32(lt, c, vb);
                    vbi = vbslq_s32(lt, vck, vbi);
                    vck = vaddq_s32(vck, vk4);
                }
                {
                    float   b_arr[4];
                    int32_t k_arr[4];
                    int     lane;
                    vst1q_f32(b_arr, vb);
                    vst1q_s32(k_arr, vbi);
                    for (lane = 0; lane < 4; lane++)
                        if (b_arr[lane] < best || (b_arr[lane] == best && k_arr[lane] < kb)) {
                            best = b_arr[lane];
                            kb = k_arr[lane];
                        }
                }
                for (; k < km; k++) {
                    float const c = d0[k] + dl * f0[k] + lpks * q0[k];
                    C[k] = c < cz ? c : cz;
                    if (c < best) { best = c; kb = k; }
                }
#else
                for (k = 1; k < km; k++) {
                    float const c = d0[k] + dl * f0[k] + lpks * q0[k];
                    C[k] = c < cz ? c : cz;
                    if (c < best) { best = c; kb = k; }
                }
#endif
                if (hv != 0) {
                    int     vx;
                    for (vx = 1; vx < FQ_NV; vx++) {
                        int     k_lo, k_hi;
                        const float *restrict dx, *restrict fx, *restrict qx;
                        if (!((hv >> vx) & 1))
                            continue;
                        k_lo = (int) u->vk_lo[vx][b];
                        k_hi = (int) u->vk_hi[vx][b];
                        if (k_lo < 1) k_lo = 1;
                        if (k_hi > km) k_hi = km;
                        if (k_lo >= k_hi)
                            continue;
                        dx = u->dist[vx][b];
                        fx = u->fb[vx][b];
                        qx = u->fbp[vx][b];
                        k = k_lo;
#if defined(FQ_NEON) && defined(FQ_A64)
                        {
                            float32x4_t const vdl_v = vdupq_n_f32(dl);
                            float32x4_t const vlp_v = vdupq_n_f32(lpks);
                            float32x4_t vb_v = vdupq_n_f32(best);
                            int32x4_t vbi_v = vdupq_n_s32(kb);
                            int32x4_t const vstep4 = vdupq_n_s32(4);
                            int32_t const kinit[4] = { k, k + 1, k + 2, k + 3 };
                            int32x4_t vck_v = vld1q_s32(kinit);
                            uint8x8_t const vvx = vdup_n_u8((uint8_t) vx);
                            for (; k + 4 <= k_hi; k += 4) {
                                float32x4_t const cx4 = vfmaq_f32(vfmaq_f32(vld1q_f32(dx + k), vdl_v, vld1q_f32(fx + k)), vlp_v, vld1q_f32(qx + k));
                                float32x4_t const cc4 = vld1q_f32(C + k);
                                uint32x4_t const m_c = vcltq_f32(cx4, cc4);
                                if (vmaxvq_u32(m_c) != 0) {
                                    vst1q_f32(C + k, vbslq_f32(m_c, cx4, cc4));
                                    {
                                        uint32_t vcur_u;
                                        memcpy(&vcur_u, var + k, 4);
                                        {
                                            uint8x8_t const vcur = vreinterpret_u8_u32(vdup_n_u32(vcur_u));
                                            uint8x8_t const m8 = vmovn_u16(vcombine_u16(vmovn_u32(m_c), vdup_n_u16(0)));
                                            uint8x8_t const vnew = vbsl_u8(m8, vvx, vcur);
                                            uint32_t const vnew_u = vget_lane_u32(vreinterpret_u32_u8(vnew), 0);
                                            memcpy(var + k, &vnew_u, 4);
                                        }
                                    }
                                    {
                                        uint32x4_t const lt_b = vandq_u32(m_c, vcltq_f32(cx4, vb_v));
                                        uint32x4_t const eq_b = vandq_u32(m_c, vandq_u32(vceqq_f32(cx4, vb_v), vcltq_s32(vck_v, vbi_v)));
                                        uint32x4_t const upd_b = vorrq_u32(lt_b, eq_b);
                                        vb_v = vbslq_f32(upd_b, cx4, vb_v);
                                        vbi_v = vbslq_s32(upd_b, vck_v, vbi_v);
                                    }
                                }
                                vck_v = vaddq_s32(vck_v, vstep4);
                            }
                            if (vminvq_f32(vb_v) <= best) {
                                float   ba[4];
                                int32_t ka[4];
                                int     ln;
                                vst1q_f32(ba, vb_v);
                                vst1q_s32(ka, vbi_v);
                                for (ln = 0; ln < 4; ln++)
                                    if (ba[ln] < best || (ba[ln] == best && ka[ln] < kb)) {
                                        best = ba[ln];
                                        kb = ka[ln];
                                    }
                            }
                        }
#endif
                        for (; k < k_hi; k++) {
                            float const cx = dx[k] + dl * fx[k] + lpks * qx[k];
                            if (cx < C[k]) {
                                C[k] = cx;
                                var[k] = (unsigned char) vx;
                                if (cx < best || (cx == best && k < kb)) {
                                    best = cx;
                                    kb = k;
                                }
                            }
                        }
                    }
                }
            }
            if (kb > 0 && u->szero[b] - kb > sbest)
                sbest = u->szero[b] - kb;
        }
    }
    u->sbest = sbest;
}

static inline float
fq_cost(const fq_unit * u, int b, int s)
{
    int const k = u->szero[b] - s;
    if (k <= 0 || k >= u->kmax[b])
        return u->C[b][0];
    return u->C[b][k];
}

static const int fq_cap1[5] = { 0, 1, 3, 7, 15 }; /* slen1 0..4 bits */
static const int fq_cap2[4] = { 0, 1, 3, 7 }; /* slen2 0..3 bits */
static const int fq_scale_long[16] = { 0, 10, 20, 30, 33, 21, 31, 41, 32, 42, 52, 43, 53, 63, 64, 74 };
static const int fq_scale_short[16] = { 0, 18, 36, 54, 54, 36, 54, 72, 54, 72, 90, 72, 90, 108, 108, 126 };
static const int fq_scale_mixed[16] = { 0, 18, 36, 54, 51, 35, 53, 71, 52, 70, 88, 69, 87, 105, 104, 122 };
static const int fq_slen1[16] = { 0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4 };
static const int fq_slen2[16] = { 0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3 };

/* best scalefactor <= cap for one band; base = step at scalefactor 0 */
static inline float
fq_best_sf(const fq_unit * u, int b, int base, int mult, int cap, int *sf_out)
{
    float   best = FQ_BIG;
    int     sf, bsf = 0;
    for (sf = 0; sf <= cap; sf++) {
        float const c = fq_cost(u, b, base - mult * sf);
        if (c < best) {
            best = c;
            bsf = sf;
        }
    }
    if (sf_out)
        *sf_out = bsf;
    return best;
}

/*
 * Fills the tables of the scratch. They are indexed by j = ghi - step, so a
 * lower step (a higher scalefactor) is a higher index. Level 0 is the cost of
 * the band at the step; level c is the lowest cost over the scalefactors
 * 0 .. fq_cap1[c] when scalefactor 0 gives the step. nj entries of level 0
 * are filled. The search reads ng entries of the other levels, from an offset
 * that is at most the preemphasis (long blocks) or the largest subblock gain
 * (short blocks); each level is as long as that and the levels above it need.
 */
static uint64_t
fq_min_tables(const fq_unit * u, fq_scratch * sc, int ghi, int nj, int ng)
{
    int     b, mi, c, j;
    int const use_l = (!u->is_short && u->nb <= 22 && nj <= FQ_MW_L);
    uint64_t active_mask = 0;
    sc->use_long_m = use_l;
    for (b = 0; b < u->nb; b++) {
        float  *restrict e = use_l ? sc->M_long[b][0] : sc->M_short[b][0];
        const float *const C = u->C[b];
        float const c0 = C[0];
        int const k0 = u->szero[b] - ghi; /* table entry at j = 0 */
        int     njb = nj, j1, j2;
        if (u->kmax[b] <= 1)
            continue;
        if (!u->is_short) {
            if (b >= u->nsf)
                njb = ng;
            else if (b >= 11)
                njb = Min(nj, ng + 32 + 4 * pretab[b]);
            else
                njb = Min(nj, ng + 64);
        }
        j1 = 1 - k0;
        j2 = u->kmax[b] - k0; /* j1 <= j < j2 is inside the table */
        if (j1 < 0)
            j1 = 0;
        if (j1 > njb)
            j1 = njb;
        if (j2 > njb)
            j2 = njb;
        if (j2 <= j1)
            continue; /* band is identically c0 across entire reachable gain window */
        active_mask |= (1ULL << b);
#ifdef FQ_NEON
        {
            float32x4_t const vc0 = vdupq_n_f32(c0);
            for (j = 0; j + 4 <= j1; j += 4)
                vst1q_f32(e + j, vc0);
            for (; j < j1; j++)
                e[j] = c0;
            {
                const float *restrict src = C + k0;
                for (j = j1; j + 4 <= j2; j += 4)
                    vst1q_f32(e + j, vld1q_f32(src + j));
                for (; j < j2; j++)
                    e[j] = src[j];
            }
            for (j = j2; j + 4 <= njb; j += 4)
                vst1q_f32(e + j, vc0);
            for (; j < njb; j++)
                e[j] = c0;
        }
#else
        for (j = 0; j < j1; j++)
            e[j] = c0;
        for (; j < j2; j++)
            e[j] = C[k0 + j];
        for (; j < njb; j++)
            e[j] = c0;
#endif
        if (b < u->nsf) {
            int const ncap = u->is_short ? (b < u->sfbdivide ? 4 : 3) : (b < 11 ? 4 : 3);
#ifdef FQ_NEON
            if (use_l && ng <= 16 && njb >= (b < 11 ? 76 : (((ng + 4 * pretab[b] + 3) & ~3) + 28))) {
                /* Register-fused NEON min-tables for long blocks (ng <= 16):
                   - Uses vextq_f32 for off=2 (zero unaligned loads!)
                   - Keeps intermediate c=1..3 levels in registers (zero store-to-load stalls!)
                   - Stores ONLY the [0..n_out-1] slices that fqi_search actually reads (~60% fewer stores!). */
                if (b < 11) {
                    /* ncap == 4, pretab[b] == 0: fqi_search only reads [0..15] (4 vecs) of rows 1..8! */
                    float32x4_t m1[11], m2[10], m3[8];
                    float32x4_t m5[18], m6[16], m7[12];
                    int     v;
                    /* mi = 0: off = 2, 4, 8, 16 */
                    {
                        float32x4_t ev = vld1q_f32(e);
                        for (v = 0; v < 11; v++) {
                            float32x4_t const en = vld1q_f32(e + (v + 1) * 4);
                            m1[v] = vminq_f32(ev, vextq_f32(ev, en, 2));
                            ev = en;
                        }
                        for (v = 0; v < 4; v++) vst1q_f32(sc->M_long[b][1] + v * 4, m1[v]);
                        for (v = 0; v < 10; v++) m2[v] = vminq_f32(m1[v], m1[v + 1]);
                        for (v = 0; v < 4; v++) vst1q_f32(sc->M_long[b][2] + v * 4, m2[v]);
                        for (v = 0; v < 8; v++) m3[v] = vminq_f32(m2[v], m2[v + 2]);
                        for (v = 0; v < 4; v++) vst1q_f32(sc->M_long[b][3] + v * 4, m3[v]);
                        for (v = 0; v < 4; v++) vst1q_f32(sc->M_long[b][4] + v * 4, vminq_f32(m3[v], m3[v + 4]));
                    }
                    /* mi = 1: off = 4, 8, 16, 32 */
                    {
                        float32x4_t ev = vld1q_f32(e);
                        for (v = 0; v < 18; v++) {
                            float32x4_t const en = vld1q_f32(e + (v + 1) * 4);
                            m5[v] = vminq_f32(ev, en);
                            ev = en;
                        }
                        for (v = 0; v < 4; v++) vst1q_f32(sc->M_long[b][5] + v * 4, m5[v]);
                        for (v = 0; v < 16; v++) m6[v] = vminq_f32(m5[v], m5[v + 2]);
                        for (v = 0; v < 4; v++) vst1q_f32(sc->M_long[b][6] + v * 4, m6[v]);
                        for (v = 0; v < 12; v++) m7[v] = vminq_f32(m6[v], m6[v + 4]);
                        for (v = 0; v < 4; v++) vst1q_f32(sc->M_long[b][7] + v * 4, m7[v]);
                        for (v = 0; v < 4; v++) vst1q_f32(sc->M_long[b][8] + v * 4, vminq_f32(m7[v], m7[v + 8]));
                    }
                }
                else {
                    /* b >= 11: ncap == 3, pretab[b] in {1, 2, 3} */
                    int const ov0 = (ng + 2 * pretab[b] + 3) >> 2; /* <= 6 */
                    int const ov1 = (ng + 4 * pretab[b] + 3) >> 2; /* <= 7 */
                    float32x4_t m1[9], m2[8];
                    float32x4_t m5[13], m6[11];
                    int     v;
                    /* mi = 0: off = 2, 4, 8 */
                    {
                        float32x4_t ev = vld1q_f32(e);
                        for (v = 0; v < ov0 + 3; v++) {
                            float32x4_t const en = vld1q_f32(e + (v + 1) * 4);
                            m1[v] = vminq_f32(ev, vextq_f32(ev, en, 2));
                            ev = en;
                        }
                        for (v = 0; v < ov0; v++) vst1q_f32(sc->M_long[b][1] + v * 4, m1[v]);
                        for (v = 0; v < ov0 + 2; v++) m2[v] = vminq_f32(m1[v], m1[v + 1]);
                        for (v = 0; v < ov0; v++) vst1q_f32(sc->M_long[b][2] + v * 4, m2[v]);
                        for (v = 0; v < ov0; v++) vst1q_f32(sc->M_long[b][3] + v * 4, vminq_f32(m2[v], m2[v + 2]));
                    }
                    /* mi = 1: off = 4, 8, 16 */
                    {
                        float32x4_t ev = vld1q_f32(e);
                        for (v = 0; v < ov1 + 6; v++) {
                            float32x4_t const en = vld1q_f32(e + (v + 1) * 4);
                            m5[v] = vminq_f32(ev, en);
                            ev = en;
                        }
                        for (v = 0; v < ov1; v++) vst1q_f32(sc->M_long[b][5] + v * 4, m5[v]);
                        for (v = 0; v < ov1 + 4; v++) m6[v] = vminq_f32(m5[v], m5[v + 2]);
                        for (v = 0; v < ov1; v++) vst1q_f32(sc->M_long[b][6] + v * 4, m6[v]);
                        for (v = 0; v < ov1; v++) vst1q_f32(sc->M_long[b][7] + v * 4, vminq_f32(m6[v], m6[v + 4]));
                    }
                }
                continue;
            }
            if (u->is_short && ng <= 16 && njb >= 132) {
                /* Register-fused NEON min-tables for short blocks (ng <= 16):
                   fqi_search reads only [0..71] (18 vecs) of rows 1..8 (8*sbg + jg <= 56 + 15 = 71). */
                float32x4_t m1[25], m2[24], m3[22];
                float32x4_t m5[32], m6[30], m7[26];
                int     v;
                if (ncap == 4) {
                    /* mi = 0: off = 2, 4, 8, 16 */
                    {
                        float32x4_t ev = vld1q_f32(e);
                        for (v = 0; v < 25; v++) {
                            float32x4_t const en = vld1q_f32(e + (v + 1) * 4);
                            m1[v] = vminq_f32(ev, vextq_f32(ev, en, 2));
                            ev = en;
                        }
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][1] + v * 4, m1[v]);
                        for (v = 0; v < 24; v++) m2[v] = vminq_f32(m1[v], m1[v + 1]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][2] + v * 4, m2[v]);
                        for (v = 0; v < 22; v++) m3[v] = vminq_f32(m2[v], m2[v + 2]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][3] + v * 4, m3[v]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][4] + v * 4, vminq_f32(m3[v], m3[v + 4]));
                    }
                    /* mi = 1: off = 4, 8, 16, 32 */
                    {
                        float32x4_t ev = vld1q_f32(e);
                        for (v = 0; v < 32; v++) {
                            float32x4_t const en = vld1q_f32(e + (v + 1) * 4);
                            m5[v] = vminq_f32(ev, en);
                            ev = en;
                        }
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][5] + v * 4, m5[v]);
                        for (v = 0; v < 30; v++) m6[v] = vminq_f32(m5[v], m5[v + 2]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][6] + v * 4, m6[v]);
                        for (v = 0; v < 26; v++) m7[v] = vminq_f32(m6[v], m6[v + 4]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][7] + v * 4, m7[v]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][8] + v * 4, vminq_f32(m7[v], m7[v + 8]));
                    }
                }
                else {
                    /* ncap == 3: mi = 0 (off = 2, 4, 8) and mi = 1 (off = 4, 8, 16) */
                    {
                        float32x4_t ev = vld1q_f32(e);
                        for (v = 0; v < 21; v++) {
                            float32x4_t const en = vld1q_f32(e + (v + 1) * 4);
                            m1[v] = vminq_f32(ev, vextq_f32(ev, en, 2));
                            ev = en;
                        }
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][1] + v * 4, m1[v]);
                        for (v = 0; v < 20; v++) m2[v] = vminq_f32(m1[v], m1[v + 1]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][2] + v * 4, m2[v]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][3] + v * 4, vminq_f32(m2[v], m2[v + 2]));
                    }
                    {
                        float32x4_t ev = vld1q_f32(e);
                        for (v = 0; v < 24; v++) {
                            float32x4_t const en = vld1q_f32(e + (v + 1) * 4);
                            m5[v] = vminq_f32(ev, en);
                            ev = en;
                        }
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][5] + v * 4, m5[v]);
                        for (v = 0; v < 22; v++) m6[v] = vminq_f32(m5[v], m5[v + 2]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][6] + v * 4, m6[v]);
                        for (v = 0; v < 18; v++) vst1q_f32(sc->M_short[b][7] + v * 4, vminq_f32(m6[v], m6[v + 4]));
                    }
                }
                continue;
            }
#endif
            for (mi = 0; mi < 2; mi++) {
                int     n[5];
                n[ncap] = ng + (u->is_short ? 56 : (2 << mi) * pretab[b]);
                for (c = ncap; c > 1; c--)
                    n[c - 1] = n[c] + ((2 << mi) << (c - 1));
                for (c = 1; c <= ncap; c++) {
                    int const off = (2 << mi) << (c - 1);
                    int const srow = (c == 1) ? 0 : (mi * 4 + c - 1);
                    int const drow = mi * 4 + c;
                    const float *restrict src = use_l ? sc->M_long[b][srow] : sc->M_short[b][srow];
                    float  *restrict m = use_l ? sc->M_long[b][drow] : sc->M_short[b][drow];
                    int const nc = n[c];
#ifdef FQ_NEON
                    /* whole vectors; up to three entries past the end are
                       computed from what lies there and not used */
                    for (j = 0; j + 16 <= nc; j += 16) {
                        float32x4_t const a0 = vminq_f32(vld1q_f32(src + j), vld1q_f32(src + j + off));
                        float32x4_t const a1 = vminq_f32(vld1q_f32(src + j + 4), vld1q_f32(src + j + 4 + off));
                        float32x4_t const a2 = vminq_f32(vld1q_f32(src + j + 8), vld1q_f32(src + j + 8 + off));
                        float32x4_t const a3 = vminq_f32(vld1q_f32(src + j + 12), vld1q_f32(src + j + 12 + off));
                        vst1q_f32(m + j, a0);
                        vst1q_f32(m + j + 4, a1);
                        vst1q_f32(m + j + 8, a2);
                        vst1q_f32(m + j + 12, a3);
                    }
                    for (; j < nc; j += 4)
                        vst1q_f32(m + j, vminq_f32(vld1q_f32(src + j), vld1q_f32(src + j + off)));
#else
                    for (j = 0; j < nc; j++)
                        m[j] = src[j] < src[j + off] ? src[j] : src[j + off];
#endif
                }
            }
        }
    }
    return active_mask;
}

/* the row of level c of band b for the multiplier index mi */
static inline const float *
fq_row(const fq_scratch * sc, int mi, int c, int b)
{
    int const row = (c == 0) ? 0 : (mi * 4 + c);
    return sc->use_long_m ? sc->M_long[b][row] : sc->M_short[b][row];
}

/*
 * The search proper. gfix is the number of global gains the vector loops run
 * over if it is known when compiling (the loops then need no counters), or 0;
 * returns 0 if the unit has more gains than that.
 */
static inline __attribute__((always_inline)) int
fqi_search(const flame_params_t * fp, const fq_unit * u, fq_scratch * sc, float lambda, const int *sf0,
           unsigned int zero0_mask, int slen1_0, int slen2_0,
           fq_choice * out, int const gfix)
{
    int     scale, pre, g, k, b, w, jg;
    float   bestJ = FQ_BIG;
    int     glo, ghi, G, GP;

    memset(out, 0, sizeof(*out));
    out->g = 210;
    if (u->sbest <= -1000) {
        /* everything is zero */
        for (b = 0; b < u->nb; b++)
            out->D += u->dz[b];
        return 1;
    }
    glo = u->sbest - fp->gdown;
    ghi = u->sbest + fp->gup;
    if (glo < 0)
        glo = 0;
    if (ghi > 255)
        ghi = 255;
    if (ghi - glo + 1 > FQ_GMAX)
        glo = ghi - FQ_GMAX + 1;
    G = ghi - glo + 1;
    if (gfix && G > gfix)
        return 0;
    GP = gfix ? gfix : ((G + 7) & ~7); /* the loops over the gains run in whole vectors */
    {
    uint64_t const active_mask = fq_min_tables(u, sc, ghi, GP + (u->is_short ? 56 : 12) + FQ_MOFF, GP);

    if (!u->is_short) {
        /* sf0: the scalefactors of the first granule, which each of the four
           scfsi classes of bands may reuse at no cost in bits */
        int const nshare = sf0 ? 16 : 1;
        int const npre = ((active_mask >> 11) & 0x3ffULL) ? 2 : 1;
        float   c3[FQ_GMAX];
        float   z_const = 0.0f;
        for (b = 0; b < u->nb; b++)
            if (!((active_mask >> b) & 1ULL))
                z_const += u->C[b][0];
        for (jg = 0; jg < GP; jg++)
            c3[jg] = z_const;
        for (b = u->nsf; b < u->nb; b++) {
            if (!((active_mask >> b) & 1ULL))
                continue;
            {
                const float *restrict row = fq_row(sc, 0, 0, b);
                for (jg = 0; jg < GP; jg++)
                    c3[jg] += row[jg];
            }
        }
        for (scale = 0; scale < 2; scale++) {
            int const mult = 2 << scale;
            /* the sums over the bands for all global gains at once: jg = ghi - g */
            float   T[4][5][FQ_GMAX], sh[4][FQ_GMAX];
            float   h1[5][FQ_GMAX];
            int     s1[5][FQ_GMAX];
            for (pre = 0; pre < npre; pre++) {
                int     cl, c;
                /* the first two classes of bands have no preemphasis: what
                   was summed for them without it serves again */
                for (cl = pre ? 2 : 0; cl < 4; cl++) {
                    int const nc = cl < 2 ? 5 : 4;
#ifdef FQ_NEON
                    if (gfix == 16) {
                        int const b_lo = scfsi_band[cl];
                        int const b_hi = Min(scfsi_band[cl + 1], u->nsf);
                        for (c = 0; c < nc; c++) {
                            float32x4_t t0 = vdupq_n_f32(0.0f), t1 = vdupq_n_f32(0.0f);
                            float32x4_t t2 = vdupq_n_f32(0.0f), t3 = vdupq_n_f32(0.0f);
                            for (b = b_lo; b < b_hi; b++) {
                                if (!((active_mask >> b) & 1ULL))
                                    continue;
                                {
                                    const float *restrict row = fq_row(sc, scale, c, b) + mult * pre * pretab[b];
                                    t0 = vaddq_f32(t0, vld1q_f32(row));
                                    t1 = vaddq_f32(t1, vld1q_f32(row + 4));
                                    t2 = vaddq_f32(t2, vld1q_f32(row + 8));
                                    t3 = vaddq_f32(t3, vld1q_f32(row + 12));
                                }
                            }
                            {
                                float  *restrict t = T[cl][c];
                                vst1q_f32(t, t0); vst1q_f32(t + 4, t1);
                                vst1q_f32(t + 8, t2); vst1q_f32(t + 12, t3);
                            }
                        }
                        if (sf0) {
                            float32x4_t s0 = vdupq_n_f32(0.0f), s1v = vdupq_n_f32(0.0f);
                            float32x4_t s2v = vdupq_n_f32(0.0f), s3v = vdupq_n_f32(0.0f);
                            for (b = b_lo; b < b_hi; b++) {
                                if (!((active_mask >> b) & 1ULL))
                                    continue;
                                {
                                    int const off = mult * pre * pretab[b];
                                    const float *restrict row = ((zero0_mask >> b) & 1)
                                        ? (fq_row(sc, scale, b < 11 ? slen1_0 : slen2_0, b) + off)
                                        : (fq_row(sc, 0, 0, b) + off + mult * sf0[b]);
                                    s0 = vaddq_f32(s0, vld1q_f32(row));
                                    s1v = vaddq_f32(s1v, vld1q_f32(row + 4));
                                    s2v = vaddq_f32(s2v, vld1q_f32(row + 8));
                                    s3v = vaddq_f32(s3v, vld1q_f32(row + 12));
                                }
                            }
                            {
                                float  *restrict t = sh[cl];
                                vst1q_f32(t, s0); vst1q_f32(t + 4, s1v);
                                vst1q_f32(t + 8, s2v); vst1q_f32(t + 12, s3v);
                            }
                        }
                    }
                    else
#endif
                    {
                        for (c = 0; c < nc; c++)
                            for (jg = 0; jg < GP; jg++)
                                T[cl][c][jg] = 0;
                        if (sf0)
                            for (jg = 0; jg < GP; jg++)
                                sh[cl][jg] = 0;
                        for (b = scfsi_band[cl]; b < scfsi_band[cl + 1] && b < u->nsf; b++) {
                            int const off = mult * pre * pretab[b];
                            if (!((active_mask >> b) & 1ULL))
                                continue;
                            for (c = 0; c < nc; c++) {
                                const float *restrict row = fq_row(sc, scale, c, b) + off;
                                float  *restrict t = T[cl][c];
                                for (jg = 0; jg < GP; jg++)
                                    t[jg] += row[jg];
                            }
                            if (sf0) {
                                const float *restrict row;
                                if ((zero0_mask >> b) & 1)
                                    row = fq_row(sc, scale, b < 11 ? slen1_0 : slen2_0, b) + off;
                                else
                                    row = fq_row(sc, 0, 0, b) + off + mult * sf0[b];
                                float  *restrict t = sh[cl];
                                for (jg = 0; jg < GP; jg++)
                                    t[jg] += row[jg];
                            }
                        }
                    }
                }
                /* the two halves of the bands (slen1 and slen2) share
                   independently: the best of each for every length */
                {
                    float   h2[4][FQ_GMAX], Jg[FQ_GMAX];
                    int     s2[4][FQ_GMAX], kg[FQ_GMAX], i;
                    for (i = 0; i < 5 && pre == 0; i++) {
                        const float *restrict t0 = T[0][i], *restrict t1 = T[1][i];
                        const float *restrict a0 = sh[0], *restrict a1 = sh[1];
                        float  *restrict h = h1[i];
                        int    *restrict sx = s1[i];
#ifdef FQ_NEON
                        if (gfix == 16) {
                            float32x4_t const vc0 = vdupq_n_f32(lambda * (float) (i * 11));
                            if (nshare > 1) {
                                float32x4_t const vc1 = vdupq_n_f32(lambda * (float) (i * 5));
                                float32x4_t const vc2 = vdupq_n_f32(lambda * (float) (i * 6));
                                int32x4_t const vs1 = vdupq_n_s32(1), vs2 = vdupq_n_s32(2), vs3 = vdupq_n_s32(3);
                                for (jg = 0; jg < 16; jg += 4) {
                                    float32x4_t const vt0 = vld1q_f32(t0 + jg), vt1 = vld1q_f32(t1 + jg);
                                    float32x4_t const va0 = vld1q_f32(a0 + jg), va1 = vld1q_f32(a1 + jg);
                                    float32x4_t hh = vaddq_f32(vaddq_f32(vt0, vt1), vc0);
                                    float32x4_t const v1 = vaddq_f32(vaddq_f32(va0, vt1), vc1);
                                    float32x4_t const v2 = vaddq_f32(vaddq_f32(vt0, va1), vc2);
                                    float32x4_t const v3 = vaddq_f32(va0, va1);
                                    uint32x4_t m1 = vcltq_f32(v1, hh);
                                    int32x4_t ss = vandq_s32(vreinterpretq_s32_u32(m1), vs1);
                                    hh = vbslq_f32(m1, v1, hh);
                                    uint32x4_t m2 = vcltq_f32(v2, hh);
                                    ss = vbslq_s32(m2, vs2, ss);
                                    hh = vbslq_f32(m2, v2, hh);
                                    uint32x4_t m3 = vcltq_f32(v3, hh);
                                    ss = vbslq_s32(m3, vs3, ss);
                                    hh = vbslq_f32(m3, v3, hh);
                                    vst1q_f32(h + jg, hh);
                                    vst1q_s32(sx + jg, ss);
                                }
                            }
                            else {
                                for (jg = 0; jg < 16; jg += 4)
                                    vst1q_f32(h + jg, vaddq_f32(vaddq_f32(vld1q_f32(t0 + jg), vld1q_f32(t1 + jg)), vc0));
                            }
                        }
                        else
#endif
                        if (nshare > 1)
                            for (jg = 0; jg < GP; jg++) {
                                float   hh = t0[jg] + t1[jg] + lambda * (i * 11);
                                float const v1 = a0[jg] + t1[jg] + lambda * (i * 5);
                                float const v2 = t0[jg] + a1[jg] + lambda * (i * 6);
                                float const v3 = a0[jg] + a1[jg] + lambda * (i * 0);
                                int     ss = 0;
                                ss = v1 < hh ? 1 : ss;
                                hh = v1 < hh ? v1 : hh;
                                ss = v2 < hh ? 2 : ss;
                                hh = v2 < hh ? v2 : hh;
                                ss = v3 < hh ? 3 : ss;
                                hh = v3 < hh ? v3 : hh;
                                h[jg] = hh;
                                sx[jg] = ss;
                            }
                        else
                            for (jg = 0; jg < GP; jg++)
                                h[jg] = t0[jg] + t1[jg] + lambda * (i * 11);
                    }
                    for (i = 0; i < 4; i++) {
                        const float *restrict t0 = T[2][i], *restrict t1 = T[3][i];
                        const float *restrict a0 = sh[2], *restrict a1 = sh[3];
                        float  *restrict h = h2[i];
                        int    *restrict sx = s2[i];
#ifdef FQ_NEON
                        if (gfix == 16) {
                            float32x4_t const vc0 = vdupq_n_f32(lambda * (float) (i * 10));
                            if (nshare > 1) {
                                float32x4_t const vc1 = vdupq_n_f32(lambda * (float) (i * 5));
                                int32x4_t const vs1 = vdupq_n_s32(1), vs2 = vdupq_n_s32(2), vs3 = vdupq_n_s32(3);
                                for (jg = 0; jg < 16; jg += 4) {
                                    float32x4_t const vt0 = vld1q_f32(t0 + jg), vt1 = vld1q_f32(t1 + jg);
                                    float32x4_t const va0 = vld1q_f32(a0 + jg), va1 = vld1q_f32(a1 + jg);
                                    float32x4_t hh = vaddq_f32(vaddq_f32(vt0, vt1), vc0);
                                    float32x4_t const v1 = vaddq_f32(vaddq_f32(va0, vt1), vc1);
                                    float32x4_t const v2 = vaddq_f32(vaddq_f32(vt0, va1), vc1);
                                    float32x4_t const v3 = vaddq_f32(va0, va1);
                                    uint32x4_t m1 = vcltq_f32(v1, hh);
                                    int32x4_t ss = vandq_s32(vreinterpretq_s32_u32(m1), vs1);
                                    hh = vbslq_f32(m1, v1, hh);
                                    uint32x4_t m2 = vcltq_f32(v2, hh);
                                    ss = vbslq_s32(m2, vs2, ss);
                                    hh = vbslq_f32(m2, v2, hh);
                                    uint32x4_t m3 = vcltq_f32(v3, hh);
                                    ss = vbslq_s32(m3, vs3, ss);
                                    hh = vbslq_f32(m3, v3, hh);
                                    vst1q_f32(h + jg, hh);
                                    vst1q_s32(sx + jg, ss);
                                }
                            }
                            else {
                                for (jg = 0; jg < 16; jg += 4)
                                    vst1q_f32(h + jg, vaddq_f32(vaddq_f32(vld1q_f32(t0 + jg), vld1q_f32(t1 + jg)), vc0));
                            }
                        }
                        else
#endif
                        if (nshare > 1)
                            for (jg = 0; jg < GP; jg++) {
                                float   hh = t0[jg] + t1[jg] + lambda * (i * 10);
                                float const v1 = a0[jg] + t1[jg] + lambda * (i * 5);
                                float const v2 = t0[jg] + a1[jg] + lambda * (i * 5);
                                float const v3 = a0[jg] + a1[jg] + lambda * (i * 0);
                                int     ss = 0;
                                ss = v1 < hh ? 1 : ss;
                                hh = v1 < hh ? v1 : hh;
                                ss = v2 < hh ? 2 : ss;
                                hh = v2 < hh ? v2 : hh;
                                ss = v3 < hh ? 3 : ss;
                                hh = v3 < hh ? v3 : hh;
                                h[jg] = hh;
                                sx[jg] = ss;
                            }
                        else
                            for (jg = 0; jg < GP; jg++)
                                h[jg] = t0[jg] + t1[jg] + lambda * (i * 10);
                    }
                    /* the best pair of lengths for every global gain; c3[jg] hoisted out of k-loop */
#ifdef FQ_NEON
                    if (gfix == 16) {
                        float32x4_t j0 = vdupq_n_f32(FQ_BIG), j1 = vdupq_n_f32(FQ_BIG);
                        float32x4_t j2 = vdupq_n_f32(FQ_BIG), j3 = vdupq_n_f32(FQ_BIG);
                        int32x4_t k0 = vdupq_n_s32(0), k1 = vdupq_n_s32(0);
                        int32x4_t k2 = vdupq_n_s32(0), k3 = vdupq_n_s32(0);
                        for (k = 0; k < 16; k++) {
                            const float *restrict a = h1[fq_slen1[k]], *restrict bb = h2[fq_slen2[k]];
                            int32x4_t const vk = vdupq_n_s32(k);
                            float32x4_t const v0 = vaddq_f32(vld1q_f32(a), vld1q_f32(bb));
                            float32x4_t const v1 = vaddq_f32(vld1q_f32(a + 4), vld1q_f32(bb + 4));
                            float32x4_t const v2 = vaddq_f32(vld1q_f32(a + 8), vld1q_f32(bb + 8));
                            float32x4_t const v3 = vaddq_f32(vld1q_f32(a + 12), vld1q_f32(bb + 12));
                            uint32x4_t const m0 = vcltq_f32(v0, j0), m1 = vcltq_f32(v1, j1);
                            uint32x4_t const m2 = vcltq_f32(v2, j2), m3 = vcltq_f32(v3, j3);
                            j0 = vbslq_f32(m0, v0, j0); k0 = vbslq_s32(m0, vk, k0);
                            j1 = vbslq_f32(m1, v1, j1); k1 = vbslq_s32(m1, vk, k1);
                            j2 = vbslq_f32(m2, v2, j2); k2 = vbslq_s32(m2, vk, k2);
                            j3 = vbslq_f32(m3, v3, j3); k3 = vbslq_s32(m3, vk, k3);
                        }
                        vst1q_f32(Jg,      vaddq_f32(j0, vld1q_f32(c3)));
                        vst1q_f32(Jg + 4,  vaddq_f32(j1, vld1q_f32(c3 + 4)));
                        vst1q_f32(Jg + 8,  vaddq_f32(j2, vld1q_f32(c3 + 8)));
                        vst1q_f32(Jg + 12, vaddq_f32(j3, vld1q_f32(c3 + 12)));
                        vst1q_s32(kg,      k0);
                        vst1q_s32(kg + 4,  k1);
                        vst1q_s32(kg + 8,  k2);
                        vst1q_s32(kg + 12, k3);
                    }
                    else
#endif
                    {
                        for (jg = 0; jg < GP; jg++) {
                            Jg[jg] = FQ_BIG;
                            kg[jg] = 0;
                        }
                        for (k = 0; k < 16; k++) {
                            const float *restrict a = h1[fq_slen1[k]], *restrict bb = h2[fq_slen2[k]];
                            for (jg = 0; jg < GP; jg++) {
                                float const J = a[jg] + bb[jg];
                                kg[jg] = J < Jg[jg] ? k : kg[jg];
                                Jg[jg] = J < Jg[jg] ? J : Jg[jg];
                            }
                        }
                        for (jg = 0; jg < GP; jg++)
                            Jg[jg] += c3[jg];
                    }
                    for (g = glo; g <= ghi; g++) {
                        if (g + scale > 255)
                            continue;
                        jg = ghi - g;
                        if (Jg[jg] < bestJ) {
                            bestJ = Jg[jg];
                            out->g = g;
                            out->scale = scale;
                            out->pre = pre;
                            out->comp = kg[jg];
                            out->share = (nshare > 1) ? (s1[fq_slen1[kg[jg]]][jg] | (s2[fq_slen2[kg[jg]]][jg] << 2)) : 0;
                        }
                    }
                }
            }
        }
        {
            int const mult = 2 << out->scale;
            for (b = 0; b < u->nb; b++) {
                int     sf = 0;
                if (b < u->nsf) {
                    int const cl = b < 6 ? 0 : b < 11 ? 1 : b < 16 ? 2 : 3;
                    if ((out->share >> cl) & 1) {
                        if ((zero0_mask >> b) & 1) {
                            int const base = out->g - (b < 11 ? 0 : mult * out->pre * pretab[b]);
                            int const cap0 = b < 11 ? fq_cap1[slen1_0] : fq_cap2[slen2_0];
                            (void) fq_best_sf(u, b, base, mult, cap0, &sf);
                        }
                        else
                            sf = sf0[b];
                    }
                    else if (b < 11)
                        (void) fq_best_sf(u, b, out->g, mult, fq_cap1[fq_slen1[out->comp]], &sf);
                    else
                        (void) fq_best_sf(u, b, out->g - mult * out->pre * pretab[b], mult,
                                          fq_cap2[fq_slen2[out->comp]], &sf);
                }
                out->sf[b] = sf;
            }
        }
    }
    else {
        int const nl = u->nl, sdiv = u->sfbdivide;
        const int *const sbits_tab = u->is_mixed ? fq_scale_mixed : fq_scale_short;
        for (scale = 0; scale < 2; scale++) {
#ifdef FQ_NEON
            if (gfix == 16) {
                float32x4_t cl1_v[5][4];
                float32x4_t wc_tot[16][4];
                int     c_l;
                for (c_l = 0; c_l < 5; c_l++) {
                    cl1_v[c_l][0] = vdupq_n_f32(0.0f); cl1_v[c_l][1] = vdupq_n_f32(0.0f);
                    cl1_v[c_l][2] = vdupq_n_f32(0.0f); cl1_v[c_l][3] = vdupq_n_f32(0.0f);
                }
                for (b = 0; b < nl; b++) {
                    if (!((active_mask >> b) & 1ULL)) continue;
                    for (c_l = 0; c_l < 5; c_l++) {
                        const float *restrict row = fq_row(sc, scale, c_l, b);
                        cl1_v[c_l][0] = vaddq_f32(cl1_v[c_l][0], vld1q_f32(row));
                        cl1_v[c_l][1] = vaddq_f32(cl1_v[c_l][1], vld1q_f32(row + 4));
                        cl1_v[c_l][2] = vaddq_f32(cl1_v[c_l][2], vld1q_f32(row + 8));
                        cl1_v[c_l][3] = vaddq_f32(cl1_v[c_l][3], vld1q_f32(row + 12));
                    }
                }
                for (k = 0; k < 16; k++) {
                    int const i1 = fq_slen1[k];
                    float32x4_t const vlam = vdupq_n_f32(lambda * (float) sbits_tab[k]);
                    wc_tot[k][0] = vaddq_f32(cl1_v[i1][0], vlam);
                    wc_tot[k][1] = vaddq_f32(cl1_v[i1][1], vlam);
                    wc_tot[k][2] = vaddq_f32(cl1_v[i1][2], vlam);
                    wc_tot[k][3] = vaddq_f32(cl1_v[i1][3], vlam);
                }
                for (w = 0; w < 3; w++) {
                    /* De-duplicated zero-spill short-block window reduction:
                       sum each band row [0..71] ONCE (18 vecs instead of 8*4=32 overlapping vecs),
                       then reduce min_{sbg=0..7} per k via 3-stage stride-2/4/8 NEON tree! */
                    float32x4_t c1_all[5][18], c2_all[4][18], c3_all[18];
                    int     c, v;
                    float32x4_t const vzero = vdupq_n_f32(0.0f);
                    for (v = 0; v < 18; v++) c3_all[v] = vzero;
                    for (c = 0; c < 5; c++)
                        for (v = 0; v < 18; v++) c1_all[c][v] = vzero;
                    for (c = 0; c < 4; c++)
                        for (v = 0; v < 18; v++) c2_all[c][v] = vzero;
                    for (b = nl + w; b < sdiv && b < u->nsf; b += 3) {
                        if (!((active_mask >> b) & 1ULL)) continue;
                        for (c = 0; c < 5; c++) {
                            const float *restrict row = fq_row(sc, scale, c, b);
                            for (v = 0; v < 18; v++)
                                c1_all[c][v] = vaddq_f32(c1_all[c][v], vld1q_f32(row + v * 4));
                        }
                    }
                    for (; b < u->nsf; b += 3) {
                        if (!((active_mask >> b) & 1ULL)) continue;
                        for (c = 0; c < 4; c++) {
                            const float *restrict row = fq_row(sc, scale, c, b);
                            for (v = 0; v < 18; v++)
                                c2_all[c][v] = vaddq_f32(c2_all[c][v], vld1q_f32(row + v * 4));
                        }
                    }
                    for (; b < u->nb; b += 3) {
                        if (!((active_mask >> b) & 1ULL)) continue;
                        {
                            const float *restrict row = fq_row(sc, 0, 0, b);
                            for (v = 0; v < 18; v++)
                                c3_all[v] = vaddq_f32(c3_all[v], vld1q_f32(row + v * 4));
                        }
                    }
                    for (c = 0; c < 4; c++)
                        for (v = 0; v < 18; v++)
                            c2_all[c][v] = vaddq_f32(c2_all[c][v], c3_all[v]);
                    for (k = 0; k < 16; k++) {
                        int const i1 = fq_slen1[k], i2 = fq_slen2[k];
                        float32x4_t t[18], m2[16], m4[12];
                        for (v = 0; v < 18; v++)
                            t[v] = vaddq_f32(c1_all[i1][v], c2_all[i2][v]);
                        for (v = 0; v < 16; v++)
                            m2[v] = vminq_f32(t[v], t[v + 2]);
                        for (v = 0; v < 12; v++)
                            m4[v] = vminq_f32(m2[v], m2[v + 4]);
                        wc_tot[k][0] = vaddq_f32(wc_tot[k][0], vminq_f32(m4[0], m4[8]));
                        wc_tot[k][1] = vaddq_f32(wc_tot[k][1], vminq_f32(m4[1], m4[9]));
                        wc_tot[k][2] = vaddq_f32(wc_tot[k][2], vminq_f32(m4[2], m4[10]));
                        wc_tot[k][3] = vaddq_f32(wc_tot[k][3], vminq_f32(m4[3], m4[11]));
                    }
                }
                {
                    float32x4_t j0 = vdupq_n_f32(FQ_BIG), j1 = j0, j2 = j0, j3 = j0;
                    int32x4_t k0 = vdupq_n_s32(0), k1 = k0, k2 = k0, k3 = k0;
                    float   Jg[16];
                    int     kg[16];
                    for (k = 0; k < 16; k++) {
                        int32x4_t const vk = vdupq_n_s32(k);
                        uint32x4_t const m0 = vcltq_f32(wc_tot[k][0], j0);
                        uint32x4_t const m1 = vcltq_f32(wc_tot[k][1], j1);
                        uint32x4_t const m2 = vcltq_f32(wc_tot[k][2], j2);
                        uint32x4_t const m3 = vcltq_f32(wc_tot[k][3], j3);
                        j0 = vbslq_f32(m0, wc_tot[k][0], j0); k0 = vbslq_s32(m0, vk, k0);
                        j1 = vbslq_f32(m1, wc_tot[k][1], j1); k1 = vbslq_s32(m1, vk, k1);
                        j2 = vbslq_f32(m2, wc_tot[k][2], j2); k2 = vbslq_s32(m2, vk, k2);
                        j3 = vbslq_f32(m3, wc_tot[k][3], j3); k3 = vbslq_s32(m3, vk, k3);
                    }
                    vst1q_f32(Jg, j0); vst1q_f32(Jg + 4, j1); vst1q_f32(Jg + 8, j2); vst1q_f32(Jg + 12, j3);
                    vst1q_s32(kg, k0); vst1q_s32(kg + 4, k1); vst1q_s32(kg + 8, k2); vst1q_s32(kg + 12, k3);
                    for (g = glo; g <= ghi; g++) {
                        if (g + scale > 255)
                            continue;
                        jg = ghi - g;
                        if (Jg[jg] < bestJ) {
                            bestJ = Jg[jg];
                            out->g = g;
                            out->scale = scale;
                            out->comp = kg[jg];
                        }
                    }
                }
                continue;
            }
#endif
            float   wc[3][5][4][FQ_GMAX];
            float   cl1[5][FQ_GMAX];
            int     c_l;
            for (c_l = 0; c_l < 5; c_l++)
                for (jg = 0; jg < GP; jg++)
                    cl1[c_l][jg] = 0.0f;
            for (b = 0; b < nl; b++) {
                if (!((active_mask >> b) & 1ULL)) continue;
                for (c_l = 0; c_l < 5; c_l++) {
                    const float *restrict row = fq_row(sc, scale, c_l, b);
                    float  *restrict t = cl1[c_l];
                    for (jg = 0; jg < GP; jg++)
                        t[jg] += row[jg];
                }
            }
            for (w = 0; w < 3; w++) {
                int     sbg, i1, i2, c;
                for (i1 = 0; i1 < 5; i1++)
                    for (i2 = 0; i2 < 4; i2++)
                        for (jg = 0; jg < GP; jg++)
                            wc[w][i1][i2][jg] = FQ_BIG;
                for (sbg = 0; sbg < 8; sbg++) {
                    float   c1[5][FQ_GMAX], c2[4][FQ_GMAX], c3[FQ_GMAX];
                    int const off = 8 * sbg;
                    for (jg = 0; jg < GP; jg++) {
                        c1[0][jg] = c1[1][jg] = c1[2][jg] = c1[3][jg] = c1[4][jg] = 0;
                        c2[0][jg] = c2[1][jg] = c2[2][jg] = c2[3][jg] = 0;
                        c3[jg] = 0;
                    }
                    for (b = nl + w; b < sdiv && b < u->nsf; b += 3) {
                        if (!((active_mask >> b) & 1ULL)) continue;
                        for (c = 0; c < 5; c++) {
                            const float *restrict row = fq_row(sc, scale, c, b) + off;
                            float  *restrict t = c1[c];
                            for (jg = 0; jg < GP; jg++)
                                t[jg] += row[jg];
                        }
                    }
                    for (; b < u->nsf; b += 3) {
                        if (!((active_mask >> b) & 1ULL)) continue;
                        for (c = 0; c < 4; c++) {
                            const float *restrict row = fq_row(sc, scale, c, b) + off;
                            float  *restrict t = c2[c];
                            for (jg = 0; jg < GP; jg++)
                                t[jg] += row[jg];
                        }
                    }
                    for (; b < u->nb; b += 3) {
                        if (!((active_mask >> b) & 1ULL)) continue;
                        {
                            const float *restrict row = fq_row(sc, 0, 0, b) + off;
                            for (jg = 0; jg < GP; jg++)
                                c3[jg] += row[jg];
                        }
                    }
                    for (i1 = 0; i1 < 5; i1++)
                        for (i2 = 0; i2 < 4; i2++) {
                            float  *restrict t = wc[w][i1][i2];
                            for (jg = 0; jg < GP; jg++) {
                                float const cc = c1[i1][jg] + c2[i2][jg] + c3[jg];
                                t[jg] = cc < t[jg] ? cc : t[jg];
                            }
                        }
                }
            }
            {
                float   Jg[FQ_GMAX];
                int     kg[FQ_GMAX];
                for (jg = 0; jg < GP; jg++) {
                    Jg[jg] = FQ_BIG;
                    kg[jg] = 0;
                }
                for (k = 0; k < 16; k++) {
                    int const i1 = fq_slen1[k], i2 = fq_slen2[k];
                    const float *restrict a0 = wc[0][i1][i2], *restrict a1 = wc[1][i1][i2], *restrict a2 = wc[2][i1][i2];
                    const float *restrict al = cl1[i1];
                    for (jg = 0; jg < GP; jg++) {
                        float const J = al[jg] + a0[jg] + a1[jg] + a2[jg] + lambda * sbits_tab[k];
                        kg[jg] = J < Jg[jg] ? k : kg[jg];
                        Jg[jg] = J < Jg[jg] ? J : Jg[jg];
                    }
                }
                for (g = glo; g <= ghi; g++) {
                    if (g + scale > 255)
                        continue;
                    jg = ghi - g;
                    if (Jg[jg] < bestJ) {
                        bestJ = Jg[jg];
                        out->g = g;
                        out->scale = scale;
                        out->comp = kg[jg];
                    }
                }
            }
        }
        {
            int const mult = 2 << out->scale;
            int const s1_i = fq_slen1[out->comp], s2_i = fq_slen2[out->comp];
            int const cap1 = fq_cap1[s1_i], cap2 = fq_cap2[s2_i];
            int const jg_w = ghi - out->g;
            for (b = 0; b < nl; b++) {
                int sf = 0;
                (void) fq_best_sf(u, b, out->g, mult, cap1, &sf);
                out->sf[b] = sf;
            }
            for (w = 0; w < 3; w++) {
                int     sbg, bsbg = 0;
                float   bc = FQ_BIG;
                for (sbg = 0; sbg < 8; sbg++) {
                    float   c = 0;
                    int const idx_s = jg_w + 8 * sbg;
                    for (b = nl + w; b < sdiv && b < u->nsf; b += 3)
                        if ((active_mask >> b) & 1ULL)
                            c += fq_row(sc, out->scale, s1_i, b)[idx_s];
                    for (; b < u->nsf; b += 3)
                        if ((active_mask >> b) & 1ULL)
                            c += fq_row(sc, out->scale, s2_i, b)[idx_s];
                    for (; b < u->nb; b += 3)
                        if ((active_mask >> b) & 1ULL)
                            c += fq_row(sc, 0, 0, b)[idx_s];
                    if (c < bc) {
                        bc = c;
                        bsbg = sbg;
                    }
                }
                out->sbg[w] = bsbg;
                for (b = nl + w; b < u->nb; b += 3) {
                    int     sf = 0;
                    if (b < sdiv && b < u->nsf)
                        (void) fq_best_sf(u, b, out->g - 8 * bsbg, mult, cap1, &sf);
                    else if (b < u->nsf)
                        (void) fq_best_sf(u, b, out->g - 8 * bsbg, mult, cap2, &sf);
                    out->sf[b] = sf;
                }
            }
        }
    }
    }

    /* the table entry of every band, estimated bits and distortion */
    {
        int const mult = 2 << out->scale;
        int     bits = u->is_short ? (u->is_mixed ? fq_scale_mixed[out->comp] : fq_scale_short[out->comp]) : fq_scale_long[out->comp];
        float   D = 0;
        for (b = 0; b < u->nb; b++) {
            int     s = out->g, kk;
            if (u->is_short && b >= u->nl)
                s -= 8 * out->sbg[(b - u->nl) % 3];
            if (b < u->nsf)
                s -= mult * (out->sf[b] + ((!u->is_short && out->pre) ? pretab[b] : 0));
            kk = u->szero[b] - s;
            if (kk <= 0 || kk >= u->kmax[b] || u->C[b][kk] >= u->C[b][0])
                kk = 0;
            out->k[b] = kk;
            if (kk == 0) {
                if (b < u->nsf && !((out->share >> (b < 6 ? 0 : b < 11 ? 1 : b < 16 ? 2 : 3)) & 1))
                    out->sf[b] = 0;
                D += u->dz[b];
            }
            else {
                out->v[b] = u->var[b][kk];
                bits += (int) u->fb[out->v[b]][b][kk];
                D += u->dist[out->v[b]][b][kk];
            }
        }
        out->estbits = bits;
        out->D = D;
    }
    return 1;
}

static void
fq_search(const flame_params_t * fp, const fq_unit * u, fq_scratch * sc, float lambda, const int *sf0,
          unsigned int zero0_mask, int slen1_0, int slen2_0, fq_choice * out)
{
    if (!fqi_search(fp, u, sc, lambda, sf0, zero0_mask, slen1_0, slen2_0, out, 16))
        (void) fqi_search(fp, u, sc, lambda, sf0, zero0_mask, slen1_0, slen2_0, out, 0);
}

/*
 * The size of the Huffman-coded part of a long-block granule, as
 * noquant_count_bits() followed by best_huffman_divide() find it, without
 * their result (which tables, which regions). Those look at some 150 ranges
 * of whole scalefactor bands; here the code lengths of every band are summed
 * once per class of tables, and a range is a difference of prefix sums.
 */
typedef struct {
    const int *ix;
    const int *sfb;
    int     nfull;           /* bands that lie wholly inside the big values */
    int     have;            /* classes whose sums are there */
    int     tail_have;       /* classes whose partial tail [sfb[nfull]..tail_end) is cached */
    int     tail_end;
    int     m[SBMAX_l];      /* largest value of each band */
    uint64_t ps[7][SBMAX_l + 1];
    uint64_t tail_acc[7];
} fq_hctx;

static inline uint64_t
fq_hpairs(const int *ix, int a, int b, int c)
{
    uint64_t acc = 0;
    int     i;
    if (c < 6) {
        const uint64_t *const pack = fq_hpack[c];
        uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0;
        for (i = a; i + 7 < b; i += 8) {
            a0 += pack[ix[i] * 16 + ix[i + 1]];
            a1 += pack[ix[i + 2] * 16 + ix[i + 3]];
            a2 += pack[ix[i + 4] * 16 + ix[i + 5]];
            a3 += pack[ix[i + 6] * 16 + ix[i + 7]];
        }
        acc = a0 + a1 + a2 + a3;
        for (; i < b; i += 2)
            acc += pack[ix[i] * 16 + ix[i + 1]];
    }
    else
        for (i = a; i < b; i += 2) {
            int     x = ix[i], y = ix[i + 1];
            uint64_t n = 0;
            if (x >= 15) {
                x = 15;
                n++;
            }
            if (y >= 15) {
                y = 15;
                n++;
            }
            acc += fq_hesc[x * 16 + y] + (n << 42);
        }
    return acc;
}

static inline uint64_t
fq_hpairs_zero(int n, int c)
{
    return (uint64_t) (n >> 1) * (c < 6 ? fq_hpack[c][0] : fq_hesc[0]);
}

static inline int
fq_max_i32(const int * restrict a, int n)
{
    int     i = 0, mx = 0;
#ifdef FQ_NEON
    if (n >= 4) {
        int32x4_t vm = vdupq_n_s32(0);
        for (; i + 4 <= n; i += 4)
            vm = vmaxq_s32(vm, vld1q_s32(a + i));
        mx = vmaxvq_s32(vm);
    }
#endif
    for (; i < n; i++)
        if (a[i] > mx) mx = a[i];
    return mx;
}

static void
fq_hfill(fq_hctx * h, int c)
{
    int     s;
    h->ps[c][0] = 0;
    for (s = 0; s < h->nfull; s++) {
        uint64_t v = 0;
        if (h->m[s] == 0)
            v = fq_hpairs_zero(h->sfb[s + 1] - h->sfb[s], c);
        else if (c == 6 || h->m[s] <= fq_hcmax[c])
            v = fq_hpairs(h->ix, h->sfb[s], h->sfb[s + 1], c);
        h->ps[c][s + 1] = h->ps[c][s] + v;
    }
    h->have |= 1 << c;
}

/* bits of the bands s0 .. s1-1 and the lines from the end of those up to end;
   mx is the largest value in all of that */
static inline int
fq_hrange_t(fq_hctx * h, int s0, int s1, int end, int mx, int *tbl_out)
{
    static const int first[6] = { 1, 2, 5, 7, 10, 13 }, count[6] = { 1, 2, 2, 3, 3, 3 };
    int     c;
    uint64_t acc;
    if (mx == 0) {
        if (tbl_out)
            *tbl_out = 0;
        return 0;
    }
    c = mx > 15 ? 6 : fq_hclass[mx];
    if (!((h->have >> c) & 1))
        fq_hfill(h, c);
    acc = h->ps[c][s1] - h->ps[c][s0];
    if (end > h->sfb[s1]) {
        if (s1 == h->nfull && end == h->tail_end) {
            if (!((h->tail_have >> c) & 1)) {
                h->tail_acc[c] = fq_hpairs(h->ix, h->sfb[s1], end, c);
                h->tail_have |= 1 << c;
            }
            acc += h->tail_acc[c];
        }
        else
            acc += fq_hpairs(h->ix, h->sfb[s1], end, c);
    }
    if (c < 6) {
        int     bits = (int) (acc & FQ_HMASK), bt = 0;
        int const b1 = (int) ((acc >> 21) & FQ_HMASK), b2 = (int) (acc >> 42);
        if (b1 < bits) { bits = b1; bt = 1; }
        if (b2 < bits) { bits = b2; bt = 2; }
        if (tbl_out) {
            int const t = first[c] + Min(bt, count[c] - 1);
            *tbl_out = (t == 14) ? 16 : t;
        }
        return bits;
    }
    else {
        /* the tables whose escapes are long enough, as choose_table() picks them */
        int const lin = mx - 15, n = (int) (acc >> 42);
        int     t1, t2, b1, b2;
        fq_esc_tables(lin, &t1, &t2);
        b1 = (int) (acc & FQ_HMASK) + n * (int) ht[t1].xlen;
        b2 = (int) ((acc >> 21) & FQ_HMASK) + n * (int) ht[t2].xlen;
        if (b1 > b2) {
            if (tbl_out) *tbl_out = t2;
            return b2;
        }
        if (tbl_out) *tbl_out = t1;
        return b1;
    }
}

static inline int
fq_hrange(fq_hctx * h, int s0, int s1, int end, int mx)
{
    return fq_hrange_t(h, s0, s1, end, mx, NULL);
}

/* Fast whole-band range bit counter (no tail, no layout output) for fq_huff_bits_ex r0/r1 search */
static inline int
fq_hrange_whole_ex(fq_hctx * h, int s0, int s1, int mx)
{
    int     c;
    uint64_t acc;
    if (mx == 0)
        return 0;
    c = mx > 15 ? 6 : fq_hclass[mx];
    if (!((h->have >> c) & 1))
        fq_hfill(h, c);
    acc = h->ps[c][s1] - h->ps[c][s0];
    if (c < 6) {
        int     bits = (int) (acc & FQ_HMASK);
        int const b1 = (int) ((acc >> 21) & FQ_HMASK), b2 = (int) (acc >> 42);
        bits = b1 < bits ? b1 : bits;
        bits = b2 < bits ? b2 : bits;
        return bits;
    }
    else {
        int const lin = mx - 15, n = (int) (acc >> 42);
        int     t1, t2, b1, b2;
        fq_esc_tables(lin, &t1, &t2);
        b1 = (int) (acc & FQ_HMASK) + n * (int) ht[t1].xlen;
        b2 = (int) ((acc >> 21) & FQ_HMASK) + n * (int) ht[t2].xlen;
        return b1 > b2 ? b2 : b1;
    }
}

/* recalc_divide_sub(): the best split with the last region ending at bigv */
static inline int
fq_hdivide_ex(fq_hctx * h, const int *r01, const int *r01_r0, const int *r01_t0, const int *r01_t1,
              int bigv, int count1, int c1bits, int c1tbl, int best, fq_hlayout * lo)
{
    int     r2, nfull = 0, i, mx = 0;
    int     tmax[SBMAX_l + 1]; /* largest value from each band up to bigv */
    while (nfull < h->nfull && h->sfb[nfull + 1] <= bigv)
        nfull++;
    for (i = h->sfb[nfull]; i < bigv; i++)
        mx = h->ix[i] > mx ? h->ix[i] : mx;
    tmax[nfull] = mx;
    for (r2 = nfull - 1; r2 >= 0; r2--)
        tmax[r2] = mx = h->m[r2] > mx ? h->m[r2] : mx;
    for (r2 = 2; r2 < SBMAX_l + 1; r2++) {
        int     bits, t2 = 0;
        if (h->sfb[r2] >= bigv)
            break;
        bits = r01[r2 - 2] + c1bits;
        if (best <= bits)
            break;
        bits += fq_hrange_t(h, r2, nfull, bigv, tmax[r2], lo ? &t2 : NULL);
        if (best <= bits)
            continue;
        best = bits;
        if (lo) {
            lo->bigv = bigv;
            lo->c1_end = count1;
            lo->c1tbl = c1tbl;
            lo->c1bits = c1bits;
            lo->r0c = r01_r0[r2 - 2];
            lo->r1c = r2 - 2 - r01_r0[r2 - 2];
            lo->r0_end = h->sfb[r01_r0[r2 - 2] + 1];
            lo->r1_end = h->sfb[r2];
            lo->tbl[0] = r01_t0[r2 - 2];
            lo->tbl[1] = r01_t1[r2 - 2];
            lo->tbl[2] = t2;
        }
    }
    return best;
}

static int fq_huff_bits_core(const lame_internal_flags * gfc, const gr_info * gi, const fq_hcache * hc,
                             fq_hlayout * lo, int count1, int bigv, int c1bits, int c1tbl);

/*
 * LAME's count, which the functions below follow, puts every trailing quad of values up to 1
 * into the count1 region. Where bands of zeros sit below sparse high lines (air coding makes
 * these), that pays a bit for each quad of zeros, while big values that end above the zeros
 * skip them for nothing in a region with table 0.
 *
 * best is the count with the big values ending at bigv. Returns the least of that and the
 * counts with them ending at the first nonzero line above each run of bands of zeros, with the
 * layout of the least in lo. hc, when there is one, saves finding the largest value of each band.
 */
#define FQ_ZRUN_MIN 16       /* shortest run of zeros, in lines, that is worth a try */
#define FQ_ZRUN_MAX 3        /* most runs tried */
static inline int
fq_zrun_try(const lame_internal_flags * gfc, const gr_info * gi, const fq_hcache * hc, fq_hlayout * lo,
            int count1, int bigv, int best)
{
    const int *const ix = gi->quant.l3_enc;
    const int *const sfb = gfc->scalefac_band.l;
    int     s, run0 = -1, n = 0;
    if (count1 - bigv < FQ_ZRUN_MIN + 8)
        return best;
    for (s = 0; sfb[s] < bigv; s++)
        ;
    for (; s < SBMAX_l && sfb[s] < count1 && n < FQ_ZRUN_MAX; s++) {
        int     m;
        if (hc)
            m = hc->bm[s];
        else {
            int     i;
            for (m = 0, i = sfb[s]; i < sfb[s + 1]; i++)
                m |= ix[i];
        }
        if (!m) {
            if (run0 < 0)
                run0 = sfb[s];
        }
        else if (run0 >= 0) {
            int     bv = sfb[s], c1n, j, bits, a1 = 0, a2 = 0;
            fq_hlayout lo2;
            while (!ix[bv])
                bv++;
            bv &= ~1;
            /* the quads count down from the end of the count1 region: keep them aligned */
            c1n = count1 + ((count1 - bv) & 2);
            if (bv - run0 >= FQ_ZRUN_MIN && c1n <= SAMPLES_PER_GRANULE) {
                for (j = bv; j < c1n; j += 4) {
                    int const p = ((ix[j] * 2 + ix[j + 1]) * 2 + ix[j + 2]) * 2 + ix[j + 3];
                    a1 += t32l[p];
                    a2 += t33l[p];
                }
                bits = fq_huff_bits_core(gfc, gi, hc, lo ? &lo2 : NULL, c1n, bv, a1 > a2 ? a2 : a1, a1 > a2 ? 1 : 0);
                if (bits < best) {
                    best = bits;
                    if (lo)
                        *lo = lo2;
                }
                n++;
            }
            run0 = -1;
        }
    }
    return best;
}

static int
fq_huff_bits_ex(const lame_internal_flags * gfc, const gr_info * gi, fq_hlayout * lo)
{
    const int *const ix = gi->quant.l3_enc;
    int     i, a1, a2, count1, bigv, c1bits, c1tbl;

    i = Min(SAMPLES_PER_GRANULE, ((gi->granule.max_nonzero_coeff + 2) >> 1) << 1);
    for (; i > 1; i -= 2)
        if (ix[i - 1] | ix[i - 2])
            break;
    count1 = i;
    a1 = a2 = 0;
    for (; i > 3; i -= 4) {
        int const x4 = ix[i - 4], x3 = ix[i - 3], x2 = ix[i - 2], x1 = ix[i - 1];
        int     p;
        if ((unsigned int) (x4 | x3 | x2 | x1) > 1)
            break;
        p = ((x4 * 2 + x3) * 2 + x2) * 2 + x1;
        a1 += t32l[p];
        a2 += t33l[p];
    }
    c1tbl = a1 > a2 ? 1 : 0;
    c1bits = c1tbl ? a2 : a1;
    bigv = i;
    return fq_zrun_try(gfc, gi, NULL, lo, count1, bigv,
                       fq_huff_bits_core(gfc, gi, NULL, lo, count1, bigv, c1bits, c1tbl));
}

/* the count for a given end of the big values: the best tables and regions for [0, bigv), with
   [bigv, count1) as count1 quads that cost c1bits with table c1tbl */
static int
fq_huff_bits_core(const lame_internal_flags * gfc, const gr_info * gi, const fq_hcache * hc,
                  fq_hlayout * lo, int count1, int bigv, int c1bits, int c1tbl)
{
    const int *const ix = gi->quant.l3_enc;
    const int *const sfb = gfc->scalefac_band.l;
    fq_hctx h;
    int     i, a1, a2, bits, best, s, r0, r1, r0c, r1c, mx;
    int     tmax[SBMAX_l + 1]; /* largest value from each band up to bigv */

    if (bigv == 0) {
        if (lo) {
            memset(lo, 0, sizeof(*lo));
            lo->c1_end = count1;
            lo->c1tbl = c1tbl;
            lo->c1bits = c1bits;
        }
        return c1bits;
    }

    h.ix = ix;
    h.sfb = sfb;
    h.have = 0;
    h.tail_have = 0;
    h.tail_end = bigv;
    if (hc)
        for (s = 0; s < SBMAX_l && sfb[s + 1] <= bigv; s++)
            h.m[s] = hc->bm[s];
    else
        for (s = 0; s < SBMAX_l && sfb[s + 1] <= bigv; s++) {
            int     mx = 0;
            for (i = sfb[s]; i < sfb[s + 1]; i++)
                mx = ix[i] > mx ? ix[i] : mx;
            h.m[s] = mx;
        }
    h.nfull = s;
    mx = 0;
    for (i = sfb[s]; i < bigv; i++)
        mx = ix[i] > mx ? ix[i] : mx;
    tmax[s] = mx;
    for (s = h.nfull - 1; s >= 0; s--)
        tmax[s] = mx = h.m[s] > mx ? h.m[s] : mx;
#define FQ_BMAX(s0_, s1_, mx_) do { int s_; mx_ = 0; for (s_ = (s0_); s_ < (s1_); s_++) mx_ = h.m[s_] > mx_ ? h.m[s_] : mx_; } while (0)

    /* noquant_count_bits(): the regions that suit the number of big values */
    r0c = gfc->sv_qnt.bv_scf[bigv - 2];
    r1c = gfc->sv_qnt.bv_scf[bigv - 1];
    a2 = sfb[r0c + r1c + 2];
    a1 = sfb[r0c + 1];
    bits = c1bits;
    {
        int     t0 = 0, t1 = 0, t2 = 0;
        if (a2 < bigv)
            bits += fq_hrange_t(&h, r0c + r1c + 2, h.nfull, bigv, tmax[r0c + r1c + 2], lo ? &t2 : NULL);
        if (a1 >= bigv)
            bits += fq_hrange_t(&h, 0, h.nfull, bigv, tmax[0], lo ? &t0 : NULL);
        else {
            FQ_BMAX(0, r0c + 1, mx);
            bits += fq_hrange_t(&h, 0, r0c + 1, a1, mx, lo ? &t0 : NULL);
            if (a2 >= bigv)
                bits += fq_hrange_t(&h, r0c + 1, h.nfull, bigv, tmax[r0c + 1], lo ? &t1 : NULL);
            else {
                FQ_BMAX(r0c + 1, r0c + r1c + 2, mx);
                bits += fq_hrange_t(&h, r0c + 1, r0c + r1c + 2, a2, mx, lo ? &t1 : NULL);
            }
        }
        if (lo) {
            lo->bigv = bigv;
            lo->c1_end = count1;
            lo->c1tbl = c1tbl;
            lo->c1bits = c1bits;
            lo->r0c = r0c;
            lo->r1c = r1c;
            lo->r0_end = a1;
            lo->r1_end = a2;
            lo->tbl[0] = t0;
            lo->tbl[1] = t1;
            lo->tbl[2] = t2;
        }
    }
#undef FQ_BMAX
    best = bits;

    /* Exact r0/r1/r2 search when count1+2 cannot trigger (~90% of calls) */
    if ((unsigned int) (ix[bigv - 2] | ix[bigv - 1]) > 1 || count1 + 2 > SAMPLES_PER_GRANULE
        || !(ix[count1 - 2] | ix[count1 - 1])) { /* (or count1 was moved up to align the quads) */
        int     r2_hi = 1, r2, best_r0 = -1, best_r1 = -1;
        int     r2bits[SBMAX_l + 1];
        while (r2_hi + 1 < SBMAX_l + 1 && sfb[r2_hi + 1] < bigv)
            r2_hi++;
        if (r2_hi >= 2) {
            for (r2 = 2; r2 <= r2_hi; r2++)
                r2bits[r2] = fq_hrange_t(&h, r2, h.nfull, bigv, tmax[r2], NULL);
            mx = 0;
            for (r0 = 0; r0 < REGION0_COUNT_LIMIT; r0++) {
                int     r0bits, mx1 = 0;
                if (r0 + 2 > r2_hi)
                    break;
                mx = h.m[r0] > mx ? h.m[r0] : mx;
                r0bits = fq_hrange_whole_ex(&h, 0, r0 + 1, mx);
                for (r1 = 0; r1 < REGION1_COUNT_LIMIT; r1++) {
                    int const r2c = r0 + r1 + 2;
                    int     r1bits, tot;
                    if (r2c > r2_hi)
                        break;
                    mx1 = h.m[r0 + r1 + 1] > mx1 ? h.m[r0 + r1 + 1] : mx1;
                    r1bits = fq_hrange_whole_ex(&h, r0 + 1, r2c, mx1);
                    tot = r0bits + r1bits + r2bits[r2c] + c1bits;
                    if (tot < best) {
                        best = tot;
                        best_r0 = r0;
                        best_r1 = r1;
                    }
                }
            }
            if (lo && best_r0 >= 0) {
                int     t0 = 0, t1 = 0, t2 = 0, mx0_w = 0, mx1_w = 0;
                int const r2_w = best_r0 + best_r1 + 2;
                for (s = 0; s < best_r0 + 1; s++)
                    mx0_w = h.m[s] > mx0_w ? h.m[s] : mx0_w;
                for (s = best_r0 + 1; s < r2_w; s++)
                    mx1_w = h.m[s] > mx1_w ? h.m[s] : mx1_w;
                (void) fq_hrange_t(&h, 0, best_r0 + 1, sfb[best_r0 + 1], mx0_w, &t0);
                (void) fq_hrange_t(&h, best_r0 + 1, r2_w, sfb[r2_w], mx1_w, &t1);
                (void) fq_hrange_t(&h, r2_w, h.nfull, bigv, tmax[r2_w], &t2);
                lo->bigv = bigv;
                lo->c1_end = count1;
                lo->c1tbl = c1tbl;
                lo->c1bits = c1bits;
                lo->r0c = best_r0;
                lo->r1c = best_r1;
                lo->r0_end = sfb[best_r0 + 1];
                lo->r1_end = sfb[r2_w];
                lo->tbl[0] = t0;
                lo->tbl[1] = t1;
                lo->tbl[2] = t2;
            }
        }
        return best;
    }

    /* best_huffman_divide(): search across both bigv and i2=count1+2 */
    {
        int     i2 = count1 + 2, a1_2 = 0, a2_2 = 0, c1t2, c1bits2;
        int     r2_hi = 1, r2, nfull2 = 0, mx2 = 0;
        int     tmax2[SBMAX_l + 1], r2c_min[SBMAX_l + 1];
        unsigned char r2_use2[SBMAX_l + 1];
        int     best_r0 = -1, best_r1 = -1, best_use2 = 0;
        for (; i2 > bigv; i2 -= 4) {
            int const p = ((ix[i2 - 4] * 2 + ix[i2 - 3]) * 2 + ix[i2 - 2]) * 2 + ix[i2 - 1];
            a1_2 += t32l[p];
            a2_2 += t33l[p];
        }
        c1t2 = a1_2 > a2_2 ? 1 : 0;
        c1bits2 = c1t2 ? a2_2 : a1_2;
        while (r2_hi + 1 < SBMAX_l + 1 && sfb[r2_hi + 1] < bigv)
            r2_hi++;
        if (r2_hi >= 2) {
            while (nfull2 < h.nfull && sfb[nfull2 + 1] <= i2)
                nfull2++;
            for (i = sfb[nfull2]; i < i2; i++)
                mx2 = ix[i] > mx2 ? ix[i] : mx2;
            tmax2[nfull2] = mx2;
            for (r2 = nfull2 - 1; r2 >= 0; r2--)
                tmax2[r2] = mx2 = h.m[r2] > mx2 ? h.m[r2] : mx2;
            for (r2 = 2; r2 <= r2_hi; r2++) {
                int const b_v1 = c1bits + fq_hrange_t(&h, r2, h.nfull, bigv, tmax[r2], NULL);
                int     b_v2 = LARGE_BITS;
                if (sfb[r2] < i2)
                    b_v2 = c1bits2 + fq_hrange_t(&h, r2, nfull2, i2, tmax2[r2], NULL);
                if (b_v2 < b_v1) {
                    r2c_min[r2] = b_v2;
                    r2_use2[r2] = 1;
                }
                else {
                    r2c_min[r2] = b_v1;
                    r2_use2[r2] = 0;
                }
            }
            mx = 0;
            for (r0 = 0; r0 < REGION0_COUNT_LIMIT; r0++) {
                int     r0bits, mx1 = 0;
                if (r0 + 2 > r2_hi)
                    break;
                mx = h.m[r0] > mx ? h.m[r0] : mx;
                r0bits = fq_hrange_whole_ex(&h, 0, r0 + 1, mx);
                for (r1 = 0; r1 < REGION1_COUNT_LIMIT; r1++) {
                    int const r2c = r0 + r1 + 2;
                    int     r1bits, tot;
                    if (r2c > r2_hi)
                        break;
                    mx1 = h.m[r0 + r1 + 1] > mx1 ? h.m[r0 + r1 + 1] : mx1;
                    r1bits = fq_hrange_whole_ex(&h, r0 + 1, r2c, mx1);
                    tot = r0bits + r1bits + r2c_min[r2c];
                    if (tot < best) {
                        best = tot;
                        best_r0 = r0;
                        best_r1 = r1;
                        best_use2 = r2_use2[r2c];
                    }
                }
            }
            if (lo && best_r0 >= 0) {
                int     t0 = 0, t1 = 0, t2 = 0, mx0_w = 0, mx1_w = 0;
                int const r2_w = best_r0 + best_r1 + 2;
                for (s = 0; s < best_r0 + 1; s++)
                    mx0_w = h.m[s] > mx0_w ? h.m[s] : mx0_w;
                for (s = best_r0 + 1; s < r2_w; s++)
                    mx1_w = h.m[s] > mx1_w ? h.m[s] : mx1_w;
                (void) fq_hrange_t(&h, 0, best_r0 + 1, sfb[best_r0 + 1], mx0_w, &t0);
                (void) fq_hrange_t(&h, best_r0 + 1, r2_w, sfb[r2_w], mx1_w, &t1);
                if (best_use2) {
                    (void) fq_hrange_t(&h, r2_w, nfull2, i2, tmax2[r2_w], &t2);
                    lo->bigv = i2;
                    lo->c1_end = count1 + 2;
                    lo->c1tbl = c1t2;
                    lo->c1bits = c1bits2;
                }
                else {
                    (void) fq_hrange_t(&h, r2_w, h.nfull, bigv, tmax[r2_w], &t2);
                    lo->bigv = bigv;
                    lo->c1_end = count1;
                    lo->c1tbl = c1tbl;
                    lo->c1bits = c1bits;
                }
                lo->r0c = best_r0;
                lo->r1c = best_r1;
                lo->r0_end = sfb[best_r0 + 1];
                lo->r1_end = sfb[r2_w];
                lo->tbl[0] = t0;
                lo->tbl[1] = t1;
                lo->tbl[2] = t2;
            }
        }
        return best;
    }
}

static int
fq_huff_bits(const lame_internal_flags * gfc, const gr_info * gi)
{
    return fq_huff_bits_ex(gfc, gi, NULL);
}

/*
 * Incremental per-band Huffman bit cache for NORM_TYPE long blocks.
 * Maintains per-band max values and per-class pair bit sums so modifying
 * a single band (e.g. during sf_polish or RDOQ Pass 4) only re-scans that
 * band's lines instead of all 576 lines.
 */
static void
fq_hcache_init(fq_hcache * hc, const int *ix, const int *sfb)
{
    int     s;
    hc->have_cls = 0;
    for (s = 0; s < SBMAX_l; s++)
        hc->bm[s] = fq_max_i32(ix + sfb[s], sfb[s + 1] - sfb[s]);
}

static inline void
fq_hcache_update_band(fq_hcache * hc, const int *ix, const int *sfb, int b)
{
    int     c;
    int const n = sfb[b + 1] - sfb[b];
    int const mx = fq_max_i32(ix + sfb[b], n);
    hc->bm[b] = mx;
    if (mx == 0) {
        for (c = 0; c < 7; c++)
            if ((hc->have_cls >> c) & 1)
                hc->bacc[c][b] = fq_hpairs_zero(n, c);
    }
    else {
        for (c = 0; c < 7; c++) {
            if ((hc->have_cls >> c) & 1)
                hc->bacc[c][b] = (c == 6 || mx <= fq_hcmax[c]) ? fq_hpairs(ix, sfb[b], sfb[b + 1], c) : 0;
        }
    }
}

static inline void
fq_hfill_cached(fq_hctx * h, fq_hcache * hc, int c)
{
    int     s;
    if (!((hc->have_cls >> c) & 1)) {
        for (s = 0; s < SBMAX_l; s++) {
            int const bm = hc->bm[s];
            if (bm == 0)
                hc->bacc[c][s] = fq_hpairs_zero(h->sfb[s + 1] - h->sfb[s], c);
            else
                hc->bacc[c][s] = (c == 6 || bm <= fq_hcmax[c]) ? fq_hpairs(h->ix, h->sfb[s], h->sfb[s + 1], c) : 0;
        }
        hc->have_cls |= 1 << c;
    }
    h->ps[c][0] = 0;
    for (s = 0; s < h->nfull; s++)
        h->ps[c][s + 1] = h->ps[c][s] + hc->bacc[c][s];
    h->have |= 1 << c;
}

static inline int
fq_hrange_ct(fq_hctx * h, fq_hcache * hc, int s0, int s1, int end, int mx, int *tbl_out)
{
    static const int first[6] = { 1, 2, 5, 7, 10, 13 }, count[6] = { 1, 2, 2, 3, 3, 3 };
    int     c;
    uint64_t acc;
    if (mx == 0) {
        if (tbl_out)
            *tbl_out = 0;
        return 0;
    }
    c = mx > 15 ? 6 : fq_hclass[mx];
    if (!((h->have >> c) & 1))
        fq_hfill_cached(h, hc, c);
    acc = h->ps[c][s1] - h->ps[c][s0];
    if (end > h->sfb[s1]) {
        if (s1 == h->nfull && end == h->tail_end) {
            if (!((h->tail_have >> c) & 1)) {
                h->tail_acc[c] = fq_hpairs(h->ix, h->sfb[s1], end, c);
                h->tail_have |= 1 << c;
            }
            acc += h->tail_acc[c];
        }
        else
            acc += fq_hpairs(h->ix, h->sfb[s1], end, c);
    }
    if (c < 6) {
        int     bits = (int) (acc & FQ_HMASK), bt = 0;
        int const b1 = (int) ((acc >> 21) & FQ_HMASK), b2 = (int) (acc >> 42);
        if (b1 < bits) { bits = b1; bt = 1; }
        if (b2 < bits) { bits = b2; bt = 2; }
        if (tbl_out) {
            int const t = first[c] + Min(bt, count[c] - 1);
            *tbl_out = (t == 14) ? 16 : t;
        }
        return bits;
    }
    else {
        int const lin = mx - 15, n = (int) (acc >> 42);
        int     t1, t2, b1, b2;
        fq_esc_tables(lin, &t1, &t2);
        b1 = (int) (acc & FQ_HMASK) + n * (int) ht[t1].xlen;
        b2 = (int) ((acc >> 21) & FQ_HMASK) + n * (int) ht[t2].xlen;
        if (b1 > b2) {
            if (tbl_out) *tbl_out = t2;
            return b2;
        }
        if (tbl_out) *tbl_out = t1;
        return b1;
    }
}

/* Fast whole-band range bit counter (no tail, no layout output) for r0/r1 search */
static inline int
fq_hrange_whole_fast(fq_hctx * h, fq_hcache * hc, int s0, int s1, int mx)
{
    int     c;
    uint64_t acc;
    if (mx == 0)
        return 0;
    c = mx > 15 ? 6 : fq_hclass[mx];
    if (!((h->have >> c) & 1))
        fq_hfill_cached(h, hc, c);
    acc = h->ps[c][s1] - h->ps[c][s0];
    if (c < 6) {
        int     bits = (int) (acc & FQ_HMASK);
        int const b1 = (int) ((acc >> 21) & FQ_HMASK), b2 = (int) (acc >> 42);
        bits = b1 < bits ? b1 : bits;
        bits = b2 < bits ? b2 : bits;
        return bits;
    }
    else {
        int const lin = mx - 15, n = (int) (acc >> 42);
        int     t1, t2, b1, b2;
        fq_esc_tables(lin, &t1, &t2);
        b1 = (int) (acc & FQ_HMASK) + n * (int) ht[t1].xlen;
        b2 = (int) ((acc >> 21) & FQ_HMASK) + n * (int) ht[t2].xlen;
        return b1 > b2 ? b2 : b1;
    }
}

static inline int
fq_hdivide_ct(fq_hctx * h, fq_hcache * hc, const int *r01, const int *r01_r0, const int *r01_t0, const int *r01_t1,
              int bigv, int count1, int c1bits, int c1tbl, int best, fq_hlayout * lo)
{
    int     r2, nfull = 0, i, mx = 0;
    int     tmax[SBMAX_l + 1];
    while (nfull < h->nfull && h->sfb[nfull + 1] <= bigv)
        nfull++;
    for (i = h->sfb[nfull]; i < bigv; i++)
        mx = h->ix[i] > mx ? h->ix[i] : mx;
    tmax[nfull] = mx;
    for (r2 = nfull - 1; r2 >= 0; r2--)
        tmax[r2] = mx = h->m[r2] > mx ? h->m[r2] : mx;
    for (r2 = 2; r2 < SBMAX_l + 1; r2++) {
        int     bits, t2 = 0;
        if (h->sfb[r2] >= bigv)
            break;
        bits = r01[r2 - 2] + c1bits;
        if (best <= bits)
            break;
        bits += fq_hrange_ct(h, hc, r2, nfull, bigv, tmax[r2], lo ? &t2 : NULL);
        if (best <= bits)
            continue;
        best = bits;
        if (lo) {
            lo->bigv = bigv;
            lo->c1_end = count1;
            lo->c1tbl = c1tbl;
            lo->c1bits = c1bits;
            lo->r0c = r01_r0[r2 - 2];
            lo->r1c = r2 - 2 - r01_r0[r2 - 2];
            lo->r0_end = h->sfb[r01_r0[r2 - 2] + 1];
            lo->r1_end = h->sfb[r2];
            lo->tbl[0] = r01_t0[r2 - 2];
            lo->tbl[1] = r01_t1[r2 - 2];
            lo->tbl[2] = t2;
        }
    }
    return best;
}

static int
fq_huff_bits_cached_nat(const lame_internal_flags * gfc, const gr_info * gi, fq_hcache * hc, fq_hlayout * lo, int limit, int *nat)
{
    const int *const ix = gi->quant.l3_enc;
    const int *const sfb = gfc->scalefac_band.l;
    fq_hctx h;
    int     i, a1, a2, count1, bigv, c1bits, c1tbl, bits, best, s, r0, r1, r0c, r1c, mx;
    int     tmax[SBMAX_l + 1];

    i = Min(SAMPLES_PER_GRANULE, ((gi->granule.max_nonzero_coeff + 2) >> 1) << 1);
    {
        int     s_hi = SBMAX_l - 1;
        uint32_t c1_acc = 0;
        while (s_hi >= 0 && sfb[s_hi] >= i)
            s_hi--;
        while (s_hi >= 0 && hc->bm[s_hi] == 0) {
            i = sfb[s_hi];
            s_hi--;
        }
        for (; i > 1; i -= 2)
            if (ix[i - 1] | ix[i - 2])
                break;
        count1 = i;
        /* Fast band-guided count1 scan: find highest band with bm > 1 in O(1) */
        {
            int     s_gt1 = s_hi;
            int     safe_lo;
            while (s_gt1 >= 0 && hc->bm[s_gt1] <= 1)
                s_gt1--;
            safe_lo = (s_gt1 >= 0) ? sfb[s_gt1 + 1] : 0;
            /* Above safe_lo, every line is guaranteed <= 1: skip zero bands & batch 4 quads */
            while (i - 3 > safe_lo) {
                while (s_hi > s_gt1 && sfb[s_hi] >= i)
                    s_hi--;
                if (s_hi > s_gt1 && hc->bm[s_hi] == 0 && i - sfb[s_hi] >= 4) {
                    int const nq_z = (i - sfb[s_hi]) >> 2;
                    c1_acc += (uint32_t) nq_z * fq_c1_pair[0];
                    i -= nq_z << 2;
                    continue;
                }
                {
                    int const stop_b = (s_hi > s_gt1) ? sfb[s_hi] : safe_lo;
                    for (; i - 15 > stop_b; i -= 16) {
                        int const p3 = (ix[i - 4] << 3) | (ix[i - 3] << 2) | (ix[i - 2] << 1) | ix[i - 1];
                        int const p2 = (ix[i - 8] << 3) | (ix[i - 7] << 2) | (ix[i - 6] << 1) | ix[i - 5];
                        int const p1 = (ix[i - 12] << 3) | (ix[i - 11] << 2) | (ix[i - 10] << 1) | ix[i - 9];
                        int const p0 = (ix[i - 16] << 3) | (ix[i - 15] << 2) | (ix[i - 14] << 1) | ix[i - 13];
                        c1_acc += fq_c1_pair[p3] + fq_c1_pair[p2] + fq_c1_pair[p1] + fq_c1_pair[p0];
                    }
                    for (; i - 3 > stop_b; i -= 4) {
                        int const p = (ix[i - 4] << 3) | (ix[i - 3] << 2) | (ix[i - 2] << 1) | ix[i - 1];
                        c1_acc += fq_c1_pair[p];
                    }
                    if (i - 3 > safe_lo && i - 4 < stop_b) {
                        int const p = (ix[i - 4] << 3) | (ix[i - 3] << 2) | (ix[i - 2] << 1) | ix[i - 1];
                        c1_acc += fq_c1_pair[p];
                        i -= 4;
                    }
                }
            }
            /* Remaining quads inside band s_gt1 (may contain > 1) */
            for (; i > 3; i -= 4) {
                int const x4 = ix[i - 4], x3 = ix[i - 3], x2 = ix[i - 2], x1 = ix[i - 1];
                if ((unsigned int) (x4 | x3 | x2 | x1) > 1)
                    break;
                c1_acc += fq_c1_pair[(x4 << 3) | (x3 << 2) | (x2 << 1) | x1];
            }
        }
        a1 = (int) (c1_acc & 0xffffu);
        a2 = (int) (c1_acc >> 16);
    }
    c1tbl = a1 > a2 ? 1 : 0;
    c1bits = c1tbl ? a2 : a1;
    bigv = i;
    nat[0] = count1;
    nat[1] = bigv;
    if (bigv == 0) {
        if (lo) {
            memset(lo, 0, sizeof(*lo));
            lo->c1_end = count1;
            lo->c1tbl = c1tbl;
            lo->c1bits = c1bits;
        }
        return c1bits;
    }
    if (lo == NULL && c1bits >= limit
        && ((unsigned int) (ix[bigv - 2] | ix[bigv - 1]) > 1 || count1 + 2 > SAMPLES_PER_GRANULE))
        return limit;

    h.ix = ix;
    h.sfb = sfb;
    h.have = 0;
    h.tail_have = 0;
    h.tail_end = bigv;
    for (s = 0; s < SBMAX_l && sfb[s + 1] <= bigv; s++)
        h.m[s] = hc->bm[s];
    h.nfull = s;
    mx = 0;
    for (i = sfb[s]; i < bigv; i++)
        mx = ix[i] > mx ? ix[i] : mx;
    tmax[s] = mx;
    for (s = h.nfull - 1; s >= 0; s--)
        tmax[s] = mx = h.m[s] > mx ? h.m[s] : mx;
#define FQ_BMAX(s0_, s1_, mx_) do { int s_; mx_ = 0; for (s_ = (s0_); s_ < (s1_); s_++) mx_ = h.m[s_] > mx_ ? h.m[s_] : mx_; } while (0)

    r0c = gfc->sv_qnt.bv_scf[bigv - 2];
    r1c = gfc->sv_qnt.bv_scf[bigv - 1];
    a2 = sfb[r0c + r1c + 2];
    a1 = sfb[r0c + 1];
    bits = c1bits;
    {
        int     t0 = 0, t1 = 0, t2 = 0;
        if (a2 < bigv)
            bits += fq_hrange_ct(&h, hc, r0c + r1c + 2, h.nfull, bigv, tmax[r0c + r1c + 2], lo ? &t2 : NULL);
        if (a1 >= bigv)
            bits += fq_hrange_ct(&h, hc, 0, h.nfull, bigv, tmax[0], lo ? &t0 : NULL);
        else {
            FQ_BMAX(0, r0c + 1, mx);
            bits += fq_hrange_ct(&h, hc, 0, r0c + 1, a1, mx, lo ? &t0 : NULL);
            if (a2 >= bigv)
                bits += fq_hrange_ct(&h, hc, r0c + 1, h.nfull, bigv, tmax[r0c + 1], lo ? &t1 : NULL);
            else {
                FQ_BMAX(r0c + 1, r0c + r1c + 2, mx);
                bits += fq_hrange_ct(&h, hc, r0c + 1, r0c + r1c + 2, a2, mx, lo ? &t1 : NULL);
            }
        }
        if (lo) {
            lo->bigv = bigv;
            lo->c1_end = count1;
            lo->c1tbl = c1tbl;
            lo->c1bits = c1bits;
            lo->r0c = r0c;
            lo->r1c = r1c;
            lo->r0_end = a1;
            lo->r1_end = a2;
            lo->tbl[0] = t0;
            lo->tbl[1] = t1;
            lo->tbl[2] = t2;
        }
    }
#undef FQ_BMAX
    best = (lo == NULL && limit < bits) ? limit : bits;

    /* Exact r0/r1/r2 search when count1+2 cannot trigger (~90% of calls) */
    if ((unsigned int) (ix[bigv - 2] | ix[bigv - 1]) > 1 || count1 + 2 > SAMPLES_PER_GRANULE) {
        int     r2_hi = 1, r2, best_r0 = -1, best_r1 = -1;
        int     r2bits[SBMAX_l + 1];
        while (r2_hi + 1 < SBMAX_l + 1 && sfb[r2_hi + 1] < bigv)
            r2_hi++;
        if (r2_hi >= 2) {
            for (r2 = 2; r2 <= r2_hi; r2++)
                r2bits[r2] = fq_hrange_ct(&h, hc, r2, h.nfull, bigv, tmax[r2], NULL);
            if (tmax[0] <= 15) {
                signed char h_cls[SBMAX_l];
                int     cmask = 0, cc_f;
                for (s = 0; s < r2_hi; s++) {
                    int const mv = h.m[s];
                    int const cl = mv ? (int) fq_hclass[mv] : -1;
                    h_cls[s] = (signed char) cl;
                    if (cl >= 0) cmask |= (1 << cl);
                }
                for (cc_f = 0; cc_f < 6; cc_f++)
                    if (((cmask >> cc_f) & 1) && !((h.have >> cc_f) & 1))
                        fq_hfill_cached(&h, hc, cc_f);
                {
                    int     c0 = -1;
                    int const r0_end_v = Min(REGION0_COUNT_LIMIT, r2_hi - 1);
                    for (r0 = 0; r0 < r0_end_v; r0++) {
                        int     r0bits, c1 = -1, r1_end_v;
                        if (h_cls[r0] > c0) c0 = h_cls[r0];
                        if (c0 < 0)
                            r0bits = 0;
                        else {
                            uint64_t const acc0 = h.ps[c0][r0 + 1];
                            int     b0 = (int) (acc0 & FQ_HMASK);
                            int const b1 = (int) ((acc0 >> 21) & FQ_HMASK);
                            int const b2 = (int) (acc0 >> 42);
                            if (b1 < b0) b0 = b1;
                            if (b2 < b0) b0 = b2;
                            r0bits = b0;
                        }
                        r1_end_v = REGION1_COUNT_LIMIT;
                        if (r1_end_v > r2_hi - r0 - 1)
                            r1_end_v = r2_hi - r0 - 1;
                        for (r1 = 0; r1 < r1_end_v; r1++) {
                            int const r2c = r0 + r1 + 2;
                            int     r1bits, tot_nc;
                            if (h_cls[r0 + r1 + 1] > c1) c1 = h_cls[r0 + r1 + 1];
                            if (c1 < 0)
                                r1bits = 0;
                            else {
                                uint64_t const acc1 = h.ps[c1][r2c] - h.ps[c1][r0 + 1];
                                int     b0 = (int) (acc1 & FQ_HMASK);
                                int const b1 = (int) ((acc1 >> 21) & FQ_HMASK);
                                int const b2 = (int) (acc1 >> 42);
                                if (b1 < b0) b0 = b1;
                                if (b2 < b0) b0 = b2;
                                r1bits = b0;
                            }
                            tot_nc = r0bits + r1bits + r2bits[r2c] + c1bits;
                            if (tot_nc < best) {
                                best = tot_nc;
                                best_r0 = r0;
                                best_r1 = r1;
                            }
                        }
                    }
                }
            }
            else {
            mx = 0;
            for (r0 = 0; r0 < REGION0_COUNT_LIMIT; r0++) {
                int     r0bits, mx1 = 0;
                if (r0 + 2 > r2_hi)
                    break;
                mx = h.m[r0] > mx ? h.m[r0] : mx;
                r0bits = fq_hrange_whole_fast(&h, hc, 0, r0 + 1, mx);
                for (r1 = 0; r1 < REGION1_COUNT_LIMIT; r1++) {
                    int const r2c = r0 + r1 + 2;
                    int     r1bits, tot;
                    if (r2c > r2_hi)
                        break;
                    mx1 = h.m[r0 + r1 + 1] > mx1 ? h.m[r0 + r1 + 1] : mx1;
                    r1bits = fq_hrange_whole_fast(&h, hc, r0 + 1, r2c, mx1);
                    tot = r0bits + r1bits + r2bits[r2c] + c1bits;
                    if (tot < best) {
                        best = tot;
                        best_r0 = r0;
                        best_r1 = r1;
                    }
                }
            }
            }
            if (lo && best_r0 >= 0) {
                int     t0 = 0, t1 = 0, t2 = 0, mx0_w = 0, mx1_w = 0;
                int const r2_w = best_r0 + best_r1 + 2;
                for (s = 0; s < best_r0 + 1; s++)
                    mx0_w = h.m[s] > mx0_w ? h.m[s] : mx0_w;
                for (s = best_r0 + 1; s < r2_w; s++)
                    mx1_w = h.m[s] > mx1_w ? h.m[s] : mx1_w;
                (void) fq_hrange_ct(&h, hc, 0, best_r0 + 1, sfb[best_r0 + 1], mx0_w, &t0);
                (void) fq_hrange_ct(&h, hc, best_r0 + 1, r2_w, sfb[r2_w], mx1_w, &t1);
                (void) fq_hrange_ct(&h, hc, r2_w, h.nfull, bigv, tmax[r2_w], &t2);
                lo->bigv = bigv;
                lo->c1_end = count1;
                lo->c1tbl = c1tbl;
                lo->c1bits = c1bits;
                lo->r0c = best_r0;
                lo->r1c = best_r1;
                lo->r0_end = sfb[best_r0 + 1];
                lo->r1_end = sfb[r2_w];
                lo->tbl[0] = t0;
                lo->tbl[1] = t1;
                lo->tbl[2] = t2;
            }
        }
        return best;
    }

    {
        int     i2 = count1 + 2, a1_2 = 0, a2_2 = 0, c1t2, c1bits2;
        int     r2_hi = 1, r2, nfull2 = 0, mx2 = 0;
        int     tmax2[SBMAX_l + 1], r2c_min[SBMAX_l + 1];
        unsigned char r2_use2[SBMAX_l + 1];
        int     best_r0 = -1, best_r1 = -1, best_use2 = 0;
        for (; i2 > bigv; i2 -= 4) {
            int const p = ((ix[i2 - 4] * 2 + ix[i2 - 3]) * 2 + ix[i2 - 2]) * 2 + ix[i2 - 1];
            a1_2 += t32l[p];
            a2_2 += t33l[p];
        }
        c1t2 = a1_2 > a2_2 ? 1 : 0;
        c1bits2 = c1t2 ? a2_2 : a1_2;
        while (r2_hi + 1 < SBMAX_l + 1 && sfb[r2_hi + 1] < bigv)
            r2_hi++;
        if (r2_hi >= 2) {
            while (nfull2 < h.nfull && sfb[nfull2 + 1] <= i2)
                nfull2++;
            for (i = sfb[nfull2]; i < i2; i++)
                mx2 = ix[i] > mx2 ? ix[i] : mx2;
            tmax2[nfull2] = mx2;
            for (r2 = nfull2 - 1; r2 >= 0; r2--)
                tmax2[r2] = mx2 = h.m[r2] > mx2 ? h.m[r2] : mx2;
            for (r2 = 2; r2 <= r2_hi; r2++) {
                int const b_v1 = c1bits + fq_hrange_ct(&h, hc, r2, h.nfull, bigv, tmax[r2], NULL);
                int     b_v2 = LARGE_BITS;
                if (sfb[r2] < i2)
                    b_v2 = c1bits2 + fq_hrange_ct(&h, hc, r2, nfull2, i2, tmax2[r2], NULL);
                if (b_v2 < b_v1) {
                    r2c_min[r2] = b_v2;
                    r2_use2[r2] = 1;
                }
                else {
                    r2c_min[r2] = b_v1;
                    r2_use2[r2] = 0;
                }
            }
            if (tmax[0] <= 15) {
                signed char h_cls[SBMAX_l];
                int     cmask = 0, cc_f;
                for (s = 0; s < r2_hi; s++) {
                    int const mv = h.m[s];
                    int const cl = mv ? (int) fq_hclass[mv] : -1;
                    h_cls[s] = (signed char) cl;
                    if (cl >= 0) cmask |= (1 << cl);
                }
                for (cc_f = 0; cc_f < 6; cc_f++)
                    if (((cmask >> cc_f) & 1) && !((h.have >> cc_f) & 1))
                        fq_hfill_cached(&h, hc, cc_f);
                {
                    int     c0 = -1;
                    int const r0_end_v = Min(REGION0_COUNT_LIMIT, r2_hi - 1);
                    for (r0 = 0; r0 < r0_end_v; r0++) {
                        int     r0bits, c1 = -1, r1_end_v;
                        if (h_cls[r0] > c0) c0 = h_cls[r0];
                        if (c0 < 0)
                            r0bits = 0;
                        else {
                            uint64_t const acc0 = h.ps[c0][r0 + 1];
                            int     b0 = (int) (acc0 & FQ_HMASK);
                            int const b1 = (int) ((acc0 >> 21) & FQ_HMASK);
                            int const b2 = (int) (acc0 >> 42);
                            if (b1 < b0) b0 = b1;
                            if (b2 < b0) b0 = b2;
                            r0bits = b0;
                        }
                        r1_end_v = REGION1_COUNT_LIMIT;
                        if (r1_end_v > r2_hi - r0 - 1)
                            r1_end_v = r2_hi - r0 - 1;
                        for (r1 = 0; r1 < r1_end_v; r1++) {
                            int const r2c = r0 + r1 + 2;
                            int     r1bits, tot;
                            if (h_cls[r0 + r1 + 1] > c1) c1 = h_cls[r0 + r1 + 1];
                            if (c1 < 0)
                                r1bits = 0;
                            else {
                                uint64_t const acc1 = h.ps[c1][r2c] - h.ps[c1][r0 + 1];
                                int     b0 = (int) (acc1 & FQ_HMASK);
                                int const b1 = (int) ((acc1 >> 21) & FQ_HMASK);
                                int const b2 = (int) (acc1 >> 42);
                                if (b1 < b0) b0 = b1;
                                if (b2 < b0) b0 = b2;
                                r1bits = b0;
                            }
                            tot = r0bits + r1bits + r2c_min[r2c];
                            if (tot < best) {
                                best = tot;
                                best_r0 = r0;
                                best_r1 = r1;
                                best_use2 = r2_use2[r2c];
                            }
                        }
                    }
                }
            }
            else {
            mx = 0;
            for (r0 = 0; r0 < REGION0_COUNT_LIMIT; r0++) {
                int     r0bits, mx1 = 0;
                if (r0 + 2 > r2_hi)
                    break;
                mx = h.m[r0] > mx ? h.m[r0] : mx;
                r0bits = fq_hrange_whole_fast(&h, hc, 0, r0 + 1, mx);
                for (r1 = 0; r1 < REGION1_COUNT_LIMIT; r1++) {
                    int const r2c = r0 + r1 + 2;
                    int     r1bits, tot;
                    if (r2c > r2_hi)
                        break;
                    mx1 = h.m[r0 + r1 + 1] > mx1 ? h.m[r0 + r1 + 1] : mx1;
                    r1bits = fq_hrange_whole_fast(&h, hc, r0 + 1, r2c, mx1);
                    tot = r0bits + r1bits + r2c_min[r2c];
                    if (tot < best) {
                        best = tot;
                        best_r0 = r0;
                        best_r1 = r1;
                        best_use2 = r2_use2[r2c];
                    }
                }
            }
            }
            if (lo && best_r0 >= 0) {
                int     t0 = 0, t1 = 0, t2 = 0, mx0_w = 0, mx1_w = 0;
                int const r2_w = best_r0 + best_r1 + 2;
                for (s = 0; s < best_r0 + 1; s++)
                    mx0_w = h.m[s] > mx0_w ? h.m[s] : mx0_w;
                for (s = best_r0 + 1; s < r2_w; s++)
                    mx1_w = h.m[s] > mx1_w ? h.m[s] : mx1_w;
                (void) fq_hrange_ct(&h, hc, 0, best_r0 + 1, sfb[best_r0 + 1], mx0_w, &t0);
                (void) fq_hrange_ct(&h, hc, best_r0 + 1, r2_w, sfb[r2_w], mx1_w, &t1);
                if (best_use2) {
                    (void) fq_hrange_ct(&h, hc, r2_w, nfull2, i2, tmax2[r2_w], &t2);
                    lo->bigv = i2;
                    lo->c1_end = count1 + 2;
                    lo->c1tbl = c1t2;
                    lo->c1bits = c1bits2;
                }
                else {
                    (void) fq_hrange_ct(&h, hc, r2_w, h.nfull, bigv, tmax[r2_w], &t2);
                    lo->bigv = bigv;
                    lo->c1_end = count1;
                    lo->c1tbl = c1tbl;
                    lo->c1bits = c1bits;
                }
                lo->r0c = best_r0;
                lo->r1c = best_r1;
                lo->r0_end = sfb[best_r0 + 1];
                lo->r1_end = sfb[r2_w];
                lo->tbl[0] = t0;
                lo->tbl[1] = t1;
                lo->tbl[2] = t2;
            }
        }
        return best;
    }
}

/* as fq_huff_bits_ex(); when no layout is wanted, a count of limit or more may come back as limit */
static inline int
fq_huff_bits_cached_lim(const lame_internal_flags * gfc, const gr_info * gi, fq_hcache * hc, fq_hlayout * lo, int limit)
{
    int     nat[2];
    int const bits = fq_huff_bits_cached_nat(gfc, gi, hc, lo, limit, nat);
    return fq_zrun_try(gfc, gi, hc, lo, nat[0], nat[1], bits);
}

static inline int
fq_huff_bits_cached(const lame_internal_flags * gfc, const gr_info * gi, fq_hcache * hc, fq_hlayout * lo)
{
    return fq_huff_bits_cached_lim(gfc, gi, hc, lo, LARGE_BITS);
}

/* Exact maximum Huffman bits of unit (gr,ch) that can strictly improve J = D + Vfut[r] (returns -1 if impossible) */
static inline int
fq_max_win_huff_bits(const float *Vfut, int r0, int rcap, int mean_bits, float cur_V, float d_dp,
                     int cur_bits, int u_bits, int part2_len)
{
    float const v_thresh = cur_V - d_dp - 1e-6f;
    int     lo = 0, hi = rcap, r_min, max_tot, max_nh;
    if (Vfut[rcap] >= v_thresh)
        return -1;
    while (lo < hi) {
        int const mid = (lo + hi) >> 1;
        if (Vfut[mid] < v_thresh)
            hi = mid;
        else
            lo = mid + 1;
    }
    r_min = lo;
    max_tot = mean_bits - 8 * (r_min - r0);
    max_nh = max_tot - (cur_bits - u_bits) - part2_len;
    if (max_nh > MAX_BITS_PER_CHANNEL - part2_len)
        max_nh = MAX_BITS_PER_CHANNEL - part2_len;
    return max_nh;
}

static inline int
fq_huff_fixed_region_b(fq_hcache * hc, const int *ix, const int *sfb, int s0, int s1, int end,
                       int mod_b, int mod_mx, const int *saved_ix_b)
{
    int     s, i, mx = 0, c;
    uint64_t acc = 0;
    for (s = s0; s < s1; s++) {
        int const mb = (s == mod_b) ? mod_mx : hc->bm[s];
        if (mb > mx)
            mx = mb;
    }
    for (i = sfb[s1]; i < end; i++)
        if (ix[i] > mx)
            mx = ix[i];
    if (mx == 0)
        return 0;
    c = mx > 15 ? 6 : fq_hclass[mx];
    if (!((hc->have_cls >> c) & 1)) {
        for (s = 0; s < SBMAX_l; s++) {
            int const bm = hc->bm[s];
            int const nw = sfb[s + 1] - sfb[s];
            if (bm == 0)
                hc->bacc[c][s] = fq_hpairs_zero(nw, c);
            else if (s == mod_b)
                hc->bacc[c][s] = (c == 6 || bm <= fq_hcmax[c]) ? fq_hpairs(saved_ix_b, 0, nw, c) : 0;
            else
                hc->bacc[c][s] = (c == 6 || bm <= fq_hcmax[c]) ? fq_hpairs(ix, sfb[s], sfb[s + 1], c) : 0;
        }
        hc->have_cls |= 1 << c;
    }
    for (s = s0; s < s1; s++) {
        if (s == mod_b)
            acc += (mod_mx == 0) ? fq_hpairs_zero(sfb[s + 1] - sfb[s], c) : fq_hpairs(ix, sfb[s], sfb[s + 1], c);
        else
            acc += hc->bacc[c][s];
    }
    if (end > sfb[s1])
        acc += fq_hpairs(ix, sfb[s1], end, c);
    if (c < 6) {
        int     bits = (int) (acc & FQ_HMASK);
        int const b1 = (int) ((acc >> 21) & FQ_HMASK), b2 = (int) (acc >> 42);
        bits = b1 < bits ? b1 : bits;
        bits = b2 < bits ? b2 : bits;
        return bits;
    }
    else {
        int const lin = mx - 15, n = (int) (acc >> 42);
        int     t1, t2, b1, b2;
        fq_esc_tables(lin, &t1, &t2);
        b1 = (int) (acc & FQ_HMASK) + n * (int) ht[t1].xlen;
        b2 = (int) ((acc >> 21) & FQ_HMASK) + n * (int) ht[t2].xlen;
        return b1 > b2 ? b2 : b1;
    }
}

static inline int
fq_huff_fixed_bits_b(fq_hcache * hc, const int *ix, const int *sfb, const fq_hlayout * lo,
                     int mod_b, int mod_mx, const int *saved_ix_b)
{
    int const bigv = lo->bigv;
    int     nfull = 0, bits = lo->c1bits;
    int const s1 = lo->r0c + 1;
    int const s2 = lo->r0c + lo->r1c + 2;
    if (bigv == 0)
        return bits;
    while (nfull < SBMAX_l && sfb[nfull + 1] <= bigv)
        nfull++;
    if (lo->r0_end >= bigv)
        bits += fq_huff_fixed_region_b(hc, ix, sfb, 0, nfull, bigv, mod_b, mod_mx, saved_ix_b);
    else {
        bits += fq_huff_fixed_region_b(hc, ix, sfb, 0, s1, lo->r0_end, mod_b, mod_mx, saved_ix_b);
        if (lo->r1_end >= bigv)
            bits += fq_huff_fixed_region_b(hc, ix, sfb, s1, nfull, bigv, mod_b, mod_mx, saved_ix_b);
        else {
            bits += fq_huff_fixed_region_b(hc, ix, sfb, s1, s2, lo->r1_end, mod_b, mod_mx, saved_ix_b);
            bits += fq_huff_fixed_region_b(hc, ix, sfb, s2, nfull, bigv, mod_b, mod_mx, saved_ix_b);
        }
    }
    return bits;
}

/* the full count, with the tables and regions that the bitstream needs */
static void
fq_huff_final(const lame_internal_flags * gfc, gr_info * gi)
{
    if (gfc->cfg.use_best_huffman == 1 && gi->granule.block_type == NORM_TYPE) {
        fq_hlayout lo;
        int const bits = fq_huff_bits_ex(gfc, gi, &lo);
        gi->huffman.big_values = lo.bigv;
        gi->huffman.count1 = lo.c1_end;
        gi->huffman.count1table_select = lo.c1tbl;
        gi->huffman.count1bits = lo.c1bits;
        gi->huffman.region0_count = lo.r0c;
        gi->huffman.region1_count = lo.r1c;
        gi->huffman.table_select[0] = lo.tbl[0];
        gi->huffman.table_select[1] = lo.tbl[1];
        gi->huffman.table_select[2] = lo.tbl[2];
        gi->huffman.part2_3_length = bits;
        return;
    }
    /* the tables of regions that are not used are written too: keep them
       from depending on what was counted before */
    memset(gi->huffman.table_select, 0, sizeof(gi->huffman.table_select));
    gi->huffman.region0_count = gi->huffman.region1_count = 0;
    gi->huffman.part2_3_length = noquant_count_bits(gfc, gi, NULL);
    if (gfc->cfg.use_best_huffman == 1)
        best_huffman_divide(gfc, gi);
}

/*
 * Writes the choice into the granule and returns its real size in bits. For
 * long blocks the Huffman details are left out (see fq_huff_bits); the frame
 * that is kept gets them from fq_huff_final().
 */
static int
fq_realize(const lame_internal_flags * gfc, const flame_params_t * fp, gr_info * gi, const fq_unit * u,
           const fq_choice * c, const FLOAT * xrpow, int will_rdoq)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    int     b;
    int    *const ix = gi->quant.l3_enc;

    gi->quant.global_gain = c->g;
    gi->quant.scalefac_scale = c->scale;
    gi->quant.preflag = c->pre;
    gi->quant.subblock_gain[0] = c->sbg[0];
    gi->quant.subblock_gain[1] = c->sbg[1];
    gi->quant.subblock_gain[2] = c->sbg[2];
    gi->quant.subblock_gain[3] = 0;
    if (u->nsf < SFBMAX)
        memset(gi->quant.scalefac + u->nsf, 0, (size_t) (SFBMAX - u->nsf) * sizeof(gi->quant.scalefac[0]));
    for (b = 0; b < u->nb; b++) {
        int const st_b = u->start[b];
        int const w_b = u->start[b + 1] - st_b;
        if (b < u->nsf)
            gi->quant.scalefac[b] = c->sf[b];
        if (c->k[b] > 0) {
            if (fq_quant_variant(fp, u, gi, xrpow, b, u->szero[b] - c->k[b], c->v[b], ix + st_b) < 0)
                memset(ix + st_b, 0, (size_t) w_b * sizeof(int));
        }
        else {
#ifdef FQ_NEON
            int32x4_t const iz = vdupq_n_s32(0);
            int     zi = 0;
            for (; zi + 4 <= w_b; zi += 4)
                vst1q_s32(ix + st_b + zi, iz);
            for (; zi < w_b; zi++)
                ix[st_b + zi] = 0;
#else
            memset(ix + st_b, 0, (size_t) w_b * sizeof(int));
#endif
        }
    }
    if (u->start[u->nb] < SAMPLES_PER_GRANULE) {
        int const st_t = u->start[u->nb];
        int const w_t = SAMPLES_PER_GRANULE - st_t;
#ifdef FQ_NEON
        int32x4_t const iz = vdupq_n_s32(0);
        int     zi = 0;
        for (; zi + 4 <= w_t; zi += 4)
            vst1q_s32(ix + st_t + zi, iz);
        for (; zi < w_t; zi++)
            ix[st_t + zi] = 0;
#else
        memset(ix + st_t, 0, (size_t) w_t * sizeof(int));
#endif
    }
    if (c->share || fp->scfsi) {
        int const sh = c->share;
        int const n1 = ((sh & 1) ? 0 : 6) + ((sh & 2) ? 0 : 5);
        int const n2 = ((sh & 4) ? 0 : 5) + ((sh & 8) ? 0 : 5);
        int     s1 = 0, s2 = 0, i;
        /* the shortest lengths that hold the scalefactors that are sent,
           without silently mutating preflag/scalefac behind scfsi's back */
        if (!u->is_short) {
            for (b = 0; b < u->nsf; b++)
                if (!((sh >> (b < 6 ? 0 : b < 11 ? 1 : b < 16 ? 2 : 3)) & 1)) {
                    if (b < 11)
                        s1 = Max(s1, c->sf[b]);
                    else
                        s2 = Max(s2, c->sf[b]);
                }
            gi->quant.scalefac_compress = c->comp;
            gi->quant.part2_length = fq_slen1[c->comp] * n1 + fq_slen2[c->comp] * n2;
            for (i = 0; i < 16; i++)
                if (s1 <= fq_cap1[fq_slen1[i]] && s2 <= fq_cap2[fq_slen2[i]]
                    && fq_slen1[i] * n1 + fq_slen2[i] * n2 < gi->quant.part2_length) {
                    gi->quant.scalefac_compress = i;
                    gi->quant.part2_length = fq_slen1[i] * n1 + fq_slen2[i] * n2;
                }
        }
        else if (scale_bitcount(gfc, gi))
            return LARGE_BITS;
    }
    else if (scale_bitcount(gfc, gi))
        return LARGE_BITS;
    if (will_rdoq && !u->is_short) {
        /* fq_rdoq will run fq_huff_bits_ex immediately; skip redundant count here */
        return gi->quant.part2_length;
    }
    if (cfg->use_best_huffman == 1 && gi->granule.block_type == NORM_TYPE) {
        int const bits = fq_huff_bits(gfc, gi);
#ifdef FQ_CHECK
        fq_huff_final(gfc, gi);
        if (bits != gi->huffman.part2_3_length) {
            fprintf(stderr, "flame: fast count %d, real %d\n", bits, gi->huffman.part2_3_length);
            abort();
        }
#endif
        return bits + gi->quant.part2_length;
    }
    fq_huff_final(gfc, gi);
    return gi->huffman.part2_3_length + gi->quant.part2_length;
}

static inline int
fq_pair_bits(int tbl, int x, int y)
{
    if (tbl == 0)
        return 0;
    if (tbl < 16) {
        int const xlen = (int) ht[tbl].xlen;
        return (int) ht[tbl].hlen[x * xlen + y];
    }
    else {
        int const linbits = (int) ht[tbl].xlen;
        int const xc = x >= 15 ? 15 : x, yc = y >= 15 ? 15 : y;
        return (int) ht[tbl].hlen[xc * 16 + yc] + ((x >= 15) + (y >= 15)) * linbits;
    }
}

static inline int
fq_tbl_max(int tbl)
{
    if (tbl == 0)
        return 0;
    if (tbl < 16)
        return (int) ht[tbl].xlen - 1;
    {
        int const m = 15 + (int) ht[tbl].linmax;
        return m > 8191 ? 8191 : m;
    }
}

/*
 * Post-realize True-Huffman RDOQ (line-level soft-decision quantization):
 * refines individual quantized coefficients ix[i] against exact Huffman pair/
 * quadruple bit costs and exact backward count1->rzero tail trimming. Always
 * gated on exact J. (Pass 4, which clamps values to the ceiling of a region's
 * table class and pulls big values into count1, is run by fq_frame_solve() on
 * the frame it settles on.)
 */
/* Exact convex/concave/piecewise lower-bound prune for single-band effective-noise step.
   Returns 1 iff dD + lpks*dP + lambda*db >= best_dJ is mathematically guaranteed. */
#if defined(__GNUC__) || defined(__clang__)
static inline __attribute__((always_inline)) int
#else
static inline int
#endif
fq_eff_prune_skip(float pl_b, float ph_b, float xm, float n_cur, float inv_n_cur, float en_new, float d_cur,
                  float p_lb, float lambda, int db, float best_dJ)
{
    float const dn_e = en_new - n_cur;
    if (pl_b > 0.0f && pl_b <= 1.0f && ph_b >= 1.0f) {
        if (n_cur <= xm && en_new <= xm) {
            if (dn_e > 0.0f) {
                float const need = best_dJ - lambda * (float) db - p_lb;
                if (need <= 0.0f || 0.998f * d_cur * pl_b * dn_e >= need * (n_cur + (1.0f - pl_b) * dn_e))
                    return 1;
            }
            else if (dn_e < 0.0f && 1.002f * d_cur * dn_e + (lambda * (float) db + p_lb - best_dJ) * n_cur >= 0.0f)
                return 1;
        }
        else if (n_cur >= xm && en_new >= xm) {
            float const lb_dD = (ph_b * d_cur * inv_n_cur) * dn_e * (dn_e > 0.0f ? 0.995f : 1.005f);
            if (lb_dD + p_lb + lambda * (float) db >= best_dJ)
                return 1;
        }
    }
    else if (pl_b > 0.0f && pl_b <= 1.0f && (ph_b <= 0.0f || (ph_b >= pl_b && ph_b <= 1.0f))) {
        if (dn_e > 0.0f) {
            float const need = best_dJ - lambda * (float) db - p_lb;
            float const pe = (ph_b > 0.0f && n_cur > xm) ? ph_b : pl_b;
            if (need <= 0.0f || 0.998f * d_cur * pe * dn_e >= need * (n_cur + (1.0f - pe) * dn_e))
                return 1;
        }
        else if (dn_e < 0.0f && 1.002f * d_cur * dn_e + (lambda * (float) db + p_lb - best_dJ) * n_cur >= 0.0f)
            return 1;
    }
    else if (pl_b >= 1.0f && (ph_b <= 0.0f || ph_b >= pl_b)) {
        float const pe_cv = (ph_b > 0.0f && n_cur > xm) ? ph_b : pl_b;
        float const lb_dD = (pe_cv * d_cur * inv_n_cur) * dn_e * (dn_e > 0.0f ? 0.995f : 1.005f);
        if (lb_dD + p_lb + lambda * (float) db >= best_dJ)
            return 1;
    }
    return 0;
}

static int
fq_rdoq_ex(const lame_internal_flags * gfc, const flame_params_t * fp, gr_info * gi, const fq_unit * u,
           const fq_choice * c, const FLOAT * xrpow, float lambda, float ks, float *D_out,
           fq_hcache * hc_out, fq_hlayout * lo_out, fq_band_cache * bc_out, int *hc_ok_out,
           int hc_in_valid, int orig_huff_in, float *orig_D_out, float *dpen_out)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    int    *const ix = gi->quant.l3_enc;
    const FLOAT *const xr = gi->granule.xr;
    int     orig_ix[SAMPLES_PER_GRANULE];
    int     b_of[SAMPLES_PER_GRANULE];
    float   ax_arr[SAMPLES_PER_GRANULE];
    float   step[SFBMAX], istep[SFBMAX], noise[SFBMAX], eq[SFBMAX], dist[SFBMAX], pen[SFBMAX];
    float   eff_n[SFBMAX], eff_inv_n[SFBMAX], raw_dist[SFBMAX], raw_slope[SFBMAX];
    unsigned char has_pen[SFBMAX], raw_ok[SFBMAX], eff_dist_ok[SFBMAX];
    float const lam_pen = (u->hcap_u > 0.0f && lambda > u->hcap_u) ? u->hcap_u : lambda;
    float const lpks = lam_pen * ks;
    float const p_base = u->p_lo_u, p_hi_u = u->p_hi_u, hole_p = fp->hole_p;
    float const h_scale = u->hole_scale, h_floor = u->hole_floor;
    int const cv_u = (p_base >= 1.0f && (p_hi_u <= 0.0f || p_hi_u >= p_base));
    int const cc_u = (p_base > 0.0f && p_base <= 1.0f && (p_hi_u <= 0.0f || (p_hi_u >= p_base && p_hi_u <= 1.0f)));
    int const pw_u = (!cv_u && !cc_u && p_base > 0.0f && p_base <= 1.0f && p_hi_u >= 1.0f);
    float   tot_D = 0, tot_pen = 0, orig_D, orig_J;
    int     b, i, orig_huff, bigv, c1_end, orig_c1_end, r0_end, r1_end;
    int     have_final_huff = 0, cached_final_huff = 0, any_chg = 0, have_hc = 0;
    unsigned int dirty_b = 0;
    fq_hcache hc_local;
    fq_hcache *const hc_p = hc_out ? hc_out : &hc_local;
    fq_hlayout orig_lo;
    const int *const sfb_l = gfc->scalefac_band.l;
    int const mult = 2 << c->scale;

    if (hc_ok_out)
        *hc_ok_out = 0;
    if (bc_out)
        bc_out->valid_mask = 0;
    if (orig_D_out)
        *orig_D_out = c->D;
    if (dpen_out)
        *dpen_out = 0.0f;

    if (u->is_short && !fp->short_rdoq) {
        /* Keep fast and safe on long/start/stop blocks (~97% of frames) */
        *D_out = c->D;
        return gi->huffman.part2_3_length + gi->quant.part2_length;
    }
    if (gi->granule.max_nonzero_coeff <= 0 || c->estbits <= (u->is_short ? (u->is_mixed ? fq_scale_mixed[c->comp] : fq_scale_short[c->comp]) : fq_scale_long[c->comp])) {
        /* All bands zeroed: nothing for RDOQ to modify */
        *D_out = c->D;
        return gi->quant.part2_length;
    }

    /* Get exact current Huffman regions and tables FIRST via cached prefix-sum layout,
       so band setup only touches bands < c1_end and end-of-RDOQ only updates dirty bands! */
    {
        if (cfg->use_best_huffman == 1 && gi->granule.block_type == NORM_TYPE) {
            if (hc_in_valid && hc_out && lo_out) {
                orig_lo = *lo_out;
                orig_huff = orig_huff_in;
            }
            else {
                fq_hcache_init(hc_p, ix, sfb_l);
                orig_huff = fq_huff_bits_cached(gfc, gi, hc_p, &orig_lo);
            }
            have_hc = 1;
            bigv = orig_lo.bigv;
            c1_end = orig_lo.c1_end;
            r0_end = orig_lo.r0_end;
            r1_end = orig_lo.r1_end;
            gi->huffman.table_select[0] = orig_lo.tbl[0];
            gi->huffman.table_select[1] = orig_lo.tbl[1];
            gi->huffman.table_select[2] = orig_lo.tbl[2];
            gi->huffman.count1table_select = orig_lo.c1tbl;
        }
        else {
            fq_huff_final(gfc, gi);
            orig_huff = gi->huffman.part2_3_length;
            bigv = gi->huffman.big_values;
            c1_end = gi->huffman.count1;
            r0_end = u->is_short ? (3 * gfc->scalefac_band.s[3]) : gfc->scalefac_band.l[8];
            r1_end = SAMPLES_PER_GRANULE;
        }
    }
    if (bigv > SAMPLES_PER_GRANULE)
        bigv = SAMPLES_PER_GRANULE;
    if (c1_end > SAMPLES_PER_GRANULE)
        c1_end = SAMPLES_PER_GRANULE;
    if (c1_end <= 0) {
        if (have_hc && hc_ok_out) {
            *hc_ok_out = 1;
            if (lo_out)
                *lo_out = orig_lo;
        }
        *D_out = c->D;
        return orig_huff + gi->quant.part2_length;
    }

    for (i = 0; i < c1_end; i++)
        b_of[i] = -1;
    for (b = 0; b < u->nb; b++) {
        int const st_b = u->start[b], en_b_idx = u->start[b + 1];
        int     s;
        has_pen[b] = (u->kappa_u > 0.0f && u->n_eff[b] > 0 && u->en[b] > u->xmin[b]) ? 1 : 0;
        if (st_b >= c1_end) {
            /* Entirely in rzero tail: never modified by Passes 1-3,
               but Pass 5 reads dist[b] and pen[b] when rescuing zeroed HF bands! */
            if (c->k[b] == 0) {
                noise[b] = u->en[b];
                eq[b] = 0.0f;
                eff_n[b] = u->en[b];
            eff_inv_n[b] = u->inv_en[b];
                dist[b] = u->dz[b];
                raw_ok[b] = 0;
                eff_dist_ok[b] = 1;
                pen[b] = has_pen[b] ? u->pz[b] : 0.0f;
                istep[b] = 0.0f; /* read by Pass 2's per-band threshold setup */
                tot_D += dist[b];
                tot_pen += pen[b];
                continue;
            }
        }
        s = c->g;
        if (u->is_short && b >= u->nl)
            s -= 8 * c->sbg[(b - u->nl) % 3];
        if (b < u->nsf)
            s -= mult * (c->sf[b] + ((!u->is_short && c->pre) ? pretab[b] : 0));
        if (s < -FQ_SOFF)
            s = -FQ_SOFF;
        if (s >= 300)
            s = 299;
        step[b] = fq_step[s + FQ_SOFF];
        istep[b] = fq_istep[s + FQ_SOFF];
        if (st_b < c1_end) {
            int const ie = Min(en_b_idx, c1_end);
            for (i = st_b; i < ie; i++)
                b_of[i] = b;
        }
        if (c->k[b] == 0) {
            int const ie = Min(en_b_idx, c1_end);
            i = st_b;
#ifdef FQ_NEON
            for (; i + 4 <= ie; i += 4)
                vst1q_f32(ax_arr + i, vabsq_f32(vld1q_f32(xr + i)));
#endif
            for (; i < ie; i++)
                ax_arr[i] = fabsf(xr[i]);
            noise[b] = u->en[b];
            eq[b] = 0.0f;
            eff_n[b] = u->en[b];
            eff_inv_n[b] = u->inv_en[b];
            dist[b] = u->dz[b];
            raw_ok[b] = 0;
            eff_dist_ok[b] = 1;
            pen[b] = has_pen[b] ? u->pz[b] : 0.0f;
            tot_D += dist[b];
            tot_pen += pen[b];
            continue;
        }
        {
            int const nb_w = en_b_idx - st_b;
            int const mx_b = (have_hc && b < SBMAX_l) ? hc_p->bm[b] : 99;
            i = st_b;
#ifdef FQ_NEON
            for (; i + 4 <= en_b_idx; i += 4)
                vst1q_f32(ax_arr + i, vabsq_f32(vld1q_f32(xr + i)));
#endif
            for (; i < en_b_idx; i++)
                ax_arr[i] = fabsf(xr[i]);
            noise[b] = fq_noise_band_ax_mx(ax_arr + st_b, ix + st_b, nb_w, s, mx_b, &eq[b]);
        }
        eff_n[b] = fq_eff_noise_m(gfc, noise[b], eq[b], u->en[b], u->sqrt_en[b], u->env_beta[b]);
        eff_inv_n[b] = (eff_n[b] > 0.0f) ? (1.0f / eff_n[b]) : 0.0f;
        dist[b] = fq_dist_fast(u->p_lo_b[b], u->p_hi_b[b], u->wxa[b], eff_n[b], u->inv_xmin[b]);
        raw_ok[b] = (u->env_beta[b] == 0.0f && u->p_lo_b[b] == p_base && u->p_hi_b[b] == p_hi_u) ? 1 : 0;
        raw_dist[b] = dist[b];
        if (raw_ok[b] && noise[b] > 0.0f) {
            float const pe_s = (p_hi_u > 0.0f && noise[b] > u->xmin[b]) ? p_hi_u : p_base;
            raw_slope[b] = pe_s * raw_dist[b] / noise[b];
        }
        else
            raw_slope[b] = 0.0f;
        eff_dist_ok[b] = 1;
        pen[b] = has_pen[b] ? fq_hole_pen_fast(u->kn[b], hole_p, h_scale, h_floor, eq[b], u->en[b], u->inv_en[b]) : 0.0f;
        tot_D += dist[b];
        tot_pen += pen[b];
    }
    orig_D = tot_D;
    float const orig_pen = tot_pen;
    if (orig_D_out)
        *orig_D_out = orig_D;
    orig_J = tot_D + lambda * (float) orig_huff + lpks * tot_pen;
    orig_c1_end = c1_end;
    memcpy(orig_ix, ix, (size_t) (u->u_air_on ? SAMPLES_PER_GRANULE : orig_c1_end) * sizeof(int));

    /* Pass 1: within-region pair RDOQ (split by region so table/hlen/xlen/qmax are hoisted) */
    {
        int     r_bounds[4], reg;
        r_bounds[0] = 0;
        r_bounds[1] = Min(r0_end, bigv);
        r_bounds[2] = Min(r1_end, bigv);
        r_bounds[3] = bigv;
        for (reg = 0; reg < 3; reg++) {
            int const rs = r_bounds[reg], re = r_bounds[reg + 1];
            int const tbl = gi->huffman.table_select[reg];
            int const qmax = fq_tbl_max(tbl);
            const uint8_t *hlen;
            int     xlen, is_esc;
            if (rs >= re || tbl == 0 || tbl >= 32 || !ht[tbl].hlen || ht[tbl].xlen == 0)
                continue;
            hlen = ht[tbl].hlen;
            xlen = (int) ht[tbl].xlen;
            is_esc = (tbl >= 16);
            for (i = rs; i < re; i += 2) {
                int     lane, cur_b = -1;
                if (ix[i] == 0 && ix[i + 1] == 0) {
                    int const b0 = b_of[i], b1 = b_of[i + 1];
                    float const th0 = (b0 >= 0 && pen[b0] > 0.0f) ? 0.25f : 0.5945f;
                    float const th1 = (b1 >= 0 && pen[b1] > 0.0f) ? 0.25f : 0.5945f;
                    if ((b0 < 0 || xrpow[i] * istep[b0] < th0) && (b1 < 0 || xrpow[i + 1] * istep[b1] < th1))
                        continue;
                }
                for (lane = 0; lane < 2; lane++) {
                    int const idx = i + lane;
                    int const bb = b_of[idx];
                    int     q0, best_q;
                    float   best_dJ = -1e-7f;
                    float   best_noise = 0, best_eq = 0, best_dist = 0, best_pen = 0;
                    if (bb < 0)
                        continue;
                    q0 = ix[idx];
                    if (q0 == 0 && (q0 >= qmax || xrpow[idx] * istep[bb] < (pen[bb] > 0.0f ? 0.25f : 0.5945f)))
                        continue;
                    if (cur_b < 0) {
                        int const ix0_v = ix[i], ix1_v = ix[i + 1];
                        if (!is_esc)
                            cur_b = (int) hlen[ix0_v * xlen + ix1_v];
                        else {
                            int const xc = ix0_v >= 15 ? 15 : ix0_v, yc = ix1_v >= 15 ? 15 : ix1_v;
                            cur_b = (int) hlen[xc * 16 + yc] + ((ix0_v >= 15) + (ix1_v >= 15)) * xlen;
                        }
                    }
                    best_q = q0;
                    {
                        int     cands[2], nc = 0, ci;
                        float const ax = ax_arr[idx];
                        float const qold_v = pow43[q0] * step[bb];
                        float const old_err2 = (ax - qold_v) * (ax - qold_v);
                        float const old_q2 = qold_v * qold_v;
                        float const en_b = u->en[bb];
                        if (q0 > 0)
                            cands[nc++] = q0 - 1;
                        if (q0 < qmax && (q0 > 0 || xrpow[idx] * istep[bb] >= 0.25f))
                            cands[nc++] = q0 + 1;
                        for (ci = 0; ci < nc; ci++) {
                            int const qn = cands[ci];
                            int const nx = (lane == 0) ? qn : ix[i];
                            int const ny = (lane == 1) ? qn : ix[i + 1];
                            int     nb_v, db;
                            float   qnew_v, dnoise, deq, nn, ne, nd, np, dJ;
                            if (!is_esc)
                                nb_v = (int) hlen[nx * xlen + ny];
                            else {
                                int const xc = nx >= 15 ? 15 : nx, yc = ny >= 15 ? 15 : ny;
                                nb_v = (int) hlen[xc * 16 + yc] + ((nx >= 15) + (ny >= 15)) * xlen;
                            }
                            db = nb_v - cur_b;
                            /* On normal rounding (v<2), q0 is MSE-optimal so q0+1 (when pen==0) and q0-1
                               (for v<=2, since deadzone only rounds down and deq<0 cannot reduce pen) both
                               guarantee dnoise >= 0 -> skip before pow43[qn] when db >= 0! */
                            if (db >= 0 && ((qn > q0 && c->v[bb] < 2 && pen[bb] == 0.0f)
                                            || (qn < q0 && c->v[bb] <= 2))) {
                                if (u->env_beta[bb] == 0.0f && u->p_lo_b[bb] == p_base && u->p_hi_b[bb] == p_hi_u)
                                    continue;
                                if (!raw_ok[bb]) {
                                    raw_dist[bb] = fq_dist_fast(p_base, p_hi_u, u->wxa[bb], noise[bb], u->inv_xmin[bb]);
                                    raw_ok[bb] = 1;
                                    if (noise[bb] > 0.0f) {
                                        float const pe_s = (p_hi_u > 0.0f && noise[bb] > u->xmin[bb]) ? p_hi_u : p_base;
                                        raw_slope[bb] = pe_s * raw_dist[bb] / noise[bb];
                                    }
                                    else
                                        raw_slope[bb] = 0.0f;
                                }
                                if ((raw_dist[bb] - dist[bb]) + lambda * (float) db >= best_dJ)
                                    continue;
                            }
                            qnew_v = pow43[qn] * step[bb];
                            dnoise = (ax - qnew_v) * (ax - qnew_v) - old_err2;
                            deq = qnew_v * qnew_v - old_q2;
                            if (db >= 0 && dnoise >= 0.0f && (pen[bb] == 0.0f || deq <= 0.0f)) {
                                if (u->env_beta[bb] == 0.0f && u->p_lo_b[bb] == p_base && u->p_hi_b[bb] == p_hi_u)
                                    continue;
                                if (!raw_ok[bb]) {
                                    raw_dist[bb] = fq_dist_fast(p_base, p_hi_u, u->wxa[bb], noise[bb], u->inv_xmin[bb]);
                                    raw_ok[bb] = 1;
                                    if (noise[bb] > 0.0f) {
                                        float const pe_s = (p_hi_u > 0.0f && noise[bb] > u->xmin[bb]) ? p_hi_u : p_base;
                                        raw_slope[bb] = pe_s * raw_dist[bb] / noise[bb];
                                    }
                                    else
                                        raw_slope[bb] = 0.0f;
                                }
                                if ((raw_dist[bb] - dist[bb]) + lambda * (float) db >= best_dJ)
                                    continue;
                            }
                            /* Exact global convex/concave lower-bound prune (zero divides in inner loop!) */
                            {
                                int const no_pen_gain = (deq <= 0.0f || pen[bb] == 0.0f || eq[bb] + deq <= en_b * h_floor);
                                float const pen_lb = no_pen_gain ? 0.0f : (-lpks * pen[bb]);
                                if (noise[bb] > 0.0f) {
                                    float   rd_cur, adj_best;
                                    if (!raw_ok[bb]) {
                                        if (u->env_beta[bb] == 0.0f && u->p_lo_b[bb] == p_base && u->p_hi_b[bb] == p_hi_u)
                                            raw_dist[bb] = dist[bb];
                                        else
                                            raw_dist[bb] = fq_dist_fast(p_base, p_hi_u, u->wxa[bb], noise[bb], u->inv_xmin[bb]);
                                        raw_ok[bb] = 1;
                                        {
                                            float const pe_s = (p_hi_u > 0.0f && noise[bb] > u->xmin[bb]) ? p_hi_u : p_base;
                                            raw_slope[bb] = pe_s * raw_dist[bb] / noise[bb];
                                        }
                                    }
                                    rd_cur = raw_dist[bb];
                                    adj_best = best_dJ - (rd_cur - dist[bb]);
                                    if (cc_u) {
                                        if (dnoise > 0.0f) {
                                            float const need = adj_best - lambda * (float) db - pen_lb;
                                            if (need <= 0.0f)
                                                continue;
                                            {
                                                float const pe = (p_hi_u > 0.0f && noise[bb] > u->xmin[bb]) ? p_hi_u : p_base;
                                                if (0.998f * rd_cur * pe * dnoise >= need * (noise[bb] + (1.0f - pe) * dnoise))
                                                    continue;
                                            }
                                        }
                                        else if (dnoise < 0.0f) {
                                            if (1.002f * rd_cur * dnoise + (lambda * (float) db + pen_lb - adj_best) * noise[bb] >= 0.0f)
                                                continue;
                                        }
                                    }
                                    else if (cv_u) {
                                        float const lb_dD = raw_slope[bb] * dnoise * (dnoise > 0.0f ? 0.995f : 1.005f);
                                        if (lb_dD + pen_lb + lambda * (float) db >= adj_best)
                                            continue;
                                    }
                                    else if (pw_u) {
                                        float const n_cur = noise[bb], n_new = n_cur + dnoise, xm = u->xmin[bb];
                                        if (n_cur <= xm && n_new <= xm) {
                                            if (dnoise > 0.0f) {
                                                float const need = adj_best - lambda * (float) db - pen_lb;
                                                if (need <= 0.0f)
                                                    continue;
                                                if (0.998f * rd_cur * p_base * dnoise >= need * (n_cur + (1.0f - p_base) * dnoise))
                                                    continue;
                                            }
                                            else if (dnoise < 0.0f) {
                                                if (1.002f * rd_cur * dnoise + (lambda * (float) db + pen_lb - adj_best) * n_cur >= 0.0f)
                                                    continue;
                                            }
                                        }
                                        else if (n_cur >= xm && n_new >= xm) {
                                            float const lb_dD = raw_slope[bb] * dnoise * (dnoise > 0.0f ? 0.995f : 1.005f);
                                            if (lb_dD + pen_lb + lambda * (float) db >= adj_best)
                                                continue;
                                        }
                                    }
                                }
                            }
                            nn = Max(0.0f, noise[bb] + dnoise);
                            ne = Max(0.0f, eq[bb] + deq);
                            nd = fq_dist_fast(p_base, p_hi_u, u->wxa[bb], nn, u->inv_xmin[bb]);
                            np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], hole_p, h_scale, h_floor, ne, en_b, u->inv_en[bb]) : 0.0f;
                            dJ = (nd - dist[bb]) + lpks * (np - pen[bb]) + lambda * (float) db;
                            if (dJ < best_dJ) {
                                best_dJ = dJ;
                                best_q = qn;
                                best_noise = nn;
                                best_eq = ne;
                                best_dist = nd;
                                best_pen = np;
                            }
                        }
                    }
                    if (best_q != q0) {
                        ix[idx] = best_q;
                        cur_b = -1; /* invalidate hoisted cur_b for lane 1 */
                        any_chg = 1;
                        if (bb < SBMAX_l) dirty_b |= (1u << bb);
                        tot_D += best_dist - dist[bb];
                        tot_pen += best_pen - pen[bb];
                        noise[bb] = best_noise;
                        eq[bb] = best_eq;
                        dist[bb] = best_dist;
                        raw_dist[bb] = best_dist;
                        raw_ok[bb] = 1;
                        if (best_noise > 0.0f) {
                            float const pe_s = (p_hi_u > 0.0f && best_noise > u->xmin[bb]) ? p_hi_u : p_base;
                            raw_slope[bb] = pe_s * best_dist / best_noise;
                        }
                        else
                            raw_slope[bb] = 0.0f;
                        if (u->env_beta[bb] == 0.0f && u->p_lo_b[bb] == p_base && u->p_hi_b[bb] == p_hi_u) {
                            eff_n[bb] = best_noise;
                            eff_inv_n[bb] = (best_noise > 0.0f) ? (1.0f / best_noise) : 0.0f;
                        }
                        else
                            eff_dist_ok[bb] = 0;
                        pen[bb] = best_pen;
                    }
                }
                /* Joint 2D pair RDOQ (catches (1,1)->(0,0), (2,1)->(1,1), (2,2)->(1,1), etc.) */
                    /* Joint 2D pair perturbation omitted (redundant with single-line RDOQ passes). */
            }
        }
    }

    /* Pass 2: within-count1 quadruple RDOQ */
    {
        const uint8_t *const tc1 = gi->huffman.count1table_select ? t33l : t32l;
        float   th_p2[SFBMAX];
        unsigned char p2_skip_z[SFBMAX];
        for (b = 0; b < u->nb; b++) {
            float const thr_f = (pen[b] > 0.0f) ? 0.25f : 0.5945f;
            th_p2[b] = (istep[b] > 0.0f) ? (thr_f / istep[b]) : FQ_BIG;
            p2_skip_z[b] = (c->v[b] < 2 && pen[b] == 0.0f && u->env_beta[b] == 0.0f) ? 1 : 0;
        }
        for (i = bigv; i + 3 < c1_end; i += 4) {
            int     lane;
            int     p_old = ((ix[i] * 2 + ix[i + 1]) * 2 + ix[i + 2]) * 2 + ix[i + 3];
            if (p_old == 0) {
                int const b0 = b_of[i];
                if (b0 >= 0 && b0 == b_of[i + 3]) {
                    /* Both t32l and t33l strictly increase bits on any 0->1 flip; on normal bands
                       without penalty/envelope, 0->1 also increases noise so it can never win. */
                    if (p2_skip_z[b0])
                        continue;
#if defined(FQ_NEON) && defined(FQ_A64)
                    if (vmaxvq_f32(vld1q_f32(xrpow + i)) < th_p2[b0])
                        continue;
#else
                    if (xrpow[i] < th_p2[b0] && xrpow[i + 1] < th_p2[b0]
                        && xrpow[i + 2] < th_p2[b0] && xrpow[i + 3] < th_p2[b0])
                        continue;
#endif
                }
            }
            for (lane = 0; lane < 4; lane++) {
                int const idx = i + lane;
                int const bb = b_of[idx];
                int     q0, qn, p_new, db;
                float   ax, st_v, dnoise, deq, nn, ne, en_new, nd, np, dJ;
                if (bb < 0)
                    continue;
                q0 = ix[idx];
                qn = q0 ^ 1;
                if (qn == 1) {
                    if (p2_skip_z[bb] || xrpow[idx] < th_p2[bb])
                        continue;
                }
                p_new = p_old ^ (1 << (3 - lane));
                db = (int) tc1[p_new] - (int) tc1[p_old];
                ax = ax_arr[idx];
                st_v = step[bb];
                if (q0 == 1) {
                    dnoise = st_v * (2.0f * ax - st_v);
                    deq = -(st_v * st_v);
                }
                else {
                    dnoise = st_v * (st_v - 2.0f * ax);
                    deq = st_v * st_v;
                }
                if (db >= 0 && dnoise >= 0.0f && u->env_beta[bb] == 0.0f && (pen[bb] == 0.0f || deq <= 0.0f))
                    continue;
                nn = Max(0.0f, noise[bb] + dnoise);
                ne = Max(0.0f, eq[bb] + deq);
                en_new = fq_eff_noise_m(gfc, nn, ne, u->en[bb], u->sqrt_en[bb], u->env_beta[bb]);
                if (eff_dist_ok[bb] && eff_n[bb] > 0.0f) {
                    if (db >= 0 && en_new >= eff_n[bb] && (pen[bb] == 0.0f || deq <= 0.0f))
                        continue;
                    {
                        int const no_pg = (deq <= 0.0f || pen[bb] == 0.0f || ne <= u->en[bb] * h_floor);
                        float const p_lb = no_pg ? 0.0f : (-lpks * pen[bb]);
                        if (fq_eff_prune_skip(u->p_lo_b[bb], u->p_hi_b[bb], u->xmin[bb],
                                              eff_n[bb], eff_inv_n[bb], en_new, dist[bb], p_lb, lambda, db, -1e-7f))
                            continue;
                    }
                }
                nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], en_new, u->inv_xmin[bb]);
                np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], hole_p, h_scale, h_floor, ne, u->en[bb], u->inv_en[bb]) : 0.0f;
                dJ = (nd - dist[bb]) + lpks * (np - pen[bb]) + lambda * (float) db;
                if (dJ < -1e-7f) {
                    ix[idx] = qn;
                    p_old = p_new;
                    any_chg = 1;
                    if (bb < SBMAX_l) dirty_b |= (1u << bb);
                    tot_D += nd - dist[bb];
                    tot_pen += np - pen[bb];
                    noise[bb] = nn;
                    eq[bb] = ne;
                    eff_n[bb] = en_new;
                    eff_inv_n[bb] = (en_new > 0.0f) ? (1.0f / en_new) : 0.0f;
                    eff_dist_ok[bb] = 1;
                    dist[bb] = nd;
                    pen[bb] = np;
                    if (np == 0.0f && pen[bb] == 0.0f) {
                        th_p2[bb] = (istep[bb] > 0.0f) ? (0.5945f / istep[bb]) : FQ_BIG;
                        p2_skip_z[bb] = (c->v[bb] < 2 && u->env_beta[bb] == 0.0f) ? 1 : 0;
                    }
                    else if (np > 0.0f) {
                        th_p2[bb] = (istep[bb] > 0.0f) ? (0.25f / istep[bb]) : FQ_BIG;
                        p2_skip_z[bb] = 0;
                    }
                }
            }
            /* Exact joint subset drop across active lanes of the count1 4-tuple (only when >= 2 lanes nonzero) */
            if (p_old & (p_old - 1)) {
                int     nz_l[4], nz_b[4], nz_n = 0;
                float   nz_dn[4], nz_de[4];
                int     same_b = 1;
                for (lane = 0; lane < 4; lane++) {
                    int const idx = i + lane;
                    int const bb = b_of[idx];
                    if (bb >= 0 && ix[idx] == 1) {
                        float const ax = ax_arr[idx], qv = step[bb];
                        nz_l[nz_n] = lane;
                        nz_b[nz_n] = bb;
                        nz_dn[nz_n] = qv * (2.0f * ax - qv);
                        nz_de[nz_n] = -(qv * qv);
                        if (nz_n > 0 && bb != nz_b[0]) same_b = 0;
                        nz_n++;
                    }
                }
                if (nz_n >= 2) {
                    int const b_old = (int) tc1[p_old];
                    int     sub, best_sub = -1;
                    float   best_dJ = -1e-7f;
                    int const nsub = (1 << nz_n) - 1;
                    for (sub = 0; sub < nsub; sub++) {
                        int const pc = (sub & 1) + ((sub >> 1) & 1) + ((sub >> 2) & 1) + ((sub >> 3) & 1);
                        if (pc == nz_n - 1)
                            continue; /* single-lane drops already tested above */
                        if (same_b) {
                            int     p_new = p_old, k_l, db;
                            int const bb = nz_b[0];
                            float   dn_s = 0.0f, de_s = 0.0f, nn, ne, en_new, nd, np, dJ_s;
                            for (k_l = 0; k_l < nz_n; k_l++) {
                                if (!((sub >> k_l) & 1)) {
                                    p_new ^= (1 << (3 - nz_l[k_l]));
                                    dn_s += nz_dn[k_l];
                                    de_s += nz_de[k_l];
                                }
                            }
                            db = (int) tc1[p_new] - b_old;
                            nn = Max(0.0f, noise[bb] + dn_s);
                            ne = Max(0.0f, eq[bb] + de_s);
                            en_new = fq_eff_noise_m(gfc, nn, ne, u->en[bb], u->sqrt_en[bb], u->env_beta[bb]);
                            /* de_s < 0 so hole penalty can only increase (p_lb = 0.0f) */
                            if (eff_dist_ok[bb] && eff_n[bb] > 0.0f
                                && fq_eff_prune_skip(u->p_lo_b[bb], u->p_hi_b[bb], u->xmin[bb],
                                                     eff_n[bb], eff_inv_n[bb], en_new, dist[bb], 0.0f, lambda, db, best_dJ))
                                continue;
                            nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], en_new, u->inv_xmin[bb]);
                            np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], hole_p, h_scale, h_floor, ne, u->en[bb], u->inv_en[bb]) : 0.0f;
                            dJ_s = (nd - dist[bb]) + lpks * (np - pen[bb]) + lambda * (float) db;
                            if (dJ_s < best_dJ) {
                                best_dJ = dJ_s;
                                best_sub = sub;
                            }
                        }
                        else {
                            int     p_new = p_old, k_l, nb_chg = 0, b_chg[4];
                            float   dn_b[4] = { 0, 0, 0, 0 }, de_b[4] = { 0, 0, 0, 0 };
                            float   dD_s = 0.0f, dP_s = 0.0f, dJ_s;
                            int     db;
                            for (k_l = 0; k_l < nz_n; k_l++) {
                                if (!((sub >> k_l) & 1)) {
                                    int const bb = nz_b[k_l];
                                    int     bi, found = -1;
                                    p_new ^= (1 << (3 - nz_l[k_l]));
                                    for (bi = 0; bi < nb_chg; bi++)
                                        if (b_chg[bi] == bb) { found = bi; break; }
                                    if (found < 0) { found = nb_chg++; b_chg[found] = bb; }
                                    dn_b[found] += nz_dn[k_l];
                                    de_b[found] += nz_de[k_l];
                                }
                            }
                            db = (int) tc1[p_new] - b_old;
                            for (k_l = 0; k_l < nb_chg; k_l++) {
                                int const bb = b_chg[k_l];
                                float const nn = Max(0.0f, noise[bb] + dn_b[k_l]);
                                float const ne = Max(0.0f, eq[bb] + de_b[k_l]);
                                float const nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], fq_eff_noise_m(gfc, nn, ne, u->en[bb], u->sqrt_en[bb], u->env_beta[bb]), u->inv_xmin[bb]);
                                float const np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], hole_p, h_scale, h_floor, ne, u->en[bb], u->inv_en[bb]) : 0.0f;
                                dD_s += nd - dist[bb];
                                dP_s += np - pen[bb];
                            }
                            dJ_s = dD_s + lpks * dP_s + lambda * (float) db;
                            if (dJ_s < best_dJ) {
                                best_dJ = dJ_s;
                                best_sub = sub;
                            }
                        }
                    }
                    if (best_sub >= 0) {
                        int     k_l, nb_chg = 0, b_chg[4];
                        for (k_l = 0; k_l < nz_n; k_l++) {
                            if (!((best_sub >> k_l) & 1)) {
                                int const ln = nz_l[k_l], idx = i + ln, bb = nz_b[k_l];
                                int     bi, found = 0;
                                ix[idx] = 0;
                                any_chg = 1;
                                if (bb < SBMAX_l) dirty_b |= (1u << bb);
                                noise[bb] = Max(0.0f, noise[bb] + nz_dn[k_l]);
                                eq[bb] = Max(0.0f, eq[bb] + nz_de[k_l]);
                                for (bi = 0; bi < nb_chg; bi++)
                                    if (b_chg[bi] == bb) { found = 1; break; }
                                if (!found) b_chg[nb_chg++] = bb;
                            }
                        }
                        for (k_l = 0; k_l < nb_chg; k_l++) {
                            int const bb = b_chg[k_l];
                            float const en_b2 = fq_eff_noise_m(gfc, noise[bb], eq[bb], u->en[bb], u->sqrt_en[bb], u->env_beta[bb]);
                            float const nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], en_b2, u->inv_xmin[bb]);
                            float const np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], hole_p, h_scale, h_floor, eq[bb], u->en[bb], u->inv_en[bb]) : 0.0f;
                            tot_D += nd - dist[bb];
                            tot_pen += np - pen[bb];
                            eff_n[bb] = en_b2;
                    eff_inv_n[bb] = (en_b2 > 0.0f) ? (1.0f / en_b2) : 0.0f;
                            eff_dist_ok[bb] = 1;
                            dist[bb] = nd;
                            pen[bb] = np;
                            if (np == 0.0f) {
                                th_p2[bb] = (istep[bb] > 0.0f) ? (0.5945f / istep[bb]) : FQ_BIG;
                                p2_skip_z[bb] = (c->v[bb] < 2 && u->env_beta[bb] == 0.0f) ? 1 : 0;
                            }
                            else {
                                th_p2[bb] = (istep[bb] > 0.0f) ? (0.25f / istep[bb]) : FQ_BIG;
                                p2_skip_z[bb] = 0;
                            }
                        }
                    }
                }
            }
        }
    }

    /* Pass 2b (c1_fill): exact RDOQ 0->1 quad-completion inside active HF count1 quads */
    if (fp->c1_fill && c1_end > bigv) {
        const uint8_t *const tc1 = gi->huffman.count1table_select ? t33l : t32l;
        for (i = bigv; i + 3 < c1_end; i += 4) {
            int const p_old = ((ix[i] * 2 + ix[i + 1]) * 2 + ix[i + 2]) * 2 + ix[i + 3];
            int const b_old = (int) tc1[p_old];
            int     z_l[4], z_b[4], z_n = 0, lane, sub, best_sub = -1, same_b = 1;
            float   z_dn[4], z_de[4];
            float   best_dJ = -1e-7f;
            if (p_old == 0 || p_old == 15)
                continue;
            for (lane = 0; lane < 4; lane++) {
                int const idx = i + lane;
                int const bb = b_of[idx];
                if (ix[idx] == 0 && bb >= 15 && u->env_beta[bb] > 0.01f && eq[bb] < u->en[bb] * 0.98f) {
                    float const ax = ax_arr[idx], qv = step[bb];
                    z_l[z_n] = lane;
                    z_b[z_n] = bb;
                    z_dn[z_n] = qv * (qv - 2.0f * ax);
                    z_de[z_n] = qv * qv;
                    if (z_n > 0 && bb != z_b[0]) same_b = 0;
                    z_n++;
                }
            }
            if (z_n == 0)
                continue;
            for (sub = 1; sub < (1 << z_n); sub++) {
                if (same_b) {
                    int     p_new = p_old, k_l, db;
                    int const bb = z_b[0];
                    float   dn_s = 0.0f, de_s = 0.0f, nn, ne, en_new, nd, np, dJ_s;
                    for (k_l = 0; k_l < z_n; k_l++) {
                        if ((sub >> k_l) & 1) {
                            p_new |= (1 << (3 - z_l[k_l]));
                            dn_s += z_dn[k_l];
                            de_s += z_de[k_l];
                        }
                    }
                    db = (int) tc1[p_new] - b_old;
                    nn = Max(0.0f, noise[bb] + dn_s);
                    ne = Max(0.0f, eq[bb] + de_s);
                    en_new = fq_eff_noise_m(gfc, nn, ne, u->en[bb], u->sqrt_en[bb], u->env_beta[bb]);
                    if (eff_dist_ok[bb] && eff_n[bb] > 0.0f) {
                        int const no_pg = (pen[bb] == 0.0f || ne <= u->en[bb] * h_floor);
                        float const p_lb = no_pg ? 0.0f : (-lpks * pen[bb]);
                        if (fq_eff_prune_skip(u->p_lo_b[bb], u->p_hi_b[bb], u->xmin[bb],
                                              eff_n[bb], eff_inv_n[bb], en_new, dist[bb], p_lb, lambda, db, best_dJ))
                            continue;
                    }
                    nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], en_new, u->inv_xmin[bb]);
                    np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], hole_p, h_scale, h_floor, ne, u->en[bb], u->inv_en[bb]) : 0.0f;
                    dJ_s = (nd - dist[bb]) + lpks * (np - pen[bb]) + lambda * (float) db;
                    if (dJ_s < best_dJ) {
                        best_dJ = dJ_s;
                        best_sub = sub;
                    }
                }
                else {
                    int     p_new = p_old, k_l, nb_chg = 0, b_chg[4];
                    float   dn_b[4] = { 0, 0, 0, 0 }, de_b[4] = { 0, 0, 0, 0 };
                    float   dD_s = 0.0f, dP_s = 0.0f, dJ_s;
                    int     db;
                    for (k_l = 0; k_l < z_n; k_l++) {
                        if ((sub >> k_l) & 1) {
                            int const bb = z_b[k_l];
                            int     bi, found = -1;
                            p_new |= (1 << (3 - z_l[k_l]));
                            for (bi = 0; bi < nb_chg; bi++)
                                if (b_chg[bi] == bb) { found = bi; break; }
                            if (found < 0) { found = nb_chg++; b_chg[found] = bb; }
                            dn_b[found] += z_dn[k_l];
                            de_b[found] += z_de[k_l];
                        }
                    }
                    db = (int) tc1[p_new] - b_old;
                    for (k_l = 0; k_l < nb_chg; k_l++) {
                        int const bb = b_chg[k_l];
                        float const nn = Max(0.0f, noise[bb] + dn_b[k_l]);
                        float const ne = Max(0.0f, eq[bb] + de_b[k_l]);
                        float const nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], fq_eff_noise_m(gfc, nn, ne, u->en[bb], u->sqrt_en[bb], u->env_beta[bb]), u->inv_xmin[bb]);
                        float const np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], hole_p, h_scale, h_floor, ne, u->en[bb], u->inv_en[bb]) : 0.0f;
                        dD_s += nd - dist[bb];
                        dP_s += np - pen[bb];
                    }
                    dJ_s = dD_s + lpks * dP_s + lambda * (float) db;
                    if (dJ_s < best_dJ) {
                        best_dJ = dJ_s;
                        best_sub = sub;
                    }
                }
            }
            if (best_sub > 0) {
                int     k_l, nb_chg = 0, b_chg[4];
                for (k_l = 0; k_l < z_n; k_l++) {
                    if ((best_sub >> k_l) & 1) {
                        int const ln = z_l[k_l], idx = i + ln, bb = z_b[k_l];
                        int     bi, found = 0;
                        ix[idx] = 1;
                        any_chg = 1;
                        if (bb < SBMAX_l) dirty_b |= (1u << bb);
                        noise[bb] = Max(0.0f, noise[bb] + z_dn[k_l]);
                        eq[bb] = Max(0.0f, eq[bb] + z_de[k_l]);
                        for (bi = 0; bi < nb_chg; bi++)
                            if (b_chg[bi] == bb) { found = 1; break; }
                        if (!found) b_chg[nb_chg++] = bb;
                    }
                }
                for (k_l = 0; k_l < nb_chg; k_l++) {
                    int const bb = b_chg[k_l];
                    float const en_b2 = fq_eff_noise_m(gfc, noise[bb], eq[bb], u->en[bb], u->sqrt_en[bb], u->env_beta[bb]);
                    float const nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], en_b2, u->inv_xmin[bb]);
                    float const np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], hole_p, h_scale, h_floor, eq[bb], u->en[bb], u->inv_en[bb]) : 0.0f;
                    tot_D += nd - dist[bb];
                    tot_pen += np - pen[bb];
                    eff_n[bb] = en_b2;
                    eff_inv_n[bb] = (en_b2 > 0.0f) ? (1.0f / en_b2) : 0.0f;
                    eff_dist_ok[bb] = 1;
                    dist[bb] = nd;
                    pen[bb] = np;
                }
            }
        }
    }

    /* Pass 3: exact backward count1 -> rzero tail trim */
    if (c1_end > bigv) {
        const uint8_t *const tc1 = gi->huffman.count1table_select ? t33l : t32l;
        float   tnoise[SFBMAX], teq[SFBMAX], tdist[SFBMAX], tpen[SFBMAX];
        float   acc_dD = 0, acc_dpen = 0, best_dJ = -1e-7f;
        int     acc_bits = 0, best_cut = -1;
        memcpy(tnoise, noise, sizeof(noise));
        memcpy(teq, eq, sizeof(eq));
        memcpy(tdist, dist, sizeof(dist));
        memcpy(tpen, pen, sizeof(pen));
        for (i = c1_end - 4; i >= bigv; i -= 4) {
            int const p = ((ix[i] * 2 + ix[i + 1]) * 2 + ix[i + 2]) * 2 + ix[i + 3];
            int     lane, nb_chg = 0, b_chg[4];
            float   dJ;
            acc_bits += (int) tc1[p];
            for (lane = 0; lane < 4; lane++) {
                int const idx = i + lane;
                int const bb = b_of[idx];
                if (bb >= 0 && ix[idx] > 0) {
                    float const ax = ax_arr[idx];
                    float const qv = pow43[ix[idx]] * step[bb];
                    int     bi, seen = 0;
                    tnoise[bb] = Max(0.0f, tnoise[bb] + ax * ax - (ax - qv) * (ax - qv));
                    teq[bb] = Max(0.0f, teq[bb] - qv * qv);
                    for (bi = 0; bi < nb_chg; bi++)
                        if (b_chg[bi] == bb) { seen = 1; break; }
                    if (!seen)
                        b_chg[nb_chg++] = bb;
                }
            }
            for (lane = 0; lane < nb_chg; lane++) {
                int const bb = b_chg[lane];
                float const nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], fq_eff_noise_m(gfc, tnoise[bb], teq[bb], u->en[bb], u->sqrt_en[bb], u->env_beta[bb]), u->inv_xmin[bb]);
                float const np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], hole_p, h_scale, h_floor, teq[bb], u->en[bb], u->inv_en[bb]) : 0.0f;
                acc_dD += nd - tdist[bb];
                acc_dpen += np - tpen[bb];
                tdist[bb] = nd;
                tpen[bb] = np;
            }
            dJ = acc_dD + lpks * acc_dpen - lambda * (float) acc_bits;
            if (dJ < best_dJ) {
                best_dJ = dJ;
                best_cut = i;
            }
        }
        if (best_cut >= 0) {
            uint64_t p3_chg = 0;
            for (i = best_cut; i < c1_end; i++) {
                int const bb = b_of[i];
                if (bb >= 0 && ix[i] > 0) {
                    float const ax = ax_arr[i];
                    float const qv = pow43[ix[i]] * step[bb];
                    noise[bb] = Max(0.0f, noise[bb] + ax * ax - (ax - qv) * (ax - qv));
                    eq[bb] = Max(0.0f, eq[bb] - qv * qv);
                    p3_chg |= (1ULL << bb);
                    ix[i] = 0;
                    any_chg = 1;
                    if (bb < SBMAX_l) dirty_b |= (1u << bb);
                }
            }
            for (b = 0; b < u->nb; b++) {
                if ((p3_chg >> b) & 1ULL) {
                    float const en_b3 = fq_eff_noise_m(gfc, noise[b], eq[b], u->en[b], u->sqrt_en[b], u->env_beta[b]);
                    float const nd = fq_dist_fast(u->p_lo_b[b], u->p_hi_b[b], u->wxa[b], en_b3, u->inv_xmin[b]);
                    float const np = has_pen[b] ? fq_hole_pen_fast(u->kn[b], hole_p, h_scale, h_floor, eq[b], u->en[b], u->inv_en[b]) : 0.0f;
                    tot_D += nd - dist[b];
                    tot_pen += np - pen[b];
                    eff_n[b] = en_b3;
                    eff_dist_ok[b] = 1;
                    dist[b] = nd;
                    pen[b] = np;
                }
            }
            c1_end = best_cut;
        }
    }

    /* Pass 5: exact rzero -> count1 HF air rescue on zeroed diffuse HF bands (b=17..21) */
    if (u->u_air_on && !u->is_short && !u->is_side_u
        && (u->stereo_t_u > 0.001f || u->env_beta[17] > 0.20f || u->env_beta[18] > 0.20f || u->env_beta[19] > 0.20f || u->env_beta[20] > 0.20f)
        && have_hc && cfg->use_best_huffman == 1 && gi->granule.block_type == NORM_TYPE) {
        int     b_r, cur_hb = 0, p5_inited = 0, cur_c1_end = c1_end;
        float   cur_Jr = 0.0f;
        for (b_r = 17; b_r < u->nb && b_r < SBMAX_l; b_r++) {
            int const st_r = u->start[b_r], n_r = u->start[b_r + 1] - st_r;
            if (u->env_beta[b_r] <= 0.20f || u->en[b_r] <= 1e-18f)
                continue;
            if (((dirty_b >> b_r) & 1u) ? (fq_max_i32(ix + st_r, n_r) > 0) : (hc_p->bm[b_r] > 0))
                continue;
            {
                int const min_bits_r = 2 + ((st_r > cur_c1_end) ? ((st_r - cur_c1_end) >> 2) : 0);
                if (dist[b_r] + lpks * pen[b_r] <= lambda * (float) min_bits_r)
                    continue;
            }
            {
                int     s_r = c->g - ((b_r < u->nsf) ? mult * (c->sf[b_r] + (c->pre ? pretab[b_r] : 0)) : 0);
                float   ax_r[SAMPLES_PER_GRANULE], n_air, eq_air;
                int     ix_r[SAMPLES_PER_GRANULE], ii_r, mx_r;
                if (s_r < -FQ_SOFF) s_r = -FQ_SOFF;
                if (s_r >= 300) s_r = 299;
                if (u->mxp[b_r] * fq_istep[s_r + FQ_SOFF] < u->air_thr_u)
                    continue;
                for (ii_r = 0; ii_r < n_r; ii_r++)
                    ax_r[ii_r] = fabsf(xr[st_r + ii_r]);
                {
                    float const qb_r = (fp->quad_bias > 0.0f) ? fp->quad_bias : fq_nn_mus_w[1025];
                    float const dith_r = (fp->air_mono > 0.0f || fp->short_air > 0.0f) ? 0.25f : 0.0f;
                    int const qdyn_r = (fp->quad_bias > 0.0f) ? 1 : 0;
                    mx_r = fq_quant_air_c1(xrpow + st_r, ax_r, n_r, s_r, st_r, u->en[b_r],
                                           u->air_target_u, u->air_thr_u, qb_r,
                                           u->frame_seed_u + (unsigned int) b_r * 131u, dith_r, qdyn_r, ix_r, &n_air, &eq_air);
                }
                if (mx_r != 1)
                    continue;
                if (!p5_inited) {
                    if (dirty_b) {
                        int     sb;
                        for (sb = 0; sb < SBMAX_l; sb++)
                            if ((dirty_b >> sb) & 1u)
                                fq_hcache_update_band(hc_p, ix, sfb_l, sb);
                        dirty_b = 0;
                    }
                    cur_hb = any_chg ? fq_huff_bits_cached(gfc, gi, hc_p, NULL) : orig_huff;
                    cur_Jr = tot_D + lambda * (float) cur_hb + lpks * tot_pen;
                    p5_inited = 1;
                }
                {
                    float const nd = fq_dist_fast(u->p_lo_b[b_r], u->p_hi_b[b_r], u->wxa[b_r],
                                                  fq_eff_noise_m(gfc, n_air, eq_air, u->en[b_r], u->sqrt_en[b_r], u->env_beta[b_r]), u->inv_xmin[b_r]);
                    float const np = has_pen[b_r] ? fq_hole_pen_fast(u->kn[b_r], hole_p, h_scale, h_floor, eq_air, u->en[b_r], u->inv_en[b_r]) : 0.0f;
                    float const dDP = (nd - dist[b_r]) + lpks * (np - pen[b_r]);
                    int const nh_lim = (lambda > 1e-20f) ? (int) floorf((cur_Jr - 1e-7f - (tot_D + lpks * tot_pen + dDP)) / lambda) : LARGE_BITS;
                    if (nh_lim >= 0) {
                        int const saved_bm = hc_p->bm[b_r], saved_hc = hc_p->have_cls;
                        uint64_t saved_ba[7];
                        int     cc_r, nh_r;
                        float   tJ_r;
                        for (cc_r = 0; cc_r < 7; cc_r++)
                            saved_ba[cc_r] = hc_p->bacc[cc_r][b_r];
                        memcpy(ix + st_r, ix_r, (size_t) n_r * sizeof(int));
                        fq_hcache_update_band(hc_p, ix, sfb_l, b_r);
                        nh_r = fq_huff_bits_cached_lim(gfc, gi, hc_p, NULL, nh_lim + 1);
                        if (nh_r <= nh_lim) {
                            tJ_r = (tot_D + (nd - dist[b_r])) + lambda * (float) nh_r + lpks * (tot_pen + (np - pen[b_r]));
                            if (tJ_r < cur_Jr - 1e-7f) {
                                tot_D += nd - dist[b_r];
                                tot_pen += np - pen[b_r];
                                noise[b_r] = n_air;
                                eq[b_r] = eq_air;
                                dist[b_r] = nd;
                                pen[b_r] = np;
                                cur_hb = nh_r;
                                cur_Jr = tJ_r;
                                if (st_r + n_r > cur_c1_end)
                                    cur_c1_end = st_r + n_r;
                                any_chg = 1;
                                have_final_huff = 0;
                                continue;
                            }
                        }
                        memset(ix + st_r, 0, (size_t) n_r * sizeof(int));
                        hc_p->bm[b_r] = saved_bm;
                        hc_p->have_cls = saved_hc;
                        for (cc_r = 0; cc_r < 7; cc_r++)
                            hc_p->bacc[cc_r][b_r] = saved_ba[cc_r];
                    }
                }
            }
        }
    }

    /* Final exact gate */
    {
        int     final_huff, have_final_lo = 0;
        float   final_J;
        fq_hlayout final_lo;
        if (have_final_huff)
            final_huff = cached_final_huff;
        else if (!any_chg) {
            if (have_hc && hc_ok_out) {
                *hc_ok_out = 1;
                if (lo_out)
                    *lo_out = orig_lo;
                if (bc_out && !u->is_short) {
                    int     sb;
                    uint32_t vm = 0;
                    for (sb = 0; sb < u->nb && sb < SBMAX_l; sb++)
                        if (eff_dist_ok[sb]) {
                            bc_out->noise[sb] = noise[sb];
                            bc_out->eq[sb] = eq[sb];
                            bc_out->dist[sb] = dist[sb];
                            bc_out->pen[sb] = pen[sb];
                            vm |= (1u << sb);
                        }
                    bc_out->valid_mask = vm;
                }
            }
            *D_out = orig_D;
            return orig_huff + gi->quant.part2_length;
        }
        else if (have_hc) {
            int     sb;
            for (sb = 0; sb < SBMAX_l; sb++)
                if ((dirty_b >> sb) & 1u)
                    fq_hcache_update_band(hc_p, ix, sfb_l, sb);
            final_huff = fq_huff_bits_cached(gfc, gi, hc_p, &final_lo);
            have_final_lo = 1;
        }
        else if (cfg->use_best_huffman == 1 && gi->granule.block_type == NORM_TYPE)
            final_huff = fq_huff_bits(gfc, gi);
        else {
            fq_huff_final(gfc, gi);
            final_huff = gi->huffman.part2_3_length;
        }
        final_J = tot_D + lambda * (float) final_huff + lpks * tot_pen;
        if (final_J >= orig_J) {
            memcpy(ix, orig_ix, (size_t) (u->u_air_on ? SAMPLES_PER_GRANULE : orig_c1_end) * sizeof(int));
            if (!have_hc)
                fq_huff_final(gfc, gi);
            *D_out = orig_D;
            return orig_huff + gi->quant.part2_length;
        }
        if (have_final_lo && hc_ok_out) {
            *hc_ok_out = 1;
            if (lo_out)
                *lo_out = final_lo;
            if (bc_out && !u->is_short) {
                int     sb;
                uint32_t vm = 0;
                for (sb = 0; sb < u->nb && sb < SBMAX_l; sb++)
                    if (eff_dist_ok[sb]) {
                        bc_out->noise[sb] = noise[sb];
                        bc_out->eq[sb] = eq[sb];
                        bc_out->dist[sb] = dist[sb];
                        bc_out->pen[sb] = pen[sb];
                        vm |= (1u << sb);
                    }
                bc_out->valid_mask = vm;
            }
        }
        if (dpen_out)
            *dpen_out = tot_pen - orig_pen;
        *D_out = tot_D;
        return final_huff + gi->quant.part2_length;
    }
}

static inline int
fq_rdoq(const lame_internal_flags * gfc, const flame_params_t * fp, gr_info * gi, const fq_unit * u,
        const fq_choice * c, const FLOAT * xrpow, float lambda, float ks, float *D_out,
        fq_hcache * hc_out, fq_hlayout * lo_out, fq_band_cache * bc_out, int *hc_ok_out)
{
    return fq_rdoq_ex(gfc, fp, gi, u, c, xrpow, lambda, ks, D_out, hc_out, lo_out, bc_out, hc_ok_out, 0, 0, NULL, NULL);
}

/* quantizes all units of a frame at one lambda into f->tt; returns the bits */
static int
fq_frame_eval(const lame_internal_flags * gfc, const flame_params_t * fp, fq_scratch * sc, fq_frame * f, double l2,
              float ks, float *D_out, int *ok_out, int use_rdoq)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    float const lambda = (float) pow(2.0, l2);
    int const search_only = (use_rdoq < 0);
    int const do_rdoq = (use_rdoq > 0 && fp->rdoq > 0) ? use_rdoq : 0;
    int     gr, ch, bits = 0, ok = 1;
    float   D = 0;
    f->share[0] = f->share[1] = 0;
    sc->same = 1;
    for (ch = 0; ch < cfg->channels_out; ch++) {
        fq_choice c_gr[2];
        int     b_gr[2] = { 0, 0 };
        float   D_gr[2] = { 0, 0 };
        int     realized_gr[2] = { 0, 0 };
        unsigned int zero0_mask = 0;
        int     slen1_0 = 0, slen2_0 = 0;
        /* Phase 1: search both granules and apply joint gr0/gr1 scfsi BEFORE realizing/RDOQ */
        for (gr = 0; gr < cfg->mode_gr; gr++) {
            fq_unit *const u = &f->units[gr * 2 + ch];
            fq_choice *const c = &c_gr[gr];
            const int *sf0 = NULL;
            if (!u->active)
                continue;
            if (gr == 1 && fp->scfsi && f->tt[0][ch].granule.block_type != SHORT_TYPE
                && f->tt[1][ch].granule.block_type != SHORT_TYPE && f->units[ch].active) {
                /* Compute exact tightened scalefac_compress for gr0 (same logic as fq_realize) */
                const fq_unit *const u0 = &f->units[ch];
                const fq_choice *const c0 = &c_gr[0];
                int     s1 = 0, s2 = 0, bi, ii, comp0 = c0->comp;
                int     p2 = fq_slen1[comp0] * 11 + fq_slen2[comp0] * 10;
                for (bi = 0; bi < u0->nsf; bi++) {
                    if (bi < 11) s1 = Max(s1, c0->sf[bi]);
                    else s2 = Max(s2, c0->sf[bi]);
                }
                for (ii = 0; ii < 16; ii++)
                    if (s1 <= fq_cap1[fq_slen1[ii]] && s2 <= fq_cap2[fq_slen2[ii]]
                        && fq_slen1[ii] * 11 + fq_slen2[ii] * 10 < p2) {
                        comp0 = ii;
                        p2 = fq_slen1[ii] * 11 + fq_slen2[ii] * 10;
                    }
                sf0 = c0->sf;
                slen1_0 = fq_slen1[comp0];
                slen2_0 = fq_slen2[comp0];
            }
            u->ks = ks;
            fq_set_lambda(fp, u, lambda);
            fq_search(fp, u, sc, lambda, sf0, zero0_mask, slen1_0, slen2_0, c);
            if (gr == 0) {
                zero0_mask = 0;
                if (!u->is_short) {
                    int     bi;
                    for (bi = 0; bi < u->nsf && bi < 21; bi++)
                        if (c->k[bi] == 0)
                            zero0_mask |= (1u << bi);
                }
            }
            if (gr == 1) {
                f->share[ch] = c->share;
                /* If scfsi reused zeroed bands of gr0, copy their sf back to gr0 BEFORE realize */
                if (sf0 && c->share) {
                    int     bi;
                    for (bi = 0; bi < u->nsf; bi++) {
                        int const cl = bi < 6 ? 0 : bi < 11 ? 1 : bi < 16 ? 2 : 3;
                        if (((c->share >> cl) & 1) && ((zero0_mask >> bi) & 1))
                            c_gr[0].sf[bi] = c->sf[bi];
                    }
                }
            }
            /* Joint gr0/gr1 scfsi optimization */
            if (gr == 1 && fp->scfsi && sf0 && f->units[ch].active) {
                const fq_unit *const u0 = &f->units[ch];
                fq_choice *const c0 = &c_gr[0];
                int const m0 = 2 << c0->scale, m1 = 2 << c->scale;
                int     cl, changed = 0;
                for (cl = 0; cl < 4; cl++) {
                    int const b_lo = scfsi_band[cl], b_hi = Min(scfsi_band[cl + 1], u->nsf);
                    int const cap0 = cl < 2 ? fq_cap1[slen1_0] : fq_cap2[slen2_0];
                    int     bi, sf_opt[SFBMAX];
                    float   cur_c = 0, new_c = 0;
                    int     old_p2, new_p2, new_share = c->share | (1 << cl);
                    {
                        int const o_n1 = ((c->share & 1) ? 0 : 6) + ((c->share & 2) ? 0 : 5);
                        int const o_n2 = ((c->share & 4) ? 0 : 5) + ((c->share & 8) ? 0 : 5);
                        int const n_n1 = ((new_share & 1) ? 0 : 6) + ((new_share & 2) ? 0 : 5);
                        int const n_n2 = ((new_share & 4) ? 0 : 5) + ((new_share & 8) ? 0 : 5);
                        int     os1 = 0, os2 = 0, ns1 = 0, ns2 = 0, ii;
                        for (bi = 0; bi < u->nsf; bi++) {
                            int const bcl = bi < 6 ? 0 : bi < 11 ? 1 : bi < 16 ? 2 : 3;
                            if (!((c->share >> bcl) & 1)) {
                                if (bi < 11) os1 = Max(os1, c->sf[bi]); else os2 = Max(os2, c->sf[bi]);
                            }
                            if (!((new_share >> bcl) & 1)) {
                                if (bi < 11) ns1 = Max(ns1, c->sf[bi]); else ns2 = Max(ns2, c->sf[bi]);
                            }
                        }
                        old_p2 = 999; new_p2 = 999;
                        for (ii = 0; ii < 16; ii++) {
                            if (os1 <= fq_cap1[fq_slen1[ii]] && os2 <= fq_cap2[fq_slen2[ii]])
                                old_p2 = Min(old_p2, fq_slen1[ii] * o_n1 + fq_slen2[ii] * o_n2);
                            if (ns1 <= fq_cap1[fq_slen1[ii]] && ns2 <= fq_cap2[fq_slen2[ii]])
                                new_p2 = Min(new_p2, fq_slen1[ii] * n_n1 + fq_slen2[ii] * n_n2);
                        }
                    }
                    for (bi = b_lo; bi < b_hi; bi++) {
                        int const base0 = c0->g - m0 * c0->pre * pretab[bi];
                        int const base1 = c->g - m1 * c->pre * pretab[bi];
                        int     sf, bsf = c0->sf[bi];
                        float   bc = FQ_BIG;
                        cur_c += fq_cost(u0, bi, base0 - m0 * c0->sf[bi]) + fq_cost(u, bi, base1 - m1 * c->sf[bi]);
                        for (sf = 0; sf <= cap0; sf++) {
                            float const cc = fq_cost(u0, bi, base0 - m0 * sf) + fq_cost(u, bi, base1 - m1 * sf);
                            if (cc < bc) {
                                bc = cc;
                                bsf = sf;
                            }
                        }
                        sf_opt[bi] = bsf;
                        new_c += bc;
                    }
                    if (new_c + lambda * (float) (new_p2 - old_p2) < cur_c - 1e-6f) {
                        for (bi = b_lo; bi < b_hi; bi++) {
                            c0->sf[bi] = sf_opt[bi];
                            c->sf[bi] = sf_opt[bi];
                        }
                        c->share = new_share;
                        changed = 1;
                    }
                }
                if (changed) {
                    int     gg;
                    for (gg = 0; gg < 2; gg++) {
                        fq_choice *const cg = &c_gr[gg];
                        const fq_unit *const ug = &f->units[gg * 2 + ch];
                        int const mg = 2 << cg->scale;
                        int     bi, eb = fq_scale_long[cg->comp];
                        float   dg = 0;
                        for (bi = 0; bi < ug->nb; bi++) {
                            int     s = cg->g, kk;
                            if (bi < ug->nsf)
                                s -= mg * (cg->sf[bi] + (cg->pre ? pretab[bi] : 0));
                            kk = ug->szero[bi] - s;
                            if (kk <= 0 || kk >= ug->kmax[bi] || ug->C[bi][kk] >= ug->C[bi][0])
                                kk = 0;
                            cg->k[bi] = kk;
                            if (kk == 0)
                                dg += ug->dz[bi];
                            else {
                                cg->v[bi] = ug->var[bi][kk];
                                eb += (int) ug->fb[cg->v[bi]][bi][kk];
                                dg += ug->dist[cg->v[bi]][bi][kk];
                            }
                        }
                        cg->estbits = eb;
                        cg->D = dg;
                    }
                    f->share[ch] = c->share;
                }
            }
            realized_gr[gr] = 1;
        }
        /* Phase 2: realize & (optionally) RDOQ each active granule ONCE (or return estbits in search_only mode) */
        if (search_only) {
            for (gr = 0; gr < cfg->mode_gr; gr++) {
                fq_unit const *const u = &f->units[gr * 2 + ch];
                fq_choice *const c = &c_gr[gr];
                int     eb;
                if (!realized_gr[gr])
                    continue;
                eb = c->estbits;
                if (!u->is_short && c->share) {
                    int const sh = c->share;
                    int const n1 = ((sh & 1) ? 0 : 6) + ((sh & 2) ? 0 : 5);
                    int const n2 = ((sh & 4) ? 0 : 5) + ((sh & 8) ? 0 : 5);
                    int const old_p2 = fq_scale_long[c->comp];
                    int const new_p2 = fq_slen1[c->comp] * n1 + fq_slen2[c->comp] * n2;
                    eb += new_p2 - old_p2;
                }
                sc->last[gr * 2 + ch] = *c;
                sc->last_valid[gr * 2 + ch] = 0;
                sc->last_hc_valid[gr * 2 + ch] = 0;
                if (eb > MAX_BITS_PER_CHANNEL)
                    ok = 0;
                bits += eb;
                D += c->D;
            }
            continue;
        }
        for (gr = 0; gr < cfg->mode_gr; gr++) {
            fq_unit *const u = &f->units[gr * 2 + ch];
            fq_choice *const c = &c_gr[gr];
            fq_choice *const last = &sc->last[gr * 2 + ch];
            int     b;
            float   d_u;
            if (!realized_gr[gr])
                continue;
            if (sc->last_valid[gr * 2 + ch] && sc->last_rdoq[gr * 2 + ch] == do_rdoq
                && !memcmp(c, last, sizeof(*c)) && (!do_rdoq || sc->last_l2[gr * 2 + ch] == l2)) {
                b = sc->last_bits[gr * 2 + ch];
                d_u = sc->last_D[gr * 2 + ch];
            }
            else {
                b = fq_realize(gfc, fp, &f->tt[gr][ch], u, c, f->xrpow[gr][ch], do_rdoq != 0);
                d_u = c->D;
                sc->last_hc_valid[gr * 2 + ch] = 0;
                if (do_rdoq && b <= MAX_BITS_PER_CHANNEL)
                    b = fq_rdoq(gfc, fp, &f->tt[gr][ch], u, c, f->xrpow[gr][ch], lambda, ks, &d_u,
                                &sc->last_hc[gr * 2 + ch], &sc->last_lo[gr * 2 + ch], &sc->last_bc[gr * 2 + ch], &sc->last_hc_valid[gr * 2 + ch]);
                *last = *c;
                sc->last_bits[gr * 2 + ch] = b;
                sc->last_D[gr * 2 + ch] = d_u;
                sc->last_l2[gr * 2 + ch] = l2;
                sc->last_rdoq[gr * 2 + ch] = do_rdoq;
                sc->last_valid[gr * 2 + ch] = 1;
                sc->same = 0;
            }
            b_gr[gr] = b;
            D_gr[gr] = d_u;
        }
        for (gr = 0; gr < cfg->mode_gr; gr++) {
            if (!realized_gr[gr])
                continue;
            if (b_gr[gr] > MAX_BITS_PER_CHANNEL)
                ok = 0;
            else {
                sc->est += c_gr[gr].estbits;
                sc->real += b_gr[gr];
            }
            bits += b_gr[gr];
            D += D_gr[gr];
        }
    }
    *D_out = D;
    *ok_out = ok;
    return bits;
}

/* deepens the tables of the frame so that they serve lambdas down to l2_floor */
static int
fq_extend(const lame_internal_flags * gfc, const flame_params_t * fp, fq_frame * f, double l2_floor)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    int     gr, ch, b, any = 0;
    for (gr = 0; gr < cfg->mode_gr; gr++)
        for (ch = 0; ch < cfg->channels_out; ch++) {
            fq_unit *const u = &f->units[gr * 2 + ch];
            if (!u->active)
                continue;
            for (b = 0; b < u->nb; b++)
                any |= u->trunc[b];
        }
    if (!any)
        return 0;
    f->l2_floor = l2_floor;
    for (gr = 0; gr < cfg->mode_gr; gr++)
        for (ch = 0; ch < cfg->channels_out; ch++)
            if (f->units[gr * 2 + ch].active)
                fq_build(gfc, fp, NULL, &f->tt[gr][ch], NULL, f->xrpow[gr][ch], &f->units[gr * 2 + ch],
                         (float) pow(2.0, l2_floor), 1, ch == 1 && f->mode_ext == MPG_MD_MS_LR, 0.0f);
    return 1;
}

#ifdef FQ_CHECK
/*
 * What the unit would cost at lambda if every band could have the step that
 * suits it best: no scalefactors to pay for and no limits on them.
 */
static void
fq_proxy_unit(const flame_params_t * fp, const fq_unit * u, float lambda, float *bits_out, float *D_out)
{
    int     b, k;
    float   bits = 0, D = 0;
    float const lam_pen = (u->hcap_u > 0.0f && lambda > u->hcap_u) ? u->hcap_u : lambda;
    float const dl = lambda - lam_pen;
    int const fast_p = (lam_pen == lambda);
    for (b = 0; b < u->nb; b++) {
        float const pz = u->pz[b];
        float const cz = u->dz[b] + lam_pen * pz;
        float   best = cz, raw[FQ_NS];
        unsigned char var[FQ_NS];
        int     kb = 0;
        int const km = u->kmax[b];
        unsigned char const hv = u->has_v[b];
        int const has_p = (pz > 0.0f);
        int const one_term = (!has_p || fast_p);
        const float *restrict d0 = u->dist[0][b];
        if (km <= 1) {
            D += u->dz[b];
            continue;
        }
        /* Fast path 1: only variant 0 exists for this band */
        if (hv == 0) {
            const float *restrict f0 = u->fb[0][b];
            const float *restrict q0 = has_p ? u->fbp[0][b] : f0;
            for (k = 1; k < km; k++) {
                float const c = one_term ? (d0[k] + lambda * q0[k]) : (d0[k] + dl * f0[k] + lam_pen * q0[k]);
                if (c < best) {
                    best = c;
                    kb = k;
                }
            }
            if (kb > 0) {
                bits += f0[kb];
                D += d0[kb];
            }
            else
                D += u->dz[b];
            continue;
        }
        /* Fast path 2: two variants (v0 + v2 or v0 + v1) */
        if (hv == 4 || hv == 2) {
            int const vx = (hv == 4) ? 2 : 1;
            const float *restrict dx = u->dist[vx][b];
            const float *restrict f0 = u->fb[0][b], *restrict fx = u->fb[vx][b];
            const float *restrict q0 = has_p ? u->fbp[0][b] : f0;
            const float *restrict qx = has_p ? u->fbp[vx][b] : fx;
            int     vb = 0;
            for (k = 1; k < km; k++) {
                float   c = one_term ? (d0[k] + lambda * q0[k]) : (d0[k] + dl * f0[k] + lam_pen * q0[k]);
                float const cx = one_term ? (dx[k] + lambda * qx[k]) : (dx[k] + dl * fx[k] + lam_pen * qx[k]);
                int     bv = 0;
                if (cx < c) { c = cx; bv = vx; }
                if (c < best) { best = c; kb = k; vb = bv; }
            }
            if (kb > 0) {
                bits += u->fb[vb][b][kb];
                D += u->dist[vb][b][kb];
            }
            else
                D += u->dz[b];
            continue;
        }
        {
        const float *restrict d1 = u->dist[1][b], *restrict d2 = u->dist[2][b], *restrict d3 = u->dist[3][b];
        int const has1 = (hv & 2) != 0, has2 = (hv & 4) != 0, has3 = (hv & 8) != 0;
        if (one_term) {
            const float *restrict q0 = has_p ? u->fbp[0][b] : u->fb[0][b];
            const float *restrict q1 = has_p ? u->fbp[1][b] : u->fb[1][b];
            const float *restrict q2 = has_p ? u->fbp[2][b] : u->fb[2][b];
            const float *restrict q3 = has_p ? u->fbp[3][b] : u->fb[3][b];
            for (k = 1; k < km; k++) {
                float   c = d0[k] + lambda * q0[k];
                int     bv = 0;
                if (has1) {
                    float const c1 = d1[k] + lambda * q1[k];
                    if (c1 < c) { c = c1; bv = 1; }
                }
                if (has2) {
                    float const c2 = d2[k] + lambda * q2[k];
                    if (c2 < c) { c = c2; bv = 2; }
                }
                if (has3) {
                    float const c3 = d3[k] + lambda * q3[k];
                    if (c3 < c) { c = c3; bv = 3; }
                }
                var[k] = (unsigned char) bv;
                raw[k] = c;
            }
        }
        else {
            const float *restrict f0 = u->fb[0][b], *restrict f1 = u->fb[1][b];
            const float *restrict f2 = u->fb[2][b], *restrict f3 = u->fb[3][b];
            const float *restrict q0 = u->fbp[0][b], *restrict q1 = u->fbp[1][b];
            const float *restrict q2 = u->fbp[2][b], *restrict q3 = u->fbp[3][b];
            for (k = 1; k < km; k++) {
                float   c = d0[k] + dl * f0[k] + lam_pen * q0[k];
                int     bv = 0;
                if (has1) {
                    float const c1 = d1[k] + dl * f1[k] + lam_pen * q1[k];
                    if (c1 < c) { c = c1; bv = 1; }
                }
                if (has2) {
                    float const c2 = d2[k] + dl * f2[k] + lam_pen * q2[k];
                    if (c2 < c) { c = c2; bv = 2; }
                }
                if (has3) {
                    float const c3 = d3[k] + dl * f3[k] + lam_pen * q3[k];
                    if (c3 < c) { c = c3; bv = 3; }
                }
                var[k] = (unsigned char) bv;
                raw[k] = c;
            }
        }
        }
        for (k = 1; k < km; k++)
            if (raw[k] < best) {
                best = raw[k];
                kb = k;
            }
        if (kb > 0) {
            bits += u->fb[var[kb]][b][kb];
            D += u->dist[var[kb]][b][kb];
        }
        else
            D += u->dz[b];
    }
    *bits_out = bits;
    *D_out = D;
}

static void
fq_proxy_frame(const lame_internal_flags * gfc, const flame_params_t * fp, const fq_frame * f, double l2,
               float *bits_out, float *D_out)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    float const lambda = (float) pow(2.0, l2);
    int     gr, ch;
    float   bits = 0, D = 0, b1, D1;
    for (gr = 0; gr < cfg->mode_gr; gr++)
        for (ch = 0; ch < cfg->channels_out; ch++) {
            const fq_unit *const u = &f->units[gr * 2 + ch];
            if (!u->active)
                continue;
            fq_proxy_unit(fp, u, lambda, &b1, &D1);
            bits += b1;
            D += D1;
        }
    *bits_out = bits;
    *D_out = D;
}
#endif

/*
 * Branchless 2-accumulator 4/8-lambda NEON proxy evaluator:
 * - Zero branches inside k-loop (missing variants already have dist == FQ_BIG)
 * - Uses precomputed fbp[v][b][k] whenever all lambdas in batch <= hole_lam_cap (1 FMA instead of 2)
 * - 2-way k-unrolled accumulators break ARM64 fcmp+bsl 5-cycle dependency chain
 * - 100% bit-exact vs scalar fq_proxy_unit.
 */
static void
fq_proxy_frame_batch(const lame_internal_flags * gfc, const flame_params_t * fp, const fq_frame * f,
                     const float *lams, int nlam, float *bits_out, float *D_out)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    int     gr, ch, j;
#ifdef FQ_NEON
    /* Dedicated 4-k-wide NEON path for single-lambda queries (avoids 4x wasted SIMD lanes!) */
    if (nlam == 1) {
        float const lam = lams[0];
        float32x4_t const vlam = vdupq_n_f32(lam);
        float   tot_b = 0.0f, tot_d = 0.0f;
        for (gr = 0; gr < cfg->mode_gr; gr++)
            for (ch = 0; ch < cfg->channels_out; ch++) {
                const fq_unit *const u = &f->units[gr * 2 + ch];
                float const hcap = u->hcap_u;
                float const lp = (hcap > 0.0f && lam > hcap) ? hcap : lam;
                float const dl = lam - lp;
                int const fast_l = (dl == 0.0f);
                float32x4_t const vlp = vdupq_n_f32(lp), vdl = vdupq_n_f32(dl);
                int     b;
                if (!u->active)
                    continue;
                for (b = 0; b < u->nb; b++) {
                    int const km = u->kmax[b];
                    unsigned char const hv = u->has_v[b];
                    float const dz = u->dz[b], pz = u->pz[b];
                    float   best = (pz == 0.0f) ? dz : (dz + lp * pz);
                    float   bb = 0.0f, bd = dz;
                    int     v;
                    if (km <= 1) {
                        tot_d += dz;
                        continue;
                    }
                    {
                        float32x4_t vb = vdupq_n_f32(best), vbb = vdupq_n_f32(0.0f), vbd = vdupq_n_f32(dz);
                        int const fast_p = (fast_l || pz == 0.0f);
                        for (v = 0; v < FQ_NV; v++) {
                            const float *restrict dv, *restrict fv, *restrict qv;
                            int     k, k_lo, k_hi;
                            if (v > 0 && !((hv >> v) & 1))
                                continue;
                            k_lo = (v == 0) ? 1 : (int) u->vk_lo[v][b];
                            k_hi = (v == 0) ? km : Min(km, (int) u->vk_hi[v][b]);
                            if (k_lo >= k_hi)
                                continue;
                            dv = u->dist[v][b];
                            fv = u->fb[v][b];
                            qv = (pz == 0.0f) ? fv : u->fbp[v][b];
                            k = k_lo;
                            if (fast_p) {
                                for (; k + 4 <= k_hi; k += 4) {
                                    float32x4_t const vd = vld1q_f32(dv + k);
                                    float32x4_t const vc = vfmaq_f32(vd, vlam, vld1q_f32(qv + k));
                                    uint32x4_t const m = vcltq_f32(vc, vb);
                                    vb = vbslq_f32(m, vc, vb);
                                    vbb = vbslq_f32(m, vld1q_f32(fv + k), vbb);
                                    vbd = vbslq_f32(m, vd, vbd);
                                }
                                for (; k < k_hi; k++) {
                                    float const c = dv[k] + lam * qv[k];
                                    if (c < best) { best = c; bb = fv[k]; bd = dv[k]; }
                                }
                            }
                            else {
                                for (; k + 4 <= k_hi; k += 4) {
                                    float32x4_t const vd = vld1q_f32(dv + k);
                                    float32x4_t const vf = vld1q_f32(fv + k);
                                    float32x4_t const vc = vfmaq_f32(vfmaq_f32(vd, vdl, vf), vlp, vld1q_f32(qv + k));
                                    uint32x4_t const m = vcltq_f32(vc, vb);
                                    vb = vbslq_f32(m, vc, vb);
                                    vbb = vbslq_f32(m, vf, vbb);
                                    vbd = vbslq_f32(m, vd, vbd);
                                }
                                for (; k < k_hi; k++) {
                                    float const c = dv[k] + dl * fv[k] + lp * qv[k];
                                    if (c < best) { best = c; bb = fv[k]; bd = dv[k]; }
                                }
                            }
                        }
                        {
                            float   ca[4], ba[4], da[4];
                            int     ln;
                            vst1q_f32(ca, vb); vst1q_f32(ba, vbb); vst1q_f32(da, vbd);
                            for (ln = 0; ln < 4; ln++)
                                if (ca[ln] < best) { best = ca[ln]; bb = ba[ln]; bd = da[ln]; }
                        }
                    }
                    tot_b += bb;
                    tot_d += bd;
                }
            }
        bits_out[0] = tot_b;
        D_out[0] = tot_d;
        return;
    }
#if defined(FQ_A64)
    /* Spill-free 16-lambda single-pass NEON path: tracks packed (v<<8)|k instead of (bb, bd),
       cutting live NEON registers below 32, removing fv loads in fast_p, and cutting bsl count 33%! */
    if (nlam > 8) {
        float   lp16[16], tot_b[16], tot_d[16];
        float32x4_t vl0, vl1, vl2, vl3;
        uint32x4_t const vone_u = vdupq_n_u32(1u);
        for (j = 0; j < 16; j++) {
            lp16[j] = (j < nlam) ? lams[j] : lams[nlam - 1];
            tot_b[j] = 0.0f;
            tot_d[j] = 0.0f;
        }
        vl0 = vld1q_f32(lp16); vl1 = vld1q_f32(lp16 + 4);
        vl2 = vld1q_f32(lp16 + 8); vl3 = vld1q_f32(lp16 + 12);
        for (gr = 0; gr < cfg->mode_gr; gr++)
            for (ch = 0; ch < cfg->channels_out; ch++) {
                const fq_unit *const u = &f->units[gr * 2 + ch];
                float const hcap = u->hcap_u;
                float32x4_t vp0, vp1, vp2, vp3, vd0, vd1, vd2, vd3;
                int     all_lo, b;
                if (!u->active)
                    continue;
                all_lo = (hcap <= 0.0f);
                if (!all_lo) {
                    all_lo = 1;
                    for (j = 0; j < nlam; j++)
                        if (lams[j] > hcap) { all_lo = 0; break; }
                }
                if (all_lo) {
                    vp0 = vl0; vp1 = vl1; vp2 = vl2; vp3 = vl3;
                }
                else {
                    float32x4_t const vh = vdupq_n_f32(hcap);
                    vp0 = vminq_f32(vl0, vh); vp1 = vminq_f32(vl1, vh);
                    vp2 = vminq_f32(vl2, vh); vp3 = vminq_f32(vl3, vh);
                }
                vd0 = vsubq_f32(vl0, vp0); vd1 = vsubq_f32(vl1, vp1);
                vd2 = vsubq_f32(vl2, vp2); vd3 = vsubq_f32(vl3, vp3);
                for (b = 0; b < u->nb; b++) {
                    int const km = u->kmax[b];
                    unsigned char const hv = u->has_v[b];
                    float const dz = u->dz[b], pz = u->pz[b];
                    float32x4_t const vdz = vdupq_n_f32(dz);
                    if (km <= 1) {
                        for (j = 0; j < nlam; j++)
                            tot_d[j] += dz;
                        continue;
                    }
                    {
                        int const fast_p = (all_lo || pz == 0.0f);
                        float32x4_t const vpz = vdupq_n_f32(pz);
                        float32x4_t b0 = (pz == 0.0f) ? vdz : vfmaq_f32(vdz, vp0, vpz);
                        float32x4_t b1 = (pz == 0.0f) ? vdz : vfmaq_f32(vdz, vp1, vpz);
                        float32x4_t b2 = (pz == 0.0f) ? vdz : vfmaq_f32(vdz, vp2, vpz);
                        float32x4_t b3 = (pz == 0.0f) ? vdz : vfmaq_f32(vdz, vp3, vpz);
                        uint32x4_t i0 = vdupq_n_u32(0u), i1 = i0, i2 = i0, i3 = i0;
                        int     k, v;
                        for (v = 0; v < FQ_NV; v++) {
                            const float *restrict dv, *restrict fv, *restrict qv;
                            int     k_lo, k_hi;
                            uint32x4_t vidx;
                            if (v > 0 && !((hv >> v) & 1))
                                continue;
                            k_lo = (v == 0) ? 1 : (int) u->vk_lo[v][b];
                            k_hi = (v == 0) ? km : Min(km, (int) u->vk_hi[v][b]);
                            if (k_lo >= k_hi)
                                continue;
                            dv = u->dist[v][b];
                            fv = u->fb[v][b];
                            qv = (pz == 0.0f) ? fv : u->fbp[v][b];
                            vidx = vdupq_n_u32((uint32_t) ((v << 8) | k_lo));
                            if (fast_p) {
#define FQ_PB16_F(V_, Q_, L_) do { \
                                    float32x4_t const vd_ = vdupq_laneq_f32((V_), L_); \
                                    float32x4_t const c0_ = vfmaq_laneq_f32(vd_, vl0, (Q_), L_); \
                                    float32x4_t const c1_ = vfmaq_laneq_f32(vd_, vl1, (Q_), L_); \
                                    float32x4_t const c2_ = vfmaq_laneq_f32(vd_, vl2, (Q_), L_); \
                                    float32x4_t const c3_ = vfmaq_laneq_f32(vd_, vl3, (Q_), L_); \
                                    uint32x4_t const m0_ = vcltq_f32(c0_, b0), m1_ = vcltq_f32(c1_, b1); \
                                    uint32x4_t const m2_ = vcltq_f32(c2_, b2), m3_ = vcltq_f32(c3_, b3); \
                                    b0 = vbslq_f32(m0_, c0_, b0); i0 = vbslq_u32(m0_, vidx, i0); \
                                    b1 = vbslq_f32(m1_, c1_, b1); i1 = vbslq_u32(m1_, vidx, i1); \
                                    b2 = vbslq_f32(m2_, c2_, b2); i2 = vbslq_u32(m2_, vidx, i2); \
                                    b3 = vbslq_f32(m3_, c3_, b3); i3 = vbslq_u32(m3_, vidx, i3); \
                                    vidx = vaddq_u32(vidx, vone_u); \
                                } while (0)
                                for (k = k_lo; k + 3 < k_hi; k += 4) {
                                    float32x4_t const vdv = vld1q_f32(dv + k);
                                    float32x4_t const vqv = vld1q_f32(qv + k);
                                    FQ_PB16_F(vdv, vqv, 0);
                                    FQ_PB16_F(vdv, vqv, 1);
                                    FQ_PB16_F(vdv, vqv, 2);
                                    FQ_PB16_F(vdv, vqv, 3);
                                }
#undef FQ_PB16_F
                                for (; k < k_hi; k++) {
                                    float32x4_t const vd_ = vdupq_n_f32(dv[k]);
                                    float32x4_t const vq_ = vdupq_n_f32(qv[k]);
                                    float32x4_t const c0_ = vfmaq_f32(vd_, vl0, vq_), c1_ = vfmaq_f32(vd_, vl1, vq_);
                                    float32x4_t const c2_ = vfmaq_f32(vd_, vl2, vq_), c3_ = vfmaq_f32(vd_, vl3, vq_);
                                    uint32x4_t const m0_ = vcltq_f32(c0_, b0), m1_ = vcltq_f32(c1_, b1);
                                    uint32x4_t const m2_ = vcltq_f32(c2_, b2), m3_ = vcltq_f32(c3_, b3);
                                    b0 = vbslq_f32(m0_, c0_, b0); i0 = vbslq_u32(m0_, vidx, i0);
                                    b1 = vbslq_f32(m1_, c1_, b1); i1 = vbslq_u32(m1_, vidx, i1);
                                    b2 = vbslq_f32(m2_, c2_, b2); i2 = vbslq_u32(m2_, vidx, i2);
                                    b3 = vbslq_f32(m3_, c3_, b3); i3 = vbslq_u32(m3_, vidx, i3);
                                    vidx = vaddq_u32(vidx, vone_u);
                                }
                            }
                            else {
#define FQ_PB16_N(V_, F_, P_, L_) do { \
                                    float32x4_t const vd_ = vdupq_laneq_f32((V_), L_); \
                                    float32x4_t const c0_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vd0, (F_), L_), vp0, (P_), L_); \
                                    float32x4_t const c1_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vd1, (F_), L_), vp1, (P_), L_); \
                                    float32x4_t const c2_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vd2, (F_), L_), vp2, (P_), L_); \
                                    float32x4_t const c3_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vd3, (F_), L_), vp3, (P_), L_); \
                                    uint32x4_t const m0_ = vcltq_f32(c0_, b0), m1_ = vcltq_f32(c1_, b1); \
                                    uint32x4_t const m2_ = vcltq_f32(c2_, b2), m3_ = vcltq_f32(c3_, b3); \
                                    b0 = vbslq_f32(m0_, c0_, b0); i0 = vbslq_u32(m0_, vidx, i0); \
                                    b1 = vbslq_f32(m1_, c1_, b1); i1 = vbslq_u32(m1_, vidx, i1); \
                                    b2 = vbslq_f32(m2_, c2_, b2); i2 = vbslq_u32(m2_, vidx, i2); \
                                    b3 = vbslq_f32(m3_, c3_, b3); i3 = vbslq_u32(m3_, vidx, i3); \
                                    vidx = vaddq_u32(vidx, vone_u); \
                                } while (0)
                                for (k = k_lo; k + 3 < k_hi; k += 4) {
                                    float32x4_t const vdv = vld1q_f32(dv + k);
                                    float32x4_t const vfv = vld1q_f32(fv + k);
                                    float32x4_t const vpv = vld1q_f32(qv + k);
                                    FQ_PB16_N(vdv, vfv, vpv, 0);
                                    FQ_PB16_N(vdv, vfv, vpv, 1);
                                    FQ_PB16_N(vdv, vfv, vpv, 2);
                                    FQ_PB16_N(vdv, vfv, vpv, 3);
                                }
#undef FQ_PB16_N
                                for (; k < k_hi; k++) {
                                    float32x4_t const vd_ = vdupq_n_f32(dv[k]);
                                    float32x4_t const vf_ = vdupq_n_f32(fv[k]);
                                    float32x4_t const vp_ = vdupq_n_f32(qv[k]);
                                    float32x4_t const c0_ = vfmaq_f32(vfmaq_f32(vd_, vd0, vf_), vp0, vp_);
                                    float32x4_t const c1_ = vfmaq_f32(vfmaq_f32(vd_, vd1, vf_), vp1, vp_);
                                    float32x4_t const c2_ = vfmaq_f32(vfmaq_f32(vd_, vd2, vf_), vp2, vp_);
                                    float32x4_t const c3_ = vfmaq_f32(vfmaq_f32(vd_, vd3, vf_), vp3, vp_);
                                    uint32x4_t const m0_ = vcltq_f32(c0_, b0), m1_ = vcltq_f32(c1_, b1);
                                    uint32x4_t const m2_ = vcltq_f32(c2_, b2), m3_ = vcltq_f32(c3_, b3);
                                    b0 = vbslq_f32(m0_, c0_, b0); i0 = vbslq_u32(m0_, vidx, i0);
                                    b1 = vbslq_f32(m1_, c1_, b1); i1 = vbslq_u32(m1_, vidx, i1);
                                    b2 = vbslq_f32(m2_, c2_, b2); i2 = vbslq_u32(m2_, vidx, i2);
                                    b3 = vbslq_f32(m3_, c3_, b3); i3 = vbslq_u32(m3_, vidx, i3);
                                    vidx = vaddq_u32(vidx, vone_u);
                                }
                            }
                        }
                        {
                            uint32_t ia[16];
                            vst1q_u32(ia, i0); vst1q_u32(ia + 4, i1);
                            vst1q_u32(ia + 8, i2); vst1q_u32(ia + 12, i3);
                            for (j = 0; j < nlam; j++) {
                                uint32_t const w = ia[j];
                                if (w) {
                                    tot_b[j] += u->fb[w >> 8][b][w & 0xFFu];
                                    tot_d[j] += u->dist[w >> 8][b][w & 0xFFu];
                                }
                                else
                                    tot_d[j] += dz;
                            }
                        }
                    }
                }
            }
        for (j = 0; j < nlam; j++) {
            bits_out[j] = tot_b[j];
            D_out[j] = tot_d[j];
        }
        return;
    }
#endif
    float   lam_pad[8];
    float32x4_t vlam0, vlam1;
    float32x4_t tot_b0 = vdupq_n_f32(0.0f), tot_b1 = vdupq_n_f32(0.0f);
    float32x4_t tot_d0 = vdupq_n_f32(0.0f), tot_d1 = vdupq_n_f32(0.0f);
    int const two_vecs = (nlam > 4);
    for (j = 0; j < 8; j++)
        lam_pad[j] = (j < nlam) ? lams[j] : lams[nlam - 1];
    vlam0 = vld1q_f32(lam_pad);
    vlam1 = vld1q_f32(lam_pad + 4);
    for (gr = 0; gr < cfg->mode_gr; gr++)
        for (ch = 0; ch < cfg->channels_out; ch++) {
            const fq_unit *const u = &f->units[gr * 2 + ch];
            float const hcap = u->hcap_u;
            float32x4_t vlp0, vlp1, vdl0, vdl1;
            int     all_lo;
            int     b;
            if (!u->active)
                continue;
            all_lo = (hcap <= 0.0f);
            if (!all_lo) {
                all_lo = 1;
                for (j = 0; j < nlam; j++)
                    if (lams[j] > hcap) { all_lo = 0; break; }
            }
            if (all_lo) {
                vlp0 = vlam0;
                vlp1 = vlam1;
            }
            else {
                float32x4_t const vh = vdupq_n_f32(hcap);
                vlp0 = vminq_f32(vlam0, vh);
                vlp1 = vminq_f32(vlam1, vh);
            }
            vdl0 = vsubq_f32(vlam0, vlp0);
            vdl1 = vsubq_f32(vlam1, vlp1);
            for (b = 0; b < u->nb; b++) {
                int const km = u->kmax[b];
                unsigned char const hv = u->has_v[b];
                float const dz = u->dz[b], pz = u->pz[b];
                float32x4_t const vdz = vdupq_n_f32(dz);
                if (km <= 1) {
                    tot_d0 = vaddq_f32(tot_d0, vdz);
                    if (two_vecs) tot_d1 = vaddq_f32(tot_d1, vdz);
                    continue;
                }
                {
                    int const fast_p = (all_lo || pz == 0.0f);
                    float32x4_t best0a = (pz == 0.0f) ? vdz : vfmaq_f32(vdz, vlp0, vdupq_n_f32(pz));
                    float32x4_t best0b = best0a;
                    float32x4_t bb0a = vdupq_n_f32(0.0f), bd0a = vdz;
                    float32x4_t bb0b = bb0a, bd0b = vdz;
                    float32x4_t best1a = two_vecs ? ((pz == 0.0f) ? vdz : vfmaq_f32(vdz, vlp1, vdupq_n_f32(pz))) : vdz;
                    float32x4_t best1b = best1a;
                    float32x4_t bb1a = vdupq_n_f32(0.0f), bd1a = vdz;
                    float32x4_t bb1b = bb1a, bd1b = vdz;
                    int     k, v;
                    for (v = 0; v < FQ_NV; v++) {
                        const float *restrict dv, *restrict fv, *restrict qv, *restrict pv;
                        int     k_lo, k_hi;
                        if (v > 0 && !((hv >> v) & 1))
                            continue;
                        k_lo = (v == 0) ? 1 : (int) u->vk_lo[v][b];
                        k_hi = (v == 0) ? km : Min(km, (int) u->vk_hi[v][b]);
                        if (k_lo >= k_hi)
                            continue;
                        dv = u->dist[v][b];
                        fv = u->fb[v][b];
                        if (fast_p) {
                            qv = (pz == 0.0f) ? fv : u->fbp[v][b];
                            if (!two_vecs) {
                                for (k = k_lo; k + 1 < k_hi; k += 2) {
                                    float32x4_t const vda = vdupq_n_f32(dv[k]);
                                    float32x4_t const vdb = vdupq_n_f32(dv[k + 1]);
                                    float32x4_t const ca = vfmaq_f32(vda, vlam0, vdupq_n_f32(qv[k]));
                                    float32x4_t const cb = vfmaq_f32(vdb, vlam0, vdupq_n_f32(qv[k + 1]));
                                    uint32x4_t const ma = vcltq_f32(ca, best0a);
                                    uint32x4_t const mb = vcltq_f32(cb, best0b);
                                    best0a = vbslq_f32(ma, ca, best0a);
                                    best0b = vbslq_f32(mb, cb, best0b);
                                    bb0a = vbslq_f32(ma, vdupq_n_f32(fv[k]), bb0a);
                                    bb0b = vbslq_f32(mb, vdupq_n_f32(fv[k + 1]), bb0b);
                                    bd0a = vbslq_f32(ma, vda, bd0a);
                                    bd0b = vbslq_f32(mb, vdb, bd0b);
                                }
                                if (k < k_hi) {
                                    float32x4_t const vda = vdupq_n_f32(dv[k]);
                                    float32x4_t const ca = vfmaq_f32(vda, vlam0, vdupq_n_f32(qv[k]));
                                    uint32x4_t const ma = vcltq_f32(ca, best0a);
                                    best0a = vbslq_f32(ma, ca, best0a);
                                    bb0a = vbslq_f32(ma, vdupq_n_f32(fv[k]), bb0a);
                                    bd0a = vbslq_f32(ma, vda, bd0a);
                                }
                            }
                            else {
#ifdef FQ_A64
#define FQ_PB_STEP_A(V_, Q_, F_, L_) do { \
                                    float32x4_t const vd_ = vdupq_laneq_f32((V_), L_); \
                                    float32x4_t const vf_ = vdupq_laneq_f32((F_), L_); \
                                    float32x4_t const c0_ = vfmaq_laneq_f32(vd_, vlam0, (Q_), L_); \
                                    float32x4_t const c1_ = vfmaq_laneq_f32(vd_, vlam1, (Q_), L_); \
                                    uint32x4_t const m0_ = vcltq_f32(c0_, best0a); \
                                    uint32x4_t const m1_ = vcltq_f32(c1_, best1a); \
                                    best0a = vbslq_f32(m0_, c0_, best0a); \
                                    bb0a = vbslq_f32(m0_, vf_, bb0a); \
                                    bd0a = vbslq_f32(m0_, vd_, bd0a); \
                                    best1a = vbslq_f32(m1_, c1_, best1a); \
                                    bb1a = vbslq_f32(m1_, vf_, bb1a); \
                                    bd1a = vbslq_f32(m1_, vd_, bd1a); \
                                } while (0)
#define FQ_PB_STEP_B(V_, Q_, F_, L_) do { \
                                    float32x4_t const vd_ = vdupq_laneq_f32((V_), L_); \
                                    float32x4_t const vf_ = vdupq_laneq_f32((F_), L_); \
                                    float32x4_t const c0_ = vfmaq_laneq_f32(vd_, vlam0, (Q_), L_); \
                                    float32x4_t const c1_ = vfmaq_laneq_f32(vd_, vlam1, (Q_), L_); \
                                    uint32x4_t const m0_ = vcltq_f32(c0_, best0b); \
                                    uint32x4_t const m1_ = vcltq_f32(c1_, best1b); \
                                    best0b = vbslq_f32(m0_, c0_, best0b); \
                                    bb0b = vbslq_f32(m0_, vf_, bb0b); \
                                    bd0b = vbslq_f32(m0_, vd_, bd0b); \
                                    best1b = vbslq_f32(m1_, c1_, best1b); \
                                    bb1b = vbslq_f32(m1_, vf_, bb1b); \
                                    bd1b = vbslq_f32(m1_, vd_, bd1b); \
                                } while (0)
                                for (k = k_lo; k + 3 < k_hi; k += 4) {
                                    float32x4_t const vdv = vld1q_f32(dv + k);
                                    float32x4_t const vqv = vld1q_f32(qv + k);
                                    float32x4_t const vfv = vld1q_f32(fv + k);
                                    FQ_PB_STEP_A(vdv, vqv, vfv, 0);
                                    FQ_PB_STEP_B(vdv, vqv, vfv, 1);
                                    FQ_PB_STEP_A(vdv, vqv, vfv, 2);
                                    FQ_PB_STEP_B(vdv, vqv, vfv, 3);
                                }
#undef FQ_PB_STEP_A
#undef FQ_PB_STEP_B
                                for (; k < k_hi; k++) {
#else
                                for (k = k_lo; k + 1 < k_hi; k += 2) {
                                    float32x4_t const vda = vdupq_n_f32(dv[k]);
                                    float32x4_t const vdb = vdupq_n_f32(dv[k + 1]);
                                    float32x4_t const vqa = vdupq_n_f32(qv[k]);
                                    float32x4_t const vqb = vdupq_n_f32(qv[k + 1]);
                                    float32x4_t const vfa = vdupq_n_f32(fv[k]);
                                    float32x4_t const vfb = vdupq_n_f32(fv[k + 1]);
                                    float32x4_t const c0a = vfmaq_f32(vda, vlam0, vqa);
                                    float32x4_t const c0b = vfmaq_f32(vdb, vlam0, vqb);
                                    float32x4_t const c1a = vfmaq_f32(vda, vlam1, vqa);
                                    float32x4_t const c1b = vfmaq_f32(vdb, vlam1, vqb);
                                    uint32x4_t const m0a = vcltq_f32(c0a, best0a);
                                    uint32x4_t const m0b = vcltq_f32(c0b, best0b);
                                    uint32x4_t const m1a = vcltq_f32(c1a, best1a);
                                    uint32x4_t const m1b = vcltq_f32(c1b, best1b);
                                    best0a = vbslq_f32(m0a, c0a, best0a);
                                    best0b = vbslq_f32(m0b, c0b, best0b);
                                    bb0a = vbslq_f32(m0a, vfa, bb0a);
                                    bb0b = vbslq_f32(m0b, vfb, bb0b);
                                    bd0a = vbslq_f32(m0a, vda, bd0a);
                                    bd0b = vbslq_f32(m0b, vdb, bd0b);
                                    best1a = vbslq_f32(m1a, c1a, best1a);
                                    best1b = vbslq_f32(m1b, c1b, best1b);
                                    bb1a = vbslq_f32(m1a, vfa, bb1a);
                                    bb1b = vbslq_f32(m1b, vfb, bb1b);
                                    bd1a = vbslq_f32(m1a, vda, bd1a);
                                    bd1b = vbslq_f32(m1b, vdb, bd1b);
                                }
                                if (k < k_hi) {
#endif
                                    float32x4_t const vd = vdupq_n_f32(dv[k]);
                                    float32x4_t const vq = vdupq_n_f32(qv[k]);
                                    float32x4_t const vf = vdupq_n_f32(fv[k]);
                                    float32x4_t const c0 = vfmaq_f32(vd, vlam0, vq);
                                    float32x4_t const c1 = vfmaq_f32(vd, vlam1, vq);
                                    uint32x4_t const m0 = vcltq_f32(c0, best0a);
                                    uint32x4_t const m1 = vcltq_f32(c1, best1a);
                                    best0a = vbslq_f32(m0, c0, best0a);
                                    bb0a = vbslq_f32(m0, vf, bb0a);
                                    bd0a = vbslq_f32(m0, vd, bd0a);
                                    best1a = vbslq_f32(m1, c1, best1a);
                                    bb1a = vbslq_f32(m1, vf, bb1a);
                                    bd1a = vbslq_f32(m1, vd, bd1a);
                                }
                            }
                        }
                        else {
                            pv = u->fbp[v][b];
                            if (!two_vecs) {
#ifdef FQ_A64
#define FQ_PBN_1A(V_, F_, P_, L_) do {                                     float32x4_t const vd_ = vdupq_laneq_f32((V_), L_);                                     float32x4_t const vf_ = vdupq_laneq_f32((F_), L_);                                     float32x4_t const c0_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vdl0, (F_), L_), vlp0, (P_), L_);                                     uint32x4_t const m0_ = vcltq_f32(c0_, best0a);                                     best0a = vbslq_f32(m0_, c0_, best0a);                                     bb0a = vbslq_f32(m0_, vf_, bb0a);                                     bd0a = vbslq_f32(m0_, vd_, bd0a);                                 } while (0)
#define FQ_PBN_1B(V_, F_, P_, L_) do {                                     float32x4_t const vd_ = vdupq_laneq_f32((V_), L_);                                     float32x4_t const vf_ = vdupq_laneq_f32((F_), L_);                                     float32x4_t const c0_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vdl0, (F_), L_), vlp0, (P_), L_);                                     uint32x4_t const m0_ = vcltq_f32(c0_, best0b);                                     best0b = vbslq_f32(m0_, c0_, best0b);                                     bb0b = vbslq_f32(m0_, vf_, bb0b);                                     bd0b = vbslq_f32(m0_, vd_, bd0b);                                 } while (0)
                                for (k = k_lo; k + 3 < k_hi; k += 4) {
                                    float32x4_t const vdv = vld1q_f32(dv + k);
                                    float32x4_t const vfv = vld1q_f32(fv + k);
                                    float32x4_t const vpv = vld1q_f32(pv + k);
                                    FQ_PBN_1A(vdv, vfv, vpv, 0);
                                    FQ_PBN_1B(vdv, vfv, vpv, 1);
                                    FQ_PBN_1A(vdv, vfv, vpv, 2);
                                    FQ_PBN_1B(vdv, vfv, vpv, 3);
                                }
#undef FQ_PBN_1A
#undef FQ_PBN_1B
                                for (; k < k_hi; k++) {
#else
                                for (k = k_lo; k + 1 < k_hi; k += 2) {
                                    float32x4_t const vda = vdupq_n_f32(dv[k]);
                                    float32x4_t const vdb = vdupq_n_f32(dv[k + 1]);
                                    float32x4_t const vfa = vdupq_n_f32(fv[k]);
                                    float32x4_t const vfb = vdupq_n_f32(fv[k + 1]);
                                    float32x4_t const ca = vfmaq_f32(vfmaq_f32(vda, vdl0, vfa), vlp0, vdupq_n_f32(pv[k]));
                                    float32x4_t const cb = vfmaq_f32(vfmaq_f32(vdb, vdl0, vfb), vlp0, vdupq_n_f32(pv[k + 1]));
                                    uint32x4_t const ma = vcltq_f32(ca, best0a);
                                    uint32x4_t const mb = vcltq_f32(cb, best0b);
                                    best0a = vbslq_f32(ma, ca, best0a);
                                    best0b = vbslq_f32(mb, cb, best0b);
                                    bb0a = vbslq_f32(ma, vfa, bb0a);
                                    bb0b = vbslq_f32(mb, vfb, bb0b);
                                    bd0a = vbslq_f32(ma, vda, bd0a);
                                    bd0b = vbslq_f32(mb, vdb, bd0b);
                                }
                                if (k < k_hi) {
#endif
                                    float32x4_t const vda = vdupq_n_f32(dv[k]);
                                    float32x4_t const vfa = vdupq_n_f32(fv[k]);
                                    float32x4_t const ca = vfmaq_f32(vfmaq_f32(vda, vdl0, vfa), vlp0, vdupq_n_f32(pv[k]));
                                    uint32x4_t const ma = vcltq_f32(ca, best0a);
                                    best0a = vbslq_f32(ma, ca, best0a);
                                    bb0a = vbslq_f32(ma, vfa, bb0a);
                                    bd0a = vbslq_f32(ma, vda, bd0a);
                                }
                            }
                            else {
#ifdef FQ_A64
#define FQ_PBN_2A(V_, F_, P_, L_) do { \
                                    float32x4_t const vd_ = vdupq_laneq_f32((V_), L_); \
                                    float32x4_t const vf_ = vdupq_laneq_f32((F_), L_); \
                                    float32x4_t const c0_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vdl0, (F_), L_), vlp0, (P_), L_); \
                                    float32x4_t const c1_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vdl1, (F_), L_), vlp1, (P_), L_); \
                                    uint32x4_t const m0_ = vcltq_f32(c0_, best0a); \
                                    uint32x4_t const m1_ = vcltq_f32(c1_, best1a); \
                                    best0a = vbslq_f32(m0_, c0_, best0a); \
                                    bb0a = vbslq_f32(m0_, vf_, bb0a); \
                                    bd0a = vbslq_f32(m0_, vd_, bd0a); \
                                    best1a = vbslq_f32(m1_, c1_, best1a); \
                                    bb1a = vbslq_f32(m1_, vf_, bb1a); \
                                    bd1a = vbslq_f32(m1_, vd_, bd1a); \
                                } while (0)
#define FQ_PBN_2B(V_, F_, P_, L_) do { \
                                    float32x4_t const vd_ = vdupq_laneq_f32((V_), L_); \
                                    float32x4_t const vf_ = vdupq_laneq_f32((F_), L_); \
                                    float32x4_t const c0_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vdl0, (F_), L_), vlp0, (P_), L_); \
                                    float32x4_t const c1_ = vfmaq_laneq_f32(vfmaq_laneq_f32(vd_, vdl1, (F_), L_), vlp1, (P_), L_); \
                                    uint32x4_t const m0_ = vcltq_f32(c0_, best0b); \
                                    uint32x4_t const m1_ = vcltq_f32(c1_, best1b); \
                                    best0b = vbslq_f32(m0_, c0_, best0b); \
                                    bb0b = vbslq_f32(m0_, vf_, bb0b); \
                                    bd0b = vbslq_f32(m0_, vd_, bd0b); \
                                    best1b = vbslq_f32(m1_, c1_, best1b); \
                                    bb1b = vbslq_f32(m1_, vf_, bb1b); \
                                    bd1b = vbslq_f32(m1_, vd_, bd1b); \
                                } while (0)
                                for (k = k_lo; k + 3 < k_hi; k += 4) {
                                    float32x4_t const vdv = vld1q_f32(dv + k);
                                    float32x4_t const vfv = vld1q_f32(fv + k);
                                    float32x4_t const vpv = vld1q_f32(pv + k);
                                    FQ_PBN_2A(vdv, vfv, vpv, 0);
                                    FQ_PBN_2B(vdv, vfv, vpv, 1);
                                    FQ_PBN_2A(vdv, vfv, vpv, 2);
                                    FQ_PBN_2B(vdv, vfv, vpv, 3);
                                }
#undef FQ_PBN_2A
#undef FQ_PBN_2B
                                for (; k < k_hi; k++) {
                                    float32x4_t const vda = vdupq_n_f32(dv[k]);
                                    float32x4_t const vfa = vdupq_n_f32(fv[k]);
                                    float32x4_t const vpa = vdupq_n_f32(pv[k]);
                                    float32x4_t const c0a = vfmaq_f32(vfmaq_f32(vda, vdl0, vfa), vlp0, vpa);
                                    float32x4_t const c1a = vfmaq_f32(vfmaq_f32(vda, vdl1, vfa), vlp1, vpa);
                                    uint32x4_t const m0a = vcltq_f32(c0a, best0a);
                                    uint32x4_t const m1a = vcltq_f32(c1a, best1a);
                                    best0a = vbslq_f32(m0a, c0a, best0a);
                                    bb0a = vbslq_f32(m0a, vfa, bb0a);
                                    bd0a = vbslq_f32(m0a, vda, bd0a);
                                    best1a = vbslq_f32(m1a, c1a, best1a);
                                    bb1a = vbslq_f32(m1a, vfa, bb1a);
                                    bd1a = vbslq_f32(m1a, vda, bd1a);
                                }
#else
                                for (k = k_lo; k + 1 < k_hi; k += 2) {
                                    float32x4_t const vda = vdupq_n_f32(dv[k]);
                                    float32x4_t const vdb = vdupq_n_f32(dv[k + 1]);
                                    float32x4_t const vfa = vdupq_n_f32(fv[k]);
                                    float32x4_t const vfb = vdupq_n_f32(fv[k + 1]);
                                    float32x4_t const vpa = vdupq_n_f32(pv[k]);
                                    float32x4_t const vpb = vdupq_n_f32(pv[k + 1]);
                                    float32x4_t const c0a = vfmaq_f32(vfmaq_f32(vda, vdl0, vfa), vlp0, vpa);
                                    float32x4_t const c0b = vfmaq_f32(vfmaq_f32(vdb, vdl0, vfb), vlp0, vpb);
                                    float32x4_t const c1a = vfmaq_f32(vfmaq_f32(vda, vdl1, vfa), vlp1, vpa);
                                    float32x4_t const c1b = vfmaq_f32(vfmaq_f32(vdb, vdl1, vfb), vlp1, vpb);
                                    uint32x4_t const m0a = vcltq_f32(c0a, best0a);
                                    uint32x4_t const m0b = vcltq_f32(c0b, best0b);
                                    uint32x4_t const m1a = vcltq_f32(c1a, best1a);
                                    uint32x4_t const m1b = vcltq_f32(c1b, best1b);
                                    best0a = vbslq_f32(m0a, c0a, best0a);
                                    best0b = vbslq_f32(m0b, c0b, best0b);
                                    bb0a = vbslq_f32(m0a, vfa, bb0a);
                                    bb0b = vbslq_f32(m0b, vfb, bb0b);
                                    bd0a = vbslq_f32(m0a, vda, bd0a);
                                    bd0b = vbslq_f32(m0b, vdb, bd0b);
                                    best1a = vbslq_f32(m1a, c1a, best1a);
                                    best1b = vbslq_f32(m1b, c1b, best1b);
                                    bb1a = vbslq_f32(m1a, vfa, bb1a);
                                    bb1b = vbslq_f32(m1b, vfb, bb1b);
                                    bd1a = vbslq_f32(m1a, vda, bd1a);
                                    bd1b = vbslq_f32(m1b, vdb, bd1b);
                                }
                                if (k < k_hi) {
                                    float32x4_t const vd = vdupq_n_f32(dv[k]);
                                    float32x4_t const vf = vdupq_n_f32(fv[k]);
                                    float32x4_t const vp = vdupq_n_f32(pv[k]);
                                    float32x4_t const c0 = vfmaq_f32(vfmaq_f32(vd, vdl0, vf), vlp0, vp);
                                    float32x4_t const c1 = vfmaq_f32(vfmaq_f32(vd, vdl1, vf), vlp1, vp);
                                    uint32x4_t const m0 = vcltq_f32(c0, best0a);
                                    uint32x4_t const m1 = vcltq_f32(c1, best1a);
                                    best0a = vbslq_f32(m0, c0, best0a);
                                    bb0a = vbslq_f32(m0, vf, bb0a);
                                    bd0a = vbslq_f32(m0, vd, bd0a);
                                    best1a = vbslq_f32(m1, c1, best1a);
                                    bb1a = vbslq_f32(m1, vf, bb1a);
                                    bd1a = vbslq_f32(m1, vd, bd1a);
                                }
#endif
                            }
                        }
                    }
                    {
                        uint32x4_t const m0_win = vcltq_f32(best0b, best0a);
                        bb0a = vbslq_f32(m0_win, bb0b, bb0a);
                        bd0a = vbslq_f32(m0_win, bd0b, bd0a);
                    }
                    tot_b0 = vaddq_f32(tot_b0, bb0a);
                    tot_d0 = vaddq_f32(tot_d0, bd0a);
                    if (two_vecs) {
                        uint32x4_t const m1_win = vcltq_f32(best1b, best1a);
                        bb1a = vbslq_f32(m1_win, bb1b, bb1a);
                        bd1a = vbslq_f32(m1_win, bd1b, bd1a);
                        tot_b1 = vaddq_f32(tot_b1, bb1a);
                        tot_d1 = vaddq_f32(tot_d1, bd1a);
                    }
                }
            }
        }
    {
        float   b_tmp[8], d_tmp[8];
        vst1q_f32(b_tmp, tot_b0);
        vst1q_f32(d_tmp, tot_d0);
        if (two_vecs) {
            vst1q_f32(b_tmp + 4, tot_b1);
            vst1q_f32(d_tmp + 4, tot_d1);
        }
        for (j = 0; j < nlam; j++) {
            bits_out[j] = b_tmp[j];
            D_out[j] = d_tmp[j];
        }
    }
#ifdef FQ_CHECK
    for (j = 0; j < nlam; j++) {
        float   b_ref, D_ref;
        float const lam = lams[j];
        float const obj_b = D_out[j] + lam * bits_out[j];
        float   obj_r;
        fq_proxy_frame(gfc, fp, f, log2((double) lam), &b_ref, &D_ref);
        obj_r = D_ref + lam * b_ref;
        if (fabsf(obj_b - obj_r) > 2e-3f * (fabsf(obj_r) + 1e-5f)
            && fabsf(bits_out[j] - b_ref) > 4.0f) {
            fprintf(stderr, "flame: batch proxy mismatch b=%.1f vs %.1f D=%.6g vs %.6g obj=%.6g vs %.6g\n",
                    bits_out[j], b_ref, D_out[j], D_ref, obj_b, obj_r);
            abort();
        }
    }
#endif
#else
    for (j = 0; j < nlam; j++) {
        float const lam = lams[j];
        float   tb = 0.0f, tD = 0.0f;
        for (gr = 0; gr < cfg->mode_gr; gr++)
            for (ch = 0; ch < cfg->channels_out; ch++) {
                const fq_unit *const u = &f->units[gr * 2 + ch];
                float const hcap = u->hcap_u;
                float const lp = (hcap > 0.0f && lam > hcap) ? hcap : lam;
                int     b;
                if (!u->active)
                    continue;
                for (b = 0; b < u->nb; b++) {
                    int const km = u->kmax[b];
                    unsigned char const hv = u->has_v[b];
                    float   best = u->dz[b] + lp * u->pz[b], bb = 0.0f, bd = u->dz[b];
                    int     k, v;
                    for (v = 0; v < FQ_NV; v++) {
                        if (v > 0 && !((hv >> v) & 1))
                            continue;
                        for (k = 1; k < km; k++) {
                            float   c;
                            if (v > 0 && u->dist[v][b][k] >= FQ_BIG)
                                continue;
                            c = (u->pz[b] > 0.0f)
                                ? (u->dist[v][b][k] + (lam - lp) * u->fb[v][b][k] + lp * u->fbp[v][b][k])
                                : (u->dist[v][b][k] + lam * u->fb[v][b][k]);
                            if (c < best) {
                                best = c;
                                bb = u->fb[v][b][k];
                                bd = u->dist[v][b][k];
                            }
                        }
                    }
                    tb += bb;
                    tD += bd;
                }
            }
        bits_out[j] = tb;
        D_out[j] = tD;
    }
#endif
}

/* the lambda at which the curve of the frame has the given bits */
static double
fq_curve_l2(const fq_frame * f, int bits)
{
    int     j;
    if (bits >= f->pt_bits[0])
        return f->pt_l2[0];
    for (j = 0; j + 1 < f->npts; j++)
        if (bits >= f->pt_bits[j + 1]) {
            double const t = (double) (f->pt_bits[j] - bits) / (f->pt_bits[j] - f->pt_bits[j + 1]);
            return f->pt_l2[j] + t * (f->pt_l2[j + 1] - f->pt_l2[j]);
        }
    return f->pt_l2[f->npts - 1];
}

/*
 * Estimates the rate-distortion curve of a frame for the plan. l2c is where
 * the last frame used about its own bits; the frame may be very different
 * (after a pause, for example), so the start is first moved to where the frame
 * can be coded at all. The frame is quantized there, and the rest of the curve
 * is what fq_proxy_frame() says, scaled to agree with the quantization at the
 * start. The samples go down to maxbits, or to where the tables end if the
 * frame is unlikely to get more bits than it has there, and up to almost no
 * bits; they are dense near the start and sparse far from it.
 */
static void
fq_frame_points(const lame_internal_flags * gfc, const flame_params_t * fp, fq_scratch * sc, fq_frame * f,
                double l2c, int maxbits, float proxy_b_ratio, float proxy_D_ratio, double *l2_mean)
{
    float   tl2[FQ_PTS], tD[FQ_PTS], D;
    int     tb[FQ_PTS], n = 0, i = 1, nd = 0, b;
    int const half = FQ_PTS / 2 - 1;
    int const lowbits = f->mean_bits / 10;
    float const topbits = 1.50f;
    float   dl2[FQ_PTS], dD[FQ_PTS];
    int     db[FQ_PTS];
    double  l2 = l2c, start = l2c;
    float const rb = proxy_b_ratio, rD = proxy_D_ratio;
    float   pb, pD;
    (void) sc;

    /* Fast path: batch start + up to 7 downward + up to 8 upward lambdas in ONE 16-lambda NEON pass! */
    int     up_pre = 0, up_i_next = 0;
    double  up_l2_next = start + fp->ptstep;
    double  up_l2_buf[8];
    float   up_bp_buf[8], up_bD_buf[8];
    {
        float   blams[16], bp[16], bD[16];
        double  bl2_v[16];
        int     nb = 1, n_dn = 1, bi;
        bl2_v[0] = start;
        blams[0] = (float) pow(2.0, start);
        l2 = start - fp->ptstep;
        i = 1;
        while (n_dn < 8 && i < half && l2 >= start - (half - 1) * fp->ptstep - 1e-9 && l2 >= f->l2_floor) {
            bl2_v[n_dn] = l2;
            blams[n_dn] = (float) pow(2.0, l2);
            n_dn++;
            i++;
            l2 -= fp->ptstep * (i > FQ_DENSE ? FQ_SPARSE : 1);
        }
        nb = n_dn;
#if defined(FQ_NEON) && defined(FQ_A64)
        {
            double  ul2 = start + fp->ptstep;
            int     ui = 0;
            while (up_pre < 8 && ui < half && ul2 <= start + half * fp->ptstep + 1e-9) {
                up_l2_buf[up_pre] = ul2;
                blams[nb] = (float) pow(2.0, ul2);
                nb++;
                up_pre++;
                ui++;
                ul2 += fp->ptstep * (ui >= FQ_DENSE ? FQ_SPARSE : 1);
            }
            up_i_next = ui;
            up_l2_next = ul2;
        }
#endif
        fq_proxy_frame_batch(gfc, fp, f, blams, nb, bp, bD);
        b = (int) (bp[0] * rb + 0.5f);
        D = bD[0] * rD;
        if (b <= maxbits && (b > 0 || D <= 0.0f)) {
            dl2[0] = (float) start;
            db[0] = b;
            dD[0] = D;
            nd = 1;
            if (b > 0 && b < maxbits) {
                for (bi = 1; bi < n_dn; bi++) {
                    b = (int) (bp[bi] * rb);
                    D = bD[bi] * rD;
                    dl2[nd] = (float) bl2_v[bi];
                    db[nd] = b;
                    dD[nd] = D;
                    nd++;
                    if (b >= maxbits || b <= 0)
                        break;
                }
            }
            for (bi = 0; bi < up_pre; bi++) {
                up_bp_buf[bi] = bp[n_dn + bi];
                up_bD_buf[bi] = bD[n_dn + bi];
            }
        }
        else {
            up_pre = 0;
            /* Rare case: start exceeded maxbits or coded to 0 bits on audible frame; adjust start */
            if (b > maxbits) {
                while (b > maxbits && start < 40) {
                    float   lam_s;
                    start += (b > 2 * maxbits) ? 4 : 1;
                    lam_s = (float) pow(2.0, start);
                    fq_proxy_frame_batch(gfc, fp, f, &lam_s, 1, &pb, &pD);
                    b = (int) (pb * rb + 0.5f);
                    D = pD * rD;
                }
            }
            else if (b == 0 && D > 0.0f) {
                double  lo_start = start;
                while (lo_start > -24 && b == 0) {
                    float   lam_s;
                    lo_start -= 4;
                    if (lo_start < f->l2_floor)
                        (void) fq_extend(gfc, fp, f, Min(lo_start, f->l2_floor - FQ_DEEPER));
                    lam_s = (float) pow(2.0, lo_start);
                    fq_proxy_frame_batch(gfc, fp, f, &lam_s, 1, &pb, &pD);
                    b = (int) (pb * rb + 0.5f);
                    D = pD * rD;
                    if (b > maxbits) {
                        double  a = lo_start, c = lo_start + 4;
                        lo_start = c;
                        for (bi = 0; bi < 4; bi++) {
                            double const m = 0.5 * (a + c);
                            float   lam_m = (float) pow(2.0, m);
                            int     bm;
                            fq_proxy_frame_batch(gfc, fp, f, &lam_m, 1, &pb, &pD);
                            bm = (int) (pb * rb + 0.5f);
                            if (bm <= maxbits && bm > 0) { lo_start = m; c = m; }
                            else if (bm > maxbits) a = m;
                            else c = m;
                        }
                        lam_s = (float) pow(2.0, lo_start);
                        fq_proxy_frame_batch(gfc, fp, f, &lam_s, 1, &pb, &pD);
                        b = (int) (pb * rb + 0.5f);
                        D = pD * rD;
                        break;
                    }
                }
                start = lo_start;
            }
            dl2[0] = (float) start;
            db[0] = b;
            dD[0] = D;
            nd = 1;
            l2 = start - fp->ptstep;
            i = 1;
        }
    }
    /* remaining downwards in lambda: more bits (evaluated in 8-lambda NEON batches!) */
    while (nd > 0 && i < half && b < maxbits && b > 0 && l2 >= start - (half - 1) * fp->ptstep - 1e-9) {
        float   blams[8], bp[8], bD[8];
        double  bl2_v[8];
        int     nb = 0, bi;
        if (l2 < f->l2_floor) {
            if (b >= maxbits || b >= topbits * f->mean_bits || !fq_extend(gfc, fp, f, Min(l2, f->l2_floor - FQ_DEEPER)))
                break;
        }
        while (nb < 8 && i < half && l2 >= start - (half - 1) * fp->ptstep - 1e-9 && l2 >= f->l2_floor) {
            bl2_v[nb] = l2;
            blams[nb] = (float) pow(2.0, l2);
            nb++;
            i++;
            l2 -= fp->ptstep * (i > FQ_DENSE ? FQ_SPARSE : 1);
        }
        if (nb == 0)
            break;
        fq_proxy_frame_batch(gfc, fp, f, blams, nb, bp, bD);
        for (bi = 0; bi < nb; bi++) {
            b = (int) (bp[bi] * rb);
            D = bD[bi] * rD;
            dl2[nd] = (float) bl2_v[bi];
            db[nd] = b;
            dD[nd] = D;
            nd++;
            if (b >= maxbits || b <= 0)
                break;
        }
    }
    for (i = nd - 1; i >= 0; i--) {
        tl2[n] = dl2[i];
        tb[n] = db[i];
        tD[n] = dD[i];
        n++;
    }
    /* upwards: fewer bits (consume pre-batched 8 upward points first, then 8-lambda batches!) */
    b = nd > 0 ? db[0] : maxbits;
    l2 = start + fp->ptstep;
    i = 0;
    if (up_pre > 0 && b > lowbits) {
        int     bi;
        for (bi = 0; bi < up_pre; bi++) {
            b = (int) (up_bp_buf[bi] * rb);
            D = up_bD_buf[bi] * rD;
            tl2[n] = (float) up_l2_buf[bi];
            tb[n] = b;
            tD[n] = D;
            n++;
            if (b <= lowbits)
                break;
        }
        i = up_i_next;
        l2 = up_l2_next;
    }
    while (i < half && b > lowbits && l2 <= start + half * fp->ptstep + 1e-9) {
        float   blams[8], bp[8], bD[8];
        double  bl2_v[8];
        int     nb = 0, bi;
        while (nb < 8 && i < half && l2 <= start + half * fp->ptstep + 1e-9) {
            bl2_v[nb] = l2;
            blams[nb] = (float) pow(2.0, l2);
            nb++;
            i++;
            l2 += fp->ptstep * (i >= FQ_DENSE ? FQ_SPARSE : 1);
        }
        fq_proxy_frame_batch(gfc, fp, f, blams, nb, bp, bD);
        for (bi = 0; bi < nb; bi++) {
            b = (int) (bp[bi] * rb);
            D = bD[bi] * rD;
            tl2[n] = (float) bl2_v[bi];
            tb[n] = b;
            tD[n] = D;
            n++;
            if (b <= lowbits)
                break;
        }
    }
    /* keep the points on which bits strictly descend and D ascends */
    f->npts = 0;
    for (i = 0; i < n; i++) {
        int const j = f->npts;
        if (j > 0 && (tb[i] >= f->pt_bits[j - 1] || tD[i] <= f->pt_D[j - 1]))
            continue;
        f->pt_l2[j] = tl2[i];
        f->pt_bits[j] = tb[i];
        f->pt_D[j] = tD[i];
        f->npts++;
    }
    if (f->npts == 0) {
        /* no sample could be coded; the solver searches the whole range */
        f->pt_l2[0] = 40;
        f->pt_bits[0] = 0;
        f->pt_D[0] = 0;
        f->npts = 1;
        f->unsampled = 1;
    }
    else
        f->unsampled = 0;
    /* Between two points the bits are taken as linear and the distortion as
       geometric (it falls by about the same factor for every bit added),
       which lets the points be far apart. */
    f->nsub = 0;
    for (i = 0; i < f->npts; i++) {
        int const sub = (i + 1 < f->npts) ? FQ_SUB : 1;
        int     k;
        for (k = 0; k < sub; k++) {
            int     sb = f->pt_bits[i];
            float   sD = f->pt_D[i];
            if (k) {
                float const t = (float) k / sub;
                sb += (int) (t * (f->pt_bits[i + 1] - f->pt_bits[i]));
                if (sD > 0 && f->pt_D[i + 1] > 0)
                    sD = (sub == 2) ? sqrtf(sD * f->pt_D[i + 1]) : (sD * powf(f->pt_D[i + 1] / sD, t));
                else
                    sD += t * (f->pt_D[i + 1] - sD);
            }
            f->sub_bits[f->nsub] = sb;
            f->sub_D[f->nsub] = sD;
            f->nsub++;
        }
    }
    /* Precompute deduplicated reservoir-DP shift/D tables once per frame for all 4 grids */
    f->dp_R = -1;
    if (f->resv_max_f >= 8) {
        int const R = f->resv_max_f / 8;
        int const R2 = R / 2, R4 = R2 / 2, R8 = R4 / 2, R16 = R8 / 2;
        int     np16 = 0, np8 = 0, np4 = 0, np2 = 0, j;
        for (j = 0; j < f->npts; j++) {
            int const bits = f->pt_bits[j];
            float const Dj = f->pt_D[j];
            int const diff = f->mean_bits - bits;
            int     s16 = (diff >= 0) ? (diff >> 7) : -((-diff + 127) >> 7);
            int     s8 = (diff >= 0) ? (diff >> 6) : -((-diff + 63) >> 6);
            int     s4 = (diff >= 0) ? (diff >> 5) : -((-diff + 31) >> 5);
            if (s16 > R16 + 1) s16 = R16 + 1;
            if (s16 < -(R16 + 1)) s16 = -(R16 + 1);
            if (np16 > 0 && f->p16_shift[np16 - 1] == s16) {
                if (Dj < f->p16_D[np16 - 1]) f->p16_D[np16 - 1] = Dj;
            }
            else {
                f->p16_shift[np16] = (int16_t) s16;
                f->p16_D[np16] = Dj;
                np16++;
            }
            if (s8 > R8 + 1) s8 = R8 + 1;
            if (s8 < -(R8 + 1)) s8 = -(R8 + 1);
            if (np8 > 0 && f->p8_shift[np8 - 1] == s8) {
                if (Dj < f->p8_D[np8 - 1]) f->p8_D[np8 - 1] = Dj;
            }
            else {
                f->p8_shift[np8] = (int16_t) s8;
                f->p8_D[np8] = Dj;
                np8++;
            }
            if (s4 > R4 + 1) s4 = R4 + 1;
            if (s4 < -(R4 + 1)) s4 = -(R4 + 1);
            if (np4 > 0 && f->p4_shift[np4 - 1] == s4) {
                if (Dj < f->p4_D[np4 - 1]) f->p4_D[np4 - 1] = Dj;
            }
            else {
                f->p4_shift[np4] = (int16_t) s4;
                f->p4_D[np4] = Dj;
                np4++;
            }
        }
        for (j = 0; j < f->nsub; j++) {
            int const bits = f->sub_bits[j];
            float const Dj = f->sub_D[j];
            int const diff = f->mean_bits - bits;
            int     s2 = (diff >= 0) ? (diff >> 4) : -((-diff + 15) >> 4);
            if (s2 > R2 + 1) s2 = R2 + 1;
            if (s2 < -(R2 + 1)) s2 = -(R2 + 1);
            if (np2 > 0 && f->p2_shift[np2 - 1] == s2) {
                if (Dj < f->p2_D[np2 - 1]) f->p2_D[np2 - 1] = Dj;
            }
            else {
                f->p2_shift[np2] = (int16_t) s2;
                f->p2_D[np2] = Dj;
                np2++;
            }
        }
        f->np16 = np16;
        f->np8 = np8;
        f->np4 = np4;
        f->np2 = np2;
        f->dp_R = R;
    }
    /* the lambda at which the frame uses its own bits. A frame that needs
       fewer bits than that everywhere (near silence) says nothing about it. */
    *l2_mean = l2c;
    if (f->pt_bits[0] > f->mean_bits)
        for (i = 0; i < f->npts; i++) {
            if (f->pt_bits[i] <= f->mean_bits) {
                *l2_mean = f->pt_l2[i];
                break;
            }
            *l2_mean = f->pt_l2[i] + fp->ptstep;
        }
    else if (f->npts > 1 && f->pt_l2[0] < l2c - 1 && f->pt_bits[0] > f->mean_bits / 4
             && f->pt_bits[0] > f->pt_bits[1] + f->pt_bits[1] / 16)
        /* The samples end before the frame uses its own bits, and it was
           still gaining there: this is not near silence, the bitrate is high
           for the material. The next frame looks further down. */
        *l2_mean = f->pt_l2[0];
}

static void
fq_build_dp_tables(fq_frame * f, int R)
{
    int const R2 = R / 2, R4 = R2 / 2, R8 = R4 / 2, R16 = R8 / 2;
    int     np16 = 0, np8 = 0, np4 = 0, np2 = 0, j;
    for (j = 0; j < f->npts; j++) {
        int const bits = f->pt_bits[j];
        float const Dj = f->pt_D[j];
        int const diff = f->mean_bits - bits;
        int     s16 = (diff >= 0) ? (diff >> 7) : -((-diff + 127) >> 7);
        int     s8 = (diff >= 0) ? (diff >> 6) : -((-diff + 63) >> 6);
        int     s4 = (diff >= 0) ? (diff >> 5) : -((-diff + 31) >> 5);
        if (s16 > R16 + 1) s16 = R16 + 1;
        if (s16 < -(R16 + 1)) s16 = -(R16 + 1);
        if (np16 > 0 && f->p16_shift[np16 - 1] == s16) {
            if (Dj < f->p16_D[np16 - 1]) f->p16_D[np16 - 1] = Dj;
        }
        else {
            f->p16_shift[np16] = (int16_t) s16;
            f->p16_D[np16] = Dj;
            np16++;
        }
        if (s8 > R8 + 1) s8 = R8 + 1;
        if (s8 < -(R8 + 1)) s8 = -(R8 + 1);
        if (np8 > 0 && f->p8_shift[np8 - 1] == s8) {
            if (Dj < f->p8_D[np8 - 1]) f->p8_D[np8 - 1] = Dj;
        }
        else {
            f->p8_shift[np8] = (int16_t) s8;
            f->p8_D[np8] = Dj;
            np8++;
        }
        if (s4 > R4 + 1) s4 = R4 + 1;
        if (s4 < -(R4 + 1)) s4 = -(R4 + 1);
        if (np4 > 0 && f->p4_shift[np4 - 1] == s4) {
            if (Dj < f->p4_D[np4 - 1]) f->p4_D[np4 - 1] = Dj;
        }
        else {
            f->p4_shift[np4] = (int16_t) s4;
            f->p4_D[np4] = Dj;
            np4++;
        }
    }
    for (j = 0; j < f->nsub; j++) {
        int const bits = f->sub_bits[j];
        float const Dj = f->sub_D[j];
        int const diff = f->mean_bits - bits;
        int     s2 = (diff >= 0) ? (diff >> 4) : -((-diff + 15) >> 4);
        if (s2 > R2 + 1) s2 = R2 + 1;
        if (s2 < -(R2 + 1)) s2 = -(R2 + 1);
        if (np2 > 0 && f->p2_shift[np2 - 1] == s2) {
            if (Dj < f->p2_D[np2 - 1]) f->p2_D[np2 - 1] = Dj;
        }
        else {
            f->p2_shift[np2] = (int16_t) s2;
            f->p2_D[np2] = Dj;
            np2++;
        }
    }
    f->np16 = np16;
    f->np8 = np8;
    f->np4 = np4;
    f->np2 = np2;
    f->dp_R = R;
}

/* Streaming range-pruned 8-wide NEON min-plus DP step (100% bit-exact):
   keeps j-outer / r-inner sequential streaming over vp while skipping infeasible r < -pshift[j]. */
static inline void
fq_dp_step(const float *restrict vp, int rcap, const int16_t *restrict pshift, const float *restrict pD,
           int np, int R_lim, float *restrict vc)
{
    int     r, j;
    (void) rcap;
#ifdef FQ_NEON
    {
        float32x4_t const vbig = vdupq_n_f32(FQ_BIG);
        for (r = 0; r + 8 <= R_lim + 1; r += 8) {
            vst1q_f32(vc + r, vbig);
            vst1q_f32(vc + r + 4, vbig);
        }
        for (; r <= R_lim; r++)
            vc[r] = FQ_BIG;
    }
    for (j = 0; j + 4 <= np; j += 4) {
        int const s0 = (int) pshift[j], s1 = (int) pshift[j + 1];
        int const s2 = (int) pshift[j + 2], s3 = (int) pshift[j + 3];
        int     smax = s0;
        int     r_lo;
        if (s1 > smax) smax = s1;
        if (s2 > smax) smax = s2;
        if (s3 > smax) smax = s3;
        r_lo = (smax < 0) ? (-smax) : 0;
        if (r_lo > R_lim)
            continue;
        r_lo &= ~7;
        {
            const float *restrict a0 = vp + s0, *restrict a1 = vp + s1;
            const float *restrict a2 = vp + s2, *restrict a3 = vp + s3;
            float const D0 = pD[j], D1 = pD[j + 1], D2 = pD[j + 2], D3 = pD[j + 3];
            float32x4_t const vD0 = vdupq_n_f32(D0), vD1 = vdupq_n_f32(D1);
            float32x4_t const vD2 = vdupq_n_f32(D2), vD3 = vdupq_n_f32(D3);
            for (r = r_lo; r + 8 <= R_lim + 1; r += 8) {
                float32x4_t v_lo = vld1q_f32(vc + r);
                float32x4_t v_hi = vld1q_f32(vc + r + 4);
                v_lo = vminq_f32(v_lo, vaddq_f32(vD0, vld1q_f32(a0 + r)));
                v_hi = vminq_f32(v_hi, vaddq_f32(vD0, vld1q_f32(a0 + r + 4)));
                v_lo = vminq_f32(v_lo, vaddq_f32(vD1, vld1q_f32(a1 + r)));
                v_hi = vminq_f32(v_hi, vaddq_f32(vD1, vld1q_f32(a1 + r + 4)));
                v_lo = vminq_f32(v_lo, vaddq_f32(vD2, vld1q_f32(a2 + r)));
                v_hi = vminq_f32(v_hi, vaddq_f32(vD2, vld1q_f32(a2 + r + 4)));
                v_lo = vminq_f32(v_lo, vaddq_f32(vD3, vld1q_f32(a3 + r)));
                v_hi = vminq_f32(v_hi, vaddq_f32(vD3, vld1q_f32(a3 + r + 4)));
                vst1q_f32(vc + r, v_lo);
                vst1q_f32(vc + r + 4, v_hi);
            }
            for (; r <= R_lim; r++) {
                float   v = vc[r];
                float const v0 = D0 + a0[r], v1 = D1 + a1[r], v2 = D2 + a2[r], v3 = D3 + a3[r];
                v = v0 < v ? v0 : v; v = v1 < v ? v1 : v;
                v = v2 < v ? v2 : v; v = v3 < v ? v3 : v;
                vc[r] = v;
            }
        }
    }
    for (; j < np; j++) {
        int const s0 = (int) pshift[j];
        int const r_lo = (s0 < 0) ? (-s0) : 0;
        const float *restrict a0 = vp + s0;
        float const D0 = pD[j];
        for (r = r_lo; r <= R_lim; r++) {
            float const v0 = D0 + a0[r];
            vc[r] = v0 < vc[r] ? v0 : vc[r];
        }
    }
#else
    for (r = 0; r <= R_lim; r++)
        vc[r] = FQ_BIG;
    for (j = 0; j < np; j++) {
        int const s0 = (int) pshift[j];
        int const r_lo = (s0 < 0) ? (-s0) : 0;
        const float *restrict a0 = vp + s0;
        float const D0 = pD[j];
        for (r = r_lo; r <= R_lim; r++) {
            float const v0 = D0 + a0[r];
            vc[r] = v0 < vc[r] ? v0 : vc[r];
        }
    }
#endif
}

static inline void
fq_vp_fill(float *restrict vp, const float *restrict Vn, int rcap, int R_lim)
{
    int     r;
    float const vcap = Vn[rcap];
    int const hi = 2 * R_lim + 1;
#ifdef FQ_NEON
    for (r = 0; r + 4 <= rcap + 1; r += 4)
        vst1q_f32(vp + r, vld1q_f32(Vn + r));
    for (; r <= rcap; r++)
        vp[r] = Vn[r];
    {
        float32x4_t const vv = vdupq_n_f32(vcap);
        for (; r + 4 <= hi + 1; r += 4)
            vst1q_f32(vp + r, vv);
    }
    for (; r <= hi; r++)
        vp[r] = vcap;
#else
    memcpy(vp, Vn, (size_t) (rcap + 1) * sizeof(float));
    for (r = rcap + 1; r <= hi; r++)
        vp[r] = vcap;
#endif
}

/* plans the reservoir over the queued frames; returns the bits the first frame may use */
static int
fq_plan(fq_state * st, int resv_bits, int resv_max)
{
    int const R = resv_max / 8;
    int const R2 = R / 2;
    int const R4 = R2 / 2;
    int const R8 = R4 / 2;
    int const R16 = R8 / 2;
    int     n = st->count;
    while (n > 1 && !st->q[(st->head + n - 1) % st->cap].built)
        n--;
    float const lam_end = (float) pow(2.0, st->l2_last) * st->p.endval;
    float  *Vn = st->V[0], *Vc = st->V[1];
    float  *restrict vp = st->Vp + (R + 1);
    int     i, r, budget = 0;
    int const r0 = Min(resv_bits, resv_max) / 8;
    int const use_r4 = (R4 >= 16 && n > 5);
    int const use_r8 = (use_r4 && R8 >= 16 && n > 10);
    int const use_r16 = (use_r8 && R16 >= 16 && n > 18);
    int const i_split = use_r4 ? 3 : (n - 1);
    int const i_split8 = use_r8 ? 8 : (n - 1);
    int const i_split16 = use_r16 ? 16 : (n - 1);

    /* Fill negative-reservoir sentinel padding ONCE for all frames and tiers */
    {
        int const neg_n = R2 + 2;
#ifdef FQ_NEON
        float32x4_t const vbig = vdupq_n_f32(FQ_BIG);
        int     nr = -neg_n;
        for (; nr + 4 <= 0; nr += 4)
            vst1q_f32(vp + nr, vbig);
        for (; nr < 0; nr++)
            vp[nr] = FQ_BIG;
#else
        for (r = -neg_n; r < 0; r++)
            vp[r] = FQ_BIG;
#endif
    }

    /* 4-tier reservoir DP with precomputed per-frame shift/D tables:
       - Far frames i = n-1..17:   16-byte (128-bit) grid (R16 states)
       - Distant frames i = 16..9:  8-byte (64-bit)  grid (R8 states)
       - Medium frames i = 8..4:    4-byte (32-bit)  grid (R4 states)
       - Near frames i = 3..1:      2-byte (16-bit)  grid (R2 states)
       - Frame 0:                   1-byte (8-bit)   resolution (R states) */
    if (use_r4) {
        if (use_r8) {
            if (use_r16) {
                for (r = 0; r <= R16; r++)
                    Vn[r] = -lam_end * 128.0f * r;
                for (i = n - 1; i > i_split16; i--) {
                    fq_frame *const f = &st->q[(st->head + i) % st->cap];
                    int const rcap16 = (st->p.reset_frame > 0 && st->nout + i == st->p.reset_frame - 1) ? 0 : R16;
                    if (f->dp_R != R)
                        fq_build_dp_tables(f, R);
                    fq_vp_fill(vp, Vn, rcap16, R16);
                    fq_dp_step(vp, rcap16, f->p16_shift, f->p16_D, f->np16, R16, Vc);
                    if (Vc[0] >= FQ_BIG) {
                        float const D = f->pt_D[f->npts - 1];
                        int const need = f->pt_bits[f->npts - 1];
                        float const inv_n = 4.0f / (float) Max(need, 1);
                        for (r = 0; r <= R16 && Vc[r] >= FQ_BIG; r++) {
                            int const avail = f->mean_bits + 128 * r;
                            Vc[r] = D * (1.0f + (need - avail) * inv_n) + Vn[0];
                        }
                    }
                    {
                        float  *const t = Vn;
                        Vn = Vc;
                        Vc = t;
                    }
                }
                /* Expand 16-byte Vn[0..R16] to 8-byte Vc[0..R8] */
                for (r = 0; r <= R8; r++) {
                    int const k = r >> 1;
                    if ((r & 1) == 0)
                        Vc[r] = (k <= R16) ? Vn[k] : (Vn[R16] + (float) (k - R16) * (Vn[R16] - Vn[R16 - 1]));
                    else if (k + 1 <= R16)
                        Vc[r] = 0.5f * (Vn[k] + Vn[k + 1]);
                    else
                        Vc[r] = Vn[R16] + 0.5f * (Vn[R16] - Vn[R16 - 1]);
                }
                {
                    float  *const t = Vn;
                    Vn = Vc;
                    Vc = t;
                }
            }
            else {
                for (r = 0; r <= R8; r++)
                    Vn[r] = -lam_end * 64.0f * r;
            }
            for (i = i_split16; i > i_split8; i--) {
                fq_frame *const f = &st->q[(st->head + i) % st->cap];
                int const rcap8 = (st->p.reset_frame > 0 && st->nout + i == st->p.reset_frame - 1) ? 0 : R8;
                if (f->dp_R != R)
                    fq_build_dp_tables(f, R);
                fq_vp_fill(vp, Vn, rcap8, R8);
                fq_dp_step(vp, rcap8, f->p8_shift, f->p8_D, f->np8, R8, Vc);
                if (Vc[0] >= FQ_BIG) {
                    float const D = f->pt_D[f->npts - 1];
                    int const need = f->pt_bits[f->npts - 1];
                    float const inv_n = 4.0f / (float) Max(need, 1);
                    for (r = 0; r <= R8 && Vc[r] >= FQ_BIG; r++) {
                        int const avail = f->mean_bits + 64 * r;
                        Vc[r] = D * (1.0f + (need - avail) * inv_n) + Vn[0];
                    }
                }
                {
                    float  *const t = Vn;
                    Vn = Vc;
                    Vc = t;
                }
            }
            /* Expand 8-byte Vn[0..R8] to 4-byte Vc[0..R4] */
            for (r = 0; r <= R4; r++) {
                int const k = r >> 1;
                if ((r & 1) == 0)
                    Vc[r] = (k <= R8) ? Vn[k] : (Vn[R8] + (float) (k - R8) * (Vn[R8] - Vn[R8 - 1]));
                else if (k + 1 <= R8)
                    Vc[r] = 0.5f * (Vn[k] + Vn[k + 1]);
                else
                    Vc[r] = Vn[R8] + 0.5f * (Vn[R8] - Vn[R8 - 1]);
            }
            {
                float  *const t = Vn;
                Vn = Vc;
                Vc = t;
            }
        }
        else {
            for (r = 0; r <= R4; r++)
                Vn[r] = -lam_end * 32.0f * r;
        }
        for (i = i_split8; i > i_split; i--) {
            fq_frame *const f = &st->q[(st->head + i) % st->cap];
            int const rcap4 = (st->p.reset_frame > 0 && st->nout + i == st->p.reset_frame - 1) ? 0 : R4;
            if (f->dp_R != R)
                fq_build_dp_tables(f, R);
            fq_vp_fill(vp, Vn, rcap4, R4);
            fq_dp_step(vp, rcap4, f->p4_shift, f->p4_D, f->np4, R4, Vc);
            if (Vc[0] >= FQ_BIG) {
                float const D = f->pt_D[f->npts - 1];
                int const need = f->pt_bits[f->npts - 1];
                float const inv_n = 4.0f / (float) Max(need, 1);
                for (r = 0; r <= R4 && Vc[r] >= FQ_BIG; r++) {
                    int const avail = f->mean_bits + 32 * r;
                    Vc[r] = D * (1.0f + (need - avail) * inv_n) + Vn[0];
                }
            }
            {
                float  *const t = Vn;
                Vn = Vc;
                Vc = t;
            }
        }
        /* Expand 4-byte Vn[0..R4] to 2-byte Vc[0..R2] */
        for (r = 0; r <= R2; r++) {
            int const k = r >> 1;
            if ((r & 1) == 0)
                Vc[r] = (k <= R4) ? Vn[k] : (Vn[R4] + (float) (k - R4) * (Vn[R4] - Vn[R4 - 1]));
            else if (k + 1 <= R4)
                Vc[r] = 0.5f * (Vn[k] + Vn[k + 1]);
            else
                Vc[r] = Vn[R4] + 0.5f * (Vn[R4] - Vn[R4 - 1]);
        }
        {
            float  *const t = Vn;
            Vn = Vc;
            Vc = t;
        }
    }
    else {
        for (r = 0; r <= R2; r++)
            Vn[r] = -lam_end * 16.0f * r;
    }
    for (i = i_split; i >= 1; i--) {
        fq_frame *const f = &st->q[(st->head + i) % st->cap];
        int const rcap2 = (st->p.reset_frame > 0 && st->nout + i == st->p.reset_frame - 1) ? 0 : R2;
        if (f->dp_R != R)
            fq_build_dp_tables(f, R);
        fq_vp_fill(vp, Vn, rcap2, R2);
        fq_dp_step(vp, rcap2, f->p2_shift, f->p2_D, f->np2, R2, Vc);
        if (Vc[0] >= FQ_BIG) {
            float const D = f->pt_D[f->npts - 1];
            int const need = f->pt_bits[f->npts - 1];
            float const inv_n = 4.0f / (float) Max(need, 1);
            for (r = 0; r <= R2 && Vc[r] >= FQ_BIG; r++) {
                int const avail = f->mean_bits + 16 * r;
                Vc[r] = D * (1.0f + (need - avail) * inv_n) + Vn[0];
            }
        }
        {
            float  *const t = Vn;
            Vn = Vc;
            Vc = t;
        }
    }
    /* Expand 2-byte Vn[0..R2] to 1-byte Vc[0..R] for frame 0 */
    for (r = 0; r <= R; r++) {
        int const k = r >> 1;
        if ((r & 1) == 0)
            Vc[r] = Vn[k];
        else if (k + 1 <= R2)
            Vc[r] = 0.5f * (Vn[k] + Vn[k + 1]);
        else
            Vc[r] = R2 > 0 ? (Vn[R2] + 0.5f * (Vn[R2] - Vn[R2 - 1])) : Vn[0];
    }
    {
        const fq_frame *const f = &st->q[st->head % st->cap];
        int const rcap = (st->p.reset_frame > 0 && st->nout == st->p.reset_frame - 1) ? 0 : R;
        int     bestr = 0, j;
        float   bestv = FQ_BIG;
        st->Vfut = Vc;
        st->r0 = r0;
        st->rcap0 = rcap;
        for (j = 0; j < f->nsub; j++) {
            int const bits = f->sub_bits[j];
            float const D = f->sub_D[j];
            int const shift = (f->mean_bits >= bits) ? (f->mean_bits - bits) / 8 : -((bits - f->mean_bits + 7) / 8);
            int const nr = r0 + shift;
            if (nr >= 0) {
                int const rr = nr > rcap ? rcap : nr;
                float const v = D + Vc[rr];
                if (v < bestv) {
                    bestv = v;
                    bestr = rr;
                }
            }
        }
        if (bestv >= FQ_BIG)
            bestr = 0;
        budget = f->mean_bits + 8 * r0 - 8 * bestr;
    }
    return budget;
}

/*
 * Quantizes frame f into f->tt and returns the bits used. The plan expects it
 * to use about budget bits; the reservoir holds r0 bytes, may hold rcap after
 * the frame, and Vfut is what the plan says it is worth then.
 */
static int
fq_frame_solve(const lame_internal_flags * gfc, const flame_params_t * fp, fq_scratch * sc, fq_frame * f, int budget,
               const float *Vfut, int r0, int rcap, float *est_b_ratio, float *rdoq_D_ratio, double *l2_used, float *D_used)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    gr_quant best_quant[2][2];
    gr_huffman best_huff[2][2];
    fq_hcache best_hc[2][2];
    fq_hlayout best_lo[2][2];
    fq_band_cache best_bc[2][2];
    int     best_ub[2][2], best_hc_ok[2][2];
    fq_hlayout lo_u[2][2];
    int     u_bits[2][2], have_lo_u[2][2];
    int     gr, ch, it, best_bits = -1, ok, best_in_tt = 0;
    int     best_share[2];
    float   best_D = 0, ks, D;
    double  best_l2 = f->pt_l2[0];

#define FQ_KEEP(bits_, D_, l2_) do { \
        best_bits = (bits_); best_D = (D_); best_l2 = (l2_); \
        best_share[0] = f->share[0]; best_share[1] = f->share[1]; \
        best_in_tt = 0; \
        for (gr = 0; gr < cfg->mode_gr; gr++) \
            for (ch = 0; ch < cfg->channels_out; ch++) { \
                best_quant[gr][ch] = f->tt[gr][ch].quant; \
                best_huff[gr][ch] = f->tt[gr][ch].huffman; \
                best_hc_ok[gr][ch] = sc->last_hc_valid[gr * 2 + ch]; \
                if (best_hc_ok[gr][ch]) { \
                    best_hc[gr][ch] = sc->last_hc[gr * 2 + ch]; \
                    best_lo[gr][ch] = sc->last_lo[gr * 2 + ch]; \
                    best_bc[gr][ch] = sc->last_bc[gr * 2 + ch]; \
                    best_ub[gr][ch] = sc->last_bits[gr * 2 + ch]; \
                } \
            } \
    } while (0)

    best_share[0] = best_share[1] = 0;
    memset(best_hc_ok, 0, sizeof(best_hc_ok));
    memset(have_lo_u, 0, sizeof(have_lo_u));
    memset(sc->last_valid, 0, sizeof(sc->last_valid));
    memset(sc->last_hc_valid, 0, sizeof(sc->last_hc_valid));

    if (!f->unsampled && fp->rdoq > 0) {
        /*
         * Two-stage solve when RDOQ is enabled:
         * Stage 1: search-only (zero fq_realize / zero fq_huff_bits!) coarse lambda
         *          hill-climb using estbits * est_b_ratio and D * rdoq_D_ratio.
         *          Caches winning fq_choice[4] and share[2].
         * Stage 2: realizes Stage-1 winner ONCE, runs RDOQ (Passes 1-3), then uses
         *          exact Vfut marginal KKT slope to decide whether 0 or 1-2 extra
         *          RDOQ probes are needed. Pass 4 runs once on the final winner.
         */
        double  l2 = fq_curve_l2(f, budget), bl2 = l2, step = FQ_CLIMB;
        float   bJ = FQ_BIG, J;
        float const rb_est = *est_b_ratio, rD_est = *rdoq_D_ratio;
        double const kkt_scale = (rD_est > 1e-6f) ? ((double) rb_est / (double) rD_est) : 1.0;
        int     dir, n = 0, pass, bits = 0, est_bits_bl2 = 0, have_s1 = 0, last_r = -1, last_raw_r = -1;
        float   raw_D_bl2 = 0.0f;
        fq_choice s1_choice[4];
        int     s1_share[2] = { 0, 0 };
        int     s1_ok = 0;
#define FQ_TRY_COARSE(l2_) do { \
            int     bits_e_, shift_, r_; \
            float   D_e_; \
            bits = fq_frame_eval(gfc, fp, sc, f, (l2_), 1.0f, &D, &ok, -1); \
            bits_e_ = (int) (bits * rb_est + 0.5f); \
            D_e_ = D * rD_est; \
            shift_ = (f->mean_bits >= bits_e_) ? (f->mean_bits - bits_e_) / 8 : -((bits_e_ - f->mean_bits + 7) / 8); \
            r_ = r0 + shift_; \
            n++; \
            J = FQ_BIG; \
            last_r = -1; \
            last_raw_r = -1; \
            if (ok && r_ >= 0) { \
                last_raw_r = r_; \
                last_r = r_ > rcap ? rcap : r_; \
                J = D_e_ + Vfut[last_r]; \
                if (J < bJ) { \
                    bJ = J; \
                    bl2 = (l2_); \
                    est_bits_bl2 = bits; \
                    raw_D_bl2 = D; \
                    s1_ok = ok; \
                    s1_share[0] = f->share[0]; s1_share[1] = f->share[1]; \
                    for (gr = 0; gr < cfg->mode_gr; gr++) \
                        for (ch = 0; ch < cfg->channels_out; ch++) \
                            s1_choice[gr * 2 + ch] = sc->last[gr * 2 + ch]; \
                    have_s1 = 1; \
                } \
            } \
        } while (0)
        FQ_TRY_COARSE(l2);
        if (J >= FQ_BIG) {
            for (; l2 < 40 && J >= FQ_BIG && n < 24; step *= 1.5) {
                l2 += step;
                FQ_TRY_COARSE(l2);
            }
        }
        else {
            int     kkt_done = 0;
            if (last_r == rcap && last_raw_r == rcap && rcap >= 1) {
                /* Exact one-sided KKT optimality check at full-reservoir boundary */
                float const dV0 = (rcap >= 2)
                    ? ((Vfut[rcap - 2] - Vfut[rcap]) * (1.0f / 16.0f))
                    : ((Vfut[rcap - 1] - Vfut[rcap]) * (1.0f / 8.0f));
                if (dV0 > 1e-20f && l2 <= log2((double) dV0 * kkt_scale) + 0.16)
                    kkt_done = 1;
            }
            else if (last_r == 0) {
                /* Exact one-sided KKT optimality check at empty-reservoir boundary */
                if (rcap == 0)
                    kkt_done = 1;
                else {
                    float const dV0 = (rcap >= 2)
                        ? ((Vfut[0] - Vfut[2]) * (1.0f / 16.0f))
                        : ((Vfut[0] - Vfut[1]) * (1.0f / 8.0f));
                    if (dV0 <= 1e-20f || l2 >= log2((double) dV0 * kkt_scale) - 0.16)
                        kkt_done = 1;
                }
            }
            if (!kkt_done && last_r > 0 && last_r < rcap) {
                float const dV0 = (last_r >= 2 && last_r + 2 <= rcap)
                    ? ((Vfut[last_r - 2] - Vfut[last_r + 2]) * (1.0f / 32.0f))
                    : ((Vfut[last_r - 1] - Vfut[last_r + 1]) * (1.0f / 16.0f));
                if (dV0 > 1e-20f) {
                    double  x0 = l2;
                    double  e0 = x0 - log2((double) dV0 * kkt_scale);
                    kkt_done = 1;
                    if (fabs(e0) >= 0.16) {
                        double  d1 = -e0;
                        double  x1;
                        int     kit;
                        if (d1 > 0.75) d1 = 0.75;
                        if (d1 < -0.75) d1 = -0.75;
                        x1 = x0 + 0.65 * d1;
                        if (x1 < f->pt_l2[0] - 4) x1 = f->pt_l2[0] - 4;
                        for (kit = 0; kit < 2; kit++) {
                            if (x1 < f->l2_floor && !fq_extend(gfc, fp, f, f->l2_floor - FQ_DEEPER))
                                f->l2_floor = -1e9;
                            FQ_TRY_COARSE(x1);
                            if (last_r <= 0 || last_r >= rcap) {
                                /* hit reservoir boundary: one local check around winner */
                                double const c = bl2;
                                double const s1 = 0.5 * step;
                                if (c - s1 >= f->pt_l2[0] - 4 && fabs((c - s1) - x0) > 0.03) {
                                    if (c - s1 < f->l2_floor && !fq_extend(gfc, fp, f, f->l2_floor - FQ_DEEPER))
                                        f->l2_floor = -1e9;
                                    FQ_TRY_COARSE(c - s1);
                                }
                                if (fabs((c + s1) - x0) > 0.03)
                                    FQ_TRY_COARSE(c + s1);
                                break;
                            }
                            {
                                float const dV1 = (last_r >= 2 && last_r + 2 <= rcap)
                                    ? ((Vfut[last_r - 2] - Vfut[last_r + 2]) * (1.0f / 32.0f))
                                    : ((Vfut[last_r - 1] - Vfut[last_r + 1]) * (1.0f / 16.0f));
                                if (dV1 <= 1e-20f)
                                    break;
                                {
                                    double const e1 = x1 - log2((double) dV1 * kkt_scale);
                                    double  x2;
                                    if (fabs(e1) < 0.16)
                                        break;
                                    if ((e1 - e0) * (x1 - x0) > 1e-6) {
                                        x2 = x1 - e1 * (x1 - x0) / (e1 - e0);
                                        if (x2 > x1 + 0.5) x2 = x1 + 0.5;
                                        if (x2 < x1 - 0.5) x2 = x1 - 0.5;
                                    }
                                    else {
                                        double  d2 = -0.65 * e1;
                                        if (d2 > 0.5) d2 = 0.5;
                                        if (d2 < -0.5) d2 = -0.5;
                                        x2 = x1 + d2;
                                    }
                                    if (x2 < f->pt_l2[0] - 4) x2 = f->pt_l2[0] - 4;
                                    if (fabs(x2 - x1) < 0.05 || fabs(x2 - x0) < 0.05)
                                        break;
                                    x0 = x1; e0 = e1; x1 = x2;
                                }
                            }
                        }
                    }
                }
            }
            if (!kkt_done) {
                int const bits_e0 = (int) (bits * rb_est + 0.5f);
                dir = (bits_e0 > budget) ? 1 : -1;
                for (pass = 0; pass < 2; pass++, dir = -dir) {
                    int     moved = 0;
                    for (;;) {
                        double const c = bl2;
                        double const nxt = c + dir * step;
                        if (dir < 0 && nxt < f->pt_l2[0] - 4)
                            break;
                        if (dir < 0 && nxt < f->l2_floor) {
                            if (!fq_extend(gfc, fp, f, f->l2_floor - FQ_DEEPER))
                                f->l2_floor = -1e9;
                        }
                        FQ_TRY_COARSE(nxt);
                        if (bl2 == c)
                            break;
                        moved = 1;
                    }
                    if (moved)
                        break;
                }
                {
                    double const c = bl2;
                    double const s1 = 0.5 * step;
                    if (c - s1 >= f->pt_l2[0] - 4) {
                        if (c - s1 < f->l2_floor && !fq_extend(gfc, fp, f, f->l2_floor - FQ_DEEPER))
                            f->l2_floor = -1e9;
                        FQ_TRY_COARSE(c - s1);
                    }
                    FQ_TRY_COARSE(c + s1);
                }
            }
        }
#undef FQ_TRY_COARSE

        /* Stage 2: exact realize + RDOQ (Passes 1-3) on Stage-1 winner, then KKT-slope check */
        l2 = bl2;
        bJ = FQ_BIG;
        n = 0;
        step = 0.5 * FQ_CLIMB;
        {
        int     cur_r2 = -1, raw_r2 = -1;
#define FQ_TRY_RDOQ(l2_) do { \
            int     shift_, r_; \
            bits = fq_frame_eval(gfc, fp, sc, f, (l2_), 1.0f, &D, &ok, 1); \
            shift_ = (f->mean_bits >= bits) ? (f->mean_bits - bits) / 8 : -((bits - f->mean_bits + 7) / 8); \
            r_ = r0 + shift_; \
            n++; \
            J = FQ_BIG; \
            if (ok && r_ >= 0) { \
                J = D + Vfut[r_ > rcap ? rcap : r_]; \
                if (J < bJ) { \
                    bJ = J; \
                    bl2 = (l2_); \
                    raw_r2 = r_; \
                    cur_r2 = r_ > rcap ? rcap : r_; \
                    FQ_KEEP(bits, D, (l2_)); \
                } \
            } \
        } while (0)
        if (have_s1 && s1_ok) {
            /* Realize Stage-1 winner ONCE (will_rdoq=1 skips pre-RDOQ huff count) + run RDOQ directly */
            float const lam_s1 = (float) pow(2.0, bl2);
            int     shift_, r_;
            bits = 0;
            D = 0.0f;
            ok = 1;
            f->share[0] = s1_share[0];
            f->share[1] = s1_share[1];
            for (gr = 0; gr < cfg->mode_gr; gr++)
                for (ch = 0; ch < cfg->channels_out; ch++) {
                    fq_unit *const u = &f->units[gr * 2 + ch];
                    fq_choice *const c = &s1_choice[gr * 2 + ch];
                    int     b_u;
                    float   d_u;
                    if (!u->active)
                        continue;
                    b_u = fq_realize(gfc, fp, &f->tt[gr][ch], u, c, f->xrpow[gr][ch], 1);
                    d_u = c->D;
                    sc->last_hc_valid[gr * 2 + ch] = 0;
                    if (b_u <= MAX_BITS_PER_CHANNEL)
                        b_u = fq_rdoq(gfc, fp, &f->tt[gr][ch], u, c, f->xrpow[gr][ch], lam_s1, 1.0f, &d_u,
                                      &sc->last_hc[gr * 2 + ch], &sc->last_lo[gr * 2 + ch], &sc->last_bc[gr * 2 + ch], &sc->last_hc_valid[gr * 2 + ch]);
                    sc->last[gr * 2 + ch] = *c;
                    sc->last_bits[gr * 2 + ch] = b_u;
                    sc->last_D[gr * 2 + ch] = d_u;
                    sc->last_l2[gr * 2 + ch] = bl2;
                    sc->last_rdoq[gr * 2 + ch] = 1;
                    sc->last_valid[gr * 2 + ch] = 1;
                    if (b_u > MAX_BITS_PER_CHANNEL)
                        ok = 0;
                    bits += b_u;
                    D += d_u;
                }
            shift_ = (f->mean_bits >= bits) ? (f->mean_bits - bits) / 8 : -((bits - f->mean_bits + 7) / 8);
            r_ = r0 + shift_;
            n++;
            J = FQ_BIG;
            if (ok && r_ >= 0) {
                J = D + Vfut[r_ > rcap ? rcap : r_];
                if (J < bJ) {
                    bJ = J;
                    raw_r2 = r_;
                    cur_r2 = r_ > rcap ? rcap : r_;
                    /* Defer heavy ~20KB FQ_KEEP copy until an actual second probe runs! */
                    best_bits = bits;
                    best_D = D;
                    best_l2 = bl2;
                    best_share[0] = f->share[0];
                    best_share[1] = f->share[1];
                    best_in_tt = 1;
                }
            }
        }
        else {
            FQ_TRY_RDOQ(l2);
        }
        if (ok && bits > 0 && est_bits_bl2 > 0) {
            float const rb_cur = (float) bits / (float) est_bits_bl2;
            if (rb_cur > 0.80f && rb_cur < 1.20f)
                *est_b_ratio = 0.95f * (*est_b_ratio) + 0.05f * rb_cur;
        }
        if (ok && D > 0.0f && raw_D_bl2 > 0.0f) {
            float const rD_cur = D / raw_D_bl2;
            if (rD_cur > 0.75f && rD_cur < 1.15f)
                *rdoq_D_ratio = 0.95f * (*rdoq_D_ratio) + 0.05f * rD_cur;
        }
        if (J >= FQ_BIG) {
            double  up_step = FQ_CLIMB;
            for (; l2 < 40 && J >= FQ_BIG && n < 24; up_step *= 1.5) {
                l2 += up_step;
                FQ_TRY_RDOQ(l2);
            }
        }
        else {
            /* Smart Stage-2 KKT check (interior + exact one-sided boundary KKT at r=rcap and r=0):
               skip when already optimal/within 0.16 of Vfut slope, else take a single damped jump! */
            double const c0 = bl2;
            int     use_kkt = 0, need_probe = 1;
            double  l2_target = c0 + ((bits > budget) ? step : -step);
            if (best_D <= 1e-12f) {
                use_kkt = 1;
                need_probe = 0;
            }
            else if (cur_r2 > 0 && cur_r2 < rcap) {
                float const dV = (cur_r2 >= 2 && cur_r2 + 2 <= rcap)
                    ? ((Vfut[cur_r2 - 2] - Vfut[cur_r2 + 2]) * (1.0f / 32.0f))
                    : ((Vfut[cur_r2 - 1] - Vfut[cur_r2 + 1]) * (1.0f / 16.0f));
                if (dV > 1e-20f) {
                    double const l2_kkt = log2((double) dV);
                    double const diff = l2_kkt - c0;
                    use_kkt = 1;
                    if (fabs(diff) < 0.50)
                        need_probe = 0;
                    else {
                        double  jump = 0.80 * diff;
                        if (jump > 0.30) jump = 0.30;
                        if (jump < -0.30) jump = -0.30;
                        l2_target = c0 + jump;
                    }
                }
            }
            else if (cur_r2 == rcap) {
                /* Full reservoir: increasing l2 can never reduce Vfut[rcap], so never probe upward */
                use_kkt = 1;
                if (raw_r2 > rcap) {
                    /* Reservoir overflow: extra bits are free -> probe downward only */
                    l2_target = c0 - step;
                }
                else if (rcap >= 1) {
                    float const dV = (rcap >= 2)
                        ? ((Vfut[rcap - 2] - Vfut[rcap]) * (1.0f / 16.0f))
                        : ((Vfut[rcap - 1] - Vfut[rcap]) * (1.0f / 8.0f));
                    if (dV > 1e-20f) {
                        double const diff = log2((double) dV) - c0;
                        if (diff >= -0.50)
                            need_probe = 0;
                        else {
                            double  jump = 0.80 * diff;
                            if (jump < -0.30) jump = -0.30;
                            l2_target = c0 + jump;
                        }
                    }
                    else
                        l2_target = c0 - step;
                }
                else
                    need_probe = 0;
            }
            else if (cur_r2 == 0) {
                /* Empty reservoir: decreasing l2 is infeasible (r<0), so never probe downward */
                use_kkt = 1;
                if (rcap >= 1) {
                    float const dV = (rcap >= 2)
                        ? ((Vfut[0] - Vfut[2]) * (1.0f / 16.0f))
                        : ((Vfut[0] - Vfut[1]) * (1.0f / 8.0f));
                    if (dV > 1e-20f) {
                        double const diff = log2((double) dV) - c0;
                        if (diff <= 0.50)
                            need_probe = 0;
                        else {
                            double  jump = 0.80 * diff;
                            if (jump > 0.30) jump = 0.30;
                            l2_target = c0 + jump;
                        }
                    }
                    else
                        need_probe = 0;
                }
                else
                    need_probe = 0;
            }
            if (need_probe) {
                if (best_in_tt)
                    FQ_KEEP(best_bits, best_D, best_l2);
                if (l2_target >= f->pt_l2[0] - 4) {
                    if (l2_target < f->l2_floor && !fq_extend(gfc, fp, f, f->l2_floor - FQ_DEEPER))
                        f->l2_floor = -1e9;
                    FQ_TRY_RDOQ(l2_target);
                }
                if (!use_kkt && bl2 == c0) {
                    double const alt = c0 + ((bits > budget) ? -step : step);
                    if (alt >= f->pt_l2[0] - 4) {
                        if (alt < f->l2_floor && !fq_extend(gfc, fp, f, f->l2_floor - FQ_DEEPER))
                            f->l2_floor = -1e9;
                        FQ_TRY_RDOQ(alt);
                    }
                }
            }
        }
#undef FQ_TRY_RDOQ
        }
    }
    else if (!f->unsampled) {
        /*
         * The curves the plan works on are estimates, but what it made of the
         * frames that follow says what every byte left in the reservoir is
         * worth. Starting where the plan expects the frame, take the real
         * quantization that is best with that: its distortion plus the value
         * of the reservoir it leaves.
         */
        double  l2 = fq_curve_l2(f, budget), bl2 = l2, step = FQ_CLIMB;
        float   bJ = FQ_BIG, J;
        int     dir, n = 0, pass, bits = 0;
#define FQ_TRY(l2_) do { \
            int     shift_, r_; \
            bits = fq_frame_eval(gfc, fp, sc, f, (l2_), 1.0f, &D, &ok, 0); \
            shift_ = (f->mean_bits >= bits) ? (f->mean_bits - bits) / 8 : -((bits - f->mean_bits + 7) / 8); \
            r_ = r0 + shift_; \
            n++; \
            J = FQ_BIG; \
            if (ok && r_ >= 0) { \
                J = D + Vfut[r_ > rcap ? rcap : r_]; \
                if (J < bJ) { \
                    bJ = J; \
                    bl2 = (l2_); \
                    FQ_KEEP(bits, D, (l2_)); \
                } \
            } \
        } while (0)
        FQ_TRY(l2);
        if (J >= FQ_BIG) {
            /* does not fit: up until it does */
            for (; l2 < 40 && J >= FQ_BIG && n < 24; step *= 1.5) {
                l2 += step;
                FQ_TRY(l2);
            }
        }
        else {
            /* first towards what the plan wanted */
            dir = (bits > budget) ? 1 : -1;
            for (pass = 0; pass < 2; pass++, dir = -dir) {
                int     moved = 0;
                for (;;) {
                    double const c = bl2;
                    if (dir < 0 && c - step < f->pt_l2[0] - 4)
                        break;
                    if (dir < 0 && c - step < f->l2_floor) {
                        /* the tables do not go that far yet */
                        if (!fq_extend(gfc, fp, f, f->l2_floor - FQ_DEEPER))
                            f->l2_floor = -1e9;
                    }
                    FQ_TRY(c + dir * step);
                    if (bl2 == c)
                        break;
                    moved = 1;
                }
                if (moved)
                    break;
            }
            {
                int     ref;
                for (ref = 0; ref < 2; ref++) {
                    double const c = bl2;
                    step *= 0.5;
                    if (c - step >= f->pt_l2[0] - 4) {
                        if (c - step < f->l2_floor && !fq_extend(gfc, fp, f, f->l2_floor - FQ_DEEPER))
                            f->l2_floor = -1e9;
                        FQ_TRY(c - step);
                    }
                    FQ_TRY(c + step);
                }
            }
        }
#undef FQ_TRY
    }
    if (best_bits < 0) {
        /* cannot afford the cheapest point: raise lambda, and if that is not
           enough, make holes cheaper */
        for (ks = 1.0f;; ks *= 0.5f) {
            double  lo = f->unsampled ? -40 : f->pt_l2[f->npts - 1], hi = 40;
            if (ks < 0.01f)
                ks = 0;
            for (it = 0; it < 14; it++) {
                double const mid = 0.5 * (lo + hi);
                int const bits = fq_frame_eval(gfc, fp, sc, f, mid, ks, &D, &ok, fp->rdoq > 0);
                if (ok && bits <= budget) {
                    hi = mid;
                    if (bits > best_bits)
                        FQ_KEEP(bits, D, mid);
                }
                else
                    lo = mid;
            }
            if (best_bits >= 0 || ks == 0)
                break;
        }
    }
#undef FQ_KEEP
    if (best_bits >= 0 && !best_in_tt) {
        f->share[0] = best_share[0];
        f->share[1] = best_share[1];
        for (gr = 0; gr < cfg->mode_gr; gr++)
            for (ch = 0; ch < cfg->channels_out; ch++) {
                f->tt[gr][ch].quant = best_quant[gr][ch];
                f->tt[gr][ch].huffman = best_huff[gr][ch];
            }
    }
    /* Post-solve RDOQ Pass 4 (cliff clamping & big_values->count1 pull) + band scalefactor polish on the single winning frame */
    if ((fp->rdoq > 0 || fp->sf_polish > 0) && best_bits >= 0 && cfg->use_best_huffman == 1) {
        float const lam_use = (float) pow(2.0, best_l2);
        float const hcap_f = (f->units[0].active && f->units[0].hcap_u > 0.0f) ? f->units[0].hcap_u : fp->hole_lam_cap;
        float const lam_pen = (hcap_f > 0.0f && lam_use > hcap_f) ? hcap_f : lam_use;
        int     cur_bits = best_bits;
        float   cur_D = best_D;
        int     cur_shift = (f->mean_bits >= cur_bits) ? (f->mean_bits - cur_bits) / 8 : -((cur_bits - f->mean_bits + 7) / 8);
        int     cur_r = r0 + cur_shift;
        if (cur_r >= 0) {
            float   cur_V = Vfut[cur_r > rcap ? rcap : cur_r];
            int     pass_p;
            fq_hcache hc_u[2][2];
            fq_band_cache bc_u[2][2];
            const int *const sfb_l = gfc->scalefac_band.l;
            for (gr = 0; gr < cfg->mode_gr; gr++)
                for (ch = 0; ch < cfg->channels_out; ch++) {
                    gr_info *const gi = &f->tt[gr][ch];
                    fq_unit const *const u = &f->units[gr * 2 + ch];
                    int const ui = gr * 2 + ch;
                    bc_u[gr][ch].valid_mask = 0;
                    if (!u->active)
                        u_bits[gr][ch] = 0;
                    else if (gi->granule.block_type == NORM_TYPE) {
                        if (best_in_tt ? sc->last_hc_valid[ui] : best_hc_ok[gr][ch]) {
                            hc_u[gr][ch] = best_in_tt ? sc->last_hc[ui] : best_hc[gr][ch];
                            lo_u[gr][ch] = best_in_tt ? sc->last_lo[ui] : best_lo[gr][ch];
                            bc_u[gr][ch] = best_in_tt ? sc->last_bc[ui] : best_bc[gr][ch];
                            u_bits[gr][ch] = best_in_tt ? sc->last_bits[ui] : best_ub[gr][ch];
                            have_lo_u[gr][ch] = 1;
                        }
                        else if (gi->granule.max_nonzero_coeff <= 0) {
                            memset(&lo_u[gr][ch], 0, sizeof(lo_u[gr][ch]));
                            memset(&hc_u[gr][ch], 0, sizeof(hc_u[gr][ch]));
                            u_bits[gr][ch] = gi->quant.part2_length;
                        }
                        else {
                            fq_hcache_init(&hc_u[gr][ch], gi->quant.l3_enc, sfb_l);
                            u_bits[gr][ch] = fq_huff_bits_cached(gfc, gi, &hc_u[gr][ch], &lo_u[gr][ch]) + gi->quant.part2_length;
                            have_lo_u[gr][ch] = 1;
                        }
                    }
                    else {
                        fq_huff_final(gfc, gi);
                        u_bits[gr][ch] = gi->huffman.part2_3_length + gi->quant.part2_length;
                    }
                }
            /* Run RDOQ Pass 4 (4a big_values->count1 pull + 4b table-class cliff clamping) */
            if (fp->rdoq > 0) {
                for (ch = 0; ch < cfg->channels_out; ch++) {
                    for (gr = 0; gr < cfg->mode_gr; gr++) {
                        gr_info *const gi = &f->tt[gr][ch];
                        fq_unit const *const u = &f->units[gr * 2 + ch];
                        int    *const ix = gi->quant.l3_enc;
                        const FLOAT *const xr = gi->granule.xr;
                        fq_hcache *const hc = &hc_u[gr][ch];
                        fq_hlayout *const lo = &lo_u[gr][ch];
                        fq_band_cache *const bc = &bc_u[gr][ch];
                        int const mult = 2 << gi->quant.scalefac_scale;
                        int     b_of[SAMPLES_PER_GRANULE];
                        float   step_b[SFBMAX], noise_b[SFBMAX], eq_b[SFBMAX], dist_b[SFBMAX], pen_b[SFBMAX];
                        unsigned char has_pen[SFBMAX];
                        uint64_t band_ready = 0;
                        int     b, i, bigv_now = lo->bigv;
                        if (!u->active || gi->granule.block_type != NORM_TYPE || bigv_now <= 0)
                            continue;
                        for (i = 0; i < bigv_now; i++)
                            b_of[i] = -1;
                        for (b = 0; b < u->nb && u->start[b] < bigv_now; b++) {
                            int const ie = Min(u->start[b + 1], bigv_now);
                            for (i = u->start[b]; i < ie; i++)
                                b_of[i] = b;
                        }
#define FQ_ENSURE_P4_BAND(bb_) do { \
                            int const b__ = (bb_); \
                            if (!((band_ready >> b__) & 1ULL)) { \
                                int     s__ = gi->quant.global_gain; \
                                if (b__ < u->nsf) \
                                    s__ -= mult * (gi->quant.scalefac[b__] + (gi->quant.preflag ? pretab[b__] : 0)); \
                                if (s__ < -FQ_SOFF) s__ = -FQ_SOFF; \
                                if (s__ >= 300) s__ = 299; \
                                step_b[b__] = fq_step[s__ + FQ_SOFF]; \
                                has_pen[b__] = (u->kappa_u > 0.0f && u->n_eff[b__] > 0 && u->en[b__] > u->xmin[b__]) ? 1 : 0; \
                                if (b__ < SBMAX_l && ((bc->valid_mask >> b__) & 1u)) { \
                                    noise_b[b__] = bc->noise[b__]; \
                                    eq_b[b__] = bc->eq[b__]; \
                                    dist_b[b__] = bc->dist[b__]; \
                                    pen_b[b__] = bc->pen[b__]; \
                                } \
                                else { \
                                    int     ii__; \
                                    int const st__ = u->start[b__], nw__ = u->start[b__ + 1] - st__; \
                                    float   ax__[SAMPLES_PER_GRANULE], nb__, eb__; \
                                    for (ii__ = 0; ii__ < nw__; ii__++) \
                                        ax__[ii__] = fabsf(xr[st__ + ii__]); \
                                    nb__ = fq_noise_band_ax_mx(ax__, ix + st__, nw__, s__, b__ < SBMAX_l ? hc->bm[b__] : 99, &eb__); \
                                    noise_b[b__] = nb__; \
                                    eq_b[b__] = eb__; \
                                    dist_b[b__] = fq_dist_fast(u->p_lo_b[b__], u->p_hi_b[b__], u->wxa[b__], fq_eff_noise_m(gfc, nb__, eb__, u->en[b__], u->sqrt_en[b__], u->env_beta[b__]), u->inv_xmin[b__]); \
                                    pen_b[b__] = has_pen[b__] ? fq_hole_pen_fast(u->kn[b__], fp->hole_p, u->hole_scale, u->hole_floor, eb__, u->en[b__], u->inv_en[b__]) : 0.0f; \
                                    if (b__ < SBMAX_l) { \
                                        bc->noise[b__] = nb__; bc->eq[b__] = eb__; \
                                        bc->dist[b__] = dist_b[b__]; bc->pen[b__] = pen_b[b__]; \
                                        bc->valid_mask |= (1u << b__); \
                                    } \
                                } \
                                band_ready |= (1ULL << b__); \
                            } \
                        } while (0)
                        /* 4a: pull big_values down into count1 by clamping stray >1s in high bands */
                        if (bigv_now > 0 && b_of[bigv_now - 1] >= 0) {
                            int const b_last = b_of[bigv_now - 1];
                            int     b_try;
                            for (b_try = b_last; b_try >= Max(0, b_last - 5); b_try--) {
                                int const rs = u->start[b_try];
                                int     cnt = 0, mxv = 0;
                                int     saved_idx[12], saved_val[12];
                                if (b_try < SBMAX_l && b_try < b_last && hc->bm[b_try] > 3)
                                    break;
                                for (i = rs; i < bigv_now; i++)
                                    if (ix[i] > 1) {
                                        if (ix[i] > mxv) mxv = ix[i];
                                        if (cnt < 12) {
                                            saved_idx[cnt] = i;
                                            saved_val[cnt] = ix[i];
                                        }
                                        cnt++;
                                    }
                                if (cnt == 0 || cnt > 10 || mxv > 3)
                                    break;
                                {
                                    float   dD = 0, dpen = 0;
                                    float   tnoise[SFBMAX], teq[SFBMAX], tdist[SFBMAX], tpen[SFBMAX];
                                    int     ci, thuff, new_ub, new_tot, new_sh, new_r, sb, cc;
                                    unsigned int dirty = 0, copied = 0;
                                    int     saved_bm[SBMAX_l], saved_have = hc->have_cls;
                                    uint64_t saved_bacc[7][SBMAX_l];
                                    for (ci = 0; ci < cnt; ci++) {
                                        int const idx = saved_idx[ci];
                                        int const bb = b_of[idx];
                                        float const ax = fabsf(xr[idx]);
                                        float   qold_v, qnew_v, nn, ne, nd, np;
                                        FQ_ENSURE_P4_BAND(bb);
                                        if (!((copied >> bb) & 1u)) {
                                            tnoise[bb] = noise_b[bb]; teq[bb] = eq_b[bb];
                                            tdist[bb] = dist_b[bb]; tpen[bb] = pen_b[bb];
                                            copied |= (1u << bb);
                                        }
                                        qold_v = pow43[ix[idx]] * step_b[bb];
                                        qnew_v = pow43[1] * step_b[bb];
                                        nn = Max(0.0f, tnoise[bb] + (ax - qnew_v) * (ax - qnew_v) - (ax - qold_v) * (ax - qold_v));
                                        ne = Max(0.0f, teq[bb] + qnew_v * qnew_v - qold_v * qold_v);
                                        nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], fq_eff_noise_m(gfc, nn, ne, u->en[bb], u->sqrt_en[bb], u->env_beta[bb]), u->inv_xmin[bb]);
                                        np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], fp->hole_p, u->hole_scale, u->hole_floor, ne, u->en[bb], u->inv_en[bb]) : 0.0f;
                                        dD += nd - tdist[bb];
                                        dpen += np - tpen[bb];
                                        tnoise[bb] = nn; teq[bb] = ne; tdist[bb] = nd; tpen[bb] = np;
                                        ix[idx] = 1;
                                        if (bb < SBMAX_l) dirty |= (1u << bb);
                                    }
                                    {
                                        int const nh_lim = fq_max_win_huff_bits(Vfut, r0, rcap, f->mean_bits, cur_V,
                                                                                dD + lam_pen * dpen, cur_bits, u_bits[gr][ch], gi->quant.part2_length);
                                        int const req_save = (u_bits[gr][ch] - gi->quant.part2_length) - nh_lim;
                                        if (nh_lim >= 0 && req_save <= cnt * 6 + ((bigv_now - rs) >> 1) + 8
                                            && dD + lam_pen * dpen < lam_use * (float) (cnt * 12 + (bigv_now - rs) * 3)) {
                                            for (sb = 0; sb < SBMAX_l; sb++)
                                                if ((dirty >> sb) & 1) {
                                                    saved_bm[sb] = hc->bm[sb];
                                                    for (cc = 0; cc < 7; cc++)
                                                        saved_bacc[cc][sb] = hc->bacc[cc][sb];
                                                    fq_hcache_update_band(hc, ix, sfb_l, sb);
                                                }
                                            thuff = fq_huff_bits_cached_lim(gfc, gi, hc, NULL, nh_lim + 1);
                                            if (thuff <= nh_lim) {
                                                new_ub = thuff + gi->quant.part2_length;
                                                new_tot = cur_bits - u_bits[gr][ch] + new_ub;
                                                new_sh = (f->mean_bits >= new_tot) ? (f->mean_bits - new_tot) / 8 : -((new_tot - f->mean_bits + 7) / 8);
                                                new_r = r0 + new_sh;
                                                if (new_ub <= MAX_BITS_PER_CHANNEL && new_r >= 0) {
                                                    float const new_V = Vfut[new_r > rcap ? rcap : new_r];
                                                    if (dD + lam_pen * dpen + (new_V - cur_V) < -1e-6f) {
                                                        cur_D += dD;
                                                        cur_bits = new_tot;
                                                        cur_r = new_r;
                                                        cur_V = new_V;
                                                        u_bits[gr][ch] = new_ub;
                                                        for (sb = 0; sb < u->nb; sb++)
                                                            if ((copied >> sb) & 1u) {
                                                                noise_b[sb] = tnoise[sb]; eq_b[sb] = teq[sb];
                                                                dist_b[sb] = tdist[sb]; pen_b[sb] = tpen[sb];
                                                                if (sb < SBMAX_l) {
                                                                    bc->noise[sb] = tnoise[sb]; bc->eq[sb] = teq[sb];
                                                                    bc->dist[sb] = tdist[sb]; bc->pen[sb] = tpen[sb];
                                                                    bc->valid_mask |= (1u << sb);
                                                                }
                                                            }
                                                        (void) fq_huff_bits_cached(gfc, gi, hc, lo);
                                                        bigv_now = lo->bigv;
                                                        continue;
                                                    }
                                                }
                                            }
                                            for (ci = 0; ci < cnt; ci++)
                                                ix[saved_idx[ci]] = saved_val[ci];
                                            for (sb = 0; sb < SBMAX_l; sb++)
                                                if ((dirty >> sb) & 1) {
                                                    hc->bm[sb] = saved_bm[sb];
                                                    for (cc = 0; cc < 7; cc++) {
                                                        if ((saved_have >> cc) & 1)
                                                            hc->bacc[cc][sb] = saved_bacc[cc][sb];
                                                        else if ((hc->have_cls >> cc) & 1)
                                                            hc->bacc[cc][sb] = (cc == 6 || saved_bm[sb] <= fq_hcmax[cc])
                                                                ? fq_hpairs(ix, sfb_l[sb], sfb_l[sb + 1], cc) : 0;
                                                    }
                                                }
                                        }
                                        else {
                                            for (ci = 0; ci < cnt; ci++)
                                                ix[saved_idx[ci]] = saved_val[ci];
                                        }
                                    }
                                }
                            }
                        }
                        /* 4b: region max-value outlier clamping omitted (0.3% accept rate, superseded by Pass 1 RDOQ) */
                        if (0) {
                            static const int cliffs[6] = { 15, 7, 5, 3, 2, 1 };
                            int     bounds[4], reg;
                            bounds[0] = 0;
                            bounds[1] = Min(lo->r0_end, bigv_now);
                            bounds[2] = Min(lo->r1_end, bigv_now);
                            bounds[3] = bigv_now;
                            for (reg = 0; reg < 3; reg++) {
                                int const rs = bounds[reg], re = bounds[reg + 1];
                                int     mxr = 0, cap = 0, k;
                                if (re <= rs) continue;
                                {
                                    int     sb_r = 0;
                                    while (sb_r < SBMAX_l && sfb_l[sb_r] < rs) sb_r++;
                                    if (sb_r < SBMAX_l && sfb_l[sb_r] == rs) {
                                        for (; sb_r < SBMAX_l && sfb_l[sb_r + 1] <= re; sb_r++)
                                            if (hc->bm[sb_r] > mxr) mxr = hc->bm[sb_r];
                                        for (i = (sb_r < SBMAX_l ? sfb_l[sb_r] : re); i < re; i++)
                                            if (ix[i] > mxr) mxr = ix[i];
                                    }
                                    else {
                                        for (i = rs; i < re; i++)
                                            if (ix[i] > mxr) mxr = ix[i];
                                    }
                                }
                                for (k = 0; k < 6; k++)
                                    if (cliffs[k] < mxr) { cap = cliffs[k]; break; }
                                if (cap == 0 || mxr > cap + 3) continue;
                                {
                                    int     cnt = 0, saved_idx[8], saved_val[8];
                                    for (i = rs; i < re; i++)
                                        if (ix[i] > cap) {
                                            if (cnt < 8) { saved_idx[cnt] = i; saved_val[cnt] = ix[i]; }
                                            cnt++;
                                        }
                                    if (cnt >= 1 && cnt <= 6) {
                                        float   dD = 0, dpen = 0;
                                        float   tnoise[SFBMAX], teq[SFBMAX], tdist[SFBMAX], tpen[SFBMAX];
                                        int     ci, thuff, new_ub, new_tot, new_sh, new_r, sb, cc;
                                        unsigned int dirty = 0, copied = 0;
                                        int     saved_bm[SBMAX_l], saved_have = hc->have_cls;
                                        uint64_t saved_bacc[7][SBMAX_l];
                                        for (ci = 0; ci < cnt; ci++) {
                                            int const idx = saved_idx[ci];
                                            int const bb = b_of[idx];
                                            float const ax = fabsf(xr[idx]);
                                            float   qold_v, qnew_v, nn, ne, nd, np;
                                            FQ_ENSURE_P4_BAND(bb);
                                            if (!((copied >> bb) & 1u)) {
                                                tnoise[bb] = noise_b[bb]; teq[bb] = eq_b[bb];
                                                tdist[bb] = dist_b[bb]; tpen[bb] = pen_b[bb];
                                                copied |= (1u << bb);
                                            }
                                            qold_v = pow43[ix[idx]] * step_b[bb];
                                            qnew_v = pow43[cap] * step_b[bb];
                                            nn = Max(0.0f, tnoise[bb] + (ax - qnew_v) * (ax - qnew_v) - (ax - qold_v) * (ax - qold_v));
                                            ne = Max(0.0f, teq[bb] + qnew_v * qnew_v - qold_v * qold_v);
                                            nd = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], fq_eff_noise_m(gfc, nn, ne, u->en[bb], u->sqrt_en[bb], u->env_beta[bb]), u->inv_xmin[bb]);
                                            np = has_pen[bb] ? fq_hole_pen_fast(u->kn[bb], fp->hole_p, u->hole_scale, u->hole_floor, ne, u->en[bb], u->inv_en[bb]) : 0.0f;
                                            dD += nd - tdist[bb];
                                            dpen += np - tpen[bb];
                                            tnoise[bb] = nn; teq[bb] = ne; tdist[bb] = nd; tpen[bb] = np;
                                            ix[idx] = cap;
                                            if (bb < SBMAX_l) dirty |= (1u << bb);
                                        }
                                        {
                                            int const nh_lim = fq_max_win_huff_bits(Vfut, r0, rcap, f->mean_bits, cur_V,
                                                                                    dD + lam_pen * dpen, cur_bits, u_bits[gr][ch], gi->quant.part2_length);
                                            int const req_save = (u_bits[gr][ch] - gi->quant.part2_length) - nh_lim;
                                            int     pass_4b = (nh_lim >= 0 && req_save <= cnt * 8 + (re - rs)
                                                               && dD + lam_pen * dpen < lam_use * (float) (cnt * 12 + (re - rs) * 3));
                                            if (pass_4b && req_save > 6) {
                                                /* Fast exact region-level bit-saving screen BEFORE mutating hc or running full r0/r1 search */
                                                int const oc = mxr > 15 ? 6 : (int) fq_hclass[mxr];
                                                int const nc = cap > 15 ? 6 : (int) fq_hclass[cap];
                                                uint64_t const na_r = fq_hpairs(ix, rs, re, nc);
                                                uint64_t oa_r;
                                                int     old_rb, new_rb;
                                                if (nc < 6) {
                                                    int b0 = (int) (na_r & FQ_HMASK), b1 = (int) ((na_r >> 21) & FQ_HMASK), b2 = (int) (na_r >> 42);
                                                    new_rb = b1 < b0 ? b1 : b0;
                                                    if (b2 < new_rb) new_rb = b2;
                                                }
                                                else {
                                                    int t1, t2, b1, b2, nesc = (int) (na_r >> 42);
                                                    fq_esc_tables(cap - 15, &t1, &t2);
                                                    b1 = (int) (na_r & FQ_HMASK) + nesc * (int) ht[t1].xlen;
                                                    b2 = (int) ((na_r >> 21) & FQ_HMASK) + nesc * (int) ht[t2].xlen;
                                                    new_rb = b1 > b2 ? b2 : b1;
                                                }
                                                /* Reconstruct old region bits quickly via exact hc->bacc when available, else single fq_hpairs */
                                                {
                                                    int     sb_s = 0;
                                                    while (sb_s < SBMAX_l && sfb_l[sb_s] < rs) sb_s++;
                                                    if (sb_s < SBMAX_l && sfb_l[sb_s] == rs && ((hc->have_cls >> oc) & 1)) {
                                                        oa_r = 0;
                                                        for (; sb_s < SBMAX_l && sfb_l[sb_s + 1] <= re; sb_s++)
                                                            oa_r += hc->bacc[oc][sb_s];
                                                        if (sb_s < SBMAX_l && sfb_l[sb_s] < re) {
                                                            for (ci = 0; ci < cnt; ci++) ix[saved_idx[ci]] = saved_val[ci];
                                                            oa_r += fq_hpairs(ix, sfb_l[sb_s], re, oc);
                                                            for (ci = 0; ci < cnt; ci++) ix[saved_idx[ci]] = cap;
                                                        }
                                                    }
                                                    else {
                                                        for (ci = 0; ci < cnt; ci++) ix[saved_idx[ci]] = saved_val[ci];
                                                        oa_r = fq_hpairs(ix, rs, re, oc);
                                                        for (ci = 0; ci < cnt; ci++) ix[saved_idx[ci]] = cap;
                                                    }
                                                }
                                                if (oc < 6) {
                                                    int b0 = (int) (oa_r & FQ_HMASK), b1 = (int) ((oa_r >> 21) & FQ_HMASK), b2 = (int) (oa_r >> 42);
                                                    old_rb = b1 < b0 ? b1 : b0;
                                                    if (b2 < old_rb) old_rb = b2;
                                                }
                                                else {
                                                    int t1, t2, b1, b2, nesc = (int) (oa_r >> 42);
                                                    fq_esc_tables(mxr - 15, &t1, &t2);
                                                    b1 = (int) (oa_r & FQ_HMASK) + nesc * (int) ht[t1].xlen;
                                                    b2 = (int) ((oa_r >> 21) & FQ_HMASK) + nesc * (int) ht[t2].xlen;
                                                    old_rb = b1 > b2 ? b2 : b1;
                                                }
                                                if ((old_rb - new_rb) + 6 < req_save)
                                                    pass_4b = 0;
                                            }
                                            if (pass_4b) {
                                                for (sb = 0; sb < SBMAX_l; sb++)
                                                    if ((dirty >> sb) & 1) {
                                                        saved_bm[sb] = hc->bm[sb];
                                                        for (cc = 0; cc < 7; cc++)
                                                            saved_bacc[cc][sb] = hc->bacc[cc][sb];
                                                        fq_hcache_update_band(hc, ix, sfb_l, sb);
                                                    }
                                                thuff = fq_huff_bits_cached_lim(gfc, gi, hc, NULL, nh_lim + 1);
                                                if (thuff <= nh_lim) {
                                                    new_ub = thuff + gi->quant.part2_length;
                                                    new_tot = cur_bits - u_bits[gr][ch] + new_ub;
                                                    new_sh = (f->mean_bits >= new_tot) ? (f->mean_bits - new_tot) / 8 : -((new_tot - f->mean_bits + 7) / 8);
                                                    new_r = r0 + new_sh;
                                                    if (new_ub <= MAX_BITS_PER_CHANNEL && new_r >= 0) {
                                                        float const new_V = Vfut[new_r > rcap ? rcap : new_r];
                                                        if (dD + lam_pen * dpen + (new_V - cur_V) < -1e-6f) {
                                                            cur_D += dD;
                                                            cur_bits = new_tot;
                                                            cur_r = new_r;
                                                            cur_V = new_V;
                                                            u_bits[gr][ch] = new_ub;
                                                            for (sb = 0; sb < u->nb; sb++)
                                                                if ((copied >> sb) & 1u) {
                                                                    noise_b[sb] = tnoise[sb]; eq_b[sb] = teq[sb];
                                                                    dist_b[sb] = tdist[sb]; pen_b[sb] = tpen[sb];
                                                                    if (sb < SBMAX_l) {
                                                                        bc->noise[sb] = tnoise[sb]; bc->eq[sb] = teq[sb];
                                                                        bc->dist[sb] = tdist[sb]; bc->pen[sb] = tpen[sb];
                                                                        bc->valid_mask |= (1u << sb);
                                                                    }
                                                                }
                                                            (void) fq_huff_bits_cached(gfc, gi, hc, lo);
                                                            continue;
                                                        }
                                                    }
                                                }
                                                for (ci = 0; ci < cnt; ci++)
                                                    ix[saved_idx[ci]] = saved_val[ci];
                                                for (sb = 0; sb < SBMAX_l; sb++)
                                                    if ((dirty >> sb) & 1) {
                                                        hc->bm[sb] = saved_bm[sb];
                                                        for (cc = 0; cc < 7; cc++) {
                                                            if ((saved_have >> cc) & 1)
                                                                hc->bacc[cc][sb] = saved_bacc[cc][sb];
                                                            else if ((hc->have_cls >> cc) & 1)
                                                                hc->bacc[cc][sb] = (cc == 6 || saved_bm[sb] <= fq_hcmax[cc])
                                                                    ? fq_hpairs(ix, sfb_l[sb], sfb_l[sb + 1], cc) : 0;
                                                        }
                                                    }
                                            }
                                            else {
                                                for (ci = 0; ci < cnt; ci++)
                                                    ix[saved_idx[ci]] = saved_val[ci];
                                            }
                                        }
                                    }
                                }
                            }
                        }
#undef FQ_ENSURE_P4_BAND
                    }
                }
            }
            for (pass_p = 0; pass_p < Min(fp->sf_polish, 1); pass_p++) { /* 1 pass converges within noise floor */
                int     any_imp = 0;
                for (ch = 0; ch < cfg->channels_out; ch++) {
                    for (gr = 0; gr < cfg->mode_gr; gr++) {
                        gr_info *const gi = &f->tt[gr][ch];
                        fq_unit const *const u = &f->units[gr * 2 + ch];
                        int const mult = 2 << gi->quant.scalefac_scale;
                        int const cap1 = fq_cap1[fq_slen1[gi->quant.scalefac_compress]];
                        int const cap2 = fq_cap2[fq_slen2[gi->quant.scalefac_compress]];
                        fq_hcache *const hc = &hc_u[gr][ch];
                        fq_hlayout *const lo_cur = &lo_u[gr][ch];
                        fq_band_cache *const bc_cur = &bc_u[gr][ch];
                        int     b;
                        if (!u->active || gi->granule.block_type != NORM_TYPE
                            || (ch == 1 && f->mode_ext == MPG_MD_MS_LR && lo_cur->bigv < 32))
                            continue;
                        for (b = 0; b < u->nsf; b++) {
                            int const cl = b < 6 ? 0 : b < 11 ? 1 : b < 16 ? 2 : 3;
                            int const cap = b < 11 ? cap1 : cap2;
                            int const sf_old = gi->quant.scalefac[b];
                            int const n = gi->granule.width[b];
                            int const st_b = u->start[b];
                            int    *const ix_b = gi->quant.l3_enc + st_b;
                            const FLOAT *const xr_b = gi->granule.xr + st_b;
                            const FLOAT *const xp_b = f->xrpow[gr][ch] + st_b;
                            float   ax_b[SAMPLES_PER_GRANULE];
                            int     saved_ix[SAMPLES_PER_GRANULE];
                            int     s_old = gi->quant.global_gain - mult * (sf_old + (gi->quant.preflag ? pretab[b] : 0));
                            float   eq_old, n_old, d_old = 0.0f, p_old = 0.0f;
                            int const has_pen_b = (u->kappa_u > 0.0f && u->n_eff[b] > 0 && u->en[b] > u->xmin[b]);
                            int     k_old, old_ready = 0, ax_ready = 0, sv_ready = 0;
                            float   fb_old;
                            int     dsf, ii_b;
                            if (((f->share[ch] >> cl) & 1) || cap == 0 || u->mxp[b] == 0.0f)
                                continue;
                            if (s_old < -FQ_SOFF) s_old = -FQ_SOFF;
                            if (s_old >= 300) s_old = 299;
                            k_old = u->szero[b] - s_old;
                            fb_old = (k_old <= 0) ? 0.0f : ((k_old < u->kmax[b]) ? u->fb[0][b][k_old] : -1.0f);
                            for (dsf = -1; dsf <= 1; dsf += 2) {
                                int const sf_new = sf_old + dsf;
                                int     s_new, k_new, mx, nh, nh_lim, new_ub, new_tot, new_sh, new_r, cc;
                                int     saved_bm_b, saved_have, from_tbl = 0;
                                uint64_t saved_bacc_b[7];
                                float   eq_new, n_new, d_new, p_new, fb_new = 0.0f, new_V, delta, d_dp;
                                if (sf_new < 0 || sf_new > cap)
                                    continue;
                                s_new = gi->quant.global_gain - mult * (sf_new + (gi->quant.preflag ? pretab[b] : 0));
                                if (s_new < -FQ_SOFF || s_new >= 300)
                                    continue;
                                if (u->mxp[b] * fq_istep[s_new + FQ_SOFF] > 8190.0f)
                                    continue;
                                k_new = u->szero[b] - s_new;
                                if (k_new <= 0 && hc->bm[b] == 0)
                                    continue;
                                if (!old_ready) {
                                    if (hc->bm[b] == 0) {
                                        d_old = u->dz[b];
                                        p_old = has_pen_b ? u->pz[b] : 0.0f;
                                    }
                                    else if (b < SBMAX_l && ((bc_cur->valid_mask >> b) & 1u)) {
                                        d_old = bc_cur->dist[b];
                                        p_old = bc_cur->pen[b];
                                    }
                                    else {
#ifdef FQ_NEON
                                        for (ii_b = 0; ii_b + 4 <= n; ii_b += 4)
                                            vst1q_f32(ax_b + ii_b, vabsq_f32(vld1q_f32(xr_b + ii_b)));
                                        for (; ii_b < n; ii_b++)
                                            ax_b[ii_b] = fabsf(xr_b[ii_b]);
#else
                                        for (ii_b = 0; ii_b < n; ii_b++)
                                            ax_b[ii_b] = fabsf(xr_b[ii_b]);
#endif
                                        ax_ready = 1;
                                        n_old = fq_noise_band_ax_mx(ax_b, ix_b, n, s_old, hc->bm[b], &eq_old);
                                        d_old = fq_dist_fast(u->p_lo_b[b], u->p_hi_b[b], u->wxa[b], fq_eff_noise_m(gfc, n_old, eq_old, u->en[b], u->sqrt_en[b], u->env_beta[b]), u->inv_xmin[b]);
                                        p_old = has_pen_b ? fq_hole_pen_fast(u->kn[b], fp->hole_p, u->hole_scale, u->hole_floor, eq_old, u->en[b], u->inv_en[b]) : 0.0f;
                                    }
                                    old_ready = 1;
                                }
                                if (k_new < u->kmax[b]) {
                                    /* O(1) exact table lookup + Vfut/fb pre-screen BEFORE quantizing! */
                                    d_new = (k_new <= 0) ? u->dz[b] : u->dist[0][b][k_new];
                                    fb_new = (k_new <= 0) ? 0.0f : u->fb[0][b][k_new];
                                    p_new = has_pen_b ? ((k_new <= 0) ? u->pz[b] : (u->fbp[0][b][k_new] - fb_new)) : 0.0f;
                                    d_dp = (d_new - d_old) + lam_pen * (p_new - p_old);
                                    nh_lim = fq_max_win_huff_bits(Vfut, r0, rcap, f->mean_bits, cur_V, d_dp,
                                                                  cur_bits, u_bits[gr][ch], gi->quant.part2_length);
                                    if (nh_lim < 0)
                                        continue;
                                    if (fb_old >= 0.0f) {
                                        int const cur_nh = u_bits[gr][ch] - gi->quant.part2_length;
                                        if ((int) (fb_new - fb_old) - 3 > nh_lim - cur_nh)
                                            continue;
                                    }
                                    if (!sv_ready) {
                                        memcpy(saved_ix, ix_b, n * sizeof(int));
                                        sv_ready = 1;
                                    }
                                    if (k_new <= 0) {
                                        memset(ix_b, 0, n * sizeof(int));
                                        mx = 0;
                                    }
                                    else
                                        mx = fq_quant_band_fits(xp_b, n, s_new, ix_b);
                                    if (!memcmp(ix_b, saved_ix, n * sizeof(int)))
                                        continue;
                                    from_tbl = 1;
                                }
                                else {
                                    if (!ax_ready) {
#ifdef FQ_NEON
                                        for (ii_b = 0; ii_b + 4 <= n; ii_b += 4)
                                            vst1q_f32(ax_b + ii_b, vabsq_f32(vld1q_f32(xr_b + ii_b)));
                                        for (; ii_b < n; ii_b++)
                                            ax_b[ii_b] = fabsf(xr_b[ii_b]);
#else
                                        for (ii_b = 0; ii_b < n; ii_b++)
                                            ax_b[ii_b] = fabsf(xr_b[ii_b]);
#endif
                                        ax_ready = 1;
                                    }
                                    if (!sv_ready) {
                                        memcpy(saved_ix, ix_b, n * sizeof(int));
                                        sv_ready = 1;
                                    }
                                    mx = fq_quant_noise_fits(xp_b, ax_b, n, s_new, u->mxp[b], ix_b, &n_new, &eq_new);
                                    if (!memcmp(ix_b, saved_ix, n * sizeof(int)))
                                        continue;
                                    d_new = fq_dist_fast(u->p_lo_b[b], u->p_hi_b[b], u->wxa[b], fq_eff_noise_m(gfc, n_new, eq_new, u->en[b], u->sqrt_en[b], u->env_beta[b]), u->inv_xmin[b]);
                                    p_new = has_pen_b ? fq_hole_pen_fast(u->kn[b], fp->hole_p, u->hole_scale, u->hole_floor, eq_new, u->en[b], u->inv_en[b]) : 0.0f;
                                    d_dp = (d_new - d_old) + lam_pen * (p_new - p_old);
                                    nh_lim = fq_max_win_huff_bits(Vfut, r0, rcap, f->mean_bits, cur_V, d_dp,
                                                                  cur_bits, u_bits[gr][ch], gi->quant.part2_length);
                                    if (nh_lim < 0) {
                                        memcpy(ix_b, saved_ix, n * sizeof(int));
                                        continue;
                                    }
                                }
                                /* Exact count1/rzero fast path: when modifying a band at/beyond bigv with new max <= 1,
                                   bigv and all three big-value regions are 100% unchanged; only count1 bits change! */
                                {
                                    int const mx_now = mx;
                                    if (st_b >= lo_cur->bigv && mx_now <= 1
                                        && (lo_cur->bigv == 0 || (unsigned int) (gi->quant.l3_enc[lo_cur->bigv - 2] | gi->quant.l3_enc[lo_cur->bigv - 1]) > 1)) {
                                        const int *const ix_u = gi->quant.l3_enc;
                                        int     ii_c = Min(SAMPLES_PER_GRANULE, Max(lo_cur->c1_end, st_b + n));
                                        int     a1_c = 0, a2_c = 0, c1_new;
                                        ii_c = ((ii_c + 1) >> 1) << 1;
                                        for (; ii_c > lo_cur->bigv; ii_c -= 2)
                                            if (ix_u[ii_c - 1] | ix_u[ii_c - 2])
                                                break;
                                        for (; ii_c - 3 >= lo_cur->bigv; ii_c -= 4) {
                                            int const p = ((ix_u[ii_c - 4] * 2 + ix_u[ii_c - 3]) * 2 + ix_u[ii_c - 2]) * 2 + ix_u[ii_c - 1];
                                            a1_c += t32l[p];
                                            a2_c += t33l[p];
                                        }
                                        if (ii_c == lo_cur->bigv) {
                                            c1_new = a1_c > a2_c ? a2_c : a1_c;
                                            nh = (u_bits[gr][ch] - gi->quant.part2_length - lo_cur->c1bits) + c1_new;
                                            new_ub = nh + gi->quant.part2_length;
                                            new_tot = cur_bits - u_bits[gr][ch] + new_ub;
                                            new_sh = (f->mean_bits >= new_tot) ? (f->mean_bits - new_tot) / 8 : -((new_tot - f->mean_bits + 7) / 8);
                                            new_r = r0 + new_sh;
                                            if (new_ub <= MAX_BITS_PER_CHANNEL && new_r >= 0) {
                                                new_V = Vfut[new_r > rcap ? rcap : new_r];
                                                delta = d_dp + (new_V - cur_V);
                                                if (delta < -1e-6f) {
                                                    gi->quant.scalefac[b] = sf_new;
                                                    cur_D += (d_new - d_old);
                                                    cur_bits = new_tot;
                                                    cur_r = new_r;
                                                    cur_V = new_V;
                                                    u_bits[gr][ch] = new_ub;
                                                    d_old = d_new;
                                                    p_old = p_new;
                                                    if (from_tbl) fb_old = fb_new;
                                                    memcpy(saved_ix, ix_b, n * sizeof(int));
                                                    fq_hcache_update_band(hc, gi->quant.l3_enc, sfb_l, b);
                                                    {
                                                        int const nh_ex = fq_huff_bits_cached(gfc, gi, hc, lo_cur);
                                                        if (nh_ex != nh) {
                                                            int const ub_ex = nh_ex + gi->quant.part2_length;
                                                            int const tot_ex = cur_bits - u_bits[gr][ch] + ub_ex;
                                                            int const sh_ex = (f->mean_bits >= tot_ex) ? (f->mean_bits - tot_ex) / 8 : -((tot_ex - f->mean_bits + 7) / 8);
                                                            cur_bits = tot_ex;
                                                            u_bits[gr][ch] = ub_ex;
                                                            cur_r = r0 + sh_ex;
                                                            cur_V = Vfut[cur_r > rcap ? rcap : cur_r];
                                                        }
                                                    }
                                                    any_imp = 1;
                                                    continue;
                                                }
                                            }
                                            memcpy(ix_b, saved_ix, n * sizeof(int));
                                            continue;
                                        }
                                    }
                                    /* Zero-cache-mutation fixed-layout screen for bands inside bigv */
                                    if (sfb_l[b + 1] < lo_cur->bigv || (sfb_l[b + 1] == lo_cur->bigv && mx_now > 1)) {
                                        int const old_bm = hc->bm[b];
                                        int const old_cls = old_bm == 0 ? -1 : (old_bm > 15 ? 6 : (int) fq_hclass[old_bm]);
                                        int const new_cls = mx_now == 0 ? -1 : (mx_now > 15 ? 6 : (int) fq_hclass[mx_now]);
                                        int const margin = (old_cls == new_cls) ? 1 : 4;
                                        int const nh_fix = fq_huff_fixed_bits_b(hc, gi->quant.l3_enc, sfb_l, lo_cur, b, mx_now, saved_ix);
                                        if (nh_fix - margin > nh_lim) {
                                            memcpy(ix_b, saved_ix, n * sizeof(int));
                                            continue;
                                        }
                                    }
                                }
                                {
                                    saved_bm_b = hc->bm[b];
                                    saved_have = hc->have_cls;
                                    for (cc = 0; cc < 7; cc++)
                                        saved_bacc_b[cc] = hc->bacc[cc][b];
                                    fq_hcache_update_band(hc, gi->quant.l3_enc, sfb_l, b);
                                    nh = fq_huff_bits_cached_lim(gfc, gi, hc, NULL, nh_lim + 1);
                                    if (nh <= nh_lim) {
                                        new_ub = nh + gi->quant.part2_length;
                                        new_tot = cur_bits - u_bits[gr][ch] + new_ub;
                                        new_sh = (f->mean_bits >= new_tot) ? (f->mean_bits - new_tot) / 8 : -((new_tot - f->mean_bits + 7) / 8);
                                        new_r = r0 + new_sh;
                                        if (new_ub <= MAX_BITS_PER_CHANNEL && new_r >= 0) {
                                            new_V = Vfut[new_r > rcap ? rcap : new_r];
                                            delta = d_dp + (new_V - cur_V);
                                            if (delta < -1e-6f) {
                                                gi->quant.scalefac[b] = sf_new;
                                                cur_D += (d_new - d_old);
                                                cur_bits = new_tot;
                                                cur_r = new_r;
                                                cur_V = new_V;
                                                u_bits[gr][ch] = new_ub;
                                                d_old = d_new;
                                                p_old = p_new;
                                                if (from_tbl) fb_old = fb_new;
                                                memcpy(saved_ix, ix_b, n * sizeof(int));
                                                (void) fq_huff_bits_cached(gfc, gi, hc, lo_cur);
                                                any_imp = 1;
                                                continue;
                                            }
                                        }
                                    }
                                }
                                memcpy(ix_b, saved_ix, n * sizeof(int));
                                hc->bm[b] = saved_bm_b;
                                for (cc = 0; cc < 7; cc++) {
                                    if ((saved_have >> cc) & 1)
                                        hc->bacc[cc][b] = saved_bacc_b[cc];
                                    else if ((hc->have_cls >> cc) & 1)
                                        hc->bacc[cc][b] = (cc == 6 || saved_bm_b <= fq_hcmax[cc])
                                            ? fq_hpairs(gi->quant.l3_enc, sfb_l[b], sfb_l[b + 1], cc) : 0;
                                }
                            }
                        }
                    }
                }
                /* Joint gr0/gr1 scalefactor polish on shared scfsi classes omitted:
                   fq_frame_eval already jointly optimizes scfsi classes before realize/RDOQ. */
                if (0 && fp->scfsi_polish && cfg->mode_gr == 2) {
                    for (ch = 0; ch < cfg->channels_out; ch++) {
                        gr_info *const gi0 = &f->tt[0][ch];
                        gr_info *const gi1 = &f->tt[1][ch];
                        fq_unit const *const u0 = &f->units[ch];
                        fq_unit const *const u1 = &f->units[2 + ch];
                        int const share_ch = f->share[ch];
                        if (!share_ch || !u0->active || !u1->active
                            || gi0->granule.block_type != NORM_TYPE || gi1->granule.block_type != NORM_TYPE
                            || !have_lo_u[0][ch] || !have_lo_u[1][ch])
                            continue;
                        {
                            int const mult0 = 2 << gi0->quant.scalefac_scale;
                            int const mult1 = 2 << gi1->quant.scalefac_scale;
                            int const cap1_0 = fq_cap1[fq_slen1[gi0->quant.scalefac_compress]];
                            int const cap2_0 = fq_cap2[fq_slen2[gi0->quant.scalefac_compress]];
                            fq_hcache *const hc0 = &hc_u[0][ch], *const hc1 = &hc_u[1][ch];
                            fq_hlayout *const lo0 = &lo_u[0][ch], *const lo1 = &lo_u[1][ch];
                            fq_band_cache *const bc0 = &bc_u[0][ch], *const bc1 = &bc_u[1][ch];
                            int     b;
                            for (b = 0; b < u0->nsf && b < u1->nsf; b++) {
                                int const cl = b < 6 ? 0 : b < 11 ? 1 : b < 16 ? 2 : 3;
                                int const cap = b < 11 ? cap1_0 : cap2_0;
                                int const sf_old = gi0->quant.scalefac[b];
                                int const n = gi0->granule.width[b];
                                int const st_b = u0->start[b];
                                int    *const ix0 = gi0->quant.l3_enc + st_b;
                                int    *const ix1 = gi1->quant.l3_enc + st_b;
                                float   ax0[SAMPLES_PER_GRANULE], ax1[SAMPLES_PER_GRANULE];
                                int     sv0[SAMPLES_PER_GRANULE], sv1[SAMPLES_PER_GRANULE];
                                int     s0_o = gi0->quant.global_gain - mult0 * (sf_old + (gi0->quant.preflag ? pretab[b] : 0));
                                int     s1_o = gi1->quant.global_gain - mult1 * (sf_old + (gi1->quant.preflag ? pretab[b] : 0));
                                float   eq0, n0, d0_o = 0.0f, p0_o = 0.0f, eq1, n1, d1_o = 0.0f, p1_o = 0.0f;
                                int const hp0 = (u0->kappa_u > 0.0f && u0->n_eff[b] > 0 && u0->en[b] > u0->xmin[b]);
                                int const hp1 = (u1->kappa_u > 0.0f && u1->n_eff[b] > 0 && u1->en[b] > u1->xmin[b]);
                                int     k0_o, k1_o, old_ready = 0, ax_ready = 0, sv_ready = 0;
                                float   fb0_o, fb1_o;
                                int     dsf, ii_b;
                                if (!((share_ch >> cl) & 1) || cap == 0 || (u0->mxp[b] == 0.0f && u1->mxp[b] == 0.0f))
                                    continue;
                                if (s0_o < -FQ_SOFF) s0_o = -FQ_SOFF;
                                if (s0_o >= 300) s0_o = 299;
                                if (s1_o < -FQ_SOFF) s1_o = -FQ_SOFF;
                                if (s1_o >= 300) s1_o = 299;
                                k0_o = u0->szero[b] - s0_o;
                                k1_o = u1->szero[b] - s1_o;
                                fb0_o = (k0_o <= 0) ? 0.0f : ((k0_o < u0->kmax[b]) ? u0->fb[0][b][k0_o] : -1.0f);
                                fb1_o = (k1_o <= 0) ? 0.0f : ((k1_o < u1->kmax[b]) ? u1->fb[0][b][k1_o] : -1.0f);
                                for (dsf = -1; dsf <= 1; dsf += 2) {
                                    int const sf_new = sf_old + dsf;
                                    int     s0_n, s1_n, k0_n, k1_n, mx0, mx1, nh0, nh1, ub0, ub1, new_tot, new_sh, new_r, cc;
                                    int     sbm0, shv0, sbm1, shv1, chg0, chg1, max_sum;
                                    uint64_t sba0[7], sba1[7];
                                    float   eq0_n, n0_n, d0_n, p0_n, eq1_n, n1_n, d1_n, p1_n, d_dp, new_V;
                                    if (sf_new < 0 || sf_new > cap)
                                        continue;
                                    s0_n = gi0->quant.global_gain - mult0 * (sf_new + (gi0->quant.preflag ? pretab[b] : 0));
                                    s1_n = gi1->quant.global_gain - mult1 * (sf_new + (gi1->quant.preflag ? pretab[b] : 0));
                                    if (s0_n < -FQ_SOFF || s0_n >= 300 || s1_n < -FQ_SOFF || s1_n >= 300)
                                        continue;
                                    if (u0->mxp[b] * fq_istep[s0_n + FQ_SOFF] > 8190.0f || u1->mxp[b] * fq_istep[s1_n + FQ_SOFF] > 8190.0f)
                                        continue;
                                    k0_n = u0->szero[b] - s0_n;
                                    k1_n = u1->szero[b] - s1_n;
                                    if (k0_n <= 0 && hc0->bm[b] == 0 && k1_n <= 0 && hc1->bm[b] == 0)
                                        continue;
                                    if (!old_ready) {
                                        int     ax0_ok = 0, ax1_ok = 0;
                                        if (hc0->bm[b] == 0) {
                                            d0_o = u0->dz[b]; p0_o = hp0 ? u0->pz[b] : 0.0f;
                                        }
                                        else if (b < SBMAX_l && ((bc0->valid_mask >> b) & 1u)) {
                                            d0_o = bc0->dist[b]; p0_o = bc0->pen[b];
                                        }
                                        else {
                                            const FLOAT *const xr0 = gi0->granule.xr + st_b;
#ifdef FQ_NEON
                                            for (ii_b = 0; ii_b + 4 <= n; ii_b += 4)
                                                vst1q_f32(ax0 + ii_b, vabsq_f32(vld1q_f32(xr0 + ii_b)));
                                            for (; ii_b < n; ii_b++) ax0[ii_b] = fabsf(xr0[ii_b]);
#else
                                            for (ii_b = 0; ii_b < n; ii_b++) ax0[ii_b] = fabsf(xr0[ii_b]);
#endif
                                            ax0_ok = 1;
                                            n0 = fq_noise_band_ax_mx(ax0, ix0, n, s0_o, hc0->bm[b], &eq0);
                                            d0_o = fq_dist_fast(u0->p_lo_b[b], u0->p_hi_b[b], u0->wxa[b], fq_eff_noise_m(gfc, n0, eq0, u0->en[b], u0->sqrt_en[b], u0->env_beta[b]), u0->inv_xmin[b]);
                                            p0_o = hp0 ? fq_hole_pen_fast(u0->kn[b], fp->hole_p, u0->hole_scale, u0->hole_floor, eq0, u0->en[b], u0->inv_en[b]) : 0.0f;
                                        }
                                        if (hc1->bm[b] == 0) {
                                            d1_o = u1->dz[b]; p1_o = hp1 ? u1->pz[b] : 0.0f;
                                        }
                                        else if (b < SBMAX_l && ((bc1->valid_mask >> b) & 1u)) {
                                            d1_o = bc1->dist[b]; p1_o = bc1->pen[b];
                                        }
                                        else {
                                            const FLOAT *const xr1 = gi1->granule.xr + st_b;
#ifdef FQ_NEON
                                            for (ii_b = 0; ii_b + 4 <= n; ii_b += 4)
                                                vst1q_f32(ax1 + ii_b, vabsq_f32(vld1q_f32(xr1 + ii_b)));
                                            for (; ii_b < n; ii_b++) ax1[ii_b] = fabsf(xr1[ii_b]);
#else
                                            for (ii_b = 0; ii_b < n; ii_b++) ax1[ii_b] = fabsf(xr1[ii_b]);
#endif
                                            ax1_ok = 1;
                                            n1 = fq_noise_band_ax_mx(ax1, ix1, n, s1_o, hc1->bm[b], &eq1);
                                            d1_o = fq_dist_fast(u1->p_lo_b[b], u1->p_hi_b[b], u1->wxa[b], fq_eff_noise_m(gfc, n1, eq1, u1->en[b], u1->sqrt_en[b], u1->env_beta[b]), u1->inv_xmin[b]);
                                            p1_o = hp1 ? fq_hole_pen_fast(u1->kn[b], fp->hole_p, u1->hole_scale, u1->hole_floor, eq1, u1->en[b], u1->inv_en[b]) : 0.0f;
                                        }
                                        ax_ready = (ax0_ok && ax1_ok);
                                        old_ready = 1;
                                    }
                                    if (k0_n < u0->kmax[b] && k1_n < u1->kmax[b]) {
                                        /* O(1) exact table lookup + Vfut/fb pre-screen BEFORE quantizing either granule! */
                                        float const fb0_n = (k0_n <= 0) ? 0.0f : u0->fb[0][b][k0_n];
                                        float const fb1_n = (k1_n <= 0) ? 0.0f : u1->fb[0][b][k1_n];
                                        d0_n = (k0_n <= 0) ? u0->dz[b] : u0->dist[0][b][k0_n];
                                        p0_n = hp0 ? ((k0_n <= 0) ? u0->pz[b] : (u0->fbp[0][b][k0_n] - fb0_n)) : 0.0f;
                                        d1_n = (k1_n <= 0) ? u1->dz[b] : u1->dist[0][b][k1_n];
                                        p1_n = hp1 ? ((k1_n <= 0) ? u1->pz[b] : (u1->fbp[0][b][k1_n] - fb1_n)) : 0.0f;
                                        d_dp = (d0_n - d0_o) + (d1_n - d1_o) + lam_pen * ((p0_n - p0_o) + (p1_n - p1_o));
                                        {
                                            float const v_th = cur_V - d_dp - 1e-6f;
                                            if (Vfut[rcap] >= v_th)
                                                continue;
                                            {
                                                int lo_r = 0, hi_r = rcap;
                                                while (lo_r < hi_r) {
                                                    int const mid_r = (lo_r + hi_r) >> 1;
                                                    if (Vfut[mid_r] < v_th) hi_r = mid_r; else lo_r = mid_r + 1;
                                                }
                                                max_sum = (f->mean_bits - 8 * (lo_r - r0)) - (cur_bits - u_bits[0][ch] - u_bits[1][ch]) - gi0->quant.part2_length - gi1->quant.part2_length;
                                            }
                                        }
                                        if (max_sum < 0)
                                            continue;
                                        nh0 = u_bits[0][ch] - gi0->quant.part2_length;
                                        nh1 = u_bits[1][ch] - gi1->quant.part2_length;
                                        if (fb0_o >= 0.0f && fb1_o >= 0.0f) {
                                            if ((int) ((fb0_n - fb0_o) + (fb1_n - fb1_o)) - 10 > max_sum - (nh0 + nh1))
                                                continue;
                                        }
                                        if (!sv_ready) {
                                            memcpy(sv0, ix0, n * sizeof(int));
                                            memcpy(sv1, ix1, n * sizeof(int));
                                            sv_ready = 1;
                                        }
                                        mx0 = (k0_n <= 0) ? (memset(ix0, 0, n * sizeof(int)), 0) : fq_quant_band_fits(f->xrpow[0][ch] + st_b, n, s0_n, ix0);
                                        mx1 = (k1_n <= 0) ? (memset(ix1, 0, n * sizeof(int)), 0) : fq_quant_band_fits(f->xrpow[1][ch] + st_b, n, s1_n, ix1);
                                        chg0 = memcmp(ix0, sv0, n * sizeof(int)) != 0;
                                        chg1 = memcmp(ix1, sv1, n * sizeof(int)) != 0;
                                        if (!chg0 && !chg1)
                                            continue;
                                        if (!chg0) { d0_n = d0_o; p0_n = p0_o; }
                                        if (!chg1) { d1_n = d1_o; p1_n = p1_o; }
                                        if (!chg0 || !chg1) {
                                            d_dp = (d0_n - d0_o) + (d1_n - d1_o) + lam_pen * ((p0_n - p0_o) + (p1_n - p1_o));
                                            float const v_th = cur_V - d_dp - 1e-6f;
                                            if (Vfut[rcap] >= v_th) {
                                                if (chg0) memcpy(ix0, sv0, n * sizeof(int));
                                                if (chg1) memcpy(ix1, sv1, n * sizeof(int));
                                                continue;
                                            }
                                            {
                                                int lo_r = 0, hi_r = rcap;
                                                while (lo_r < hi_r) {
                                                    int const mid_r = (lo_r + hi_r) >> 1;
                                                    if (Vfut[mid_r] < v_th) hi_r = mid_r; else lo_r = mid_r + 1;
                                                }
                                                max_sum = (f->mean_bits - 8 * (lo_r - r0)) - (cur_bits - u_bits[0][ch] - u_bits[1][ch]) - gi0->quant.part2_length - gi1->quant.part2_length;
                                            }
                                            if (max_sum < 0) {
                                                if (chg0) memcpy(ix0, sv0, n * sizeof(int));
                                                if (chg1) memcpy(ix1, sv1, n * sizeof(int));
                                                continue;
                                            }
                                        }
                                    }
                                    else {
                                        if (!ax_ready) {
                                            const FLOAT *const xr0 = gi0->granule.xr + st_b;
                                            const FLOAT *const xr1 = gi1->granule.xr + st_b;
                                            for (ii_b = 0; ii_b < n; ii_b++) {
                                                ax0[ii_b] = fabsf(xr0[ii_b]);
                                                ax1[ii_b] = fabsf(xr1[ii_b]);
                                            }
                                            ax_ready = 1;
                                        }
                                        if (!sv_ready) {
                                            memcpy(sv0, ix0, n * sizeof(int));
                                            memcpy(sv1, ix1, n * sizeof(int));
                                            sv_ready = 1;
                                        }
                                        mx0 = fq_quant_noise_fits(f->xrpow[0][ch] + st_b, ax0, n, s0_n, u0->mxp[b], ix0, &n0_n, &eq0_n);
                                        mx1 = fq_quant_noise_fits(f->xrpow[1][ch] + st_b, ax1, n, s1_n, u1->mxp[b], ix1, &n1_n, &eq1_n);
                                        chg0 = memcmp(ix0, sv0, n * sizeof(int)) != 0;
                                        chg1 = memcmp(ix1, sv1, n * sizeof(int)) != 0;
                                        if (!chg0 && !chg1)
                                            continue;
                                        d0_n = chg0 ? fq_dist_fast(u0->p_lo_b[b], u0->p_hi_b[b], u0->wxa[b], fq_eff_noise_m(gfc, n0_n, eq0_n, u0->en[b], u0->sqrt_en[b], u0->env_beta[b]), u0->inv_xmin[b]) : d0_o;
                                        p0_n = chg0 ? (hp0 ? fq_hole_pen_fast(u0->kn[b], fp->hole_p, u0->hole_scale, u0->hole_floor, eq0_n, u0->en[b], u0->inv_en[b]) : 0.0f) : p0_o;
                                        d1_n = chg1 ? fq_dist_fast(u1->p_lo_b[b], u1->p_hi_b[b], u1->wxa[b], fq_eff_noise_m(gfc, n1_n, eq1_n, u1->en[b], u1->sqrt_en[b], u1->env_beta[b]), u1->inv_xmin[b]) : d1_o;
                                        p1_n = chg1 ? (hp1 ? fq_hole_pen_fast(u1->kn[b], fp->hole_p, u1->hole_scale, u1->hole_floor, eq1_n, u1->en[b], u1->inv_en[b]) : 0.0f) : p1_o;
                                        d_dp = (d0_n - d0_o) + (d1_n - d1_o) + lam_pen * ((p0_n - p0_o) + (p1_n - p1_o));
                                        {
                                            float const v_th = cur_V - d_dp - 1e-6f;
                                            if (Vfut[rcap] >= v_th) {
                                                if (chg0) memcpy(ix0, sv0, n * sizeof(int));
                                                if (chg1) memcpy(ix1, sv1, n * sizeof(int));
                                                continue;
                                            }
                                            {
                                                int lo_r = 0, hi_r = rcap;
                                                while (lo_r < hi_r) {
                                                    int const mid_r = (lo_r + hi_r) >> 1;
                                                    if (Vfut[mid_r] < v_th) hi_r = mid_r; else lo_r = mid_r + 1;
                                                }
                                                max_sum = (f->mean_bits - 8 * (lo_r - r0)) - (cur_bits - u_bits[0][ch] - u_bits[1][ch]) - gi0->quant.part2_length - gi1->quant.part2_length;
                                            }
                                        }
                                        if (max_sum < 0) {
                                            if (chg0) memcpy(ix0, sv0, n * sizeof(int));
                                            if (chg1) memcpy(ix1, sv1, n * sizeof(int));
                                            continue;
                                        }
                                        nh0 = u_bits[0][ch] - gi0->quant.part2_length;
                                        nh1 = u_bits[1][ch] - gi1->quant.part2_length;
                                    }
                                    {
                                        int     lim0, lim1, upd0 = 0, upd1 = 0;
                                        /* Exact count1/rzero fast path + zero-cache-mutation fixed-layout screen! */
                                        {
                                            int     est_nh0 = nh0, est_nh1 = nh1, m_tot = 0, ok_scr = 1;
                                            int     ex0 = !chg0, ex1 = !chg1;
                                            if (chg0) {
                                                if (st_b >= lo0->bigv && mx0 <= 1
                                                    && (lo0->bigv == 0 || (unsigned int) (gi0->quant.l3_enc[lo0->bigv - 2] | gi0->quant.l3_enc[lo0->bigv - 1]) > 1)) {
                                                    const int *const ix_u = gi0->quant.l3_enc;
                                                    int ii_c = Min(SAMPLES_PER_GRANULE, Max(lo0->c1_end, st_b + n));
                                                    int a1_c = 0, a2_c = 0;
                                                    ii_c = ((ii_c + 1) >> 1) << 1;
                                                    for (; ii_c > lo0->bigv; ii_c -= 2) if (ix_u[ii_c - 1] | ix_u[ii_c - 2]) break;
                                                    for (; ii_c - 3 >= lo0->bigv; ii_c -= 4) {
                                                        int const p = ((ix_u[ii_c - 4] * 2 + ix_u[ii_c - 3]) * 2 + ix_u[ii_c - 2]) * 2 + ix_u[ii_c - 1];
                                                        a1_c += t32l[p]; a2_c += t33l[p];
                                                    }
                                                    if (ii_c == lo0->bigv) {
                                                        est_nh0 = (nh0 - lo0->c1bits) + (a1_c > a2_c ? a2_c : a1_c);
                                                        nh0 = est_nh0;
                                                        ex0 = 1;
                                                    }
                                                    else
                                                        ok_scr = 0;
                                                }
                                                else if (sfb_l[b + 1] < lo0->bigv || (sfb_l[b + 1] == lo0->bigv && mx0 > 1)) {
                                                    int const obm = hc0->bm[b];
                                                    int const ocl = obm == 0 ? -1 : (obm > 15 ? 6 : (int) fq_hclass[obm]);
                                                    int const ncl = mx0 == 0 ? -1 : (mx0 > 15 ? 6 : (int) fq_hclass[mx0]);
                                                    m_tot += (ocl == ncl) ? 2 : 8;
                                                    est_nh0 = fq_huff_fixed_bits_b(hc0, gi0->quant.l3_enc, sfb_l, lo0, b, mx0, sv0);
                                                }
                                                else
                                                    ok_scr = 0;
                                            }
                                            if (chg1) {
                                                if (st_b >= lo1->bigv && mx1 <= 1
                                                    && (lo1->bigv == 0 || (unsigned int) (gi1->quant.l3_enc[lo1->bigv - 2] | gi1->quant.l3_enc[lo1->bigv - 1]) > 1)) {
                                                    const int *const ix_u = gi1->quant.l3_enc;
                                                    int ii_c = Min(SAMPLES_PER_GRANULE, Max(lo1->c1_end, st_b + n));
                                                    int a1_c = 0, a2_c = 0;
                                                    ii_c = ((ii_c + 1) >> 1) << 1;
                                                    for (; ii_c > lo1->bigv; ii_c -= 2) if (ix_u[ii_c - 1] | ix_u[ii_c - 2]) break;
                                                    for (; ii_c - 3 >= lo1->bigv; ii_c -= 4) {
                                                        int const p = ((ix_u[ii_c - 4] * 2 + ix_u[ii_c - 3]) * 2 + ix_u[ii_c - 2]) * 2 + ix_u[ii_c - 1];
                                                        a1_c += t32l[p]; a2_c += t33l[p];
                                                    }
                                                    if (ii_c == lo1->bigv) {
                                                        est_nh1 = (nh1 - lo1->c1bits) + (a1_c > a2_c ? a2_c : a1_c);
                                                        nh1 = est_nh1;
                                                        ex1 = 1;
                                                    }
                                                    else
                                                        ok_scr = 0;
                                                }
                                                else if (ok_scr && (sfb_l[b + 1] < lo1->bigv || (sfb_l[b + 1] == lo1->bigv && mx1 > 1))) {
                                                    int const obm = hc1->bm[b];
                                                    int const ocl = obm == 0 ? -1 : (obm > 15 ? 6 : (int) fq_hclass[obm]);
                                                    int const ncl = mx1 == 0 ? -1 : (mx1 > 15 ? 6 : (int) fq_hclass[mx1]);
                                                    m_tot += (ocl == ncl) ? 2 : 8;
                                                    est_nh1 = fq_huff_fixed_bits_b(hc1, gi1->quant.l3_enc, sfb_l, lo1, b, mx1, sv1);
                                                }
                                                else
                                                    ok_scr = 0;
                                            }
                                            if (ok_scr && (est_nh0 + est_nh1 - m_tot) > max_sum) {
                                                if (chg0) memcpy(ix0, sv0, n * sizeof(int));
                                                if (chg1) memcpy(ix1, sv1, n * sizeof(int));
                                                continue;
                                            }
                                            sbm0 = hc0->bm[b]; shv0 = hc0->have_cls;
                                            sbm1 = hc1->bm[b]; shv1 = hc1->have_cls;
                                            if (!ex0) {
                                                int const lb_nh1 = ex1 ? nh1 : (ok_scr ? Max(lo1->c1bits, est_nh1 - m_tot) : lo1->c1bits);
                                                lim0 = Min(MAX_BITS_PER_CHANNEL - gi0->quant.part2_length, max_sum - lb_nh1);
                                                if (lim0 < 0) {
                                                    memcpy(ix0, sv0, n * sizeof(int));
                                                    if (chg1) memcpy(ix1, sv1, n * sizeof(int));
                                                    continue;
                                                }
                                                for (cc = 0; cc < 7; cc++) sba0[cc] = hc0->bacc[cc][b];
                                                fq_hcache_update_band(hc0, gi0->quant.l3_enc, sfb_l, b);
                                                upd0 = 1;
                                                nh0 = fq_huff_bits_cached_lim(gfc, gi0, hc0, NULL, lim0 + 1);
                                                if (nh0 > lim0) {
                                                    memcpy(ix0, sv0, n * sizeof(int));
                                                    if (chg1) memcpy(ix1, sv1, n * sizeof(int));
                                                    hc0->bm[b] = sbm0;
                                                    for (cc = 0; cc < 7; cc++) {
                                                        if ((shv0 >> cc) & 1) hc0->bacc[cc][b] = sba0[cc];
                                                        else if ((hc0->have_cls >> cc) & 1)
                                                            hc0->bacc[cc][b] = (sbm0 == 0) ? fq_hpairs_zero(n, cc) : ((cc == 6 || sbm0 <= fq_hcmax[cc]) ? fq_hpairs(gi0->quant.l3_enc, sfb_l[b], sfb_l[b + 1], cc) : 0);
                                                    }
                                                    continue;
                                                }
                                            }
                                            if (!ex1) {
                                                lim1 = Min(MAX_BITS_PER_CHANNEL - gi1->quant.part2_length, max_sum - nh0);
                                                if (lim1 < 0) {
                                                    if (chg0) memcpy(ix0, sv0, n * sizeof(int));
                                                    memcpy(ix1, sv1, n * sizeof(int));
                                                    if (upd0) {
                                                        hc0->bm[b] = sbm0;
                                                        for (cc = 0; cc < 7; cc++) {
                                                            if ((shv0 >> cc) & 1) hc0->bacc[cc][b] = sba0[cc];
                                                            else if ((hc0->have_cls >> cc) & 1)
                                                                hc0->bacc[cc][b] = (sbm0 == 0) ? fq_hpairs_zero(n, cc) : ((cc == 6 || sbm0 <= fq_hcmax[cc]) ? fq_hpairs(gi0->quant.l3_enc, sfb_l[b], sfb_l[b + 1], cc) : 0);
                                                        }
                                                    }
                                                    continue;
                                                }
                                                for (cc = 0; cc < 7; cc++) sba1[cc] = hc1->bacc[cc][b];
                                                fq_hcache_update_band(hc1, gi1->quant.l3_enc, sfb_l, b);
                                                upd1 = 1;
                                                nh1 = fq_huff_bits_cached_lim(gfc, gi1, hc1, NULL, lim1 + 1);
                                                if (nh1 > lim1) {
                                                    if (chg0) memcpy(ix0, sv0, n * sizeof(int));
                                                    memcpy(ix1, sv1, n * sizeof(int));
                                                    if (upd0) {
                                                        hc0->bm[b] = sbm0;
                                                        for (cc = 0; cc < 7; cc++) {
                                                            if ((shv0 >> cc) & 1) hc0->bacc[cc][b] = sba0[cc];
                                                            else if ((hc0->have_cls >> cc) & 1)
                                                                hc0->bacc[cc][b] = (sbm0 == 0) ? fq_hpairs_zero(n, cc) : ((cc == 6 || sbm0 <= fq_hcmax[cc]) ? fq_hpairs(gi0->quant.l3_enc, sfb_l[b], sfb_l[b + 1], cc) : 0);
                                                        }
                                                    }
                                                    hc1->bm[b] = sbm1;
                                                    for (cc = 0; cc < 7; cc++) {
                                                        if ((shv1 >> cc) & 1) hc1->bacc[cc][b] = sba1[cc];
                                                        else if ((hc1->have_cls >> cc) & 1)
                                                            hc1->bacc[cc][b] = (sbm1 == 0) ? fq_hpairs_zero(n, cc) : ((cc == 6 || sbm1 <= fq_hcmax[cc]) ? fq_hpairs(gi1->quant.l3_enc, sfb_l[b], sfb_l[b + 1], cc) : 0);
                                                    }
                                                    continue;
                                                }
                                            }
                                            ub0 = nh0 + gi0->quant.part2_length;
                                            ub1 = nh1 + gi1->quant.part2_length;
                                            new_tot = cur_bits - u_bits[0][ch] - u_bits[1][ch] + ub0 + ub1;
                                            new_sh = (f->mean_bits >= new_tot) ? (f->mean_bits - new_tot) / 8 : -((new_tot - f->mean_bits + 7) / 8);
                                            new_r = r0 + new_sh;
                                            if (ub0 <= MAX_BITS_PER_CHANNEL && ub1 <= MAX_BITS_PER_CHANNEL && new_r >= 0) {
                                                new_V = Vfut[new_r > rcap ? rcap : new_r];
                                                if (d_dp + (new_V - cur_V) < -1e-6f) {
                                                    gi0->quant.scalefac[b] = sf_new;
                                                    gi1->quant.scalefac[b] = sf_new;
                                                    cur_D += (d0_n - d0_o) + (d1_n - d1_o);
                                                    cur_bits = new_tot; cur_r = new_r; cur_V = new_V;
                                                    u_bits[0][ch] = ub0; u_bits[1][ch] = ub1;
                                                    d0_o = d0_n; p0_o = p0_n; d1_o = d1_n; p1_o = p1_n;
                                                    if (chg0) {
                                                        memcpy(sv0, ix0, n * sizeof(int));
                                                        if (!upd0) fq_hcache_update_band(hc0, gi0->quant.l3_enc, sfb_l, b);
                                                        {
                                                            int const nh0_ex = fq_huff_bits_cached(gfc, gi0, hc0, lo0);
                                                            if (nh0_ex != nh0) {
                                                                int const ub0_ex = nh0_ex + gi0->quant.part2_length;
                                                                cur_bits += ub0_ex - u_bits[0][ch];
                                                                u_bits[0][ch] = ub0_ex;
                                                            }
                                                        }
                                                    }
                                                    if (chg1) {
                                                        memcpy(sv1, ix1, n * sizeof(int));
                                                        if (!upd1) fq_hcache_update_band(hc1, gi1->quant.l3_enc, sfb_l, b);
                                                        {
                                                            int const nh1_ex = fq_huff_bits_cached(gfc, gi1, hc1, lo1);
                                                            if (nh1_ex != nh1) {
                                                                int const ub1_ex = nh1_ex + gi1->quant.part2_length;
                                                                cur_bits += ub1_ex - u_bits[1][ch];
                                                                u_bits[1][ch] = ub1_ex;
                                                            }
                                                        }
                                                    }
                                                    {
                                                        int const sh_ex = (f->mean_bits >= cur_bits) ? (f->mean_bits - cur_bits) / 8 : -((cur_bits - f->mean_bits + 7) / 8);
                                                        cur_r = r0 + sh_ex;
                                                        cur_V = Vfut[cur_r > rcap ? rcap : cur_r];
                                                    }
                                                    any_imp = 1;
                                                    break;
                                                }
                                            }
                                            if (chg0) memcpy(ix0, sv0, n * sizeof(int));
                                            if (chg1) memcpy(ix1, sv1, n * sizeof(int));
                                            if (upd0) {
                                                hc0->bm[b] = sbm0;
                                                for (cc = 0; cc < 7; cc++) {
                                                    if ((shv0 >> cc) & 1) hc0->bacc[cc][b] = sba0[cc];
                                                    else if ((hc0->have_cls >> cc) & 1)
                                                        hc0->bacc[cc][b] = (sbm0 == 0) ? fq_hpairs_zero(n, cc) : ((cc == 6 || sbm0 <= fq_hcmax[cc]) ? fq_hpairs(gi0->quant.l3_enc, sfb_l[b], sfb_l[b + 1], cc) : 0);
                                                }
                                            }
                                            if (upd1) {
                                                hc1->bm[b] = sbm1;
                                                for (cc = 0; cc < 7; cc++) {
                                                    if ((shv1 >> cc) & 1) hc1->bacc[cc][b] = sba1[cc];
                                                    else if ((hc1->have_cls >> cc) & 1)
                                                        hc1->bacc[cc][b] = (sbm1 == 0) ? fq_hpairs_zero(n, cc) : ((cc == 6 || sbm1 <= fq_hcmax[cc]) ? fq_hpairs(gi1->quant.l3_enc, sfb_l[b], sfb_l[b + 1], cc) : 0);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (!any_imp)
                    break;
            }
            /* Scalefac_compress (slen1/slen2) drop search: save 5-11 bits/granule by clamping 1-3 outlier scalefactors */
            {
                for (ch = 0; ch < cfg->channels_out; ch++) {
                    for (gr = 0; gr < cfg->mode_gr; gr++) {
                        gr_info *const gi = &f->tt[gr][ch];
                        fq_unit const *const u = &f->units[gr * 2 + ch];
                        int const mult = 2 << gi->quant.scalefac_scale;
                        int     comp_cur = gi->quant.scalefac_compress;
                        int     n1_u = 11, n2_u = 10, grp;
                        if (!u->active || gi->granule.block_type != NORM_TYPE || gi->granule.max_nonzero_coeff <= 0)
                            continue;
                        if (gr == 1 && f->share[ch]) {
                            n1_u = ((f->share[ch] & 1) ? 0 : 6) + ((f->share[ch] & 2) ? 0 : 5);
                            n2_u = ((f->share[ch] & 4) ? 0 : 5) + ((f->share[ch] & 8) ? 0 : 5);
                        }
                        for (grp = 0; grp < 2; grp++) {
                            int const b_lo = grp == 0 ? 0 : 11;
                            int const b_hi = grp == 0 ? Min(11, u->nsf) : u->nsf;
                            int const sl_cur = grp == 0 ? fq_slen1[comp_cur] : fq_slen2[comp_cur];
                            int const n_u = grp == 0 ? n1_u : n2_u;
                            int     sl_try, cap_try, b, cnt_over = 0, over_b[4], new_comp = -1, new_p2 = 999, ii;
                            int     other_max = 0;
                            if (sl_cur <= 0 || n_u == 0)
                                continue;
                            sl_try = sl_cur - 1;
                            cap_try = grp == 0 ? fq_cap1[sl_try] : fq_cap2[sl_try];
                            for (b = 0; b < u->nsf; b++) {
                                int const cl = b < 6 ? 0 : b < 11 ? 1 : b < 16 ? 2 : 3;
                                if (gr == 1 && ((f->share[ch] >> cl) & 1))
                                    continue;
                                if (b < b_lo || b >= b_hi) {
                                    if (gi->quant.scalefac[b] > other_max)
                                        other_max = gi->quant.scalefac[b];
                                }
                            }
                            for (ii = 0; ii < 16; ii++) {
                                int const c1 = fq_cap1[fq_slen1[ii]], c2 = fq_cap2[fq_slen2[ii]];
                                int const ok_g = (grp == 0) ? (c1 >= cap_try && fq_slen1[ii] <= sl_try && c2 >= other_max)
                                                            : (c2 >= cap_try && fq_slen2[ii] <= sl_try && c1 >= other_max);
                                int const p2 = fq_slen1[ii] * n1_u + fq_slen2[ii] * n2_u;
                                if (ok_g && p2 < new_p2) { new_p2 = p2; new_comp = ii; }
                            }
                            if (new_comp < 0 || new_p2 >= gi->quant.part2_length)
                                continue;
                            for (b = b_lo; b < b_hi; b++) {
                                int const cl = b < 6 ? 0 : b < 11 ? 1 : b < 16 ? 2 : 3;
                                if (gi->quant.scalefac[b] > cap_try) {
                                    if ((f->share[ch] >> cl) & 1) { cnt_over = 99; break; }
                                    if (cnt_over < 4) over_b[cnt_over] = b;
                                    cnt_over++;
                                }
                            }
                            if (cnt_over == 0 || cnt_over > 3)
                                continue;
                            {
                                int     saved_ix_all[SAMPLES_PER_GRANULE], k_o;
                                fq_hcache saved_hc = hc_u[gr][ch];
                                float   dD_tot = 0.0f, dP_tot = 0.0f;
                                int     ok_q = 1;
                                memcpy(saved_ix_all, gi->quant.l3_enc, SAMPLES_PER_GRANULE * sizeof(int));
                                for (k_o = 0; k_o < cnt_over; k_o++) {
                                    int const bb = over_b[k_o];
                                    int const n = gi->granule.width[bb], st_b = u->start[bb];
                                    int    *const ix_b = gi->quant.l3_enc + st_b;
                                    const FLOAT *const xr_b = gi->granule.xr + st_b;
                                    const FLOAT *const xp_b = f->xrpow[gr][ch] + st_b;
                                    float   ax_b[SAMPLES_PER_GRANULE], eq_o, n_o, eq_n, n_n, d_o, d_n, p_o, p_n;
                                    int     s_o = gi->quant.global_gain - mult * (gi->quant.scalefac[bb] + (gi->quant.preflag ? pretab[bb] : 0));
                                    int     s_n = gi->quant.global_gain - mult * (cap_try + (gi->quant.preflag ? pretab[bb] : 0));
                                    int const hp = (u->kappa_u > 0.0f && u->n_eff[bb] > 0 && u->en[bb] > u->xmin[bb]);
                                    int     ii_b;
                                    if (s_o < -FQ_SOFF) s_o = -FQ_SOFF;
                                    if (s_o >= 300) s_o = 299;
                                    if (s_n < -FQ_SOFF || s_n >= 300 || u->mxp[bb] * fq_istep[s_n + FQ_SOFF] > 8190.0f) { ok_q = 0; break; }
                                    for (ii_b = 0; ii_b < n; ii_b++) ax_b[ii_b] = fabsf(xr_b[ii_b]);
                                    n_o = fq_noise_band_ax_mx(ax_b, ix_b, n, s_o, hc_u[gr][ch].bm[bb], &eq_o);
                                    d_o = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], fq_eff_noise_m(gfc, n_o, eq_o, u->en[bb], u->sqrt_en[bb], u->env_beta[bb]), u->inv_xmin[bb]);
                                    p_o = hp ? fq_hole_pen_fast(u->kn[bb], fp->hole_p, u->hole_scale, u->hole_floor, eq_o, u->en[bb], u->inv_en[bb]) : 0.0f;
                                    (void) fq_quant_noise_fits(xp_b, ax_b, n, s_n, u->mxp[bb], ix_b, &n_n, &eq_n);
                                    d_n = fq_dist_fast(u->p_lo_b[bb], u->p_hi_b[bb], u->wxa[bb], fq_eff_noise_m(gfc, n_n, eq_n, u->en[bb], u->sqrt_en[bb], u->env_beta[bb]), u->inv_xmin[bb]);
                                    p_n = hp ? fq_hole_pen_fast(u->kn[bb], fp->hole_p, u->hole_scale, u->hole_floor, eq_n, u->en[bb], u->inv_en[bb]) : 0.0f;
                                    dD_tot += (d_n - d_o);
                                    dP_tot += (p_n - p_o);
                                    fq_hcache_update_band(&hc_u[gr][ch], gi->quant.l3_enc, sfb_l, bb);
                                }
                                if (ok_q) {
                                    fq_hlayout lo_try;
                                    int const nh = fq_huff_bits_cached(gfc, gi, &hc_u[gr][ch], &lo_try);
                                    int const new_ub = nh + new_p2;
                                    int const new_tot = cur_bits - u_bits[gr][ch] + new_ub;
                                    int const new_sh = (f->mean_bits >= new_tot) ? (f->mean_bits - new_tot) / 8 : -((new_tot - f->mean_bits + 7) / 8);
                                    int const new_r = r0 + new_sh;
                                    if (new_ub <= MAX_BITS_PER_CHANNEL && new_r >= 0) {
                                        float const new_V = Vfut[new_r > rcap ? rcap : new_r];
                                        if (dD_tot + lam_pen * dP_tot + (new_V - cur_V) < -1e-6f) {
                                            for (k_o = 0; k_o < cnt_over; k_o++)
                                                gi->quant.scalefac[over_b[k_o]] = cap_try;
                                            gi->quant.scalefac_compress = new_comp;
                                            gi->quant.part2_length = new_p2;
                                            comp_cur = new_comp;
                                            cur_D += dD_tot;
                                            cur_bits = new_tot;
                                            cur_r = new_r;
                                            cur_V = new_V;
                                            u_bits[gr][ch] = new_ub;
                                            lo_u[gr][ch] = lo_try;
                                            continue;
                                        }
                                    }
                                }
                                memcpy(gi->quant.l3_enc, saved_ix_all, SAMPLES_PER_GRANULE * sizeof(int));
                                hc_u[gr][ch] = saved_hc;
                            }
                        }
                    }
                }
            }
            /* Post-sf_polish RDOQ omitted: pre-sf_polish RDOQ + sf_polish already converge within noise floor. */
            best_bits = cur_bits;
            best_D = cur_D;
        }
    }
    for (gr = 0; gr < cfg->mode_gr; gr++)
        for (ch = 0; ch < cfg->channels_out; ch++) {
            if (f->units[gr * 2 + ch].active) {
                gr_info *const gi = &f->tt[gr][ch];
                if (have_lo_u[gr][ch]) {
                    fq_hlayout const *const lo = &lo_u[gr][ch];
                    gi->huffman.big_values = lo->bigv;
                    gi->huffman.count1 = lo->c1_end;
                    gi->huffman.count1table_select = lo->c1tbl;
                    gi->huffman.count1bits = lo->c1bits;
                    gi->huffman.region0_count = lo->r0c;
                    gi->huffman.region1_count = lo->r1c;
                    gi->huffman.table_select[0] = lo->tbl[0];
                    gi->huffman.table_select[1] = lo->tbl[1];
                    gi->huffman.table_select[2] = lo->tbl[2];
                    gi->huffman.part2_3_length = u_bits[gr][ch] - gi->quant.part2_length;
#ifdef FQ_CHECK
                    {
                        fq_hlayout lo_ref;
                        int const b_ref = fq_huff_bits_ex(gfc, gi, &lo_ref);
                        if (b_ref != gi->huffman.part2_3_length || lo_ref.bigv != lo->bigv || lo_ref.c1_end != lo->c1_end
                            || lo_ref.r0c != lo->r0c || lo_ref.r1c != lo->r1c || lo_ref.c1tbl != lo->c1tbl
                            || lo_ref.tbl[0] != lo->tbl[0] || lo_ref.tbl[1] != lo->tbl[1] || lo_ref.tbl[2] != lo->tbl[2]) {
                            fprintf(stderr, "flame: cached lo_u mismatch bits %d vs %d\n", gi->huffman.part2_3_length, b_ref);
                            abort();
                        }
                    }
#endif
                }
                else
                    fq_huff_final(gfc, gi);
            }
        }
#ifdef FQ_CHECK
    if (best_bits >= 0) {
        int     sum = 0;
        for (gr = 0; gr < cfg->mode_gr; gr++)
            for (ch = 0; ch < cfg->channels_out; ch++)
                if (f->units[gr * 2 + ch].active)
                    sum += f->tt[gr][ch].huffman.part2_3_length + f->tt[gr][ch].quant.part2_length;
        if (sum != best_bits) {
            fprintf(stderr, "flame: frame is %d bits, was counted as %d\n", sum, best_bits);
            abort();
        }
    }
#endif
    *l2_used = best_l2;
    *D_used = best_D;
    return Max(best_bits, 0);
}


/*
 * FLAME's own masking model.
 *
 * LAME's thresholds are made to find what cannot be heard at all. At the
 * bitrates FLAME works at the noise is well above them nearly everywhere, and
 * what matters is how the thresholds of the bands compare. Measured against
 * six objective quality models, a second opinion on that helps: thresholds
 * computed from the MDCT energies of the bands themselves, where
 *  - every band masks its neighbours, 8 dB per Bark upwards and 20 downwards
 *    (mask_up, mask_lo), far wider than LAME spreads;
 *  - a band whose energy sits in a few lines masks up to mask_tonal dB less
 *    than a band of noise. Without this term the model does harm.
 * The result is scaled so that over the audible bands of the block it agrees
 * with LAME's thresholds on average (only the shape is taken from it, the
 * level stays LAME's), and each threshold then moves the fraction mask_blend
 * of the way, in dB, from LAME's value to the model's.
 *
 * hf_offset moves the thresholds from 4.5 kHz up, by that many dB from 12 kHz
 * up and proportionally less (in Bark) below.
 */
static void
fq_geom_init(const lame_internal_flags * gfc, const flame_params_t * fp, const gr_info * gi, fq_geom * g)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    int const nb = gi->granule.psymax, nl = gi->granule.psy_lmax, nsf = gi->granule.sfbmax;
    int const is_short = (gi->granule.block_type == SHORT_TYPE);
    float const hz_l = cfg->samplerate_out / 1152.0f, hz_s = cfg->samplerate_out / 384.0f;
    float const lp_hz = (cfg->lowpass2 > 0) ? (0.5f * cfg->lowpass2 * cfg->samplerate_out) : 0.0f;
    float   z[SFBMAX];
    int     win[SFBMAX], b, k, j = 0;
    for (b = 0; b < nb; b++) {
        int const n = gi->granule.width[b];
        float   lo, hi, hi_clip, fc, r;
        int     ne;
        if (b < nl) {
            lo = j * hz_l;
            hi = (j + n) * hz_l;
            win[b] = 0;
        }
        else {
            int const sfb = gi->granule.sfb_smin + (b - nl) / 3;
            lo = gfc->scalefac_band.s[sfb] * hz_s;
            hi = gfc->scalefac_band.s[sfb + 1] * hz_s;
            win[b] = 1 + (b - nl) % 3;
        }
        z[b] = fq_bark(0.5f * (lo + hi));
        g->zb[b] = z[b];
        g->wz[b] = fq_bark(hi) - fq_bark(lo);
        g->kap_mul[b] = 1.0f;
        hi_clip = (lp_hz > 0.0f && hi > lp_hz) ? Max(lo, lp_hz) : hi;
        g->w_band[b] = fq_band_weight(fp, lo, hi_clip, (is_short && b >= nl));
        fc = 0.5f * (lo + hi_clip); (void) fc;
        if (lp_hz > 0.0f && hi > lp_hz)
            ne = (hi_clip <= lo) ? 0 : Max(1, (int) (n * (hi_clip - lo) / (hi - lo) + 0.5f));
        else
            ne = n;
        if (b >= nsf)
            ne = 0;
        g->n_eff[b] = ne;
        r = (z[b] - 18.0f) / (23.5f - 18.0f);
        r = Min(Max(r, 0.0f), 1.0f);
        g->hf[b] = powf(10.0f, 0.1f * fp->hf_offset * r);
        {
            float const tr = (z[b] - 21.4f) / (24.2f - 21.4f);
            g->sthf[b] = Min(Max(tr, 0.0f), 1.0f);
        }
        j += n;
    }
    for (b = 0; b < nb; b++)
        for (k = 0; k < nb; k++) {
            float const dz = z[b] - z[k];
            float const a = (dz >= 0) ? fp->mask_up * dz : -fp->mask_lo * dz;
            /* the windows of a short block do not mask each other here */
            g->S[b][k] = (win[k] == win[b] && a < 80) ? powf(10.0f, -0.1f * a) : 0.0f;
        }
    g->dp_lo = 0.0f;
    g->dp_hi = 0.0f;
    g->nb = nb;
    g->nsf = nsf;
    g->ready = 1;
}

static void
fq_mask_model_ex(const lame_internal_flags * gfc, const flame_params_t * fp, fq_geom * g, const gr_info * gi,
                 FLOAT * l3_xmin, float *en_out, float *ton_out, float *ath_out)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    ATH_t const *const ATH = gfc->ATH;
    int const nb = gi->granule.psymax, nl = gi->granule.psy_lmax;
    float const hz_l = cfg->samplerate_out / 1152.0f, hz_s = cfg->samplerate_out / 384.0f;
    float   en[SFBMAX], eg[SFBMAX], M[SFBMAX], ath[SFBMAX];
    float   sw = 0, sd = 0, c = 1;
    int     b, k, j = 0;

    if (!g->ready || g->nb != nb || g->nsf != gi->granule.sfbmax)
        fq_geom_init(gfc, fp, gi, g);
    if (fp->mask_blend > 0) {
        for (b = 0; b < nb; b++) {
            const FLOAT *const xr = gi->granule.xr + j;
            int const n = gi->granule.width[b];
            float   e = 0, pk = 0, ton = 0, lf;
            int     i;
            for (i = 0; i < n; i++) {
                float const x2 = xr[i] * xr[i];
                e += x2;
                if (x2 > pk)
                    pk = x2;
            }
            if (b < nl) {
                lf = gfc->sv_qnt.longfact[b];
                ath[b] = athAdjust(ATH->adjust_factor, ATH->l[b], ATH->floor, cfg->ATHfixpoint) * lf;
                if (e > 1e-20f && n >= 4) {
                    /* peak line over mean line: about 0.58 + ln(n) for noise, most of n for a tone */
                    float const rn = 0.58f + 0.69314718f * fq_fast_log2f((float) n), rt = Max(0.7f * n, rn * 1.3f);
                    ton = fq_fast_log2f(pk * n / (e * rn)) / fq_fast_log2f(rt / rn);
                    ton = Min(Max(ton, 0.0f), 1.0f);
                }
                if (en_out) {
                    en_out[b] = e;
                    ton_out[b] = ton;
                    ath_out[b] = ath[b];
                }
            }
            else {
                int const sfb = gi->granule.sfb_smin + (b - nl) / 3;
                lf = gfc->sv_qnt.shortfact[sfb];
                ath[b] = athAdjust(ATH->adjust_factor, ATH->s[sfb], ATH->floor, cfg->ATHfixpoint) * lf;
            }
            en[b] = e;
            eg[b] = e * fq_fast_exp2f(-0.3321928095f * fp->mask_tonal * ton);
            M[b] = lf; /* for now */
            j += n;
        }
        for (b = 0; b < nb; b++) {
            const float *const S = g->S[b];
            float   m = 0;
            for (k = 0; k < nb; k++)
                m += S[k] * eg[k];
            M[b] *= m;
            if (en[b] > ath[b] && l3_xmin[b] < en[b] && M[b] > 0) {
                sw += g->wz[b];
                sd += g->wz[b] * (fq_fast_log2f(l3_xmin[b]) - fq_fast_log2f(Max(M[b], ath[b])));
            }
        }
        if (sw > 0)
            c = fq_fast_exp2f(sd / sw);
        j = 0;
        for (b = 0; b < nb; b++) {
            int const n = gi->granule.width[b];
            float   x, fl;
            if (b < nl)
                fl = j * hz_l;
            else
                fl = gfc->scalefac_band.s[gi->granule.sfb_smin + (b - nl) / 3] * hz_s;
            j += n;
            if (en[b] <= ath[b] || l3_xmin[b] >= en[b])
                continue;
            x = Max(M[b] * c, ath[b]);
            x = fq_fast_exp2f((1.0f - fp->mask_blend) * fq_fast_log2f(l3_xmin[b]) + fp->mask_blend * fq_fast_log2f(x));
            if (cfg->hf_masking_cap > 0 && fl >= cfg->hf_masking_cap_freq && x > en[b] * cfg->hf_masking_cap)
                x = en[b] * cfg->hf_masking_cap;
            if (x > en[b])
                x = en[b];
            l3_xmin[b] = x;
        }
    }
    if (fp->hf_offset != 0)
        for (b = 0; b < nb; b++)
            l3_xmin[b] *= g->hf[b];
}

static inline void
fq_mask_model(const lame_internal_flags * gfc, const flame_params_t * fp, fq_geom * g, const gr_info * gi, FLOAT * l3_xmin)
{
    fq_mask_model_ex(gfc, fp, g, gi, l3_xmin, NULL, NULL, NULL);
}

/* Two count1 quads span about 306 Hz. Concentrate diffuse high-band
   energy onto the stronger lines in each group before the bit search.
   Keep each M/S component's energy and skip transients and isolated tones. */
static void
fq_concentrate_texture(gr_info *gi, float strength)
{
    int start;
    if (gi->granule.block_type != NORM_TYPE || strength <= 0.0f)
        return;
    for (start = 176; start < SAMPLES_PER_GRANULE; start += 8) {
        FLOAT *x = gi->granule.xr + start;
        float energy = 0.0f, peak = 0.0f, kept = 0.0f;
        float threshold, gain;
        int i;
        for (i = 0; i < 8; ++i) {
            energy += x[i] * x[i];
            peak = Max(peak, fabsf(x[i]));
        }
        if (energy < 1e-20f || peak * peak > 0.65f * energy)
            continue;
        threshold = strength * peak * Min(1.0f, (start - 176) / 144.0f);
        for (i = 0; i < 8; ++i) {
            x[i] = copysignf(Max(0.0f, fabsf(x[i]) - threshold), x[i]);
            kept += x[i] * x[i];
        }
        gain = sqrtf(energy / kept);
        for (i = 0; i < 8; ++i)
            x[i] *= gain;
    }
}

static void
fq_hf_side_fold(lame_internal_flags * gfc, const fq_state * st, int gr)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    III_side_info_t *const l3_side = &gfc->l3_side;
    gr_info *gi0, *gi1;
    int     b_tr, ii;
    if (fq_high_profile(gfc)) {
        float const strength = 0.28f * Min(1.0f, Max(0.0f, (st->stereo_env - 0.002f) / 0.035f));
        fq_concentrate_texture(&l3_side->tt[gr][0], strength);
        fq_concentrate_texture(&l3_side->tt[gr][1], strength);
    }
    if (cfg->channels_out != 2 || st->p.side_cut <= 0 || st->p.side_cut >= 22)
        return;
    gi0 = &l3_side->tt[gr][0];
    gi1 = &l3_side->tt[gr][1];
    if (st->p.start_stop_fold) {
        if (gi0->granule.block_type == SHORT_TYPE || gi1->granule.block_type == SHORT_TYPE)
            return;
    }
    else if (gi0->granule.block_type != NORM_TYPE || gi1->granule.block_type != NORM_TYPE)
        return;
    for (b_tr = st->p.side_cut; b_tr < 22; b_tr++) {
        float const ramp = Min(1.0f, (float) (b_tr - st->p.side_cut + 1) / 3.0f);
        int const s0 = gfc->scalefac_band.l[b_tr];
        int const s1 = (b_tr < 21) ? gfc->scalefac_band.l[b_tr + 1] : SAMPLES_PER_GRANULE;
        float   eM = 0.0f, eS = 0.0f, eL = 0.0f, eR = 0.0f;
        float   g_side;
        for (ii = s0; ii < s1; ii++) {
            float const xm = gi0->granule.xr[ii], xs = gi1->granule.xr[ii];
            float const xl = (xm + xs) * 0.70710678f;
            float const xr = (xm - xs) * 0.70710678f;
            eM += xm * xm;
            eS += xs * xs;
            eL += xl * xl;
            eR += xr * xr;
        }
        if ((eL + eR) <= 1e-20f || eS <= 1e-20f)
            continue;
        {
            float const bal = 2.0f * sqrtf(eL * eR) / (eL + eR);
            g_side = 1.0f - ramp * (bal * bal);
        }
        if (g_side >= 0.999f)
            continue;
        for (ii = s0; ii < s1; ii++)
            gi1->granule.xr[ii] *= g_side;
        if (eM > 1e-20f) {
            float const removed_e = (1.0f - g_side * g_side) * eS;
            float const gm = Min(sqrtf(1.0f + removed_e / eM), 1.41421356f);
            for (ii = s0; ii < s1; ii++)
                gi0->granule.xr[ii] *= gm;
        }
    }
}

static void
fq_hf_side_fold_lr(lame_internal_flags * gfc, const fq_state * st, int gr)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    III_side_info_t *const l3_side = &gfc->l3_side;
    gr_info *gi0, *gi1;
    int     b_tr, ii;
    if (cfg->channels_out != 2 || st->p.side_cut <= 0 || st->p.side_cut >= 22)
        return;
    gi0 = &l3_side->tt[gr][0];
    gi1 = &l3_side->tt[gr][1];
    if (st->p.start_stop_fold) {
        if (gi0->granule.block_type == SHORT_TYPE || gi1->granule.block_type == SHORT_TYPE)
            return;
    }
    else if (gi0->granule.block_type != NORM_TYPE || gi1->granule.block_type != NORM_TYPE)
        return;
    for (b_tr = st->p.side_cut; b_tr < 22; b_tr++) {
        float const ramp = Min(1.0f, (float) (b_tr - st->p.side_cut + 1) / 3.0f);
        int const s0 = gfc->scalefac_band.l[b_tr];
        int const s1 = (b_tr < 21) ? gfc->scalefac_band.l[b_tr + 1] : SAMPLES_PER_GRANULE;
        float   eM = 0.0f, eS = 0.0f, eL = 0.0f, eR = 0.0f;
        float   g_side, gm = 1.0f;
        for (ii = s0; ii < s1; ii++) {
            float const xl = gi0->granule.xr[ii], xr = gi1->granule.xr[ii];
            float const xm = (xl + xr) * 0.70710678f;
            float const xs = (xl - xr) * 0.70710678f;
            eM += xm * xm;
            eS += xs * xs;
            eL += xl * xl;
            eR += xr * xr;
        }
        if ((eL + eR) <= 1e-20f || eS <= 1e-20f)
            continue;
        {
            float const bal = 2.0f * sqrtf(eL * eR) / (eL + eR);
            g_side = 1.0f - ramp * (bal * bal);
        }
        if (g_side >= 0.999f)
            continue;
        if (eM > 1e-20f) {
            float const removed_e = (1.0f - g_side * g_side) * eS;
            gm = Min(sqrtf(1.0f + removed_e / eM), 1.41421356f);
        }
        for (ii = s0; ii < s1; ii++) {
            float const xl = gi0->granule.xr[ii], xr = gi1->granule.xr[ii];
            float const xm = (xl + xr) * (0.70710678f * gm);
            float const xs = (xl - xr) * (0.70710678f * g_side);
            gi0->granule.xr[ii] = (xm + xs) * 0.70710678f;
            gi1->granule.xr[ii] = (xm - xs) * 0.70710678f;
        }
    }
}

static void
fq_analyze_units(lame_internal_flags * gfc, fq_state * st, fq_frame * f,
                 const III_psy_ratio ratio[2][2], int mode_ext)
{
    SessionConfig_t *const cfg = &gfc->cfg;
    III_side_info_t *const l3_side = &gfc->l3_side;
    FLOAT   l3_xmin[SFBMAX];
    int     gr, ch;
    float const orig_hfcap = cfg->hf_masking_cap;

    f->mode_ext = mode_ext;
    for (gr = 0; gr < cfg->mode_gr; gr++) {
        if (mode_ext == MPG_MD_MS_LR) {
            ms_convert(&gfc->l3_side, gr);
            fq_hf_side_fold(gfc, st, gr);
        }
        else if (st->p.rdo_ms >= 2 && cfg->channels_out == 2) {
            fq_hf_side_fold_lr(gfc, st, gr);
        }
        for (ch = 0; ch < cfg->channels_out; ch++) {
            gr_info *const gi = &l3_side->tt[gr][ch];
            fq_unit *const u = &f->units[gr * 2 + ch];
            int const is_side = (ch == 1 && mode_ext == MPG_MD_MS_LR);
            int const sfb21_extra = gfc->sv_qnt.sfb21_extra;
            gfc->sv_qnt.sfb21_extra = 1;
            set_masking_lower(gfc, gi, 0);
            init_outer_loop(gfc, gi);
            u->active = init_xrpow(gfc, gi, f->xrpow[gr][ch]);
            if (u->active) {
                if (is_side && st->p.side_hfcap != 0.0f) {
                    cfg->hf_masking_cap = (st->p.side_hfcap > 0.0f) ? 0.0f
                        : powf(10.0f, 0.1f * st->p.side_hfcap);
                }
                (void) calc_xmin(gfc, &ratio[gr][ch], gi, l3_xmin);
                {
                    fq_geom *const gm = &st->geom[gi->granule.block_type == SHORT_TYPE];
                    float const r_sm = (gfc->flame_ms_ener_ratio && cfg->channels_out == 2) ? gfc->flame_ms_ener_ratio[gr] : 0.0f;
                    float const stereo_t = Min(Max((r_sm - 0.02f) / 0.12f, 0.0f), 1.0f);
                    float const stereo_t_env = Min(Max((st->stereo_env - 0.02f) / 0.12f, 0.0f), 1.0f);
                    float const hf_db = st->p.hf_rolloff + st->p.stereo_hf * stereo_t;
                    if (st->p.mask_blend > 0 || st->p.hf_offset != 0)
                        fq_mask_model(gfc, &st->p, gm, gi, l3_xmin);
                    else if (!gm->ready || gm->nb != gi->granule.psymax || gm->nsf != gi->granule.sfbmax)
                        fq_geom_init(gfc, &st->p, gi, gm);
                    if (hf_db != 0.0f) {
                        int     b;
                        for (b = 0; b < gi->granule.psymax; b++)
                            if (gm->sthf[b] > 0.0f)
                                l3_xmin[b] *= fq_db10(hf_db * gm->sthf[b]);
                    }
                    if (is_side) {
                        const fq_unit *const um = &f->units[gr * 2];
                        int const nlow = (gi->granule.block_type != SHORT_TYPE) ? 8 : 12;
                        int     b;
                        if (um->active && um->nb == gi->granule.psymax)
                            for (b = 0; b < um->nb; b++) {
                                float const sm = st->side_mask * (b < nlow ? FQ_SIDEMASK_LOW : 1.0f);
                                float const t = sm * um->en[b];
                                if (l3_xmin[b] < t)
                                    l3_xmin[b] = t;
                            }
                    }
                    {
                        float   cur_en_t[SFBMAX];
                        unsigned int hyst_mask = 0;
                        int     b_t;
                        if (st->p.hyst != 0.0f && gi->granule.block_type != SHORT_TYPE && gm->ready) {
                            int     jj_t = 0;
                            int const nb_t = gi->granule.psymax;
                            for (b_t = 0; b_t < nb_t; b_t++) {
                                int const nw = gi->granule.width[b_t];
                                float   eb_t = 0.0f;
                                int     ii_t;
                                for (ii_t = 0; ii_t < nw; ii_t++) {
                                    float const v = gi->granule.xr[jj_t + ii_t];
                                    eb_t += v * v;
                                }
                                cur_en_t[b_t] = eb_t;
                                jj_t += nw;
                            }
                            /* which way the penalty moves is decided when the frame is written
                               (flame_cbr_frame), from the granule written just before it */
                            if (st->prev_en_ok[ch])
                                for (b_t = 0; b_t < nb_t && b_t < 22; b_t++)
                                    if (gm->zb[b_t] > 14.0f && cur_en_t[b_t] > l3_xmin[b_t]) {
                                        float const pe = st->prev_en[ch][b_t];
                                        if (fabsf(fq_fast_log2f((cur_en_t[b_t] + 1e-12f) / (pe + 1e-12f))) < 1.5f)
                                            hyst_mask |= 1u << b_t;
                                    }
                            memcpy(st->prev_en[ch], cur_en_t, (size_t) nb_t * sizeof(float));
                            st->prev_en_ok[ch] = 1;
                        }
                        else if (gi->granule.block_type == SHORT_TYPE) {
                            st->prev_en_ok[ch] = 0;
                        }
                        cfg->hf_masking_cap = orig_hfcap;
                        u->frame_seed_u = f->frame_seed_f + (unsigned int) (gr * 2 + ch) * 37u;
                        fq_build(gfc, &st->p, gm, gi, l3_xmin, f->xrpow[gr][ch], u, (float) pow(2.0, f->l2_floor), 0, is_side, stereo_t_env);
                        u->hyst_mask = hyst_mask;
                    }
                }
            }
            gfc->sv_qnt.sfb21_extra = sfb21_extra;
            f->tt[gr][ch] = *gi;
        }
    }
    cfg->hf_masking_cap = orig_hfcap;
}

/*
 * Bidirectional 1-frame lookahead path (active whenever nn_scale > 0):
 *   1. fq_prepare_frame() runs calc_xmin, ms_convert, mask_model, hf_rolloff on frame N
 *      and caches l3_xmin, cur_en, tonal, ath inside fq_frame.
 *   2. fq_finalize_frame() runs on frame N-1 with exact access to frame N (t+1 and t+2 granules),
 *      computes the 14 global + 22x16 per-band bidirectional features, evaluates the embedded
 *      multi-scale Bark ConvNet + SE model, and runs fq_build() + fq_frame_points().
 */
static void
fq_prepare_frame(lame_internal_flags * gfc, fq_state * st, fq_frame * f,
                 const III_psy_ratio ratio[2][2], int mode_ext, int resv_max)
{
    SessionConfig_t *const cfg = &gfc->cfg;
    III_side_info_t *const l3_side = &gfc->l3_side;
    ATH_t const *const ATH = gfc->ATH;
    int     gr, ch;
    float const orig_hfcap = cfg->hf_masking_cap;

    f->mode_ext = mode_ext;
    f->resv_max_f = resv_max;
    f->stereo_t_env_f = Min(Max((st->stereo_env - 0.02f) / 0.12f, 0.0f), 1.0f);
    f->built = 0;
    f->hyst_done = 0;        /* the tables are built afresh */

    for (gr = 0; gr < cfg->mode_gr; gr++) {
        f->r_sm_f[gr] = (gfc->flame_ms_ener_ratio && cfg->channels_out == 2) ? gfc->flame_ms_ener_ratio[gr] : 0.0f;
        if (mode_ext == MPG_MD_MS_LR) {
            ms_convert(&gfc->l3_side, gr);
            fq_hf_side_fold(gfc, st, gr);
        }
        else if (st->p.rdo_ms >= 2 && cfg->channels_out == 2) {
            fq_hf_side_fold_lr(gfc, st, gr);
        }
        f->virt_side_ok[gr] = 0;
        if (st->p.lr_side_nn && mode_ext != MPG_MD_MS_LR && cfg->channels_out == 2
            && l3_side->tt[gr][0].granule.block_type != SHORT_TYPE
            && l3_side->tt[gr][1].granule.block_type != SHORT_TYPE) {
            int b_v, jj_v = 0;
            const int *const sfb_l = gfc->scalefac_band.l;
            for (b_v = 0; b_v < 22; b_v++) {
                int const s1 = (b_v < 21) ? sfb_l[b_v + 1] : SAMPLES_PER_GRANULE;
                float es_v = 0.0f;
                for (; jj_v < s1; jj_v++) {
                    float const d = (l3_side->tt[gr][0].granule.xr[jj_v] - l3_side->tt[gr][1].granule.xr[jj_v]) * 0.70710678f;
                    es_v += d * d;
                }
                f->virt_side_f[gr][b_v] = es_v;
            }
            f->virt_side_ok[gr] = 1;
        }
        for (ch = 0; ch < cfg->channels_out; ch++) {
            gr_info *const gi = &l3_side->tt[gr][ch];
            fq_unit *const u = &f->units[gr * 2 + ch];
            int const is_side = (ch == 1 && mode_ext == MPG_MD_MS_LR);
            int const sfb21_extra = gfc->sv_qnt.sfb21_extra;
            FLOAT *const l3_xmin = f->saved_xmin[gr][ch];
            gfc->sv_qnt.sfb21_extra = 1;
            set_masking_lower(gfc, gi, 0);
            init_outer_loop(gfc, gi);
            u->active = init_xrpow(gfc, gi, f->xrpow[gr][ch]);
            f->nb_f[gr][ch] = 0;
            if (u->active) {
                fq_geom *const gm = &st->geom[gi->granule.block_type == SHORT_TYPE];
                float const stereo_t = Min(Max((f->r_sm_f[gr] - 0.02f) / 0.12f, 0.0f), 1.0f);
                float const hf_db = st->p.hf_rolloff + st->p.stereo_hf * stereo_t - (st->p.mus_nn_scale > 0.0f ? fq_nn_mus_w[1024] * st->p.mus_nn_scale * f->stereo_t_env_f : 0.0f);
                if (is_side && st->p.side_hfcap != 0.0f) {
                    cfg->hf_masking_cap = (st->p.side_hfcap > 0.0f) ? 0.0f
                        : powf(10.0f, 0.1f * st->p.side_hfcap);
                }
                int const want_nn_feat = (gi->granule.block_type != SHORT_TYPE && gi->granule.psymax <= 22);
                int     got_nn_feat = 0;
                (void) calc_xmin(gfc, &ratio[gr][ch], gi, l3_xmin);
                if (st->p.mask_blend > 0 || st->p.hf_offset != 0) {
                    if (want_nn_feat && st->p.mask_blend > 0 && gi->granule.psy_lmax >= gi->granule.psymax) {
                        fq_mask_model_ex(gfc, &st->p, gm, gi, l3_xmin,
                                         f->cur_en_f[gr][ch], f->tonal_f[gr][ch], f->ath_f[gr][ch]);
                        f->nb_f[gr][ch] = gi->granule.psymax;
                        got_nn_feat = 1;
                    }
                    else
                        fq_mask_model(gfc, &st->p, gm, gi, l3_xmin);
                }
                else if (!gm->ready || gm->nb != gi->granule.psymax || gm->nsf != gi->granule.sfbmax)
                    fq_geom_init(gfc, &st->p, gi, gm);
                if (hf_db != 0.0f) {
                    int     b;
                    for (b = 0; b < gi->granule.psymax; b++)
                        if (gm->sthf[b] > 0.0f)
                            l3_xmin[b] *= fq_db10(hf_db * gm->sthf[b]);
                }
                cfg->hf_masking_cap = orig_hfcap;
                if (want_nn_feat && !got_nn_feat) {
                    int     b_t, jj_t = 0;
                    int const nb_t = gi->granule.psymax;
                    f->nb_f[gr][ch] = nb_t;
                    for (b_t = 0; b_t < nb_t; b_t++) {
                        int const nw = gi->granule.width[b_t];
                        float   eb_t = 0.0f, pk_t = 0.0f, ton = 0.0f;
                        int     ii_t;
                        for (ii_t = 0; ii_t < nw; ii_t++) {
                            float const v = gi->granule.xr[jj_t + ii_t];
                            float const v2 = v * v;
                            eb_t += v2;
                            if (v2 > pk_t) pk_t = v2;
                        }
                        if (eb_t > 1e-20f && nw >= 4) {
                            float const rn = 0.58f + 0.69314718f * fq_fast_log2f((float) nw), rt = Max(0.7f * nw, rn * 1.3f);
                            ton = fq_fast_log2f(pk_t * nw / (eb_t * rn)) / fq_fast_log2f(rt / rn);
                            ton = Min(Max(ton, 0.0f), 1.0f);
                        }
                        f->cur_en_f[gr][ch][b_t] = eb_t;
                        f->tonal_f[gr][ch][b_t] = ton;
                        f->ath_f[gr][ch][b_t] = athAdjust(ATH->adjust_factor, ATH->l[b_t], ATH->floor, cfg->ATHfixpoint) * gfc->sv_qnt.longfact[b_t];
                        jj_t += nw;
                    }
                }
            }
            gfc->sv_qnt.sfb21_extra = sfb21_extra;
            f->tt[gr][ch] = *gi;
        }
    }
    cfg->hf_masking_cap = orig_hfcap;
}

static void
fq_finalize_frame(lame_internal_flags * gfc, fq_state * st, fq_frame * f, const fq_frame * f_next, const fq_frame * f_next2)
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    int     gr, ch;
    double  l2c;
    float const stereo_t_env = f->stereo_t_env_f;

    for (gr = 0; gr < cfg->mode_gr; gr++) {
        float   mid_dsd_db[22];
        float   mid_dsphi[22];
        float   mid_w3_dw_side[22];
        float   mid_w3_dm_side[22];
        float   mid_w3_dk_side[22];
        float   mid_w3_dfr_side = 0.0f;
        int     mid_dsphi_ok = 0;
        int     mid_dsd_nb = 0;
        int     mid_w3_side_ok = 0;
        for (ch = 0; ch < cfg->channels_out; ch++) {
            gr_info *const gi = &f->tt[gr][ch];
            fq_unit *const u = &f->units[gr * 2 + ch];
            int const is_side = (ch == 1 && f->mode_ext == MPG_MD_MS_LR);
            FLOAT *const l3_xmin = f->saved_xmin[gr][ch];
            if (!u->active) {
                if (gi->granule.block_type == SHORT_TYPE)
                    st->prev_en_ok[ch] = 0;
                continue;
            }
            {
                fq_geom *const gm = &st->geom[gi->granule.block_type == SHORT_TYPE];
                float   w_save[SFBMAX];
                int     did_w_mod = 0, did_kap_mod = 0, b_t;
                int const nb_t = f->nb_f[gr][ch];
                int     long_ok;

                if (!gm->ready || gm->nb != gi->granule.psymax || gm->nsf != gi->granule.sfbmax)
                    fq_geom_init(gfc, &st->p, gi, gm);
                long_ok = (gi->granule.block_type != SHORT_TYPE && gm->ready && nb_t > 0 && nb_t <= 22);

                if (is_side) {
                    if (mid_dsphi_ok && gi->granule.block_type != SHORT_TYPE) {
                        int     bs_;
                        gm->mus_active = 1;
                        for (bs_ = 0; bs_ < 22; bs_++)
                            gm->mus_dsphi[bs_] = mid_dsphi[bs_];
                        did_kap_mod = 1;
                    }
                    if (mid_w3_side_ok && gi->granule.block_type != SHORT_TYPE && nb_t > 0 && nb_t <= 22) {
                        int     bs_;
                        if (!did_w_mod) {
                            memcpy(w_save, gm->w_band, sizeof(w_save));
                            did_w_mod = 1;
                        }
                        did_kap_mod = 1;
                        for (bs_ = 0; bs_ < nb_t; bs_++) {
                            gm->w_band[bs_] *= fq_db10(mid_w3_dw_side[bs_] + mid_w3_dfr_side);
                            l3_xmin[bs_]    *= fq_db10(mid_w3_dm_side[bs_]);
                            gm->kap_mul[bs_] = fq_db10(mid_w3_dk_side[bs_]);
                        }
                    }
                    const fq_unit *const um = &f->units[gr * 2];
                    int const nlow = (gi->granule.block_type != SHORT_TYPE) ? 8 : 12;
                    int     b;
                    if (um->active && um->nb == gi->granule.psymax) {
                        for (b = 0; b < um->nb; b++) {
                            float   sm = st->side_mask * (b < nlow ? FQ_SIDEMASK_LOW : 1.0f);
                            if (b < mid_dsd_nb)
                                sm *= fq_db10(mid_dsd_db[b]);
                            {
                                float const t = sm * um->en[b];
                                if (l3_xmin[b] < t)
                                    l3_xmin[b] = t;
                            }
                        }
                    }
                }

                if (long_ok && !is_side) {
                    const float *const cur_en = f->cur_en_f[gr][ch];
                    const float *const tonal_b = f->tonal_f[gr][ch];
                    const float *const ath_b = f->ath_f[gr][ch];
                    /* Exact future granule t+1 and t+2 band energies */
                    const float *en_p1 = cur_en;
                    const float *en_p2 = cur_en;
                    const float *se_p1 = NULL;
                    float   stereo_t_next = stereo_t_env;
                    if (gr == 0) {
                        if (f->nb_f[1][ch] == nb_t) {
                            en_p1 = f->cur_en_f[1][ch];
                            if (cfg->channels_out == 2 && f->mode_ext == MPG_MD_MS_LR && f->nb_f[1][1] == nb_t)
                                se_p1 = f->cur_en_f[1][1];
                        }
                        if (f_next && f_next->nb_f[0][ch] == nb_t)
                            en_p2 = f_next->cur_en_f[0][ch];
                        else
                            en_p2 = en_p1;
                        stereo_t_next = Min(Max((f->r_sm_f[1] - 0.02f) / 0.12f, 0.0f), 1.0f);
                    }
                    else {
                        if (f_next && f_next->nb_f[0][ch] == nb_t) {
                            en_p1 = f_next->cur_en_f[0][ch];
                            if (cfg->channels_out == 2 && f_next->mode_ext == MPG_MD_MS_LR && f_next->nb_f[0][1] == nb_t)
                                se_p1 = f_next->cur_en_f[0][1];
                            stereo_t_next = Min(Max((f_next->r_sm_f[0] - 0.02f) / 0.12f, 0.0f), 1.0f);
                        }
                        if (f_next && f_next->nb_f[1][ch] == nb_t)
                            en_p2 = f_next->cur_en_f[1][ch];
                        else
                            en_p2 = en_p1;
                    }
                    {
                        float   g_in[14], x_band[22][16], le[22], le_p1[22], le_p2[22], side_en[22];
                        float   e_tot = 1e-12f, e0 = 0, e1 = 0, e2 = 0, e3 = 0, e4 = 0;
                        float   sum_le = 0, sum_ton = 0, sum_fp = 0, sum_ff = 0, max_pos_ff = 0, z_cent = 0;
                        int const has_side_ms = (ch == 0 && f->mode_ext == MPG_MD_MS_LR && cfg->channels_out == 2 && f->nb_f[gr][1] == nb_t);
                        int const has_side_lr = (st->p.lr_side_nn && f->mode_ext != MPG_MD_MS_LR && f->virt_side_ok[gr]);
                        int const has_side = (has_side_ms || has_side_lr);
                        for (b_t = 0; b_t < nb_t; b_t++) {
                            float const eb = cur_en[b_t];
                            float const zb = gm->zb[b_t];
                            side_en[b_t] = has_side_ms ? f->cur_en_f[gr][1][b_t] : (has_side_lr ? f->virt_side_f[gr][b_t] : 0.0f);
                            le[b_t] = fq_fast_log2f(eb + 1e-12f);
                            le_p1[b_t] = fq_fast_log2f(en_p1[b_t] + 1e-12f);
                            le_p2[b_t] = fq_fast_log2f(en_p2[b_t] + 1e-12f);
                            sum_le += le[b_t];
                            sum_ton += tonal_b[b_t];
                            e_tot += eb;
                            z_cent += eb * zb;
                            if (zb < 5.0f) e0 += eb;
                            else if (zb < 11.0f) e1 += eb;
                            else if (zb < 18.5f) e2 += eb;
                            else if (zb < 23.0f) e3 += eb;
                            else e4 += eb;
                        }
                        {
                            float const mean_le = sum_le / (float) nb_t;
                            float const ltot = fq_fast_log2f(e_tot);
                            float   dw_db[22], dm_db[22], dk_db[22], dfr_db = 0.0f, dp_lo = 0.0f, dp_hi = 0.0f;
                            for (b_t = 0; b_t < nb_t; b_t++) {
                                float const zn = gm->zb[b_t] * (1.0f / 24.0f);
                                float const pe = st->prev_en_ok[ch] ? st->prev_en[ch][b_t] : cur_en[b_t];
                                float const l_prev = fq_fast_log2f(pe + 1e-12f);
                                float const l_lo = (b_t > 0) ? le[b_t - 1] : le[b_t];
                                float const l_hi = (b_t + 1 < nb_t) ? le[b_t + 1] : le[b_t];
                                float const fp_b = Min(Max((le[b_t] - l_prev) * (1.0f / 6.0f), -2.0f), 2.0f);
                                float const ff_b = Min(Max((le_p1[b_t] - le[b_t]) * (1.0f / 6.0f), -2.0f), 2.0f);
                                float const ff2_b = Min(Max((le_p2[b_t] - le[b_t]) * (1.0f / 6.0f), -2.0f), 2.0f);
                                float const pbi_b = Min(Max((0.5f * (l_prev + le_p1[b_t]) - le[b_t]) * (1.0f / 6.0f), -2.0f), 2.0f);
                                x_band[b_t][0] = zn;
                                x_band[b_t][1] = zn * zn;
                                x_band[b_t][2] = Min(Max((le[b_t] - mean_le) * (1.0f / 12.0f), -2.0f), 2.0f);
                                x_band[b_t][3] = Min(Max((l_lo - le[b_t]) * (1.0f / 8.0f), -2.0f), 2.0f);
                                x_band[b_t][4] = Min(Max((l_hi - le[b_t]) * (1.0f / 8.0f), -2.0f), 2.0f);
                                x_band[b_t][5] = tonal_b[b_t];
                                x_band[b_t][6] = Min(Max((le[b_t] - fq_fast_log2f(l3_xmin[b_t] + 1e-12f)) * 0.1f, -2.0f), 2.0f);
                                x_band[b_t][7] = fp_b;
                                x_band[b_t][8] = Min(Max((le[b_t] - fq_fast_log2f(ath_b[b_t] + 1e-12f)) * 0.08f - 1.0f, -2.0f), 2.0f);
                                x_band[b_t][9] = has_side
                                    ? Min(Max((fq_fast_log2f(side_en[b_t] + 1e-12f) - le[b_t]) * 0.125f + 1.0f, -2.0f), 2.0f)
                                    : -2.0f;
                                x_band[b_t][10] = (st->prev_coded_ok && st->prev_coded[ch][b_t]) ? 1.0f : -1.0f;
                                x_band[b_t][11] = Min(Max((0.5f * (l_lo + l_hi) - le[b_t]) * 0.25f, -2.0f), 2.0f);
                                x_band[b_t][12] = ff_b;
                                x_band[b_t][13] = ff2_b;
                                x_band[b_t][14] = pbi_b;
                                x_band[b_t][15] = se_p1
                                    ? Min(Max((fq_fast_log2f(se_p1[b_t] + 1e-12f) - le_p1[b_t]) * 0.125f + 1.0f, -2.0f), 2.0f)
                                    : -2.0f;
                                sum_fp += fabsf(fp_b);
                                sum_ff += fabsf(ff_b);
                                if (ff_b > max_pos_ff) max_pos_ff = ff_b;
                            }
                            g_in[0] = Min(Max((fq_fast_log2f(e0 + 1e-12f) - ltot) * 0.1f, -2.0f), 1.0f);
                            g_in[1] = Min(Max((fq_fast_log2f(e1 + 1e-12f) - ltot) * 0.1f, -2.0f), 1.0f);
                            g_in[2] = Min(Max((fq_fast_log2f(e2 + 1e-12f) - ltot) * 0.1f, -2.0f), 1.0f);
                            g_in[3] = Min(Max((fq_fast_log2f(e3 + 1e-12f) - ltot) * 0.1f, -2.0f), 1.0f);
                            g_in[4] = Min(Max((fq_fast_log2f(e4 + 1e-12f) - ltot) * 0.1f, -2.0f), 1.0f);
                            g_in[5] = Min(Max((mean_le - 10.0f) * 0.1f, -2.0f), 2.0f);
                            g_in[6] = stereo_t_env;
                            g_in[7] = sum_ton / (float) nb_t;
                            g_in[8] = Min(Max(((float) cfg->avg_bitrate - 64.0f) * (1.0f / 32.0f), -1.0f), 2.0f);
                            g_in[9] = Min(Max(sum_fp / (float) nb_t, 0.0f), 2.0f);
                            g_in[10] = Min(Max(sum_ff / (float) nb_t, 0.0f), 2.0f);
                            g_in[11] = max_pos_ff;
                            g_in[12] = stereo_t_next;
                            g_in[13] = Min(Max((z_cent / e_tot) * (1.0f / 24.0f), 0.0f), 1.0f);

                            {
                                fq_mus_out mo;
                                fq_univ_out uo;
                                fq_w3_out w3o;
                                float   u_ctx[8];
                                float   w3_ctx[12];
                                float   x_w3[22][4];
                                float   e_pres = 0.0f, e_sib = 0.0f, max_fut_ltot = ltot;
                                int     n_above_ath = 0;
                                int const is_lr_f = (cfg->channels_out == 2 && f->mode_ext != MPG_MD_MS_LR) ? 1 : 0;
                                float const w3_sc = (st->p.w3_scale < 0.0f) ? 0.0f
                                                  : ((st->p.w3_scale > 0.0f) ? st->p.w3_scale : 1.0f);
                                for (b_t = 0; b_t < nb_t; b_t++) {
                                    float const zb = gm->zb[b_t];
                                    if (zb >= 13.0f && zb < 20.0f) e_pres += cur_en[b_t];
                                    else if (zb >= 20.0f && zb < 22.8f) e_sib += cur_en[b_t];
                                    if (cur_en[b_t] > ath_b[b_t] * 2.0f) n_above_ath++;
                                }
                                if (f_next && f_next->nb_f[0][ch] == nb_t) {
                                    int fg;
                                    for (fg = 0; fg < cfg->mode_gr; fg++) {
                                        float ef = 1e-12f;
                                        for (b_t = 0; b_t < nb_t; b_t++) ef += f_next->cur_en_f[fg][ch][b_t];
                                        { float const lf = fq_fast_log2f(ef); if (lf > max_fut_ltot) max_fut_ltot = lf; }
                                    }
                                }
                                if (f_next2 && f_next2->nb_f[0][ch] == nb_t) {
                                    int fg;
                                    for (fg = 0; fg < cfg->mode_gr; fg++) {
                                        float ef = 1e-12f;
                                        for (b_t = 0; b_t < nb_t; b_t++) ef += f_next2->cur_en_f[fg][ch][b_t];
                                        { float const lf = fq_fast_log2f(ef); if (lf > max_fut_ltot) max_fut_ltot = lf; }
                                    }
                                }
                                if (!st->ema_le_ok) {
                                    st->ema_le = mean_le;
                                    st->ema_le_ok = 1;
                                }
                                else if (e_tot > 1e-6f) {
                                    st->ema_le = 0.96f * st->ema_le + 0.04f * mean_le;
                                }
                                if (!st->ema_le_fast_ok) {
                                    st->ema_le_fast = mean_le;
                                    st->ema_le_fast_ok = 1;
                                }
                                else if (e_tot > 1e-6f) {
                                    st->ema_le_fast = 0.82f * st->ema_le_fast + 0.18f * mean_le;
                                }
                                u_ctx[0] = Min(Max(((float) f->mean_bits / (1.0f + stereo_t_env) - 1671.0f) * (1.0f / 600.0f), -2.0f), 2.5f);
                                u_ctx[1] = ((float) cfg->samplerate_out - 44100.0f) * (1.0f / 3900.0f);
                                u_ctx[2] = (cfg->channels_out == 1) ? 1.0f : 0.0f;
                                u_ctx[3] = Min(Max((mean_le - st->ema_le) * 0.125f, -2.0f), 2.0f);
                                u_ctx[4] = Min(Max((fq_fast_log2f(e_pres + 1e-12f) - ltot) * 0.1f, -2.0f), 1.0f);
                                u_ctx[5] = Min(Max((fq_fast_log2f(e_sib + 1e-12f) - ltot) * 0.1f, -2.0f), 1.0f);
                                u_ctx[6] = Min(Max((max_fut_ltot - ltot) * 0.125f, -1.0f), 2.0f);
                                u_ctx[7] = stereo_t_env;
                                for (b_t = 0; b_t < 8; b_t++) w3_ctx[b_t] = u_ctx[b_t];
                                w3_ctx[8]  = is_lr_f ? 1.0f : 0.0f;
                                w3_ctx[9]  = (cfg->channels_out == 2) ? Min(Max((f->r_sm_f[gr] - 0.02f) * 4.0f, 0.0f), 2.0f) : 0.0f;
                                w3_ctx[10] = Min(Max((mean_le - st->ema_le_fast) * 0.25f, -2.0f), 2.0f);
                                w3_ctx[11] = ((float) n_above_ath / (float) nb_t) * 2.0f - 1.0f;
                                {
                                    int const has_other_lr = (is_lr_f && f->nb_f[gr][1 - ch] == nb_t) ? 1 : 0;
                                    const float *const other_en = has_other_lr ? f->cur_en_f[gr][1 - ch] : NULL;
                                    for (b_t = 0; b_t < nb_t; b_t++) {
                                        float const zb = gm->zb[b_t];
                                        if (has_other_lr)
                                            x_w3[b_t][0] = Min(Max((le[b_t] - fq_fast_log2f(other_en[b_t] + 1e-12f)) * 0.125f, -2.0f), 2.0f);
                                        else if (has_side)
                                            x_w3[b_t][0] = Min(Max((fq_fast_log2f(side_en[b_t] + 1e-12f) - le[b_t]) * 0.125f + 1.0f, -2.0f), 2.0f);
                                        else
                                            x_w3[b_t][0] = 0.0f;
                                        x_w3[b_t][1] = Min(Max((le[b_t] - ltot) * 0.125f + 1.0f, -2.0f), 2.0f);
                                        x_w3[b_t][2] = Min(Max((zb - 20.0f) * 0.25f, 0.0f), 1.0f) * Min(Max(1.0f - tonal_b[b_t], 0.0f), 1.0f);
                                        x_w3[b_t][3] = Min(Max(1.0f - 0.5f * fabsf(le_p1[b_t] - le[b_t]), -1.0f), 1.0f);
                                    }
                                }
                                fq_nn_eval(g_in, x_band, nb_t, stereo_t_env, st->p.nn_scale, st->p.mus_nn_scale,
                                           u_ctx, gm->zb, w3_ctx, x_w3, w3_sc,
                                           dw_db, dm_db, dk_db, &dfr_db, mid_dsd_db, &dp_lo, &dp_hi, &mo, &uo, &w3o);
                                {
                                    float const mm = w3o.active ? w3o.dmus_mul : 1.0f;
                                    mid_dsd_nb = nb_t;
                                    memcpy(w_save, gm->w_band, sizeof(w_save));
                                    did_w_mod = 1;
                                    did_kap_mod = 1;
                                    {
                                        float const dmb_tot = ((st->p.mus_nn_scale > 0.0f && stereo_t_env > 0.001f) ? (mm * mo.dmb) : 0.0f)
                                                            + (uo.active ? uo.dmb : 0.0f)
                                                            + (w3o.active ? w3o.dmb : 0.0f);
                                        if (dmb_tot > 0.01f) {
                                            FLOAT   xm_m[SFBMAX];
                                            flame_params_t fp_tmp = st->p;
                                            memcpy(xm_m, l3_xmin, sizeof(xm_m));
                                            fp_tmp.mask_blend = Min(dmb_tot, 0.65f);
                                            fq_mask_model(gfc, &fp_tmp, gm, gi, xm_m);
                                            memcpy(l3_xmin, xm_m, sizeof(xm_m));
                                        }
                                    }
                                    gm->mus_active = (st->p.mus_nn_scale > 0.0f && stereo_t_env > 0.001f && mm > 0.01f) ? 1 : 0;
                                    gm->u_active = (uo.active || w3o.active) ? 1 : 0;
                                    {
                                        float const at_base = gm->mus_active ? fq_nn_mus_w[1021] : (uo.active ? uo.air_target : fq_nn_mus_w[1021]);
                                        float const ah_base = gm->mus_active ? fq_nn_mus_w[1022] : (uo.active ? uo.air_thr    : fq_nn_mus_w[1022]);
                                        gm->air_target_g = w3o.active ? Min(Max(at_base + w3o.dair_target, 0.45f), 0.96f) : at_base;
                                        gm->air_thr_g    = w3o.active ? Min(Max(ah_base + w3o.dair_thr,    0.10f), 0.44f) : ah_base;
                                    }
                                    {
                                        float const hc_db = (gm->mus_active ? (mm * mo.dhcap_db) : 0.0f)
                                                          + (uo.active ? uo.dhcap_db : 0.0f)
                                                          + (w3o.active ? w3o.dhcap_db : 0.0f);
                                        gm->mus_hcap_mul = (gm->mus_active || uo.active || w3o.active) ? fq_db10(hc_db) : 1.0f;
                                    }
                                    mid_dsphi_ok = (gm->mus_active || (uo.active && stereo_t_env > 0.001f)) ? 1 : 0;
                                    if (w3o.active && stereo_t_env > 0.001f && !is_lr_f && ch == 0) {
                                        mid_w3_side_ok = 1;
                                        mid_w3_dfr_side = w3o.dfr_side;
                                        for (b_t = 0; b_t < nb_t; b_t++) {
                                            mid_w3_dw_side[b_t] = w3o.dw_side[b_t];
                                            mid_w3_dm_side[b_t] = w3o.dm_side[b_t];
                                            mid_w3_dk_side[b_t] = w3o.dk_side[b_t];
                                        }
                                    }
                                    for (b_t = 0; b_t < nb_t; b_t++) {
                                        float   dk_u = dk_db[b_t] + mm * mo.dk[b_t] + uo.dk[b_t] + w3o.dk[b_t];
                                        float   dm_u = dm_db[b_t] + mm * mo.dm[b_t] + uo.dm[b_t] + w3o.dm[b_t];
                                        if (gm->zb[b_t] > 21.0f) {
                                            float const t_hf = Min(Max((gm->zb[b_t] - 21.0f) * (1.0f / 3.0f), 0.0f), 1.0f);
                                            if (uo.active && uo.hfr_sub != 0.0f)
                                                dm_u -= uo.hfr_sub * t_hf;
                                            if (w3o.active && (w3o.hfr_sub != 0.0f || w3o.lr_hfr != 0.0f))
                                                dm_u -= (w3o.hfr_sub + w3o.lr_hfr) * t_hf;
                                        }
                                        if ((gm->mus_active || uo.active || w3o.active) && b_t >= 15 && st->prev_en_ok[ch] && en_p1 != cur_en) {
                                            float const hc_w = (gm->mus_active ? mm * fq_nn_mus_w[1023] * stereo_t_env * st->p.mus_nn_scale : 0.0f)
                                                             + (uo.active ? uo.hf_cont : 0.0f)
                                                             + (w3o.active ? w3o.hf_cont : 0.0f);
                                            if (hc_w > 0.001f) {
                                                float const ec = cur_en[b_t], ep = st->prev_en[ch][b_t], en1 = en_p1[b_t];
                                                if (ec > ath_b[b_t] * 2.0f && ep > 1e-12f && en1 > 1e-12f) {
                                                    float const dp = fabsf(fq_fast_log2f((ec + 1e-12f) / (ep + 1e-12f)));
                                                    float const dn = fabsf(fq_fast_log2f((ec + 1e-12f) / (en1 + 1e-12f)));
                                                    if (dp < 2.0f && dn < 2.0f)
                                                        dk_u += hc_w * (1.0f - 0.25f * (dp + dn));
                                                }
                                            }
                                        }
                                        gm->w_band[b_t] *= fq_db10(dw_db[b_t] + dfr_db + mm * (mo.dw[b_t] + mo.dfr) + uo.dw[b_t] + uo.dfr + w3o.dw[b_t] + w3o.dfr_resv);
                                        l3_xmin[b_t] *= fq_db10(dm_u);
                                        gm->kap_mul[b_t] = fq_db10(dk_u);
                                        gm->mus_dplo[b_t] = mm * mo.dplo[b_t] + uo.dplo[b_t] + w3o.dplo[b_t];
                                        gm->mus_dphi[b_t] = mm * mo.dphi[b_t] + uo.dphi[b_t] + w3o.dphi[b_t];
                                        {
                                            float env_v = mm * mo.env[b_t] + uo.env[b_t] + w3o.denv[b_t];
                                            if (w3o.active && w3o.lr_air != 0.0f && b_t >= 14 && gm->zb[b_t] >= 20.0f)
                                                env_v += w3o.lr_air * Min(Max(1.0f - tonal_b[b_t], 0.0f), 1.0f);
                                            gm->mus_env[b_t] = Min(Max(env_v, 0.0f), 0.85f);
                                        }
                                        mid_dsd_db[b_t] += mm * mo.dsd[b_t] + uo.dsd[b_t] + w3o.dsd[b_t];
                                        mid_dsphi[b_t] = mm * mo.dsphi[b_t] + uo.dsphi[b_t];
                                    }
                                    gm->dp_lo = dp_lo;
                                    gm->dp_hi = dp_hi;
                                }
                            }
                        }
                    }
                }

                if (long_ok && st->p.hyst != 0.0f && st->prev_coded_ok && st->prev_en_ok[ch]) {
                    did_kap_mod = 1;
                    for (b_t = 0; b_t < nb_t && b_t < 22; b_t++) {
                        if (gm->zb[b_t] > 14.0f && f->cur_en_f[gr][ch][b_t] > l3_xmin[b_t]) {
                            float const pe = st->prev_en[ch][b_t];
                            float const d_en = fabsf(fq_fast_log2f((f->cur_en_f[gr][ch][b_t] + 1e-12f) / (pe + 1e-12f)));
                            if (d_en < 1.5f) {
                                if (st->prev_coded[ch][b_t])
                                    gm->kap_mul[b_t] *= (1.0f + st->p.hyst);
                                else
                                    gm->kap_mul[b_t] *= (1.0f / (1.0f + 0.5f * st->p.hyst));
                            }
                        }
                    }
                }
                if (long_ok) {
                    memcpy(st->prev_en[ch], f->cur_en_f[gr][ch], (size_t) nb_t * sizeof(float));
                    st->prev_en_ok[ch] = 1;
                }
                else if (gi->granule.block_type == SHORT_TYPE) {
                    st->prev_en_ok[ch] = 0;
                    if (!is_side && fq_w3_w_loaded == 2 && st->p.w3_scale >= 0.0f && gm->ready && nb_t > 0) {
                        float const w3_sc_s = (st->p.w3_scale > 0.0f) ? st->p.w3_scale : 1.0f;
                        float const hp_sh_sal  = 4.0f * fq_tanhf(fq_w3_w[1848]) * w3_sc_s;
                        float const hp_sh_flux = 4.0f * fq_tanhf(fq_w3_w[1849]) * w3_sc_s;
                        if (fabsf(hp_sh_sal) > 1e-4f || fabsf(hp_sh_flux) > 1e-4f) {
                            float sum_ls = 0.0f;
                            int   bs;
                            for (bs = 0; bs < nb_t; bs++)
                                sum_ls += fq_fast_log2f(f->cur_en_f[gr][ch][bs] + 1e-12f);
                            {
                                float const ml_s = sum_ls / (float) nb_t;
                                float const surge_s = st->ema_le_fast_ok ? Min(Max((ml_s - st->ema_le_fast) * 0.25f, -2.0f), 2.0f) : 0.0f;
                                float const dfr_sh = Min(Max(hp_sh_sal + hp_sh_flux * surge_s, -5.0f), 5.0f);
                                if (fabsf(dfr_sh) > 1e-4f) {
                                    float const mul_s = powf(10.0f, 0.1f * dfr_sh);
                                    if (!did_w_mod) {
                                        memcpy(w_save, gm->w_band, sizeof(w_save));
                                        did_w_mod = 1;
                                    }
                                    for (bs = 0; bs < gm->nb; bs++)
                                        gm->w_band[bs] *= mul_s;
                                }
                            }
                        }
                    }
                }

                u->frame_seed_u = f->frame_seed_f + (unsigned int) (gr * 2 + ch) * 37u;
                fq_build(gfc, &st->p, gm, gi, l3_xmin, f->xrpow[gr][ch], u, (float) pow(2.0, f->l2_floor), 0, is_side, stereo_t_env);
                if (did_kap_mod) {
                    for (b_t = 0; b_t < 22; b_t++) {
                        gm->kap_mul[b_t] = 1.0f;
                        gm->mus_dplo[b_t] = 0.0f;
                        gm->mus_dphi[b_t] = 0.0f;
                        gm->mus_dsphi[b_t] = 0.0f;
                        gm->mus_env[b_t] = 0.0f;
                    }
                    gm->dp_lo = 0.0f;
                    gm->dp_hi = 0.0f;
                    gm->mus_active = 0;
                    gm->u_active = 0;
                    gm->mus_hcap_mul = 1.0f;
                    gm->air_target_g = 0.0f;
                    gm->air_thr_g = 0.0f;
                }
                if (did_w_mod)
                    memcpy(gm->w_band, w_save, sizeof(w_save));
            }
        }
    }
    fq_frame_points(gfc, &st->p, &st->sc, f, st->l2_center, f->mean_bits + f->resv_max_f, st->proxy_b_ratio, st->proxy_D_ratio, &l2c);
    st->l2_center = l2c;
    f->built = 1;
}

static void
flame_cbr_frame(lame_internal_flags * gfc, const III_psy_ratio ratio[2][2])
{
    SessionConfig_t const *const cfg = &gfc->cfg;
    III_side_info_t *const l3_side = &gfc->l3_side;
    fq_state *st = (fq_state *) gfc->flame;
    fq_frame *f;
    int     gr, ch, mean_bits, resv_max, budget, bits;
    double  l2c, l2_used;
    float   D_used;

    if (!st) {
        fq_tables_init();
        st = (fq_state *) calloc(1, sizeof(fq_state));
        if (st)
            st->q = (fq_frame *) calloc(Max(cfg->flame.lookahead, 0) + 1, sizeof(fq_frame));
        if (!st || !st->q) {
            free(st);
            gfc->sv_enc.internal_error = 1;
            return;
        }
        st->p = cfg->flame;
        st->side_mask = (st->p.side_mask == -30.0f) ? 0.001f : (float) pow(10.0, 0.1 * st->p.side_mask);
        st->cap = Max(st->p.lookahead, 0) + 1;
        st->stereo_env = -1.0f;
        st->rdoq_b_ratio = 0.96f;
        st->est_b_ratio = 1.00f;
        st->rdoq_D_ratio = 0.98f;
        st->proxy_b_ratio = 1.05f;
        st->proxy_D_ratio = 1.00f;
        gfc->flame = st;
    }

    /* analyse the new frame into the queue */
    f = &st->q[(st->head + st->count) % st->cap];
    f->mode_ext = gfc->ov_enc.mode_ext;
    f->padding = gfc->ov_enc.padding;
    f->hyst_done = 0;
    f->mean_bits = getframebits(gfc) - cfg->sideinfo_len * 8;
    f->frame_seed_f = (unsigned int) (st->nout + st->count) * 1664525u + 1013904223u;
    resv_max = Min(cfg->buffer_constraint - getframebits(gfc), (8 * 256) * cfg->mode_gr - 8);
    if (resv_max < 0 || cfg->disable_reservoir)
        resv_max = 0;
    f->l2_floor = st->l2_center - FQ_DEPTH;
    {
        float const r_fr = (gfc->flame_ms_ener_ratio && cfg->channels_out == 2)
            ? 0.5f * (gfc->flame_ms_ener_ratio[0] + gfc->flame_ms_ener_ratio[1]) : 0.0f;
        st->stereo_env = (st->stereo_env < 0.0f) ? r_fr : (0.96f * st->stereo_env + 0.04f * r_fr);
    }

    /* Keep near-mono frames in M/S when both channels share block types,
       preventing spurious L/R switches on mono speech. */
    {
        int const force_nm_ms = (cfg->mode == JOINT_STEREO && !cfg->force_ms && cfg->channels_out == 2
            && gfc->ov_enc.mode_ext != MPG_MD_MS_LR
            && gfc->flame_masking_ms && gfc->flame_ms_ener_ratio
            && gfc->flame_ms_ener_ratio[0] < 0.05f && gfc->flame_ms_ener_ratio[1] < 0.05f
            && l3_side->tt[0][0].granule.block_type == l3_side->tt[0][1].granule.block_type
            && l3_side->tt[1][0].granule.block_type == l3_side->tt[1][1].granule.block_type);
        const III_psy_ratio (*use_ratio)[2] = force_nm_ms ? (const III_psy_ratio (*)[2]) gfc->flame_masking_ms : ratio;
        int     use_mext = force_nm_ms ? MPG_MD_MS_LR : gfc->ov_enc.mode_ext;

        /* True RDO MS vs LR frame selection when enabled */
        if (st->p.rdo_ms > 0 && !force_nm_ms && cfg->mode == JOINT_STEREO && !cfg->force_ms
            && cfg->channels_out == 2 && gfc->flame_masking_ms && gfc->flame_masking_lr
            && l3_side->tt[0][0].granule.block_type == l3_side->tt[0][1].granule.block_type
            && l3_side->tt[1][0].granule.block_type == l3_side->tt[1][1].granule.block_type
            && (!gfc->flame_ms_ener_ratio || gfc->flame_ms_ener_ratio[0] >= 0.04f || gfc->flame_ms_ener_ratio[1] >= 0.04f)) {
            if (!st->rdo_trial)
                st->rdo_trial = (fq_frame *) calloc(1, sizeof(fq_frame));
            if (st->rdo_trial) {
                fq_frame *const ft = st->rdo_trial;
                gr_info saved_tt[2][2];
                float   saved_prev_en[2][SFBMAX];
                int     saved_prev_en_ok[2];
                float const lam_t = (float) pow(2.0, st->l2_center);
                float   b_ms = 0, D_ms = 0, b_lr = 0, D_lr = 0;
                float const mbias = (st->p.ms_bias > 0.0f) ? st->p.ms_bias : 1.0f;
                int     gg, cc;
                for (gg = 0; gg < cfg->mode_gr; gg++)
                    for (cc = 0; cc < 2; cc++)
                        saved_tt[gg][cc] = l3_side->tt[gg][cc];
                memcpy(saved_prev_en, st->prev_en, sizeof(saved_prev_en));
                saved_prev_en_ok[0] = st->prev_en_ok[0];
                saved_prev_en_ok[1] = st->prev_en_ok[1];
                /* Trial 1: MS */
                ft->l2_floor = f->l2_floor;
                ft->frame_seed_f = f->frame_seed_f;
                fq_analyze_units(gfc, st, ft, gfc->flame_masking_ms, MPG_MD_MS_LR);
                fq_proxy_frame_batch(gfc, &st->p, ft, &lam_t, 1, &b_ms, &D_ms);
                /* Restore raw L/R and prev_en, Trial 2: LR */
                for (gg = 0; gg < cfg->mode_gr; gg++)
                    for (cc = 0; cc < 2; cc++)
                        l3_side->tt[gg][cc] = saved_tt[gg][cc];
                memcpy(st->prev_en, saved_prev_en, sizeof(saved_prev_en));
                st->prev_en_ok[0] = saved_prev_en_ok[0];
                st->prev_en_ok[1] = saved_prev_en_ok[1];
                ft->l2_floor = f->l2_floor;
                ft->frame_seed_f = f->frame_seed_f;
                fq_analyze_units(gfc, st, ft, gfc->flame_masking_lr, MPG_MD_LR_LR);
                fq_proxy_frame_batch(gfc, &st->p, ft, &lam_t, 1, &b_lr, &D_lr);
                /* Restore raw L/R and prev_en for final encode */
                for (gg = 0; gg < cfg->mode_gr; gg++)
                    for (cc = 0; cc < 2; cc++)
                        l3_side->tt[gg][cc] = saved_tt[gg][cc];
                memcpy(st->prev_en, saved_prev_en, sizeof(saved_prev_en));
                st->prev_en_ok[0] = saved_prev_en_ok[0];
                st->prev_en_ok[1] = saved_prev_en_ok[1];
                {
                    float const J_ms = D_ms + lam_t * b_ms * st->proxy_b_ratio;
                    float const J_lr = D_lr + lam_t * b_lr * st->proxy_b_ratio;
                    if (J_lr * mbias < J_ms) {
                        use_mext = MPG_MD_LR_LR;
                        use_ratio = gfc->flame_masking_lr;
                    }
                    else {
                        use_mext = MPG_MD_MS_LR;
                        use_ratio = gfc->flame_masking_ms;
                    }
                }
            }
        }

        if (st->p.nn_scale > 0.0f) {
            fq_prepare_frame(gfc, st, f, use_ratio, use_mext, resv_max);
            if (st->cap >= 3) {
                if (st->count >= 2) {
                    int const p2_idx = (st->head + st->count - 2) % st->cap;
                    int const p1_idx = (st->head + st->count - 1) % st->cap;
                    if (!st->q[p2_idx].built)
                        fq_finalize_frame(gfc, st, &st->q[p2_idx], &st->q[p1_idx], f);
                }
            }
            else {
                int const prev_idx = (st->count > 0) ? ((st->head + st->count - 1) % st->cap) : -1;
                if (prev_idx >= 0 && !st->q[prev_idx].built)
                    fq_finalize_frame(gfc, st, &st->q[prev_idx], f, NULL);
                if (st->cap <= 1)
                    fq_finalize_frame(gfc, st, f, NULL, NULL);
            }
            st->count++;
        }
        else {
            fq_analyze_units(gfc, st, f, use_ratio, use_mext);
            fq_frame_points(gfc, &st->p, &st->sc, f, st->l2_center, f->mean_bits + resv_max, st->proxy_b_ratio, st->proxy_D_ratio, &l2c);
            st->l2_center = l2c;
            f->built = 1;
            st->count++;
        }
    }

    if (st->count < st->cap) {
        gfc->flame_skip_output = 1;
        return;
    }

    /* write the oldest frame */
    f = &st->q[st->head];
    if (!f->built) {
        const fq_frame *fn1 = (st->count >= 2) ? &st->q[(st->head + 1) % st->cap] : NULL;
        const fq_frame *fn2 = (st->count >= 3) ? &st->q[(st->head + 2) % st->cap] : NULL;
        fq_finalize_frame(gfc, st, f, fn1, fn2);
    }
    if (!f->hyst_done) {
        /* Anti-birdie hysteresis: the hole penalty of a steady high band is raised where the
           granule before this frame coded the band and lowered where it did not. That is only
           known now that the frame before has been written, so the tables are scaled here and
           not when the frame was analysed, lookahead frames earlier. */
        f->hyst_done = 1;
        if (st->prev_coded_ok)
            for (gr = 0; gr < cfg->mode_gr; gr++)
                for (ch = 0; ch < cfg->channels_out; ch++) {
                    fq_unit *const u = &f->units[gr * 2 + ch];
                    int     b, v, k;
                    if (!u->active || u->is_short || !u->hyst_mask)
                        continue;
                    for (b = 0; b < u->nb && b < 22; b++) {
                        float const m = st->prev_coded[ch][b] ? (1.0f + st->p.hyst) : (1.0f / (1.0f + 0.5f * st->p.hyst));
                        if (!((u->hyst_mask >> b) & 1) || u->pz[b] <= 0.0f)
                            continue;
                        u->kn[b] *= m;
                        u->pz[b] *= m;
                        for (v = 0; v < FQ_NV; v++)
                            for (k = 0; k < FQ_NS; k++)
                                u->fbp[v][b][k] = u->fb[v][b][k] + m * (u->fbp[v][b][k] - u->fb[v][b][k]);
                    }
                }
    }
    gfc->ov_enc.mode_ext = f->mode_ext;
    gfc->ov_enc.padding = f->padding;
    (void) ResvFrameBegin(gfc, &mean_bits);
    budget = fq_plan(st, gfc->sv_enc.ResvSize, gfc->sv_enc.ResvMax);
    {
        float const previous_est = st->est_b_ratio;
        float const previous_rdoq = st->rdoq_D_ratio;
        int const available = f->mean_bits + 8 * st->r0;
        bits = fq_frame_solve(gfc, &st->p, &st->sc, f, budget, st->Vfut, st->r0, st->rcap0,
                              &st->est_b_ratio, &st->rdoq_D_ratio, &l2_used, &D_used);
        /* mpg123 reads ahead while decoding Huffman codes. If a tiny final
           granule begins in the last few bytes of the physical frame, some
           decoders discard PCM even though the declared codes fit. */
        if (cfg->vbr == vbr_off && available - bits < 32) {
            int last_granule_bits = 0;
            for (gr = cfg->mode_gr - 1; gr >= 0 && last_granule_bits == 0; --gr)
                for (ch = cfg->channels_out - 1; ch >= 0 && last_granule_bits == 0; --ch) {
                    gr_info const *gi = &f->tt[gr][ch];
                    last_granule_bits = gi->huffman.part2_3_length + gi->quant.part2_length;
                }
            if (last_granule_bits > 0 && available - bits + last_granule_bits < 32) {
                /* Retry with four fewer bytes available. Offset the value
                   curve so each physical reservoir level keeps its cost. */
                int const offset = Min(4, st->rcap0);
                st->est_b_ratio = previous_est;
                st->rdoq_D_ratio = previous_rdoq;
                bits = fq_frame_solve(gfc, &st->p, &st->sc, f, budget, st->Vfut + offset,
                                      st->r0 - 4, st->rcap0 - offset,
                                      &st->est_b_ratio, &st->rdoq_D_ratio, &l2_used, &D_used);
            }
        }
    }
    if (st->p.hyst != 0.0f || st->p.nn_scale > 0.0f) {
        int const last_gr = cfg->mode_gr - 1;
        for (ch = 0; ch < cfg->channels_out; ch++) {
            const gr_info *const gi1 = &f->tt[last_gr][ch];
            const fq_unit *const u1 = &f->units[last_gr * 2 + ch];
            if (u1->active && !u1->is_short) {
                int     bb;
                for (bb = 0; bb < u1->nb && bb < 22; bb++) {
                    int     ii, nz = 0;
                    for (ii = u1->start[bb]; ii < u1->start[bb + 1]; ii++)
                        if (gi1->quant.l3_enc[ii]) { nz = 1; break; }
                    st->prev_coded[ch][bb] = (unsigned char) nz;
                }
            }
        }
        st->prev_coded_ok = 1;
    }
    st->l2_last = l2_used;
    if ((st->nout < 8 || (st->nout & 3) == 0) && bits > 0 && D_used > 0.0f) {
        float   lam_u = (float) pow(2.0, l2_used), pb_u, pD_u;
        fq_proxy_frame_batch(gfc, &st->p, f, &lam_u, 1, &pb_u, &pD_u);
        if (pb_u > 32.0f) {
            float const rb_u = (float) bits / pb_u;
            if (rb_u > 0.70f && rb_u < 1.50f)
                st->proxy_b_ratio = 0.92f * st->proxy_b_ratio + 0.08f * rb_u;
        }
        if (pD_u > 1e-8f) {
            float const rD_u = D_used / pD_u;
            if (rD_u > 0.50f && rD_u < 2.00f)
                st->proxy_D_ratio = 0.92f * st->proxy_D_ratio + 0.08f * rD_u;
        }
    }
    if (st->p.verbose > 1)
        fprintf(stderr, "fr %ld resv=%d budget=%d bits=%d npts=%d pt=[%d@%.1f .. %d@%.1f] l2=%.2f D=%.4f\n", st->nout,
                gfc->sv_enc.ResvSize, budget, bits, f->npts, f->pt_bits[0], f->pt_l2[0],
                f->pt_bits[f->npts - 1], f->pt_l2[f->npts - 1], l2_used, D_used);
    for (gr = 0; gr < cfg->mode_gr; gr++)
        for (ch = 0; ch < cfg->channels_out; ch++) {
            l3_side->tt[gr][ch] = f->tt[gr][ch];
            st->sumPart2 += f->tt[gr][ch].quant.part2_length;
            st->sumShort += (f->tt[gr][ch].granule.block_type == SHORT_TYPE);
        }
    {
        /* the search has decided what is shared (nothing unless "scfsi" is on); mark it for
           the bitstream. LAME's own finalization is not used: its scfsi_calc would share
           scalefactors regardless of the option. */
        for (ch = 0; ch < cfg->channels_out; ch++) {
            int     cl, b;
            for (cl = 0; cl < 4; cl++) {
                l3_side->scfsi[ch][cl] = st->p.scfsi ? (f->share[ch] >> cl) & 1 : 0;
                if (l3_side->scfsi[ch][cl])
                    for (b = scfsi_band[cl]; b < scfsi_band[cl + 1]; b++)
                        l3_side->tt[1][ch].quant.scalefac[b] = SCALEFAC_SCFSI;
            }
            for (gr = 0; gr < cfg->mode_gr; gr++)
                ResvAdjust(gfc, &l3_side->tt[gr][ch]);
        }
    }
    for (ch = 0; ch < cfg->channels_out; ch++)
        for (gr = 0; gr < 4; gr++)
            st->sumScfsi += l3_side->scfsi[ch][gr];
    st->sumLR += (f->mode_ext != MPG_MD_MS_LR);
    if (st->p.reset_frame > 0 && st->nout == st->p.reset_frame - 1)
        gfc->sv_enc.ResvMax = 0; /* pad out what is left so the next frame starts with an empty reservoir */
    st->sumD += D_used;
    st->sumBits += bits;
    st->sumBudget += f->mean_bits;
    st->nout++;
    st->head = (st->head + 1) % st->cap;
    st->count--;
    ResvFrameEnd(gfc, mean_bits);
}
