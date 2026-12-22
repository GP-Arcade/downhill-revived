/* The SSE/SSE2 calls that port/hle/vif.c and port/runtime/vu0_interp.c use, in plain C for the PS
   Vita (ARMv7). The aarch64 builds map them to NEON with SIMDe; on ARMv7 NEON's float arithmetic
   always rounds to nearest and flushes denormals, whatever FPSCR says, while the VU needs the mode
   the code sets (toward zero, flush to zero: host_fp_set_csr). So every float operation here is a
   scalar C operation, which GCC compiles to VFP instructions that follow FPSCR, and the integer
   ones are plain lane loops (GCC may vectorise those; integer NEON is exact). Only the calls the
   two files use are here; each follows Intel's definition, including the integer-indefinite result
   of a float to int conversion that overflows (0x80000000). Written for the Vita port. */
#ifndef DHD_VITA_SSE_H
#define DHD_VITA_SSE_H
#include <stdint.h>
#include <string.h>

typedef union { float f[4]; int32_t i[4]; uint32_t u[4]; } __attribute__((aligned(16))) __m128;
typedef union { int64_t q[2]; int32_t i[4]; uint32_t u[4]; int16_t h[8]; uint16_t uh[8]; int8_t b[16]; uint8_t ub[16]; }
    __attribute__((aligned(16))) __m128i;
typedef union { double d[2]; uint64_t q[2]; } __attribute__((aligned(16))) __m128d;

#define SSE_INLINE static inline __attribute__((always_inline))
#define SSE_LANES4(stmt) for (int k = 0; k < 4; k++) { stmt; }

/* casts and constructors */
SSE_INLINE __m128i _mm_castps_si128(__m128 a) { __m128i r; memcpy(&r, &a, 16); return r; }
SSE_INLINE __m128 _mm_castsi128_ps(__m128i a) { __m128 r; memcpy(&r, &a, 16); return r; }
SSE_INLINE __m128d _mm_castsi128_pd(__m128i a) { __m128d r; memcpy(&r, &a, 16); return r; }
SSE_INLINE __m128 _mm_castpd_ps(__m128d a) { __m128 r; memcpy(&r, &a, 16); return r; }
SSE_INLINE __m128 _mm_setzero_ps(void) { __m128 r = {{0, 0, 0, 0}}; return r; }
SSE_INLINE __m128i _mm_setzero_si128(void) { __m128i r; memset(&r, 0, 16); return r; }
SSE_INLINE __m128 _mm_set1_ps(float a) { __m128 r = {{a, a, a, a}}; return r; }
SSE_INLINE __m128 _mm_setr_ps(float a, float b, float c, float d) { __m128 r = {{a, b, c, d}}; return r; }
SSE_INLINE __m128 _mm_set_ss(float a) { __m128 r = {{a, 0, 0, 0}}; return r; }
SSE_INLINE __m128i _mm_set1_epi32(int a) { __m128i r; for (int k = 0; k < 4; k++) r.i[k] = a; return r; }
SSE_INLINE __m128i _mm_setr_epi32(int a, int b, int c, int d) { __m128i r; r.i[0] = a; r.i[1] = b; r.i[2] = c; r.i[3] = d; return r; }
SSE_INLINE __m128i _mm_set1_epi64x(long long a) { __m128i r; r.q[0] = r.q[1] = a; return r; }
SSE_INLINE __m128i _mm_cvtsi32_si128(int a) { __m128i r = _mm_setzero_si128(); r.i[0] = a; return r; }
SSE_INLINE float _mm_cvtss_f32(__m128 a) { return a.f[0]; }

/* loads and stores */
SSE_INLINE __m128 _mm_loadu_ps(const float *p) { __m128 r; memcpy(&r, p, 16); return r; }
SSE_INLINE void _mm_storeu_ps(float *p, __m128 a) { memcpy(p, &a, 16); }
SSE_INLINE __m128i _mm_loadu_si128(const void *p) { __m128i r; memcpy(&r, p, 16); return r; }
SSE_INLINE void _mm_storeu_si128(void *p, __m128i a) { memcpy(p, &a, 16); }

