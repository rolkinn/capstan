// dsp_math.h — Shared constexpr/inline DSP primitives (varispeed, reverse clock, PolyBLEP, LUT interp, FLT env)
#pragma once
#include <stdint.h>
#include "sin_lut.h"

namespace looper {

// Consistent elapsed-in-beat phase for forward and reverse playback (eliminates reverse 23-tick 0xF8 skips)
constexpr uint32_t computeSampleInBeat(uint32_t tf, uint32_t safeSpb, bool rev) {
  uint32_t spb = (safeSpb > 0u) ? safeSpb : 1u;
  uint32_t rem = tf % spb;
  return rev ? ((spb - 1u) - rem) : rem;
}

// 4-point Catmull-Rom cubic Hermite interpolation for fractional offset t in [0, 1)
constexpr float hermite4(float ym1, float y0, float y1, float y2, float t) {
  float c1 = 0.5f * (y1 - ym1);
  float c2 = ym1 - 2.5f * y0 + 2.0f * y1 - 0.5f * y2;
  float c3 = 0.5f * (y2 - ym1) + 1.5f * (y0 - y1);
  return ((c3 * t + c2) * t + c1) * t + y0;
}

// Pre-decimation 3-tap symmetric linear-phase anti-aliasing weight for |speed| in (1.00x .. 2.00x]
// absQ <= 4 -> 0.0f (bit-exact bypass), absQ == 8 (2.00x) -> 0.25f ([1, 2, 1]/4 Nyquist-null kernel)
constexpr float varispeedDecimWeight(uint32_t absQ) {
  return (absQ > 4u) ? (0.0625f * (float)((absQ <= 8u) ? (absQ - 4u) : 4u)) : 0.0f;
}

constexpr float preDecim3Tap(float a, float b, float c, float w) {
  return b + w * (a + c - (b + b));
}

// Decoupled filter envelope modulation: AMT = 1.0f -> fltEnv (100% legacy parity); AMT = 0.0f -> 1.0f (open bypass)
constexpr float instEffectiveFltMod(float fltAmt, float fltEnv) {
  return 1.0f - fltAmt * (1.0f - fltEnv);
}

// 32-bit phase sine LUT lookup with 16-bit fractional linear interpolation (~114 dB RMS SNR)
constexpr float instSinLutPhase32FromTable(const SinLutTable &tbl, uint32_t phase) {
  uint32_t idx = (phase >> (32 - INST_LUT_BITS)) & INST_LUT_MASK;
  float frac = (float)((phase >> 6) & 0xFFFFu) * (1.0f / 65536.0f);
  float s0 = tbl.v[idx];
  float s1 = tbl.v[(idx + 1u) & INST_LUT_MASK];
  return s0 + frac * (s1 - s0);
}

// Division-free 2-sample PolyBLEP residual for unit discontinuity at phase == 0 (invStep = 1.0f / (float)step)
constexpr float instPolyBlep(uint32_t phase, uint32_t step, float invStep) {
  if (step == 0u) return 0.0f;
  if (__builtin_expect(phase < step, 0)) {
    float t = (float)phase * invStep;
    return t + t - t * t - 1.0f;
  }
  uint32_t rem = 0u - phase; // exact 2^32 - phase in uint32_t modular arithmetic
  if (__builtin_expect(rem <= step && rem != 0u, 0)) {
    float w = (float)rem * invStep;
    float u = 1.0f - w;
    return u * u;
  }
  return 0.0f;
}

} // namespace looper
