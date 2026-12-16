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

// Continuous 16.16 fixed-point pre-decimation weight for |speedFp| in (65536 .. 131072]
constexpr float varispeedDecimWeightFp(uint32_t absFp) {
  if (absFp <= 65536u) return 0.0f;
  uint32_t excess = (absFp <= 131072u) ? (absFp - 65536u) : 65536u;
  return 0.25f * ((float)excess * (1.0f / 65536.0f));
}

constexpr int32_t speedQuarterToFp(int speedQuarter) {
  return (int32_t)speedQuarter * 16384;
}

constexpr int8_t speedFpToNearestQuarter(int32_t speedFp) {
  if (speedFp == 0) return 0;
  bool neg = (speedFp < 0);
  uint32_t absFp = (uint32_t)(neg ? -speedFp : speedFp);
  uint32_t q = (absFp + 8192u) >> 14;
  if (q == 0u) q = 1u;
  if (q > 20u) q = 20u;
  return neg ? (int8_t)(-(int)q) : (int8_t)q;
}

// Armed Audio/MIDI recording is permitted at +/-0.50x (-12 st), +/-1.00x (0 st), and +/-2.00x (+12 st)
constexpr bool isValidRecordingSpeedFp(int32_t speedFp) {
  int32_t a = (speedFp < 0) ? -speedFp : speedFp;
  return (a == 65536) || (a == 32768) || (a == 131072);
}

// Constexpr 2^x for x in [-1.05, +1.05] (7th-order minimax/Taylor series, < 2e-7 relative error)
constexpr double constexprExp2Unit(double x) {
  // Split integer part so |f| <= 0.5
  int k = 0;
  while (x > 0.5)  { x -= 1.0; k++; }
  while (x < -0.5) { x += 1.0; k--; }
  const double ln2 = 0.69314718055994530942;
  const double u = x * ln2;
  const double u2 = u * u;
  double p = 1.0 + u + u2 * (0.5 + u * (1.0 / 6.0 + u * (1.0 / 24.0 + u * (1.0 / 120.0 + u * (1.0 / 720.0 + u / 5040.0)))));
  while (k > 0) { p *= 2.0; k--; }
  while (k < 0) { p *= 0.5; k++; }
  return p;
}

// Exact 12-TET semitone (-12..+12) + fine cents (-50..+50) -> signed 16.16 fixed-point speed
constexpr int32_t semitoneCentsToSpeedFp(int semitones, int cents, bool reverse) {
  int totalCents = semitones * 100 + cents;
  if (totalCents < -1250) totalCents = -1250;
  if (totalCents >  1250) totalCents =  1250;
  int32_t mag = 65536;
  if (totalCents == -1200) {
    mag = 32768;
  } else if (totalCents == 0) {
    mag = 65536;
  } else if (totalCents == 1200) {
    mag = 131072;
  } else {
    double r = constexprExp2Unit((double)totalCents / 1200.0);
    mag = (int32_t)(r * 65536.0 + 0.5);
    if (mag < 16384) mag = 16384;
    if (mag > 147456) mag = 147456;
  }
  return reverse ? -mag : mag;
}

// Capstan motor slew step in 16.16 fp units per 44.1 kHz sample (0 = instant)
// mode: 0 = Instant, 1 = Cassette 65ms (~2867 samp), 2 = Reel 220ms (~9702 samp), 3 = Brake 450ms (~19845 samp)
constexpr int32_t motorSlewStepPerSample(uint8_t mode) {
  return (mode == 1u) ? 23 : (mode == 2u) ? 7 : (mode == 3u) ? 4 : 0;
}

constexpr int32_t stepMotorSpeedFp(int32_t curFp, int32_t goalFp, int32_t maxStep) {
  if (maxStep <= 0) return goalFp;
  int32_t diff = goalFp - curFp;
  if (diff > maxStep)  return curFp + maxStep;
  if (diff < -maxStep) return curFp - maxStep;
  return goalFp;
}

// 32-sample (0.73 ms) linear step-residual micro-splice declicker
constexpr int32_t applySpliceDeclickResidual(int32_t delta, uint8_t rem) {
  return (delta * (int32_t)rem) >> 5;
}

constexpr float preDecim3Tap(float a, float b, float c, float w) {
  return b + w * (a + c - (b + b));
}

// Decoupled filter envelope modulation: AMT = 1.0f -> fltEnv (100% legacy parity); AMT = 0.0f -> 1.0f (open bypass)
constexpr float instEffectiveFltMod(float fltAmt, float fltEnv) {
  return 1.0f - fltAmt * (1.0f - fltEnv);
}

// [5/4] Pade approximant to tan(w) across w in [0, pi/2) (24-bit float accuracy up to Nyquist)
constexpr double constexprPrewarpTan(double w) {
  constexpr double kHalfPi    = 1.57079632679489661923;
  constexpr double kQuarterPi = 0.78539816339744830962;
  if (w <= 0.0) return 0.0;
  if (w > kHalfPi - 1e-4) w = kHalfPi - 1e-4;
  const bool invert = (w > kQuarterPi);
  const double u  = invert ? (kHalfPi - w) : w;
  const double u2 = u * u;
  const double u4 = u2 * u2;
  const double t  = (u * (945.0 - 105.0 * u2 + u4)) / (945.0 - 420.0 * u2 + 15.0 * u4);
  return invert ? (1.0 / t) : t;
}

// Compile-time 129-point prewarped TPT SVF integrator gain LUT (18 Hz .. 18 kHz @ 44.1 kHz)
constexpr uint32_t SVF_G_LUT_STEPS = 128u;
struct SvfGLutTable {
  float v[SVF_G_LUT_STEPS + 1u];

  constexpr SvfGLutTable() : v{} {
    constexpr double kPiOverFs = 3.14159265358979323846 / 44100.0;
    constexpr double kLog2Span = 9.965784284662087; // log2(18000 / 18) = log2(1000)
    for (uint32_t k = 0; k <= SVF_G_LUT_STEPS; k++) {
      const double u  = (double)k * (1.0 / (double)SVF_G_LUT_STEPS);
      const double fc = 18.0 * constexprExp2Unit(kLog2Span * u);
      v[k] = (float)constexprPrewarpTan(kPiOverFs * fc);
    }
  }
};

// Quadratic resonance damping k = 1/Q for RES 0..100:
//   RES=0 -> k = 1.4142 (Butterworth Q = 0.707), RES=100 -> k = 0.07 (Q ~ 14.3)
constexpr float instFilterDampingK(uint8_t resPct) {
  uint8_t c = (resPct > 100u) ? 100u : resPct;
  float omr = 1.0f - (float)c * 0.01f;
  return 0.07f + 1.34421356f * (omr * omr);
}

// Gentle high-Q passband headroom compensation for RES 0..100 (1.0 at RES=0, ~-2.6 dB at RES=100)
constexpr float instFilterQComp(uint8_t resPct) {
  uint8_t c = (resPct > 100u) ? 100u : resPct;
  float r = (float)c * 0.01f;
  return 1.0f / (1.0f + 0.35f * r * r);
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