/* float arithmetic: scalar, so VFP rounds and flushes as FPSCR says */
SSE_INLINE __m128 _mm_add_ps(__m128 a, __m128 b) { __m128 r; SSE_LANES4(r.f[k] = a.f[k] + b.f[k]); return r; }
SSE_INLINE __m128 _mm_sub_ps(__m128 a, __m128 b) { __m128 r; SSE_LANES4(r.f[k] = a.f[k] - b.f[k]); return r; }
SSE_INLINE __m128 _mm_mul_ps(__m128 a, __m128 b) { __m128 r; SSE_LANES4(r.f[k] = a.f[k] * b.f[k]); return r; }
SSE_INLINE __m128 _mm_div_ss(__m128 a, __m128 b) { a.f[0] = a.f[0] / b.f[0]; return a; }
SSE_INLINE __m128d _mm_mul_pd(__m128d a, __m128d b) { __m128d r; r.d[0] = a.d[0] * b.d[0]; r.d[1] = a.d[1] * b.d[1]; return r; }

/* float compares: all ones where true (NaN compares false, but cmpneq is true) */
#define SSE_CMP_PS(name, op) \
    SSE_INLINE __m128 name(__m128 a, __m128 b) { __m128 r; SSE_LANES4(r.u[k] = (a.f[k] op b.f[k]) ? 0xffffffffu : 0); return r; }
SSE_CMP_PS(_mm_cmpeq_ps, ==)
SSE_CMP_PS(_mm_cmplt_ps, <)
SSE_CMP_PS(_mm_cmple_ps, <=)
SSE_CMP_PS(_mm_cmpgt_ps, >)
SSE_CMP_PS(_mm_cmpge_ps, >=)
SSE_INLINE __m128 _mm_cmpneq_ps(__m128 a, __m128 b) { __m128 r; SSE_LANES4(r.u[k] = !(a.f[k] == b.f[k]) ? 0xffffffffu : 0); return r; }
SSE_INLINE __m128d _mm_cmpgt_pd(__m128d a, __m128d b) {
    __m128d r; for (int k = 0; k < 2; k++) r.q[k] = a.d[k] > b.d[k] ? ~0ull : 0; return r;
}
SSE_INLINE int _mm_movemask_ps(__m128 a) { return (int)((a.u[0] >> 31) | (a.u[1] >> 31) << 1 | (a.u[2] >> 31) << 2 | (a.u[3] >> 31) << 3); }

/* bitwise */
SSE_INLINE __m128 _mm_and_ps(__m128 a, __m128 b) { SSE_LANES4(a.u[k] &= b.u[k]); return a; }
SSE_INLINE __m128 _mm_andnot_ps(__m128 a, __m128 b) { SSE_LANES4(a.u[k] = ~a.u[k] & b.u[k]); return a; }
SSE_INLINE __m128 _mm_or_ps(__m128 a, __m128 b) { SSE_LANES4(a.u[k] |= b.u[k]); return a; }
SSE_INLINE __m128 _mm_xor_ps(__m128 a, __m128 b) { SSE_LANES4(a.u[k] ^= b.u[k]); return a; }
SSE_INLINE __m128d _mm_and_pd(__m128d a, __m128d b) { a.q[0] &= b.q[0]; a.q[1] &= b.q[1]; return a; }
SSE_INLINE __m128i _mm_and_si128(__m128i a, __m128i b) { SSE_LANES4(a.u[k] &= b.u[k]); return a; }
SSE_INLINE __m128i _mm_andnot_si128(__m128i a, __m128i b) { SSE_LANES4(a.u[k] = ~a.u[k] & b.u[k]); return a; }
SSE_INLINE __m128i _mm_or_si128(__m128i a, __m128i b) { SSE_LANES4(a.u[k] |= b.u[k]); return a; }
SSE_INLINE __m128i _mm_xor_si128(__m128i a, __m128i b) { SSE_LANES4(a.u[k] ^= b.u[k]); return a; }

/* integer arithmetic, compares and shifts */
SSE_INLINE __m128i _mm_add_epi32(__m128i a, __m128i b) { SSE_LANES4(a.u[k] += b.u[k]); return a; }
SSE_INLINE __m128i _mm_cmpeq_epi32(__m128i a, __m128i b) { SSE_LANES4(a.u[k] = a.i[k] == b.i[k] ? 0xffffffffu : 0); return a; }
SSE_INLINE __m128i _mm_cmpgt_epi32(__m128i a, __m128i b) { SSE_LANES4(a.u[k] = a.i[k] > b.i[k] ? 0xffffffffu : 0); return a; }
SSE_INLINE __m128i _mm_cmplt_epi32(__m128i a, __m128i b) { SSE_LANES4(a.u[k] = a.i[k] < b.i[k] ? 0xffffffffu : 0); return a; }
SSE_INLINE __m128i _mm_slli_epi32(__m128i a, int n) { SSE_LANES4(a.u[k] = n > 31 ? 0 : a.u[k] << n); return a; }
SSE_INLINE __m128i _mm_srli_epi32(__m128i a, int n) { SSE_LANES4(a.u[k] = n > 31 ? 0 : a.u[k] >> n); return a; }
SSE_INLINE __m128i _mm_srai_epi32(__m128i a, int n) { SSE_LANES4(a.i[k] = a.i[k] >> (n > 31 ? 31 : n)); return a; }
SSE_INLINE __m128i _mm_mullo_epi16(__m128i a, __m128i b) {
    for (int k = 0; k < 8; k++) a.uh[k] = (uint16_t)(a.uh[k] * b.uh[k]); return a;
}
SSE_INLINE __m128i _mm_unpacklo_epi8(__m128i a, __m128i b) {
    __m128i r; for (int k = 0; k < 8; k++) { r.ub[2 * k] = a.ub[k]; r.ub[2 * k + 1] = b.ub[k]; } return r;
}
SSE_INLINE __m128i _mm_unpacklo_epi16(__m128i a, __m128i b) {
    __m128i r; for (int k = 0; k < 4; k++) { r.uh[2 * k] = a.uh[k]; r.uh[2 * k + 1] = b.uh[k]; } return r;
}
SSE_INLINE __m128i _mm_unpacklo_epi32(__m128i a, __m128i b) {
    __m128i r; r.u[0] = a.u[0]; r.u[1] = b.u[0]; r.u[2] = a.u[1]; r.u[3] = b.u[1]; return r;
}

/* conversions */
SSE_INLINE __m128 _mm_cvtepi32_ps(__m128i a) { __m128 r; SSE_LANES4(r.f[k] = (float)a.i[k]); return r; }
SSE_INLINE __m128i _mm_cvttps_epi32(__m128 a) {
    __m128i r;
    SSE_LANES4(r.i[k] = (a.f[k] >= -2147483648.0f && a.f[k] < 2147483648.0f) ? (int32_t)a.f[k] : INT32_MIN);
    return r;
}
SSE_INLINE __m128d _mm_cvtps_pd(__m128 a) { __m128d r; r.d[0] = a.f[0]; r.d[1] = a.f[1]; return r; }
SSE_INLINE __m128d _mm_cvtepi32_pd(__m128i a) { __m128d r; r.d[0] = a.i[0]; r.d[1] = a.i[1]; return r; }

/* shuffles (the immediate as Intel's _MM_SHUFFLE builds it) */
#define _MM_SHUFFLE(z, y, x, w) (((z) << 6) | ((y) << 4) | ((x) << 2) | (w))
SSE_INLINE __m128 sse_shuffle_ps(__m128 a, __m128 b, unsigned imm) {
    __m128 r; r.u[0] = a.u[imm & 3]; r.u[1] = a.u[(imm >> 2) & 3]; r.u[2] = b.u[(imm >> 4) & 3]; r.u[3] = b.u[(imm >> 6) & 3];
    return r;
}
SSE_INLINE __m128i sse_shuffle_epi32(__m128i a, unsigned imm) {
    __m128i r; for (int k = 0; k < 4; k++) r.u[k] = a.u[(imm >> (2 * k)) & 3]; return r;
}
#define _mm_shuffle_ps(a, b, imm) sse_shuffle_ps((a), (b), (unsigned)(imm))
#define _mm_shuffle_epi32(a, imm) sse_shuffle_epi32((a), (unsigned)(imm))
SSE_INLINE __m128 _mm_movehl_ps(__m128 a, __m128 b) { a.u[0] = b.u[2]; a.u[1] = b.u[3]; return a; }

/* MXCSR's names the files use for the FP word (host_fp_csr's) */
#ifndef _MM_ROUND_TOWARD_ZERO
#define _MM_ROUND_TOWARD_ZERO 0x6000
#endif

#endif
