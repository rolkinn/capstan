// master_fx.cpp — Modular Master Effects Bus (Chorus -> Delay -> Reverb -> Tape -> Comp -> 3-Band EQ)
#include "master_fx.h"
#include "engine.h"
#include "instruments.h"
#include "midi_seq.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace looper {

// ============================================================================
// Fast Real-Time DSP Math Primitives
// ============================================================================

// Fast 7th-order minimax sine on x in [-pi/2, +pi/2]
static inline float fastSinQuadrant(float x) {
  float x2 = x * x;
  return x * (1.0f - x2 * (0.16666667f - x2 * (0.00833333f - 0.00019841f * x2)));
}

// Fast sine for normalized phase u in [0, 1)
static inline float fastSin01(float u) {
  float p = u - (int)u;
  if (p < 0.0f) p += 1.0f;
  float q;
  if (p < 0.25f) {
    q = p;
  } else if (p < 0.75f) {
    q = 0.5f - p;
  } else {
    q = p - 1.0f;
  }
  return fastSinQuadrant(q * 6.28318531f);
}

static inline float fastSqrtPos(float x) {
#if defined(__VFP_FP__) && !defined(__SOFTFP__)
  float r;
  __asm__("vsqrt.f32 %0, %1" : "=t"(r) : "t"(x));
  return r;
#else
  return sqrtf(x);
#endif
}

// Smooth, strictly monotonic C^inf algebraic saturator on (-inf, +inf):
// matches unity slope at 0 and approaches +/-1 asymptotically with zero flat-topping
// (fast IEEE-754 + Newton-Raphson rsqrt avoids 28-cycle non-pipelined vsqrt+vdiv stalls).
static inline float softTanhRational(float u) {
  float x = 1.0f + u * u;
  uint32_t i;
  memcpy(&i, &x, sizeof(i));
  i = 0x5f375a86u - (i >> 1);
  float y;
  memcpy(&y, &i, sizeof(y));
  y = y * (1.5f - 0.5f * x * y * y);
  return u * y;
}

// Rational C1-continuous soft-knee safety ceiling (exact unity below `knee`, asymptotic to `ceiling`)
__attribute__((noinline)) float softKneeClip(float x, float knee, float ceiling) {
  float ax = fabsf(x);
  if (ax <= knee) return x;
  float w = ceiling - knee;
  float u = ax - knee;
  float y = knee + (w * u) / (w + u);
  return (x >= 0.0f) ? y : -y;
}

FLASHMEM void LookaheadMonitorLimiter::reset() {
  memset(delayL, 0, sizeof(delayL));
  memset(delayR, 0, sizeof(delayR));
  for (uint32_t i = 0; i < LOOKAHEAD; i++) {
    boxBuf[i] = ONE_Q24;
  }
  boxSum = FULL_BOX;
  dqHead = 0;
  dqTail = 0;
  sampleTick = 0;
  pos = 0;
  relGain = 1.0f;
  slowGain = 1.0f;
}

__attribute__((noinline)) float LookaheadMonitorLimiter::stepGain(float pk) {
  constexpr float REL_FAST = 0.00075f;  // ~30 ms smooth transient recovery (zero chord modulation)
  constexpr float REL_SLOW = 0.00014f;  // ~160 ms sustain recovery
  constexpr float SLOW_ATK = 0.00070f;  // ~32 ms sustain detector

  const uint16_t t = sampleTick++;
  const uint32_t p = pos;
  pos = (p + 1u) & (LOOKAHEAD - 1u);

  if (pk <= thresh && dqHead == dqTail && relGain >= 1.0f && boxSum == FULL_BOX) {
    return 1.0f;
  }

  float req = (pk > thresh) ? (thresh / pk) : 1.0f;

  while (dqHead != dqTail && (uint16_t)(t - dqIdx[dqHead & DQ_MASK]) >= MIN_WIN) {
    dqHead++;
  }
  if (req < 1.0f) {
    while (dqHead != dqTail && dqVal[(dqTail - 1u) & DQ_MASK] >= req) {
      dqTail--;
    }
    dqIdx[dqTail & DQ_MASK] = t;
    dqVal[dqTail & DQ_MASK] = req;
    dqTail++;
  }
  float minG = (dqHead != dqTail) ? dqVal[dqHead & DQ_MASK] : 1.0f;

  if (minG <= relGain) {
    relGain = minG;
    slowGain += (minG - slowGain) * SLOW_ATK;
  } else {
    slowGain += (1.0f - slowGain) * REL_SLOW;
    if (slowGain > 0.9998f) slowGain = 1.0f;
    if (relGain < slowGain) {
      relGain += (slowGain - relGain) * REL_FAST;
      if (relGain > slowGain) relGain = slowGain;
    } else {
      relGain = slowGain;
    }
    if (relGain > 0.9998f) relGain = 1.0f;
  }

  uint32_t q24 = (relGain >= 1.0f) ? ONE_Q24 : (uint32_t)(relGain * (float)ONE_Q24);
  if (q24 > ONE_Q24) q24 = ONE_Q24;
  boxSum = boxSum + q24 - boxBuf[p];
  boxBuf[p] = q24;

  return (boxSum >= FULL_BOX) ? 1.0f : ((float)boxSum * INV_BOX_Q24);
}

__attribute__((noinline)) float LookaheadMonitorLimiter::run(float inL, float inR, float &outL, float &outR) {
  const uint32_t p = pos;
  float dL = delayL[p];
  float dR = delayR[p];
  delayL[p] = inL;
  delayR[p] = inR;

  float pk = max(fabsf(inL), fabsf(inR));
  float g = stepGain(pk);
  if (g < 1.0f) {
    dL *= g;
    dR *= g;
  }
  outL = (fabsf(dL) <= knee) ? dL : softKneeClip(dL, knee, ceil);
  outR = (fabsf(dR) <= knee) ? dR : softKneeClip(dR, knee, ceil);
  return g;
}

// Asymmetric analog oxide/tube soft saturator: positive and negative halves saturate
// with slightly different knees to generate warm 2nd-harmonic fullness and 3rd-harmonic
// rounding while remaining strictly monotonic and zero-centered at x = 0.
static inline float warmAsymSaturate(float x, float drive, float invNorm, float asym) {
  float u = x * drive;
  float k = (u >= 0.0f) ? (1.0f + asym) : (1.0f - 0.65f * asym);
  return softTanhRational(u * k) * invNorm;
}

// Fast IEEE-754 + 4th-order minimax log2(x) for x > 0 (max error < 6e-5)
static inline float fastLog2f(float x) {
  union { float f; uint32_t u; } v;
  v.f = x;
  int32_t exp = (int32_t)((v.u >> 23) & 0xFF) - 127;
  v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;
  float m = v.f;
  float log2m = -1.7417939f + m * (2.8212026f + m * (-1.4699568f + m * (0.44717955f - 0.056570851f * m)));
  return (float)exp + log2m;
}

// Fast IEEE-754 + 4th-order minimax 2^x (max error < 3e-5)
static inline float fastExp2f(float x) {
  if (x < -126.0f) return 0.0f;
  if (x > 126.0f) x = 126.0f;
  int32_t k = (int32_t)x;
  if (x < (float)k) k--;
  float f = x - (float)k;
  float p = 1.0f + f * (0.6931472f + f * (0.2402265f + f * (0.0558011f + 0.0108252f * f)));
  union { uint32_t u; float flt; } scale;
  scale.u = (uint32_t)((k + 127) << 23);
  return p * scale.flt;
}

// Fast xorshift32 PRNG returning uniform float in [-1.0f, +1.0f]
static uint32_t masterFxRngState = 0x9E3779B9u;
static inline float nextFxRandMinus1To1() {
  uint32_t x = masterFxRngState;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  masterFxRngState = x;
  return (float)(int32_t)x * (1.0f / 2147483648.0f);
}

// ============================================================================
// 1. Chorus ("CHOR") — Stereo Quadrature Modulated Chorus (0% Dry .. 100% Wet)
// ============================================================================

static int16_t chorBufL[CHORUS_BUF_LEN];
static int16_t chorBufR[CHORUS_BUF_LEN];

// Smooth C^1 soft-knee ceiling for Q14 (+/-2.0) delay/allpass buffers:
// exact linear pass-through up to +/-1.40 (+2.9 dBFS), smoothly asymptotic to +/-1.999.
__attribute__((noinline)) static float softLimitQ14Slow(float x) {
  float ax = fabsf(x);
  constexpr float W = 0.599f;
  float u = ax - 1.40f;
  float y = 1.40f + (W * u) / (W + u);
  return (x >= 0.0f) ? y : -y;
}

static inline float softLimitQ14(float x) {
  return __builtin_expect(fabsf(x) <= 1.40f, 1) ? x : softLimitQ14Slow(x);
}

static inline int16_t floatToQ14(float x) {
  float scaled = x * 16384.0f;
#if defined(__arm__) && defined(__VFP_FP__) && !defined(__SOFTFP__)
  int32_t q;
  __asm__("vcvtr.s32.f32 %0, %0" : "+t"(scaled));
  __asm__("vmov %0, %1" : "=r"(q) : "t"(scaled));
  __asm__("ssat %0, #16, %0" : "+r"(q));
  return (int16_t)q;
#else
  float c = constrain(x, -1.9999f, 1.9999f) * 16384.0f;
  return (int16_t)((c >= 0.0f) ? (c + 0.5f) : (c - 0.5f));
#endif
}

static inline float readDelayTapQ14(const int16_t *buf, int bufLen, int writeIdx, float delaySamples) {
  int dInt = (int)delaySamples;
  float dFrac = delaySamples - (float)dInt;
  if (dInt < 1) dInt = 1;
  else if (dInt > bufLen - 2) dInt = bufLen - 2;
  int r0 = writeIdx + dInt;
  if (r0 >= bufLen) r0 -= bufLen;
  int r1 = r0 + 1;
  if (r1 >= bufLen) r1 -= bufLen;
  float s0 = (float)buf[r0] * (1.0f / 16384.0f);
  float s1 = (float)buf[r1] * (1.0f / 16384.0f);
  return s0 + dFrac * (s1 - s0);
}

struct ChorusState {
  int16_t *bufL = nullptr;
  int16_t *bufR = nullptr;
  int writeIdx = 0;
  float lfoPhase = 0.0f;
  float lpStateL = 0.0f;
  float lpStateR = 0.0f;
  float curWetMix = 0.0f;
  float curModDepth = 0.0f;
  uint8_t curPct = 0;
  volatile bool enabled = false;
  volatile float wetMix = 0.0f;             // 0.0f (100% dry) .. 1.0f (100% wet)
  volatile float baseDelaySamples = 529.2f; // 12.0 ms center tap at 44.1 kHz
  volatile float lfoInc = 0.0f;             // LFO phase increment per sample
  volatile float modDepthSamples = 0.0f;    // Modulation excursion in samples
};

static ChorusState chor = { chorBufL, chorBufR };
static uint8_t masterChorPct = 0;
static uint8_t instChorPct = 0;
static uint8_t trackChorPct = 0;
static uint8_t inChorPct = 0;
static bool inputSmpRecActive = false;
static float masterChorAuxBoostL = 0.0f;
static float masterChorAuxBoostR = 0.0f;

static inline uint8_t effMasterChorForArb() {
  return (inputSmpRecActive && inChorPct > 0) ? 0u : masterChorPct;
}

FLASHMEM static void resetChorusUnit(ChorusState &u) {
  uint32_t irq = saveIrq();
  u.writeIdx = 0;
  u.lfoPhase = 0.0f;
  u.lpStateL = 0.0f;
  u.lpStateR = 0.0f;
  u.curWetMix = u.wetMix;
  u.curModDepth = u.modDepthSamples;
  restoreIrq(irq);

  if (u.bufL) memset(u.bufL, 0, CHORUS_BUF_LEN * sizeof(int16_t));
  if (u.bufR) memset(u.bufR, 0, CHORUS_BUF_LEN * sizeof(int16_t));
}

FLASHMEM static void configureChorusUnit(ChorusState &u, uint8_t pct, bool clearBuffers = true) {
  pct = (uint8_t)constrain((int)pct, 0, 100);
  if (pct == 0) {
    uint32_t irq = saveIrq();
    bool wasEnabled = u.enabled;
    u.curPct = 0;
    u.enabled = false;
    u.wetMix = 0.0f;
    u.curWetMix = 0.0f;
    u.lfoInc = 0.0f;
    u.modDepthSamples = 0.0f;
    u.curModDepth = 0.0f;
    u.lpStateL = 0.0f;
    u.lpStateR = 0.0f;
    restoreIrq(irq);
    if (wasEnabled && clearBuffers) {
      if (u.bufL) memset(u.bufL, 0, CHORUS_BUF_LEN * sizeof(int16_t));
      if (u.bufR) memset(u.bufR, 0, CHORUS_BUF_LEN * sizeof(int16_t));
    }
    return;
  }

  float c = (float)pct * 0.01f;
  float mix = c; // 0% = completely dry, 100% = completely wet
  float rateHz = 0.55f + 0.65f * c;
  float depthMs = 0.6f + 2.9f * c;
  float lfoStep = rateHz * (1.0f / (float)SAMPLE_RATE_HZ);
  float modSamples = depthMs * ((float)SAMPLE_RATE_HZ * 0.001f);

  uint32_t irq = saveIrq();
  if (!u.enabled) {
    u.curWetMix = mix;
    u.curModDepth = modSamples;
  }
  u.curPct = pct;
  u.wetMix = mix;
  u.lfoInc = lfoStep;
  u.modDepthSamples = modSamples;
  u.enabled = true;
  restoreIrq(irq);
}

__attribute__((noinline)) static void processChorusBlock(ChorusState &u, float *bufL, float *bufR, int n,
                                                         float mMixCap, const float *auxInL,
                                                         const float *auxInR, bool pureWetOnly) {
  if (n <= 0) return;
  int16_t *__restrict__ bL = u.bufL;
  int16_t *__restrict__ bR = u.bufR;
  int wIdx = u.writeIdx;
  float lfoPhase = u.lfoPhase;
  float lpL = u.lpStateL;
  float lpR = u.lpStateR;
  float curWetMix = u.curWetMix;
  float curModDepth = u.curModDepth;
  const float tgtWetMix = u.wetMix;
  const float tgtModDepth = u.modDepthSamples;
  const float baseDel = u.baseDelaySamples;
  const float lfoInc = u.lfoInc;

  float mBoostL = 0.0f, mBoostR = 0.0f;
  if (!pureWetOnly) {
    mBoostL = masterChorAuxBoostL;
    mBoostR = masterChorAuxBoostR;
    masterChorAuxBoostL = 0.0f;
    masterChorAuxBoostR = 0.0f;
  }

  float sL0 = (n > 1) ? fastSin01(lfoPhase) : 0.0f;
  float sR0 = (n > 1) ? fastSin01(lfoPhase + 0.25f) : 0.0f;

  for (int base = 0; base < n; base += 8) {
    const int chunk = min(8, n - base);
    float nextPhase = lfoPhase + lfoInc * (float)chunk;
    if (nextPhase >= 1.0f) nextPhase -= 1.0f;
    const float sL1 = fastSin01(nextPhase);
    const float sR1 = fastSin01(nextPhase + 0.25f);
    float sLStep, sRStep;
    if (chunk == 1) {
      sL0 = 0.0f;
      sR0 = 0.0f;
      sLStep = sL1;
      sRStep = sR1;
    } else {
      const float invChunk = (chunk == 8) ? 0.125f : (1.0f / (float)chunk);
      sLStep = (sL1 - sL0) * invChunk;
      sRStep = (sR1 - sR0) * invChunk;
    }

    float masterScale = 1.0f;
    if (!pureWetOnly && mMixCap < curWetMix && curWetMix > 1e-5f) {
      masterScale = mMixCap / curWetMix;
    }

    for (int k = 0; k < chunk; k++) {
      const int i = base + k;
      sL0 += sLStep;
      sR0 += sRStep;
      curWetMix += 0.002f * (tgtWetMix - curWetMix);
      curModDepth += 0.002f * (tgtModDepth - curModDepth);

      const float dL = baseDel + curModDepth * sL0;
      const float dR = baseDel + curModDepth * sR0;
      const float tapL = readDelayTapQ14(bL, CHORUS_BUF_LEN, wIdx, dL);
      const float tapR = readDelayTapQ14(bR, CHORUS_BUF_LEN, wIdx, dR);

      const float xL = bufL[i];
      const float xR = bufR[i];
      float inL = xL;
      float inR = xR;
      if (!pureWetOnly) {
        inL = masterScale * xL + mBoostL;
        inR = masterScale * xR + mBoostR;
        mBoostL = 0.0f;
        mBoostR = 0.0f;
        if (auxInL && auxInR) {
          inL += auxInL[i];
          inR += auxInR[i];
        }
      }

      bL[wIdx] = floatToQ14(softLimitQ14(inL));
      bR[wIdx] = floatToQ14(softLimitQ14(inR));
      if (--wIdx < 0) wIdx = CHORUS_BUF_LEN - 1;

      lpL += 0.76f * (tapL - lpL);
      lpR += 0.76f * (tapR - lpR);

      const float wetG = 0.85f * curWetMix;
      const float wetL = wetG * lpL;
      const float wetR = wetG * lpR;
      if (pureWetOnly) {
        bufL[i] = wetL;
        bufR[i] = wetR;
      } else {
        const float applied = (mMixCap < curWetMix) ? mMixCap : curWetMix;
        const float dryG = 1.0f - 0.25f * applied;
        bufL[i] = dryG * xL + wetL;
        bufR[i] = dryG * xR + wetR;
      }
    }
    sL0 = sL1;
    sR0 = sR1;
    lfoPhase = nextPhase;
  }

  u.writeIdx = wIdx;
  u.lfoPhase = lfoPhase;
  u.lpStateL = lpL;
  u.lpStateR = lpR;
  u.curWetMix = curWetMix;
  u.curModDepth = curModDepth;
}

static inline void stepChorusTank(ChorusState &u, float inL, float inR, float &wetL, float &wetR) {
  wetL = inL;
  wetR = inR;
  processChorusBlock(u, &wetL, &wetR, 1, 2.0f, nullptr, nullptr, true);
}

static bool isChorusEnabled() {
  return effMasterChorForArb() > 0 && chor.enabled;
}

FLASHMEM static void resetChorusState() {
  resetChorusUnit(chor);
}

static void refreshPureInstAuxCache();

FLASHMEM void setMasterChorus(uint8_t pct) {
  masterChorPct = (uint8_t)constrain((int)pct, 0, 100);
  uint8_t eff = max(max(effMasterChorForArb(), instChorPct), max(trackChorPct, inChorPct));
  if (eff != chor.curPct || eff == 0) {
    configureChorusUnit(chor, eff);
  }
  refreshPureInstAuxCache();
}

static inline void processChorusSample(float &xL, float &xR) {
  processChorusBlock(chor, &xL, &xR, 1, 2.0f, nullptr, nullptr, false);
}

__attribute__((noinline)) static void processMasterChorusSample(float &xL, float &xR) {
  processChorusBlock(chor, &xL, &xR, 1, (float)masterChorPct * 0.01f, nullptr, nullptr, false);
}

// ============================================================================
// 2. Stereo Delay ("DLAY" & "D.FB") — Analog / Tape-Style Delay (FREE ~325ms or Tempo-Synced BBD)
// ============================================================================

static constexpr int DELAY_BUF_LEN = 14440; // 327.4 ms capacity at 44.1 kHz (max tap with wow is 14,432 samples)
static constexpr float DELAY_BASE_L_SAMPLES = 14200.2f; // 322.0 ms Left tap
static constexpr float DELAY_BASE_R_SAMPLES = 14420.7f; // 327.0 ms Right tap (+5 ms stereo offset)

static int16_t delayBufL[DELAY_BUF_LEN];
DMAMEM static int16_t delayBufR[DELAY_BUF_LEN];

PROGMEM static const char *const DELAY_SUBDIV_BOX_LABELS[DLY_SUBDIV_COUNT] = {
  "D.FB", "1/16", "1/8T", "1/8", "1/8D", "1/4"
};
PROGMEM static const char *const DELAY_SUBDIV_COMPACT_LABELS[DLY_SUBDIV_COUNT] = {
  "DFB", "/16", "8T", "/8", "8D", "/4"
};
PROGMEM static const char *const DELAY_SUBDIV_TOAST_LABELS[DLY_SUBDIV_COUNT] = {
  "DELAY: FREE (325MS)",
  "DELAY: 1/16 SYNC",
  "DELAY: 1/8T SYNC",
  "DELAY: 1/8 SYNC",
  "DELAY: 1/8D SYNC",
  "DELAY: 1/4 SYNC"
};

struct DelayState {
  int16_t *bufL = nullptr;
  int16_t *bufR = nullptr;
  int bufLen = DELAY_BUF_LEN;
  float tgtBaseL = DELAY_BASE_L_SAMPLES;
  float tgtBaseR = DELAY_BASE_R_SAMPLES;
  float curBaseL = DELAY_BASE_L_SAMPLES;
  float curBaseR = DELAY_BASE_R_SAMPLES;
  int writeIdx = 0;
  float wowPhase = 0.0f;
  float lpStateL = 0.0f, lpStateR = 0.0f;
  float hpStateL = 0.0f, hpStateR = 0.0f;
  float accInL = 0.0f, accInR = 0.0f;
  float prevTapL = 0.0f, prevTapR = 0.0f;
  float curTapL = 0.0f, curTapR = 0.0f;
  float curWetMix = 0.0f;
  float curWowExc = 6.0f;
  uint8_t wetPct = 0;
  uint8_t fbPct = 0;
  uint8_t clkShift = 0; // 0=1x (44.1k), 1=2x (22.05k), 2=4x (11.025k), 3=8x (5.5125k)
  uint8_t clkPhase = 0;
  volatile bool enabled = false;
  volatile float wetMix = 0.0f;
  volatile float fbGain = 0.0f;
  volatile float wowExcursion = 6.0f;
  volatile float lpAlpha = 0.56f;
  volatile float hpAlpha = 0.0064f;
  volatile float satDrive = 1.05f;
  volatile float satInvDrive = 0.95238095f;
  volatile float satAsym = 0.010f;
};

static DelayState dly = { delayBufL, delayBufR, DELAY_BUF_LEN,
                          DELAY_BASE_L_SAMPLES, DELAY_BASE_R_SAMPLES,
                          DELAY_BASE_L_SAMPLES, DELAY_BASE_R_SAMPLES };
static uint8_t curDelaySubdiv = DLY_SUBDIV_FREE;
static float curDelayBpm = DEFAULT_BPM;
static uint8_t masterDlyPct = 0;
static uint8_t masterDfbPct = 0;
static uint8_t instDlyPct = 0;
static uint8_t instDfbPct = 0;
static uint8_t trackDlyPct = 0;
static uint8_t trackDfbPct = 0;
static uint8_t inDlyPct = 0;
static uint8_t inDfbPct = 0;
static float masterDlyAuxBoostL = 0.0f;
static float masterDlyAuxBoostR = 0.0f;
static uint8_t dubDlyHoldPct = 0;
static uint8_t dubDlyHoldFbPct = 0;
static uint8_t dubDlyTailPct = 0;
static uint8_t dubDlyTailFbPct = 0;
static volatile uint16_t dubDlyTailBlocks = 0;
static volatile bool dubDlyTailExpired = false;

static inline uint8_t effMasterDlyForArb() {
  return (inputSmpRecActive && inDlyPct > 0) ? 0u : masterDlyPct;
}

static inline uint8_t effMasterDfbForArb() {
  return (inputSmpRecActive && inDlyPct > 0) ? 0u : masterDfbPct;
}

static inline uint8_t effMasterDlySendForArb() {
  uint8_t base = effMasterDlyForArb();
  return (dubDlyHoldPct > base) ? dubDlyHoldPct : base;
}

static inline uint8_t effMasterDlyTankPct() {
  uint8_t send = effMasterDlySendForArb();
  uint8_t tail = (dubDlyTailBlocks > 0) ? dubDlyTailPct : 0u;
  return (tail > send) ? tail : send;
}

static inline uint8_t effMasterDlyTankFbPct() {
  uint8_t base = effMasterDfbForArb();
  uint8_t hold = (dubDlyHoldFbPct > base) ? dubDlyHoldFbPct : base;
  uint8_t tail = (dubDlyTailBlocks > 0) ? dubDlyTailFbPct : 0u;
  return (tail > hold) ? tail : hold;
}

static inline float warmDelaySaturate(float x, float drive, float invDrive, float asym) {
  constexpr float HEADROOM = 1.85f;
  constexpr float INV_HEADROOM = 1.0f / HEADROOM;
  float rawU = (x * drive) * INV_HEADROOM;
  float u = 1.45f * softTanhRational(rawU * (1.0f / 1.45f));
  float u2 = u * u;
  // Soft cubic tape knee scaled to Q14 (+6 dBFS) headroom with subtle even-harmonic warmth (zero DC at u = 0)
  float shaped = HEADROOM * (u - 0.14814815f * u2 * u + asym * (u2 - 0.15f * u2 * u2)) * invDrive;
  return softLimitQ14(shaped);
}

FLASHMEM static void resetDelayUnit(DelayState &u) {
  uint32_t irq = saveIrq();
  u.writeIdx = 0;
  u.wowPhase = 0.0f;
  u.lpStateL = u.lpStateR = 0.0f;
  u.hpStateL = u.hpStateR = 0.0f;
  u.accInL = u.accInR = 0.0f;
  u.prevTapL = u.prevTapR = 0.0f;
  u.curTapL = u.curTapR = 0.0f;
  u.clkPhase = 0;
  u.curBaseL = u.tgtBaseL;
  u.curBaseR = u.tgtBaseR;
  u.curWetMix = u.wetMix;
  u.curWowExc = u.wowExcursion;
  restoreIrq(irq);

  if (u.bufL) memset(u.bufL, 0, u.bufLen * sizeof(int16_t));
  if (u.bufR) memset(u.bufR, 0, u.bufLen * sizeof(int16_t));
}

FLASHMEM static void recomputeDelayTiming(DelayState &u, bool snap) {
  constexpr float STEREO_OFF = DELAY_BASE_R_SAMPLES - DELAY_BASE_L_SAMPLES; // +5.0 ms (220.5 samples)
  float fullL = DELAY_BASE_L_SAMPLES;
  if (curDelaySubdiv != DLY_SUBDIV_FREE) {
    float beats = 0.5f;
    switch (curDelaySubdiv) {
      case DLY_SUBDIV_1_16: beats = 0.25f; break;
      case DLY_SUBDIV_1_8T: beats = 1.0f / 3.0f; break;
      case DLY_SUBDIV_1_8:  beats = 0.50f; break;
      case DLY_SUBDIV_1_8D: beats = 0.75f; break;
      case DLY_SUBDIV_1_4:  beats = 1.00f; break;
      default:              beats = 0.50f; break;
    }
    float safeBpm = constrain(curDelayBpm, MIN_BPM, MAX_BPM);
    float spb = (60.0f * (float)SAMPLE_RATE_HZ) / safeBpm;
    fullL = beats * spb;
  }

  uint8_t shift = 0;
  while (shift < 3u && ((fullL + STEREO_OFF) / (float)(1u << shift)) > 14416.0f) {
    shift++;
  }
  const float divF = (float)(1u << shift);
  const float tL = constrain(fullL / divF, 32.0f, 14416.0f);
  const float tR = constrain((fullL + STEREO_OFF) / divF, 32.0f, 14420.7f);

  const float fbNorm = (float)u.fbPct * 0.01f;
  const float effSr = (float)SAMPLE_RATE_HZ / divF;
  const float fcLp = min(5800.0f - 2400.0f * fbNorm, 0.42f * effSr);
  const float fcHp = min(45.0f + 35.0f * fbNorm, 0.20f * effSr);
  const float aLp = 1.0f - fastExp2f((-6.28318531f * 1.44269504f / effSr) * fcLp);
  const float aHp = 1.0f - fastExp2f((-6.28318531f * 1.44269504f / effSr) * fcHp);
  const float scale = (float)u.bufLen / (float)DELAY_BUF_LEN;
  const float wowExc = ((6.0f + 5.0f * fbNorm) * scale) / divF;

  uint32_t irq = saveIrq();
  const bool shiftChanged = (shift != u.clkShift);
  u.tgtBaseL = tL;
  u.tgtBaseR = tR;
  u.lpAlpha = aLp;
  u.hpAlpha = aHp;
  u.wowExcursion = wowExc;
  if (snap || !u.enabled || shiftChanged) {
    u.curBaseL = tL;
    u.curBaseR = tR;
    u.curWowExc = wowExc;
    u.clkShift = shift;
    u.clkPhase = 0;
    u.accInL = u.accInR = 0.0f;
    u.prevTapL = u.curTapL;
    u.prevTapR = u.curTapR;
  }
  restoreIrq(irq);
}

FLASHMEM static void updateDelayUnitFeedback(DelayState &u, uint8_t fbPct) {
  fbPct = (uint8_t)constrain((int)fbPct, 0, 100);
  float fbNorm = (float)fbPct * 0.01f;
  float fb = 0.88f * fbNorm;
  float drive = 1.05f + 0.30f * fbNorm;
  float invDrive = 1.0f / drive;
  float asym = 0.010f + 0.018f * fbNorm;

  uint32_t irq = saveIrq();
  u.fbPct = fbPct;
  u.fbGain = fb;
  u.satDrive = drive;
  u.satInvDrive = invDrive;
  u.satAsym = asym;
  restoreIrq(irq);

  recomputeDelayTiming(u, !u.enabled);
}

FLASHMEM DelaySubdiv getDelaySubdiv() {
  return (DelaySubdiv)curDelaySubdiv;
}

FLASHMEM void setDelaySubdiv(uint8_t subdiv, float bpmVal, bool snap) {
  curDelaySubdiv = (subdiv < DLY_SUBDIV_COUNT) ? subdiv : (uint8_t)DLY_SUBDIV_FREE;
  curDelayBpm = constrain(bpmVal, MIN_BPM, MAX_BPM);
  recomputeDelayTiming(dly, snap);
}

FLASHMEM DelaySubdiv cycleDelaySubdiv(float bpmVal) {
  uint8_t next = (uint8_t)((curDelaySubdiv + 1u) % DLY_SUBDIV_COUNT);
  setDelaySubdiv(next, bpmVal, false);
  return (DelaySubdiv)curDelaySubdiv;
}

FLASHMEM void syncDelayTempoBpm(float bpmVal) {
  float clamped = constrain(bpmVal, MIN_BPM, MAX_BPM);
  if (fabsf(clamped - curDelayBpm) < 0.05f) return;
  curDelayBpm = clamped;
  if (curDelaySubdiv != DLY_SUBDIV_FREE) {
    recomputeDelayTiming(dly, false);
  }
}

FLASHMEM const char *delayFbBoxLabel(bool compact) {
  uint8_t idx = (curDelaySubdiv < DLY_SUBDIV_COUNT) ? curDelaySubdiv : 0u;
  return compact ? DELAY_SUBDIV_COMPACT_LABELS[idx] : DELAY_SUBDIV_BOX_LABELS[idx];
}

FLASHMEM const char *delaySubdivToastLabel() {
  uint8_t idx = (curDelaySubdiv < DLY_SUBDIV_COUNT) ? curDelaySubdiv : 0u;
  return DELAY_SUBDIV_TOAST_LABELS[idx];
}

uint16_t delayMinGateBlocks() {
  uint32_t fullSamples = (uint32_t)(dly.tgtBaseR * (float)(1u << dly.clkShift));
  uint32_t blocks = (fullSamples / (uint32_t)AUDIO_BLOCK_SAMPLES) + 32u;
  return (uint16_t)max((uint32_t)132u, min(blocks, (uint32_t)2048u));
}

FLASHMEM static void configureDelayUnit(DelayState &u, uint8_t pct, bool clearBuffers = true) {
  pct = (uint8_t)constrain((int)pct, 0, 100);
  if (pct == 0) {
    uint32_t irq = saveIrq();
    bool wasEnabled = u.enabled;
    u.wetPct = 0;
    u.enabled = false;
    u.wetMix = 0.0f;
    u.curWetMix = 0.0f;
    u.lpStateL = u.lpStateR = 0.0f;
    u.hpStateL = u.hpStateR = 0.0f;
    u.accInL = u.accInR = 0.0f;
    u.prevTapL = u.prevTapR = 0.0f;
    u.curTapL = u.curTapR = 0.0f;
    u.clkPhase = 0;
    restoreIrq(irq);
    if (wasEnabled && clearBuffers) {
      if (u.bufL) memset(u.bufL, 0, u.bufLen * sizeof(int16_t));
      if (u.bufR) memset(u.bufR, 0, u.bufLen * sizeof(int16_t));
    }
    return;
  }

  float mix = (float)pct * 0.01f;
  uint32_t irq = saveIrq();
  if (!u.enabled) {
    u.curWetMix = mix;
    u.curWowExc = u.wowExcursion;
    u.curBaseL = u.tgtBaseL;
    u.curBaseR = u.tgtBaseR;
  }
  u.wetPct = pct;
  u.wetMix = mix;
  u.enabled = true;
  restoreIrq(irq);
}

__attribute__((noinline)) static void processDelayBlock(DelayState &u, float *bufL, float *bufR, int n,
                                                        float mMixCap, const float *auxInL,
                                                        const float *auxInR, bool pureWetOnly) {
  if (n <= 0) return;
  int16_t *__restrict__ bL = u.bufL;
  int16_t *__restrict__ bR = u.bufR;
  const int bufLen = u.bufLen;
  const float tgtBaseL = u.tgtBaseL;
  const float tgtBaseR = u.tgtBaseR;
  float curBaseL = u.curBaseL;
  float curBaseR = u.curBaseR;
  int wIdx = u.writeIdx;
  float wowPhase = u.wowPhase;
  float lpStateL = u.lpStateL, lpStateR = u.lpStateR;
  float hpStateL = u.hpStateL, hpStateR = u.hpStateR;
  float accInL = u.accInL, accInR = u.accInR;
  float prevTapL = u.prevTapL, prevTapR = u.prevTapR;
  float curTapL = u.curTapL, curTapR = u.curTapR;
  const uint8_t clkShift = u.clkShift;
  const uint8_t clkDiv = (uint8_t)(1u << clkShift);
  const float invClkDiv = (clkShift == 0) ? 1.0f : (1.0f / (float)clkDiv);
  uint8_t clkPhase = u.clkPhase;
  float curWetMix = u.curWetMix;
  float curWowExc = u.curWowExc;
  const float tgtWetMix = u.wetMix;
  const float tgtWowExc = u.wowExcursion;
  const float fb = u.fbGain;
  const float aHp = u.hpAlpha;
  const float aLp = u.lpAlpha;
  const float drive = u.satDrive;
  const float invDrive = u.satInvDrive;
  const float asym = u.satAsym;
  constexpr float WOW_INC = 0.75f / (float)SAMPLE_RATE_HZ;

  float mBoostL = 0.0f, mBoostR = 0.0f;
  if (!pureWetOnly) {
    mBoostL = masterDlyAuxBoostL;
    mBoostR = masterDlyAuxBoostR;
    masterDlyAuxBoostL = 0.0f;
    masterDlyAuxBoostR = 0.0f;
  }

  float sL0 = (n > 1) ? fastSin01(wowPhase) : 0.0f;
  float sR0 = (n > 1) ? fastSin01(wowPhase + 0.2f) : 0.0f;

  for (int base = 0; base < n; base += 8) {
    const int chunk = min(8, n - base);
    float nextPhase = wowPhase + WOW_INC * (float)chunk;
    if (nextPhase >= 1.0f) nextPhase -= 1.0f;
    const float sL1 = fastSin01(nextPhase);
    const float sR1 = fastSin01(nextPhase + 0.2f);
    float sLStep, sRStep;
    if (chunk == 1) {
      sL0 = 0.0f;
      sR0 = 0.0f;
      sLStep = sL1;
      sRStep = sR1;
    } else {
      const float invChunk = (chunk == 8) ? 0.125f : (1.0f / (float)chunk);
      sLStep = (sL1 - sL0) * invChunk;
      sRStep = (sR1 - sR0) * invChunk;
    }

    float masterScale = 1.0f;
    if (!pureWetOnly && mMixCap < curWetMix && curWetMix > 1e-5f) {
      masterScale = mMixCap / curWetMix;
    }

    for (int k = 0; k < chunk; k++) {
      const int i = base + k;
      sL0 += sLStep;
      sR0 += sRStep;
      curWetMix += 0.002f * (tgtWetMix - curWetMix);
      curWowExc += 0.002f * (tgtWowExc - curWowExc);
      curBaseL  += 0.0015f * (tgtBaseL - curBaseL);
      curBaseR  += 0.0015f * (tgtBaseR - curBaseR);

      const float xL = bufL[i];
      const float xR = bufR[i];
      float srcL = xL;
      float srcR = xR;
      if (!pureWetOnly) {
        srcL = masterScale * xL + mBoostL;
        srcR = masterScale * xR + mBoostR;
        mBoostL = 0.0f;
        mBoostR = 0.0f;
        if (auxInL && auxInR) {
          srcL += auxInL[i];
          srcR += auxInR[i];
        }
      }

      float tapL, tapR;
      if (clkShift == 0) {
        const float dL = curBaseL + curWowExc * sL0;
        const float dR = curBaseR + curWowExc * sR0;
        const float rawTapL = readDelayTapQ14(bL, bufLen, wIdx, dL);
        const float rawTapR = readDelayTapQ14(bR, bufLen, wIdx, dR);

        const float hpL = rawTapL - hpStateL;
        hpStateL += aHp * hpL;
        lpStateL += aLp * (hpL - lpStateL);
        tapL = warmDelaySaturate(lpStateL, drive, invDrive, asym);

        const float hpR = rawTapR - hpStateR;
        hpStateR += aHp * hpR;
        lpStateR += aLp * (hpR - lpStateR);
        tapR = warmDelaySaturate(lpStateR, drive, invDrive, asym);

        const float inL = 0.96f * srcL + 0.04f * srcR;
        const float inR = 0.96f * srcR + 0.04f * srcL;
        const float fbL = fb * (0.86f * tapL + 0.16f * tapR);
        const float fbR = fb * (0.82f * tapR + 0.14f * tapL);

        bL[wIdx] = floatToQ14(softLimitQ14(inL + fbL));
        bR[wIdx] = floatToQ14(softLimitQ14(inR + fbR));
        if (--wIdx < 0) wIdx = bufLen - 1;
      } else {
        // Multi-rate Lo-Fi Dub BBD clock (2x / 4x / 8x) with boxcar input & linear tap interpolation
        if (clkPhase == 0) {
          prevTapL = curTapL;
          prevTapR = curTapR;
          const float dL = curBaseL + curWowExc * sL0;
          const float dR = curBaseR + curWowExc * sR0;
          const float rawTapL = readDelayTapQ14(bL, bufLen, wIdx, dL);
          const float rawTapR = readDelayTapQ14(bR, bufLen, wIdx, dR);

          const float hpL = rawTapL - hpStateL;
          hpStateL += aHp * hpL;
          lpStateL += aLp * (hpL - lpStateL);
          curTapL = warmDelaySaturate(lpStateL, drive, invDrive, asym);

          const float hpR = rawTapR - hpStateR;
          hpStateR += aHp * hpR;
          lpStateR += aLp * (hpR - lpStateR);
          curTapR = warmDelaySaturate(lpStateR, drive, invDrive, asym);
        }

        accInL += srcL;
        accInR += srcR;
        const float frac = (float)(clkPhase + 1u) * invClkDiv;
        tapL = prevTapL + frac * (curTapL - prevTapL);
        tapR = prevTapR + frac * (curTapR - prevTapR);

        if (++clkPhase >= clkDiv) {
          clkPhase = 0;
          const float avgL = accInL * invClkDiv;
          const float avgR = accInR * invClkDiv;
          accInL = 0.0f;
          accInR = 0.0f;

          const float inL = 0.96f * avgL + 0.04f * avgR;
          const float inR = 0.96f * avgR + 0.04f * avgL;
          const float fbL = fb * (0.86f * curTapL + 0.16f * curTapR);
          const float fbR = fb * (0.82f * curTapR + 0.14f * curTapL);

          bL[wIdx] = floatToQ14(softLimitQ14(inL + fbL));
          bR[wIdx] = floatToQ14(softLimitQ14(inR + fbR));
          if (--wIdx < 0) wIdx = bufLen - 1;
        }
      }

      const float wetG = 0.85f * curWetMix;
      const float wetL = wetG * tapL;
      const float wetR = wetG * tapR;
      if (pureWetOnly) {
        bufL[i] = wetL;
        bufR[i] = wetR;
      } else {
        const float applied = (mMixCap < curWetMix) ? mMixCap : curWetMix;
        const float dryG = 1.0f - 0.12f * applied;
        bufL[i] = dryG * xL + wetL;
        bufR[i] = dryG * xR + wetR;
      }
    }
    sL0 = sL1;
    sR0 = sR1;
    wowPhase = nextPhase;
  }

  u.writeIdx = wIdx;
  u.wowPhase = wowPhase;
  u.curBaseL = curBaseL;
  u.curBaseR = curBaseR;
  u.lpStateL = lpStateL;
  u.lpStateR = lpStateR;
  u.hpStateL = hpStateL;
  u.hpStateR = hpStateR;
  u.accInL = accInL;
  u.accInR = accInR;
  u.prevTapL = prevTapL;
  u.prevTapR = prevTapR;
  u.curTapL = curTapL;
  u.curTapR = curTapR;
  u.clkPhase = clkPhase;
  u.curWetMix = curWetMix;
  u.curWowExc = curWowExc;
}

static inline void stepDelayTank(DelayState &u, float srcL, float srcR, float &wetL, float &wetR) {
  wetL = srcL;
  wetR = srcR;
  processDelayBlock(u, &wetL, &wetR, 1, 2.0f, nullptr, nullptr, true);
}

static bool isDelayEnabled() {
  return effMasterDlyTankPct() > 0 && dly.enabled;
}

static bool isDelayFeedbackActive() {
  return masterDfbPct > 0 || dubDlyHoldFbPct > 0;
}

FLASHMEM static void resetDelayState() {
  resetDelayUnit(dly);
}

FLASHMEM void setMasterDelay(uint8_t pct) {
  masterDlyPct = (uint8_t)constrain((int)pct, 0, 100);
  uint8_t eff = max(max(effMasterDlyTankPct(), instDlyPct), max(trackDlyPct, inDlyPct));
  if (eff != dly.wetPct || eff == 0) {
    configureDelayUnit(dly, eff);
  }
  refreshPureInstAuxCache();
}

FLASHMEM void setMasterDelayFeedback(uint8_t pct) {
  masterDfbPct = (uint8_t)constrain((int)pct, 0, 100);
  uint8_t eff = max(max(effMasterDlyTankFbPct(), instDfbPct), max(trackDfbPct, inDfbPct));
  if (eff != dly.fbPct || eff == 0) {
    updateDelayUnitFeedback(dly, eff);
  }
}

static inline void processDelaySample(float &xL, float &xR) {
  processDelayBlock(dly, &xL, &xR, 1, 2.0f, nullptr, nullptr, false);
}

__attribute__((noinline)) static void processMasterDelaySample(float &xL, float &xR) {
  processDelayBlock(dly, &xL, &xR, 1, (float)masterDlyPct * 0.01f, nullptr, nullptr, false);
}

// ============================================================================
// 3. Reverb ("RVRB") — 3 Series Schroeder Allpasses/ch + Global Feedback + LPF
// ============================================================================

static constexpr int VERB_AP1_L_LEN = 1804; // 0.0408s * 44100 = 1799.28
static constexpr int VERB_AP2_L_LEN = 2076; // 0.0454s * 44100 = 2002.14 (+/- 66.15 max mod -> max tap 2069)
static constexpr int VERB_AP3_L_LEN = 2308; // 0.0522s * 44100 = 2302.02
static constexpr int VERB_AP1_R_LEN = 1996; // 0.0451s * 44100 = 1988.91
static constexpr int VERB_AP2_R_LEN = 1912; // 0.0417s * 44100 = 1838.97 (+/- 66.15 max mod -> max tap 1906)
static constexpr int VERB_AP3_R_LEN = 2532; // 0.0573s * 44100 = 2526.93

static int16_t verbAp1BufL[VERB_AP1_L_LEN];
static int16_t verbAp2BufL[VERB_AP2_L_LEN];
DMAMEM static int16_t verbAp3BufL[VERB_AP3_L_LEN];
static int16_t verbAp1BufR[VERB_AP1_R_LEN];
DMAMEM static int16_t verbAp2BufR[VERB_AP2_R_LEN];
static int16_t verbAp3BufR[VERB_AP3_R_LEN];

struct ReverbState {
  int16_t *ap1L = nullptr, *ap2L = nullptr, *ap3L = nullptr;
  int16_t *ap1R = nullptr, *ap2R = nullptr, *ap3R = nullptr;
  int idx1aL = 0, idx1bL = 0, idx1cL = 0;
  int idx2L = 0, idx3L = 0;
  int idx1aR = 0, idx1bR = 0, idx1cR = 0;
  int idx2R = 0, idx3R = 0;
  float lpfL = 0.0f, lpfR = 0.0f;
  float outLpL = 0.0f, outLpR = 0.0f;
  float lfoPhase = 0.0f;
  float curModExc = 0.0f;
  float curMix = 0.0f;
  uint8_t curPct = 0;
  volatile bool enabled = false;
  volatile float feedback = 0.0f;
  volatile float dampAlpha = 0.55f;
  volatile float inGain = 1.0f;
  volatile float modExcursion = 0.0f;
  volatile float mix = 0.0f;
};

static ReverbState verb = {
  verbAp1BufL, verbAp2BufL, verbAp3BufL,
  verbAp1BufR, verbAp2BufR, verbAp3BufR
};
enum VerbOwner : uint8_t {
  VERB_OWNER_MASTER = 0,
  VERB_OWNER_INST   = 1,
  VERB_OWNER_TRACK  = 2,
  VERB_OWNER_INPUT  = 3
};
static uint8_t masterVerbPct = 0;
static float masterVerbTargetMix = 0.0f;
static uint8_t instVerbPct = 0;
static uint8_t trackVerbPct = 0;
static uint8_t inVerbPct = 0;
static volatile uint8_t verbOwner = VERB_OWNER_MASTER;
static float masterVerbAuxBoostL = 0.0f;
static float masterVerbAuxBoostR = 0.0f;
static uint8_t dubVerbHoldPct = 0;
static float dubVerbHoldMix = 0.0f;
static uint8_t dubVerbTailPct = 0;
static volatile uint16_t dubVerbTailBlocks = 0;
static volatile bool dubVerbTailExpired = false;

static inline uint8_t effMasterVerbForArb() {
  return (inputSmpRecActive && inVerbPct > 0) ? 0u : masterVerbPct;
}

static inline uint8_t effMasterVerbTankPct() {
  uint8_t base = effMasterVerbForArb();
  uint8_t hold = (dubVerbHoldPct > base) ? dubVerbHoldPct : base;
  uint8_t tail = (dubVerbTailBlocks > 0) ? dubVerbTailPct : 0u;
  return (tail > hold) ? tail : hold;
}

static inline void refreshVerbOwner() {
  const uint8_t effMV = effMasterVerbTankPct();
  if (effMV > 0)                                   verbOwner = VERB_OWNER_MASTER;
  else if (trackVerbPct > 0)                       verbOwner = VERB_OWNER_TRACK;
  else if (instVerbPct > 0 && inVerbPct > 0)       verbOwner = VERB_OWNER_TRACK;
  else if (instVerbPct > 0)                        verbOwner = VERB_OWNER_INST;
  else if (inVerbPct > 0)                          verbOwner = VERB_OWNER_INPUT;
}

static inline bool isMasterReverbBusActive() {
  const uint8_t effMV = effMasterVerbTankPct();
  return verb.enabled &&
         (effMV > 0 ||
          (verbOwner == VERB_OWNER_MASTER && instVerbPct == 0 && trackVerbPct == 0 && inVerbPct == 0));
}

static inline bool isInstReverbBusActive() {
  return verb.enabled && effMasterVerbTankPct() == 0 && trackVerbPct == 0 && inVerbPct == 0 &&
         (instVerbPct > 0 || verbOwner == VERB_OWNER_INST);
}

static inline bool isInputReverbInlineActive() {
  return verb.enabled && effMasterVerbTankPct() == 0 && trackVerbPct == 0 && instVerbPct == 0 &&
         (inVerbPct > 0 || verbOwner == VERB_OWNER_INPUT);
}

// Fixed-delay Schroeder allpass (integer tap -> zero fractional interpolation loss)
static inline float runFixedApQ14(int16_t *buf, int bufLen, int &writeIdx,
                                  int delaySamples, float g, float x) {
  int r0 = writeIdx + delaySamples;
  if (r0 >= bufLen) r0 -= bufLen;
  float yDel = (float)buf[r0] * (1.0f / 16384.0f);
  float vIn = softLimitQ14(x + g * yDel);
  buf[writeIdx] = floatToQ14(vIn);
  if (--writeIdx < 0) writeIdx = bufLen - 1;
  return yDel - g * vIn;
}

// Fixed-delay Schroeder allpass that also outputs the pure delayed tap (zero t=0 feedthrough)
static inline float runFixedApTapQ14(int16_t *buf, int bufLen, int &writeIdx,
                                     int delaySamples, float g, float x, float &outTap) {
  int r0 = writeIdx + delaySamples;
  if (r0 >= bufLen) r0 -= bufLen;
  float yDel = (float)buf[r0] * (1.0f / 16384.0f);
  outTap = yDel;
  float vIn = softLimitQ14(x + g * yDel);
  buf[writeIdx] = floatToQ14(vIn);
  if (--writeIdx < 0) writeIdx = bufLen - 1;
  return yDel - g * vIn;
}

// Modulated Schroeder allpass that also outputs the pure delayed tap (zero t=0 feedthrough)
static inline float runModApTapQ14(int16_t *buf, int bufLen, int &writeIdx,
                                   int dInt, float dFrac, float g, float x, float &outTap) {
  if (dInt < 1) dInt = 1;
  else if (dInt > bufLen - 2) dInt = bufLen - 2;
  int r0 = writeIdx + dInt;
  if (r0 >= bufLen) r0 -= bufLen;
  int r1 = r0 + 1;
  if (r1 >= bufLen) r1 -= bufLen;
  float s0 = (float)buf[r0] * (1.0f / 16384.0f);
  float s1 = (float)buf[r1] * (1.0f / 16384.0f);
  float yDel = s0 + dFrac * (s1 - s0);
  outTap = yDel;
  float vIn = softLimitQ14(x + g * yDel);
  buf[writeIdx] = floatToQ14(vIn);
  if (--writeIdx < 0) writeIdx = bufLen - 1;
  return yDel - g * vIn;
}

FLASHMEM static void clearReverbUnitBuffers(ReverbState &u) {
  if (u.ap1L) memset(u.ap1L, 0, VERB_AP1_L_LEN * sizeof(int16_t));
  if (u.ap2L) memset(u.ap2L, 0, VERB_AP2_L_LEN * sizeof(int16_t));
  if (u.ap3L) memset(u.ap3L, 0, VERB_AP3_L_LEN * sizeof(int16_t));
  if (u.ap1R) memset(u.ap1R, 0, VERB_AP1_R_LEN * sizeof(int16_t));
  if (u.ap2R) memset(u.ap2R, 0, VERB_AP2_R_LEN * sizeof(int16_t));
  if (u.ap3R) memset(u.ap3R, 0, VERB_AP3_R_LEN * sizeof(int16_t));
}

FLASHMEM static void resetReverbUnit(ReverbState &u) {
  uint32_t irq = saveIrq();
  u.idx1aL = u.idx1bL = u.idx1cL = 0;
  u.idx2L = u.idx3L = 0;
  u.idx1aR = u.idx1bR = u.idx1cR = 0;
  u.idx2R = u.idx3R = 0;
  u.lpfL = u.lpfR = 0.0f;
  u.outLpL = u.outLpR = 0.0f;
  u.lfoPhase = 0.0f;
  u.curModExc = u.modExcursion;
  u.curMix = u.mix;
  u.enabled = (u.curPct > 0);
  restoreIrq(irq);

  clearReverbUnitBuffers(u);
}

FLASHMEM static void configureReverbUnit(ReverbState &u, uint8_t pct, bool clearBuffers = true) {
  pct = (uint8_t)constrain((int)pct, 0, 100);
  if (pct == 0) {
    uint32_t irq = saveIrq();
    u.curPct = 0;
    if (!u.enabled) {
      restoreIrq(irq);
      return;
    }
    // Keep u.enabled true while stepReverbTank smoothly glides curMix -> 0 (~95 ms, zero clicks/pops)
    u.mix = 0.0f;
    if (u.feedback > 0.85f) u.feedback = 0.85f;
    restoreIrq(irq);
    (void)clearBuffers;
    return;
  }

  float v = (float)pct * 0.01f;
  // Independent reverb decay curve:
  //   10% -> fb = 0.75 (room)
  //   25% -> fb = 0.82 (chamber)
  //   50% -> fb = 0.90 (hall)
  //   75% -> fb = 0.957 (large hall)
  //  100% -> fb = 0.974 (lush cavern)
  float shape = 1.0f - (1.0f - v) * (1.0f - v);
  float fb = 0.70f + 0.274f * shape;
  float damp = 0.62f - 0.14f * v;
  float inG = 0.80f - 0.25f * shape; // -6 dB diffuser/tank headroom (restored by 2.50x wetG)
  float modDepth = 0.50f + 0.25f * v;
  float modExc = ((float)SAMPLE_RATE_HZ / 500.0f) * modDepth;
  float mix = 0.14f + 0.72f * fastExp2f(0.75f * fastLog2f(v));

  if (!u.enabled) {
    // Tank is guaranteed idle in ISR while !u.enabled: clear stale samples before smooth curMix 0->mix ramp
    clearReverbUnitBuffers(u);
    uint32_t irq = saveIrq();
    u.curPct = pct;
    u.idx1aL = u.idx1bL = u.idx1cL = 0;
    u.idx2L = u.idx3L = 0;
    u.idx1aR = u.idx1bR = u.idx1cR = 0;
    u.idx2R = u.idx3R = 0;
    u.lpfL = u.lpfR = 0.0f;
    u.outLpL = u.outLpR = 0.0f;
    u.lfoPhase = 0.0f;
    u.curModExc = modExc;
    u.curMix = 0.0f;
    u.feedback = fb;
    u.dampAlpha = damp;
    u.inGain = inG;
    u.modExcursion = modExc;
    u.mix = mix;
    u.enabled = true;
    restoreIrq(irq);
    return;
  }

  uint32_t irq = saveIrq();
  u.curPct = pct;
  u.feedback = fb;
  u.dampAlpha = damp;
  u.inGain = inG;
  u.modExcursion = modExc;
  u.mix = mix;
  restoreIrq(irq);
}

__attribute__((noinline)) static float computeReverbMix(uint8_t pct) {
  if (pct == 0) return 0.0f;
  float v = (float)constrain((int)pct, 0, 100) * 0.01f;
  return 0.14f + 0.72f * fastExp2f(0.75f * fastLog2f(v));
}

__attribute__((noinline)) static void processReverbBlock(ReverbState &u, float *bufL, float *bufR, int n,
                                                         float mMixCap, const float *auxInL,
                                                         const float *auxInR, bool pureWetOnly) {
  if (n <= 0) return;
  int16_t *__restrict__ ap1L = u.ap1L;
  int16_t *__restrict__ ap2L = u.ap2L;
  int16_t *__restrict__ ap3L = u.ap3L;
  int16_t *__restrict__ ap1R = u.ap1R;
  int16_t *__restrict__ ap2R = u.ap2R;
  int16_t *__restrict__ ap3R = u.ap3R;
  int idx1aL = u.idx1aL, idx1bL = u.idx1bL, idx1cL = u.idx1cL;
  int idx2L  = u.idx2L,  idx3L  = u.idx3L;
  int idx1aR = u.idx1aR, idx1bR = u.idx1bR, idx1cR = u.idx1cR;
  int idx2R  = u.idx2R,  idx3R  = u.idx3R;
  float lpfL = u.lpfL, lpfR = u.lpfR;
  float outLpL = u.outLpL, outLpR = u.outLpR;
  float lfoPhase = u.lfoPhase;
  float curModExc = u.curModExc;
  float curMix = u.curMix;
  const float tgtMix = u.mix;
  const float tgtModExc = u.modExcursion;
  const float fb = u.feedback;
  const float damp = u.dampAlpha;
  const float inG = u.inGain;
  constexpr float VERB_LFO_INC = 0.85f / (float)SAMPLE_RATE_HZ;

  float mBoostL = 0.0f, mBoostR = 0.0f;
  if (!pureWetOnly) {
    mBoostL = masterVerbAuxBoostL;
    mBoostR = masterVerbAuxBoostR;
    masterVerbAuxBoostL = 0.0f;
    masterVerbAuxBoostR = 0.0f;
  }

  float sL0 = (n > 1) ? fastSin01(lfoPhase) : 0.0f;
  float sR0 = (n > 1) ? fastSin01(lfoPhase + 0.25f) : 0.0f;

  bool disabledEarly = false;
  for (int base = 0; base < n && !disabledEarly; base += 8) {
    const int chunk = min(8, n - base);
    float nextPhase = lfoPhase + VERB_LFO_INC * (float)chunk;
    if (nextPhase >= 1.0f) nextPhase -= 1.0f;
    const float sL1 = fastSin01(nextPhase);
    const float sR1 = fastSin01(nextPhase + 0.25f);
    float sLStep, sRStep;
    if (chunk == 1) {
      sL0 = 0.0f;
      sR0 = 0.0f;
      sLStep = sL1;
      sRStep = sR1;
    } else {
      const float invChunk = (chunk == 8) ? 0.125f : (1.0f / (float)chunk);
      sLStep = (sL1 - sL0) * invChunk;
      sRStep = (sR1 - sR0) * invChunk;
    }

    float masterScale = 1.0f;
    if (!pureWetOnly) {
      if (curMix > 1e-5f) {
        masterScale = (mMixCap < curMix) ? (mMixCap / curMix) : 1.0f;
      } else {
        masterScale = (mMixCap > 0.0f) ? 1.0f : 0.0f;
      }
    }

    for (int k = 0; k < chunk; k++) {
      const int i = base + k;
      curMix += 0.002f * (tgtMix - curMix);
      if (tgtMix == 0.0f && curMix < 1.5e-4f) {
        curMix = 0.0f;
        u.enabled = false;
        if (pureWetOnly) {
          for (int r = i; r < n; r++) {
            bufL[r] = 0.0f;
            bufR[r] = 0.0f;
          }
        }
        disabledEarly = true;
        break;
      }

      sL0 += sLStep;
      sR0 += sRStep;
      curModExc += 0.002f * (tgtModExc - curModExc);

      const float d2L = 2002.14f + curModExc * sL0;
      const int d2IntL = (int)d2L;
      const float d2FracL = d2L - (float)d2IntL;

      const float d2R = 1838.97f + curModExc * sR0;
      const int d2IntR = (int)d2R;
      const float d2FracR = d2R - (float)d2IntR;

      const float xL = bufL[i];
      const float xR = bufR[i];
      float srcL = xL;
      float srcR = xR;
      if (!pureWetOnly) {
        srcL = masterScale * xL + mBoostL;
        srcR = masterScale * xR + mBoostR;
        mBoostL = 0.0f;
        mBoostR = 0.0f;
        if (auxInL && auxInR) {
          srcL += auxInL[i];
          srcR += auxInR[i];
        }
      }

      const float inL = (0.92f * srcL + 0.08f * srcR) * inG;
      const float inR = (0.92f * srcR + 0.08f * srcL) * inG;

      float dL = runFixedApQ14(ap1L,       220,  idx1aL, 211,  0.70f, inL);
      dL       = runFixedApQ14(ap1L + 220, 570,  idx1bL, 557,  0.68f, dL);
      dL       = runFixedApQ14(ap1L + 790, 1014, idx1cL, 997,  0.65f, dL);

      float dR = runFixedApQ14(ap1R,       272,  idx1aR, 263,  0.70f, inR);
      dR       = runFixedApQ14(ap1R + 272, 656,  idx1bR, 643,  0.68f, dR);
      dR       = runFixedApQ14(ap1R + 928, 1068, idx1cR, 1051, 0.65f, dR);

      const float rotL = 0.80f * lpfL + 0.60f * lpfR;
      const float rotR = 0.80f * lpfR - 0.60f * lpfL;

      const float tankInL = softTanhRational(dL + fb * rotL);
      const float tankInR = softTanhRational(dR + fb * rotR);

      float tap2L = 0.0f, tap3L = 0.0f;
      const float y2L = runModApTapQ14(ap2L, VERB_AP2_L_LEN, idx2L, d2IntL, d2FracL, 0.60f, tankInL, tap2L);
      const float y3L = runFixedApTapQ14(ap3L, VERB_AP3_L_LEN, idx3L, 2302, 0.55f, y2L, tap3L);
      lpfL += damp * (y3L - lpfL);

      float tap2R = 0.0f, tap3R = 0.0f;
      const float y2R = runModApTapQ14(ap2R, VERB_AP2_R_LEN, idx2R, d2IntR, d2FracR, 0.60f, tankInR, tap2R);
      const float y3R = runFixedApTapQ14(ap3R, VERB_AP3_R_LEN, idx3R, 2526, 0.55f, y2R, tap3R);
      lpfR += damp * (y3R - lpfR);

      const float rawWetL = 0.55f * tap3L + 0.35f * tap2R + 0.25f * tap3R;
      const float rawWetR = 0.55f * tap3R + 0.35f * tap2L + 0.25f * tap3L;
      outLpL += 0.52f * (rawWetL - outLpL);
      outLpR += 0.52f * (rawWetR - outLpR);

      const float wetG = 2.50f * curMix;
      const float wetL = wetG * outLpL;
      const float wetR = wetG * outLpR;
      if (pureWetOnly) {
        bufL[i] = wetL;
        bufR[i] = wetR;
      } else {
        const float applied = (mMixCap < curMix) ? mMixCap : curMix;
        const float dryG = 1.0f - 0.18f * applied;
        bufL[i] = dryG * xL + wetL;
        bufR[i] = dryG * xR + wetR;
      }
    }
    if (!disabledEarly) {
      sL0 = sL1;
      sR0 = sR1;
      lfoPhase = nextPhase;
    }
  }

  u.idx1aL = idx1aL; u.idx1bL = idx1bL; u.idx1cL = idx1cL;
  u.idx2L  = idx2L;  u.idx3L  = idx3L;
  u.idx1aR = idx1aR; u.idx1bR = idx1bR; u.idx1cR = idx1cR;
  u.idx2R  = idx2R;  u.idx3R  = idx3R;
  u.lpfL   = lpfL;   u.lpfR   = lpfR;
  u.outLpL = outLpL; u.outLpR = outLpR;
  u.lfoPhase  = lfoPhase;
  u.curModExc = curModExc;
  u.curMix    = curMix;
}

static inline void stepReverbTank(ReverbState &u, float srcL, float srcR, float &wetL, float &wetR) {
  wetL = srcL;
  wetR = srcR;
  processReverbBlock(u, &wetL, &wetR, 1, 2.0f, nullptr, nullptr, true);
}

static bool isReverbEnabled() {
  return isMasterReverbBusActive();
}

FLASHMEM static void resetReverbState() {
  resetReverbUnit(verb);
}

FLASHMEM void setMasterReverb(uint8_t pct) {
  masterVerbPct = (uint8_t)constrain((int)pct, 0, 100);
  masterVerbTargetMix = computeReverbMix(masterVerbPct);
  refreshVerbOwner();
  uint8_t eff = max(max(effMasterVerbTankPct(), instVerbPct), max(trackVerbPct, inVerbPct));
  if (eff != verb.curPct || eff == 0) {
    configureReverbUnit(verb, eff);
  }
  refreshPureInstAuxCache();
}

static inline void processReverbSample(float &xL, float &xR) {
  processReverbBlock(verb, &xL, &xR, 1, 2.0f, nullptr, nullptr, false);
}

__attribute__((noinline)) static void processMasterReverbSample(float &xL, float &xR) {
  processReverbBlock(verb, &xL, &xR, 1, masterVerbTargetMix, nullptr, nullptr, false);
}

// ============================================================================
// 4. Tape ("TAPE") — Head FIR + Low-End Bump -> Gentle Wow/Flutter -> Warm Sat -> 2-Pole Head LPF
// ============================================================================

static constexpr int TAPE_FIR_TAPS   = 17;
static constexpr int TAPE_FIR_STRIDE = 36; // 2 * 17 mirrored circular taps + 2 pad (4-byte aligned)
// Reversed 17-tap Core Tape Head IR quantized to Q15 (+ trailing 0 pad for 9x dual-MAC smlad);
// dry impulse tap k == 7 aligns at reversed index j == 9.
alignas(4) static const int16_t TAPE_FIR_Q15[18] = {
  736, 1286, 1614, 1013, 1146, 1738, 1009, 2319,
  3584, 3584, 3373, 2090, 2044, 1380, 795, 773,
  413, 0
};

static inline float evalTapeFirMonoQ14(const int16_t *p) {
#if defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
  const uint32_t *w32 = reinterpret_cast<const uint32_t *>(TAPE_FIR_Q15);
  int32_t acc = 0;
  for (int k = 0; k < 9; k++) {
    uint32_t s2;
    memcpy(&s2, p + k * 2, sizeof(s2));
    __asm__("smlad %0, %1, %2, %0" : "+r"(acc) : "r"(s2), "r"(w32[k]));
  }
  return (float)acc * (1.0f / 32768.0f);
#else
  int32_t acc = 0;
  for (int j = 0; j < TAPE_FIR_TAPS; j++) {
    acc += (int32_t)p[j] * (int32_t)TAPE_FIR_Q15[j];
  }
  return (float)acc * (1.0f / 32768.0f);
#endif
}

static inline void evalTapeFirStereoQ14(const int16_t *pL, const int16_t *pR, float &outAccL, float &outAccR) {
#if defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
  const uint32_t *w32 = reinterpret_cast<const uint32_t *>(TAPE_FIR_Q15);
  int32_t accL = 0;
  int32_t accR = 0;
  for (int k = 0; k < 9; k++) {
    const uint32_t wk = w32[k];
    uint32_t sL, sR;
    memcpy(&sL, pL + k * 2, sizeof(sL));
    memcpy(&sR, pR + k * 2, sizeof(sR));
    __asm__("smlad %0, %1, %2, %0" : "+r"(accL) : "r"(sL), "r"(wk));
    __asm__("smlad %0, %1, %2, %0" : "+r"(accR) : "r"(sR), "r"(wk));
  }
  outAccL = (float)accL * (1.0f / 32768.0f);
  outAccR = (float)accR * (1.0f / 32768.0f);
#else
  outAccL = evalTapeFirMonoQ14(pL);
  outAccR = evalTapeFirMonoQ14(pR);
#endif
}

static constexpr int TAPE_WOW_DELAY_LEN     = 88; // max sweep = 1.0 + 85.0 = 86.0 samples at 44.1 kHz
static constexpr int TAPE_FLUTTER_DELAY_LEN = 40; // max sweep = 1.0 + 36.0 = 37.0 samples at 44.1 kHz
static constexpr int TOTAL_TAPE_CHANNELS    = 2 + NUM_STEREO_AUDIO_TRACKS * 2 + NUM_MONO_AUDIO_TRACKS; // 14

// Split Q14 wow/flutter buffers across RAM2 (11 ch = 2,816 B) and RAM1 (3 ch = 768 B) to preserve
// both >= 32 KB RAM2 headroom and >= 64 KB RAM1 headroom across Model:01 and Model:02.
DMAMEM static int16_t tapeWowPoolDma[11][TAPE_WOW_DELAY_LEN];
DMAMEM static int16_t tapeFlutPoolDma[11][TAPE_FLUTTER_DELAY_LEN];
static int16_t tapeWowPoolRam1[3][TAPE_WOW_DELAY_LEN];
static int16_t tapeFlutPoolRam1[3][TAPE_FLUTTER_DELAY_LEN];
alignas(4) static int16_t tapeFirPool[TOTAL_TAPE_CHANNELS][TAPE_FIR_STRIDE];

struct TapeChanState {
  float subHpState = 0.0f;
  float bumpLpState = 0.0f;
  float rwState = 0.0f;
  float noiseX1 = 0.0f, noiseX2 = 0.0f;
  float noiseY1 = 0.0f, noiseY2 = 0.0f;
  float lpf1State = 0.0f, lpf2State = 0.0f;
  float cachedAlpha = 0.85f;
  float cachedDrop = 1.0f;
  float smoothDrop = 1.0f;
};

static TapeChanState tapeChanPool[TOTAL_TAPE_CHANNELS];

struct TapeUnit {
  int16_t *firL = nullptr;
  int16_t *firR = nullptr;
  int16_t *wowL = nullptr;
  int16_t *wowR = nullptr;
  int16_t *flutL = nullptr;
  int16_t *flutR = nullptr;
  TapeChanState *chState = nullptr;
  int16_t firIdx = 0;
  int16_t wowIdx = 0;
  int16_t flutIdx = 0;
  uint8_t modSubPhase = 0;
  uint8_t curPct = 0;
  volatile bool enabled = false;
  float wowPhase = 0.0f;
  float flutPhase = 0.0f;
  float flutRandPrev = 0.0f;
  float flutRandNext = 0.0f;
  float flutSmooth = 0.0f;
  float wowCur = 0.0f;
  float flutCur = 0.0f;
  volatile float irMix = 0.0f;
  volatile float satMix = 0.0f;
  volatile float headBumpGain = 0.0f;
  volatile float wowTarget = 0.0f;
  volatile float flutTarget = 0.0f;
  volatile float noisePole = 0.998f;
  volatile float noiseModDepth = 0.0f;
  volatile float dropoutDepth = 0.0f;
  volatile float baseLpAlpha = 0.85f;
  volatile float satDrive = 1.0f;
  volatile float invSatNorm = 1.0f;
  volatile float satAsym = 0.0f;
};

static TapeUnit masterTape = {
  tapeFirPool[0],     tapeFirPool[1],
  tapeWowPoolDma[0],  tapeWowPoolDma[1],
  tapeFlutPoolDma[0], tapeFlutPoolDma[1],
  &tapeChanPool[0]
};

static TapeUnit trackTape[NUM_AUDIO_TRACKS] = {
  { tapeFirPool[2],  tapeFirPool[3],  tapeWowPoolDma[2],  tapeWowPoolDma[3],  tapeFlutPoolDma[2],  tapeFlutPoolDma[3], &tapeChanPool[2]  },
  { tapeFirPool[4],  tapeFirPool[5],  tapeWowPoolDma[4],  tapeWowPoolDma[5],  tapeFlutPoolDma[4],  tapeFlutPoolDma[5], &tapeChanPool[4]  },
  { tapeFirPool[6],  tapeFirPool[7],  tapeWowPoolDma[6],  tapeWowPoolDma[7],  tapeFlutPoolDma[6],  tapeFlutPoolDma[7], &tapeChanPool[6]  },
  { tapeFirPool[8],  tapeFirPool[9],  tapeWowPoolDma[8],  tapeWowPoolDma[9],  tapeFlutPoolDma[8],  tapeFlutPoolDma[9], &tapeChanPool[8]  },
  { tapeFirPool[10], nullptr,         tapeWowPoolDma[10], nullptr,            tapeFlutPoolDma[10], nullptr,            &tapeChanPool[10] },
  { tapeFirPool[11], nullptr,         tapeWowPoolRam1[0], nullptr,            tapeFlutPoolRam1[0], nullptr,            &tapeChanPool[11] },
  { tapeFirPool[12], nullptr,         tapeWowPoolRam1[1], nullptr,            tapeFlutPoolRam1[1], nullptr,            &tapeChanPool[12] },
  { tapeFirPool[13], nullptr,         tapeWowPoolRam1[2], nullptr,            tapeFlutPoolRam1[2], nullptr,            &tapeChanPool[13] }
};

static inline void runTapeDelayQ14(int16_t *bufL, int16_t *bufR, int bufLen, int16_t &writeIdx,
                                   float delaySamples, float &xL, float &xR, bool stereo) {
  int w = (int)writeIdx;
  bufL[w] = floatToQ14(softLimitQ14(xL));
  if (stereo) {
    bufR[w] = floatToQ14(softLimitQ14(xR));
  }
  int dInt = (int)delaySamples;
  if (dInt > bufLen - 2) dInt = bufLen - 2;
  float dFrac = delaySamples - (float)dInt;
  int r0 = w + dInt;
  if (r0 >= bufLen) r0 -= bufLen;
  int r1 = r0 + 1;
  if (r1 >= bufLen) r1 -= bufLen;
  float s0L = (float)bufL[r0] * (1.0f / 16384.0f);
  float s1L = (float)bufL[r1] * (1.0f / 16384.0f);
  xL = s0L + dFrac * (s1L - s0L);
  if (stereo) {
    float s0R = (float)bufR[r0] * (1.0f / 16384.0f);
    float s1R = (float)bufR[r1] * (1.0f / 16384.0f);
    xR = s0R + dFrac * (s1R - s0R);
  }
  if (--w < 0) w = bufLen - 1;
  writeIdx = (int16_t)w;
}

FLASHMEM static void clearTapeUnitBuffers(TapeUnit &u) {
  if (u.firL)  memset(u.firL,  0, TAPE_FIR_STRIDE * sizeof(int16_t));
  if (u.firR)  memset(u.firR,  0, TAPE_FIR_STRIDE * sizeof(int16_t));
  if (u.wowL)  memset(u.wowL,  0, TAPE_WOW_DELAY_LEN * sizeof(int16_t));
  if (u.wowR)  memset(u.wowR,  0, TAPE_WOW_DELAY_LEN * sizeof(int16_t));
  if (u.flutL) memset(u.flutL, 0, TAPE_FLUTTER_DELAY_LEN * sizeof(int16_t));
  if (u.flutR) memset(u.flutR, 0, TAPE_FLUTTER_DELAY_LEN * sizeof(int16_t));
}

FLASHMEM static void resetTapeChanSlice(TapeUnit &u, float baseAlpha) {
  int nCh = (u.firR != nullptr) ? 2 : 1;
  for (int ch = 0; ch < nCh; ch++) {
    u.chState[ch] = TapeChanState{};
    u.chState[ch].cachedAlpha = baseAlpha;
  }
}

FLASHMEM static void resetTapeUnit(TapeUnit &u) {
  uint32_t irq = saveIrq();
  u.firIdx = 0;
  u.wowIdx = 0;
  u.flutIdx = 0;
  u.wowPhase = 0.0f;
  u.flutPhase = 0.0f;
  u.flutRandPrev = 0.0f;
  u.flutRandNext = 0.0f;
  u.flutSmooth = 0.0f;
  u.wowCur = u.wowTarget;
  u.flutCur = u.flutTarget;
  u.modSubPhase = 0;
  resetTapeChanSlice(u, u.baseLpAlpha);
  restoreIrq(irq);

  clearTapeUnitBuffers(u);
}

PROGMEM static const char *const TAPE_OXIDE_BOX_LABELS[TAPE_OXIDE_COUNT] = {
  "TAPE", "WORN", "STUD"
};
PROGMEM static const char *const TAPE_OXIDE_COMPACT_LABELS[TAPE_OXIDE_COUNT] = {
  "TAP", "WRN", "STD"
};
PROGMEM static const char *const TAPE_OXIDE_TOAST_LABELS[TAPE_OXIDE_COUNT] = {
  "TAPE: CHROME (BALANCED)",
  "TAPE: WORN 4-TRK",
  "TAPE: STUDIO REEL"
};
static uint8_t curTapeOxideMode = TAPE_OXIDE_CHROME;

FLASHMEM TapeOxideMode getTapeOxideMode() {
  return (TapeOxideMode)curTapeOxideMode;
}

FLASHMEM const char *tapeBoxLabel(bool compact) {
  uint8_t idx = (curTapeOxideMode < TAPE_OXIDE_COUNT) ? curTapeOxideMode : 0u;
  return compact ? TAPE_OXIDE_COMPACT_LABELS[idx] : TAPE_OXIDE_BOX_LABELS[idx];
}

FLASHMEM const char *tapeOxideToastLabel() {
  uint8_t idx = (curTapeOxideMode < TAPE_OXIDE_COUNT) ? curTapeOxideMode : 0u;
  return TAPE_OXIDE_TOAST_LABELS[idx];
}

FLASHMEM static void configureTapeUnit(TapeUnit &u, uint8_t pct) {
  pct = (uint8_t)constrain((int)pct, 0, 100);
  if (pct == 0) {
    bool wasEnabled = u.enabled;
    uint32_t irq = saveIrq();
    u.curPct = 0;
    u.enabled = false;
    u.irMix = 0.0f;
    u.satMix = 0.0f;
    u.headBumpGain = 0.0f;
    u.wowTarget = 0.0f;
    u.flutTarget = 0.0f;
    u.wowCur = 0.0f;
    u.flutCur = 0.0f;
    u.noisePole = 0.998f;
    u.noiseModDepth = 0.0f;
    u.dropoutDepth = 0.0f;
    u.baseLpAlpha = 0.85f;
    u.satDrive = 1.0f;
    u.invSatNorm = 1.0f;
    u.satAsym = 0.0f;
    u.modSubPhase = 0;
    resetTapeChanSlice(u, 0.85f);
    restoreIrq(irq);
    if (wasEnabled) {
      clearTapeUnitBuffers(u);
    }
    return;
  }

  float t = (float)pct * 0.01f;
  float satMix = min(1.0f, 1.8f * t);
  float irMix = 0.65f * sqrtf(t);
  float bumpGain = 0.40f * t;

  float curve = 0.0f;
  if (t > 0.05f) {
    float s = (t - 0.05f) * 1.05263158f;
    curve = s * (0.42f + 0.58f * s);
  }
  float wowTgt = 85.0f * curve;
  float flutTgt = 36.0f * curve;
  float nPole = 0.998f + 0.0015f * t;
  float nMod = 0.012f * t;
  float dropDepth = 0.14f * t;
  float fcBase = 14000.0f - 8500.0f * sqrtf(t * sqrtf(t));
  float drive = 1.0f + 1.50f * t * (0.50f + 0.50f * t);
  float asym = 0.16f * t;

  if (curTapeOxideMode == TAPE_OXIDE_WORN) {
    // Worn 4-Track cassette: stronger head color, faster wow/flutter onset, deeper dropouts, darker 3.8 kHz ceiling
    irMix = min(0.90f, 0.85f * sqrtf(t));
    bumpGain = 0.52f * t;
    float wornCurve = (curve > 0.0f) ? sqrtf(curve) : 0.0f;
    wowTgt = min(85.0f, 85.0f * wornCurve);
    flutTgt = min(36.0f, 36.0f * wornCurve);
    nMod = 0.022f * t;
    dropDepth = 0.28f * t;
    fcBase = 10500.0f - 6700.0f * sqrtf(t * sqrtf(t));
    drive = 1.0f + 2.15f * t * (0.55f + 0.45f * t);
    asym = 0.24f * t;
  } else if (curTapeOxideMode == TAPE_OXIDE_STUDIO) {
    // Clean 15-ips Studio Reel: open 18..12 kHz bandwidth, tight transport, gentle warm saturation
    irMix = 0.35f * sqrtf(t);
    bumpGain = 0.24f * t;
    wowTgt = 22.0f * curve;
    flutTgt = 9.0f * curve;
    nMod = 0.004f * t;
    dropDepth = 0.03f * t;
    fcBase = 18000.0f - 6000.0f * t * t;
    drive = 1.0f + 0.95f * t * (0.50f + 0.50f * t);
    asym = 0.09f * t;
  }

  float baseAlpha = 1.0f - expf(-6.28318531f * fcBase / (float)SAMPLE_RATE_HZ);
  float refOut = softTanhRational(drive * 0.55f) / 0.55f;
  float invNorm = (refOut > 0.01f) ? (1.0f / refOut) : 1.0f;

  uint32_t irq = saveIrq();
  u.curPct = pct;
  u.irMix = irMix;
  u.satMix = satMix;
  u.headBumpGain = bumpGain;
  u.wowTarget = wowTgt;
  u.flutTarget = flutTgt;
  u.noisePole = nPole;
  u.noiseModDepth = nMod;
  u.dropoutDepth = dropDepth;
  u.baseLpAlpha = baseAlpha;
  u.satDrive = drive;
  u.invSatNorm = invNorm;
  u.satAsym = asym;
  if (!u.enabled) {
    int nCh = (u.firR != nullptr) ? 2 : 1;
    for (int ch = 0; ch < nCh; ch++) {
      u.chState[ch].cachedAlpha = baseAlpha;
      u.chState[ch].cachedDrop = 1.0f;
      u.chState[ch].smoothDrop = 1.0f;
    }
  }
  u.enabled = true;
  restoreIrq(irq);
}

__attribute__((noinline)) static void processTapeBlock(TapeUnit &u, float *bufL, float *bufR, int n, bool stereo) {
  if (n <= 0) return;
  const bool st = stereo && (u.firR != nullptr);
  int16_t *__restrict__ firL = u.firL;
  int16_t *__restrict__ firR = u.firR;
  int16_t *__restrict__ wowL = u.wowL;
  int16_t *__restrict__ wowR = u.wowR;
  int16_t *__restrict__ flutL = u.flutL;
  int16_t *__restrict__ flutR = u.flutR;

  int fIdx = (int)u.firIdx;
  int16_t wowIdx = u.wowIdx;
  int16_t flutIdx = u.flutIdx;
  uint8_t modSubPhase = u.modSubPhase;
  float wowPhase = u.wowPhase;
  float flutPhase = u.flutPhase;
  float flutRandPrev = u.flutRandPrev;
  float flutRandNext = u.flutRandNext;
  float flutSmooth = u.flutSmooth;
  float wowCur = u.wowCur;
  float flutCur = u.flutCur;

  const float ir = u.irMix;
  const float dryIr = 1.0f - ir;
  const float bumpG = u.headBumpGain;
  const float wowTarget = u.wowTarget;
  const float flutTarget = u.flutTarget;
  const float drive = u.satDrive;
  const float invNorm = u.invSatNorm;
  const float asym = u.satAsym;
  const float sMix = u.satMix;
  const float drySat = 1.0f - sMix;
  const float nPole = u.noisePole;
  const float nMod = u.noiseModDepth;
  const float baseAlpha = u.baseLpAlpha;
  const float dropDepth = u.dropoutDepth;

  TapeChanState *__restrict__ cs = u.chState;
  const int nCh = st ? 2 : 1;

  constexpr float WOW_INC = 1.6f / (float)SAMPLE_RATE_HZ;
  constexpr float FLUT_INC = 11.5f / (float)SAMPLE_RATE_HZ;
  float wowLfo0 = (n > 1) ? (0.5f * fastSin01(wowPhase) + 0.5f) : 0.0f;

  for (int base = 0; base < n; base += 8) {
    const int chunk = min(8, n - base);
    float nextWowPhase = wowPhase + WOW_INC * (float)chunk;
    if (nextWowPhase >= 1.0f) nextWowPhase -= 1.0f;
    const float wowLfo1 = 0.5f * fastSin01(nextWowPhase) + 0.5f;
    float wowLfoStep;
    if (chunk == 1) {
      wowLfo0 = 0.0f;
      wowLfoStep = wowLfo1;
    } else {
      const float invChunk = (chunk == 8) ? 0.125f : (1.0f / (float)chunk);
      wowLfoStep = (wowLfo1 - wowLfo0) * invChunk;
    }

    for (int k = 0; k < chunk; k++) {
      const int i = base + k;
      float xL = bufL[i];
      float xR = st ? bufR[i] : xL;

      if (--fIdx < 0) fIdx = TAPE_FIR_TAPS - 1;
      const int16_t qL = floatToQ14(softLimitQ14(xL));
      firL[fIdx] = qL;
      firL[fIdx + TAPE_FIR_TAPS] = qL;

      if (st) {
        const int16_t qR = floatToQ14(softLimitQ14(xR));
        firR[fIdx] = qR;
        firR[fIdx + TAPE_FIR_TAPS] = qR;
        float accL, accR;
        evalTapeFirStereoQ14(firL + fIdx, firR + fIdx, accL, accR);
        xL = (ir * accL + dryIr * (float)firL[fIdx + 9]) * (1.0f / 16384.0f);
        xR = (ir * accR + dryIr * (float)firR[fIdx + 9]) * (1.0f / 16384.0f);
      } else {
        const float accL = evalTapeFirMonoQ14(firL + fIdx);
        xL = (ir * accL + dryIr * (float)firL[fIdx + 9]) * (1.0f / 16384.0f);
      }

      cs[0].subHpState += 0.00427f * (xL - cs[0].subHpState);
      const float cleanL = xL - cs[0].subHpState;
      cs[0].bumpLpState += 0.01344f * (cleanL - cs[0].bumpLpState);
      xL = cleanL + bumpG * cs[0].bumpLpState;

      if (st) {
        cs[1].subHpState += 0.00427f * (xR - cs[1].subHpState);
        const float cleanR = xR - cs[1].subHpState;
        cs[1].bumpLpState += 0.01344f * (cleanR - cs[1].bumpLpState);
        xR = cleanR + bumpG * cs[1].bumpLpState;
      }

      wowCur += (wowTarget - wowCur) * 0.0005f;
      flutCur += (flutTarget - flutCur) * 0.0005f;
      wowLfo0 += wowLfoStep;
      const float wowDelay = 1.0f + wowCur * wowLfo0;
      runTapeDelayQ14(wowL, wowR, TAPE_WOW_DELAY_LEN, wowIdx, wowDelay, xL, xR, st);

      flutPhase += FLUT_INC;
      if (flutPhase >= 1.0f) {
        flutPhase -= 1.0f;
        flutRandPrev = flutRandNext;
        flutRandNext = nextFxRandMinus1To1();
      }
      const float rawFlut = flutRandPrev + flutPhase * (flutRandNext - flutRandPrev);
      flutSmooth += 0.08f * (rawFlut - flutSmooth);
      const float flutDelay = 1.0f + flutCur * (0.5f * flutSmooth + 0.5f);
      runTapeDelayQ14(flutL, flutR, TAPE_FLUTTER_DELAY_LEN, flutIdx, flutDelay, xL, xR, st);

      const float shapedL = warmAsymSaturate(xL, drive, invNorm, asym);
      xL = drySat * xL + sMix * shapedL;
      if (st) {
        const float shapedR = warmAsymSaturate(xR, drive, invNorm, asym);
        xR = drySat * xR + sMix * shapedR;
      }

      if ((modSubPhase++ & 7u) == 0u) {
        constexpr float LWR_A0 = 0.0001117914f;
        constexpr float LWR_A1 = 0.0002235828f;
        constexpr float LWR_A2 = 0.0001117914f;
        constexpr float LWR_B1 = -1.9788855f;
        constexpr float LWR_B2 = 0.9793327f;

        for (int ch = 0; ch < nCh; ch++) {
          TapeChanState &c = cs[ch];
          float rw = constrain(nextFxRandMinus1To1() + c.rwState, -4.0f, 4.0f);
          c.rwState = rw * nPole;
          float nz = LWR_A0 * rw + LWR_A1 * c.noiseX1 + LWR_A2 * c.noiseX2
                   - LWR_B1 * c.noiseY1 - LWR_B2 * c.noiseY2;
          nz = constrain(nz, -4.0f, 4.0f);
          c.noiseX2 = c.noiseX1;
          c.noiseX1 = rw;
          c.noiseY2 = c.noiseY1;
          c.noiseY1 = nz;
          float modVal = nMod * nz;
          float m2 = modVal * modVal;
          float modSq = m2 * (1.0f - m2);
          c.cachedAlpha = constrain(baseAlpha * (1.0f - 0.35f * modSq), 0.25f, 0.90f);
          c.cachedDrop = 1.0f - dropDepth * modSq;
        }
      }

      cs[0].smoothDrop += 0.05f * (cs[0].cachedDrop - cs[0].smoothDrop);
      cs[0].lpf1State += cs[0].cachedAlpha * (xL - cs[0].lpf1State);
      cs[0].lpf2State += cs[0].cachedAlpha * (cs[0].lpf1State - cs[0].lpf2State);
      xL = cs[0].lpf2State * cs[0].smoothDrop;

      if (st) {
        cs[1].smoothDrop += 0.05f * (cs[1].cachedDrop - cs[1].smoothDrop);
        cs[1].lpf1State += cs[1].cachedAlpha * (xR - cs[1].lpf1State);
        cs[1].lpf2State += cs[1].cachedAlpha * (cs[1].lpf1State - cs[1].lpf2State);
        xR = cs[1].lpf2State * cs[1].smoothDrop;
      } else {
        xR = xL;
      }

      bufL[i] = xL;
      if (stereo) bufR[i] = xR;
    }
    wowLfo0 = wowLfo1;
    wowPhase = nextWowPhase;
  }

  u.firIdx = (int16_t)fIdx;
  u.wowIdx = wowIdx;
  u.flutIdx = flutIdx;
  u.modSubPhase = modSubPhase;
  u.wowPhase = wowPhase;
  u.flutPhase = flutPhase;
  u.flutRandPrev = flutRandPrev;
  u.flutRandNext = flutRandNext;
  u.flutSmooth = flutSmooth;
  u.wowCur = wowCur;
  u.flutCur = flutCur;
}

static inline void processTapeUnit(TapeUnit &u, float &xL, float &xR, bool stereo) {
  processTapeBlock(u, &xL, &xR, 1, stereo);
}

static bool isTapeEnabled() {
  return masterTape.enabled;
}

FLASHMEM static void resetTapeState() {
  resetTapeUnit(masterTape);
}

FLASHMEM void setMasterTape(uint8_t pct) {
  configureTapeUnit(masterTape, pct);
}

__attribute__((noinline)) static void processTapeSample(float &xL, float &xR) {
  processTapeUnit(masterTape, xL, xR, true);
}

// ============================================================================
// 5. Comp ("COMP") — Warm Analog Bus / Opto Glue Compressor with Dynamic HF Silk
// ============================================================================

struct CompChanState {
  float env = 0.0f;
  float scHp = 0.0f;
  float silkLp = 0.0f;
  float bodyLp = 0.0f;
  float outLp1 = 0.0f;
  float outLp2 = 0.0f;
};

static CompChanState compChanPool[TOTAL_TAPE_CHANNELS];

struct CompUnit {
  CompChanState *chState = nullptr;
  uint8_t numCh = 2;
  uint8_t subPhase = 0;
  volatile bool enabled = false;
  float gainSmooth = 1.0f;
  float targetGainLin = 1.0f;
  float silkTrim = 0.20f;
  volatile float mix = 0.0f;
  volatile float amount = 0.0f;
  volatile float alphaAtk = 0.999f;
  volatile float alphaRel = 0.9998f;
  volatile float baseSlope = 0.5f;
  volatile float bodyLiftMaxDb = 0.0f;
  volatile float makeupGain = 1.0f;
  volatile float satDrive = 1.0f;
  volatile float satInvNorm = 1.0f;
  volatile float satAsym = 0.0f;
  volatile float outLpAlpha = 0.82f;
};

static CompUnit masterComp = { &compChanPool[0], 2 };
static CompUnit trackComp[NUM_AUDIO_TRACKS] = {
  { &compChanPool[2],  2 },
  { &compChanPool[4],  2 },
  { &compChanPool[6],  2 },
  { &compChanPool[8],  2 },
  { &compChanPool[10], 1 },
  { &compChanPool[11], 1 },
  { &compChanPool[12], 1 },
  { &compChanPool[13], 1 }
};

FLASHMEM static void resetCompUnit(CompUnit &u) {
  uint32_t irq = saveIrq();
  for (int ch = 0; ch < (int)u.numCh; ch++) {
    u.chState[ch] = CompChanState{};
  }
  u.gainSmooth = 1.0f;
  u.targetGainLin = 1.0f;
  u.silkTrim = 0.20f;
  u.subPhase = 0;
  restoreIrq(irq);
}

FLASHMEM static void configureCompUnit(CompUnit &u, uint8_t pct) {
  pct = (uint8_t)constrain((int)pct, 0, 100);
  if (pct == 0) {
    uint32_t irq = saveIrq();
    u.enabled = false;
    u.mix = 0.0f;
    u.amount = 0.0f;
    restoreIrq(irq);
    resetCompUnit(u);
    return;
  }

  float c = (float)pct * 0.01f;
  float mix = (c < 0.4f) ? (2.5f * c) : 1.0f;
  float ratio = 1.8f + 3.7f * c; // 1.8:1 gentle glue up to 5.5:1 warm opto bus compression

  // True 1/e musical time constants: 35 ms -> 15 ms attack, 240 ms -> 140 ms release
  float atkMs = 35.0f - 20.0f * c;
  float relMs = 240.0f - 100.0f * c;
  float aAtk = expf(-1.0f / (atkMs * 0.001f * (float)SAMPLE_RATE_HZ));
  float aRel = expf(-1.0f / (relMs * 0.001f * (float)SAMPLE_RATE_HZ));

  float slope = 1.0f - (1.0f / ratio);
  float bodyLiftDb = 0.8f * c; // Subtle bounded body lift in [-48 dB, -14 dB] without volume inflation
  float makeup = 1.0f;

  // Warm, thick vintage tube/transformer saturation that scales progressively with COMP %
  float drive = 1.0f + 3.20f * c * (0.40f + 0.60f * c);
  float asym = 0.28f * c;
  float stage2Drive = 1.0f + 0.15f * c;
  float ref1 = softTanhRational(drive * 0.34f);
  float ref2 = softTanhRational(ref1 * stage2Drive);
  float invNorm = (ref2 > 0.01f) ? (0.34f / ref2) : 1.0f;
  float outLpAlpha = 0.80f - 0.33f * c;

  uint32_t irq = saveIrq();
  u.mix = mix;
  u.amount = c;
  u.alphaAtk = aAtk;
  u.alphaRel = aRel;
  u.baseSlope = slope;
  u.bodyLiftMaxDb = bodyLiftDb;
  u.makeupGain = makeup;
  u.satDrive = drive;
  u.satInvNorm = invNorm;
  u.satAsym = asym;
  u.outLpAlpha = outLpAlpha;
  u.enabled = true;
  restoreIrq(irq);
}

__attribute__((noinline)) static void processCompBlock(CompUnit &u, float *bufL, float *bufR, int n, bool stereo) {
  if (n <= 0) return;
  const bool st = stereo && (u.numCh > 1);
  const float aAtk = u.alphaAtk;
  const float aRel = u.alphaRel;
  const float cAmt = u.amount;
  const float slope = u.baseSlope;
  const float bodyLiftMaxDb = u.bodyLiftMaxDb;
  const float makeupGain = u.makeupGain;
  const float dryBody = 1.0f - 0.18f * cAmt;
  const float bodyWeight = 0.50f * cAmt;
  const float drive = u.satDrive;
  const float invNorm = u.satInvNorm;
  const float asym = u.satAsym;
  const float stage2Drive = 1.0f + 0.15f * cAmt;
  const float outAlpha = u.outLpAlpha;
  const float cMix = u.mix;
  const float dryMix = 1.0f - cMix;

  CompChanState c0 = u.chState[0];
  CompChanState c1 = st ? u.chState[1] : CompChanState{};
  float gainSmooth = u.gainSmooth;
  float targetGainLin = u.targetGainLin;
  float silkTrim = u.silkTrim;
  uint8_t subPhase = u.subPhase;

  for (int i = 0; i < n; i++) {
    const float x0 = bufL[i];
    c0.scHp += 0.01274f * (x0 - c0.scHp);
    const float scHp0 = x0 - c0.scHp;
    c0.silkLp += 0.52f * (x0 - c0.silkLp);
    const float hf0 = x0 - c0.silkLp;
    const float det0 = scHp0 + 0.45f * hf0;
    const float x2_0 = det0 * det0;
    const float a0 = (x2_0 > c0.env) ? aAtk : aRel;
    c0.env = constrain(x2_0 + a0 * (c0.env - x2_0), 0.0f, 2.0f);

    float x1 = x0;
    float hf1 = 0.0f;
    if (st) {
      x1 = bufR[i];
      c1.scHp += 0.01274f * (x1 - c1.scHp);
      const float scHp1 = x1 - c1.scHp;
      c1.silkLp += 0.52f * (x1 - c1.silkLp);
      hf1 = x1 - c1.silkLp;
      const float det1 = scHp1 + 0.45f * hf1;
      const float x2_1 = det1 * det1;
      const float a1 = (x2_1 > c1.env) ? aAtk : aRel;
      c1.env = constrain(x2_1 + a1 * (c1.env - x2_1), 0.0f, 2.0f);
    }

    if ((subPhase++ & 3u) == 0u) {
      const float msAvg = st ? (0.5f * (c0.env + c1.env)) : c0.env;
      const float levelDb = (msAvg > 1e-10f) ? max(-96.0f, 3.01029995f * fastLog2f(msAvg)) : -96.0f;

      const float overDb = levelDb - (-18.0f);
      float downGainDb = 0.0f;
      if (overDb > -6.0f) {
        if (overDb < 6.0f) {
          const float k = overDb + 6.0f;
          downGainDb = -slope * (k * k) * (1.0f / 24.0f);
        } else {
          downGainDb = -slope * overDb;
        }
      }

      float bodyLiftDb = 0.0f;
      if (levelDb > -48.0f && levelDb < -14.0f) {
        const float norm = (levelDb + 31.0f) * (1.0f / 17.0f);
        const float win = 1.0f - norm * norm;
        if (win > 0.0f) {
          bodyLiftDb = bodyLiftMaxDb * (win * win);
        }
      }

      const float totalGainDb = downGainDb + bodyLiftDb;
      targetGainLin = fastExp2f(totalGainDb * 0.16609640f) * makeupGain;
      const float grDb = -downGainDb;
      silkTrim = min(0.62f, (0.20f + 0.32f * cAmt) + 0.022f * grDb);
    }

    gainSmooth += 0.008f * (targetGainLin - gainSmooth);

    const float comp0 = (x0 - silkTrim * hf0) * gainSmooth;
    c0.bodyLp += 0.0253f * (comp0 - c0.bodyLp);
    const float preSat0 = dryBody * comp0 + bodyWeight * c0.bodyLp;
    const float sat1_0 = warmAsymSaturate(preSat0, drive, 1.0f, asym);
    const float sat2_0 = softTanhRational(sat1_0 * stage2Drive) * invNorm;
    c0.outLp1 += outAlpha * (sat2_0 - c0.outLp1);
    c0.outLp2 += outAlpha * (c0.outLp1 - c0.outLp2);
    const float out0 = dryMix * x0 + cMix * c0.outLp2;
    bufL[i] = out0;

    if (st) {
      const float comp1 = (x1 - silkTrim * hf1) * gainSmooth;
      c1.bodyLp += 0.0253f * (comp1 - c1.bodyLp);
      const float preSat1 = dryBody * comp1 + bodyWeight * c1.bodyLp;
      const float sat1_1 = warmAsymSaturate(preSat1, drive, 1.0f, asym);
      const float sat2_1 = softTanhRational(sat1_1 * stage2Drive) * invNorm;
      c1.outLp1 += outAlpha * (sat2_1 - c1.outLp1);
      c1.outLp2 += outAlpha * (c1.outLp1 - c1.outLp2);
      bufR[i] = dryMix * x1 + cMix * c1.outLp2;
    } else if (stereo) {
      bufR[i] = out0;
    }
  }

  u.chState[0] = c0;
  if (st) u.chState[1] = c1;
  u.gainSmooth = gainSmooth;
  u.targetGainLin = targetGainLin;
  u.silkTrim = silkTrim;
  u.subPhase = subPhase;
}

static inline void processCompUnit(CompUnit &u, float &xL, float &xR, bool stereo) {
  processCompBlock(u, &xL, &xR, 1, stereo);
}

static bool isCompEnabled() {
  return masterComp.enabled;
}

FLASHMEM static void resetCompState() {
  resetCompUnit(masterComp);
}

FLASHMEM void setMasterComp(uint8_t pct) {
  configureCompUnit(masterComp, pct);
}

__attribute__((noinline)) static void processCompSample(float &xL, float &xR) {
  processCompUnit(masterComp, xL, xR, true);
}

// ============================================================================
// 6. Post-Comp 3-Band Parametric Master EQ (Cytomic TPT SVF: Low Shelf + Bell + High Shelf)
// ============================================================================

struct MasterEqBandState {
  float tgtG    = 0.0f;
  float tgtK    = 1.41421356f;
  float tgtM0   = 1.0f;
  float tgtM1   = 0.0f;
  float tgtM2   = 0.0f;
  bool  tgtFlat = true;

  float curG   = 0.0f;
  float curK   = 1.41421356f;
  float curM0  = 1.0f;
  float curM1  = 0.0f;
  float curM2  = 0.0f;
  float a1     = 1.0f;
  float a2     = 0.0f;
  float a3     = 0.0f;
  bool  bandOn = false;

  float s1[2]  = {0.0f, 0.0f};
  float s2[2]  = {0.0f, 0.0f};
};

struct MasterEqUnit {
  MasterEqParams cfg{};
  MasterEqBandState band[3]{};
  uint8_t subPhase = 0;
  bool smoothing = false;
  bool active = false;
};

static MasterEqUnit masterEq;

PROGMEM static const char *const MASTER_EQ_LABELS[MASTER_EQ_COUNT] = {
  "LOW", "L.FR", "MID", "M.FR", "HIGH", "H.FR"
};

FLASHMEM const char *masterEqLabel(int col) {
  int idx = constrain(col, 0, MASTER_EQ_COUNT - 1);
  return MASTER_EQ_LABELS[idx];
}

FLASHMEM uint16_t masterEqColFreqHz(int col, uint8_t idx) {
  if (col == MASTER_EQ_LFRQ) {
    uint8_t c = (uint8_t)constrain((int)idx, 0, (int)MASTER_EQ_LOW_FREQ_MAX_IDX);
    return (uint16_t)(20u + (uint16_t)c);
  }
  if (col == MASTER_EQ_MFRQ) {
    uint8_t c = (uint8_t)constrain((int)idx, 0, (int)MASTER_EQ_MID_FREQ_MAX_IDX);
    if (c <= 75u) {
      return (uint16_t)(250u + (uint16_t)c * 10u);
    }
    return (uint16_t)(1000u + (uint16_t)(c - 75u) * 50u);
  }
  uint8_t c = (uint8_t)constrain((int)idx, 0, (int)MASTER_EQ_HIGH_FREQ_MAX_IDX);
  if (c <= 120u) {
    return (uint16_t)(4000u + (uint16_t)c * 50u);
  }
  return (uint16_t)(10000u + (uint16_t)(c - 120u) * 100u);
}

FLASHMEM const MasterEqParams &masterEqParams() {
  return masterEq.cfg;
}

FLASHMEM bool isMasterEqColActive(int col) {
  const MasterEqParams &p = masterEq.cfg;
  switch (col) {
    case MASTER_EQ_LOW:
    case MASTER_EQ_LFRQ:
      return p.lowHalfDb != 0;
    case MASTER_EQ_MID:
    case MASTER_EQ_MFRQ:
      return p.midHalfDb != 0;
    case MASTER_EQ_HIGH:
    case MASTER_EQ_HFRQ:
      return p.highHalfDb != 0;
    default:
      return false;
  }
}

FLASHMEM void formatMasterEqValue(int col, char *out, size_t outSz) {
  if (!out || outSz == 0) return;
  const MasterEqParams &p = masterEq.cfg;
  if (col == MASTER_EQ_LOW || col == MASTER_EQ_MID || col == MASTER_EQ_HIGH) {
    int hdb = (col == MASTER_EQ_LOW) ? (int)p.lowHalfDb
            : (col == MASTER_EQ_MID) ? (int)p.midHalfDb
                                     : (int)p.highHalfDb;
    if (hdb == 0) {
      snprintf(out, outSz, "0.0");
    } else {
      int absH = abs(hdb);
      snprintf(out, outSz, "%s%d.%d", (hdb > 0) ? "+" : "-", absH / 2, (absH & 1) * 5);
    }
    return;
  }
  uint8_t idx = (col == MASTER_EQ_LFRQ) ? p.lowFreqIdx
              : (col == MASTER_EQ_MFRQ) ? p.midFreqIdx
                                        : p.highFreqIdx;
  uint16_t hz = masterEqColFreqHz(col, idx);
  if (hz < 1000u) {
    snprintf(out, outSz, "%u", (unsigned)hz);
  } else if (hz >= 10000u) {
    snprintf(out, outSz, "%u.%uk", (unsigned)(hz / 1000u), (unsigned)((hz % 1000u) / 100u));
  } else {
    snprintf(out, outSz, "%u.%02uk", (unsigned)(hz / 1000u), (unsigned)((hz % 1000u) / 10u));
  }
}

FLASHMEM static MasterEqParams sanitizeMasterEqParams(const MasterEqParams &in) {
  MasterEqParams out;
  out.lowHalfDb   = (int8_t)constrain((int)in.lowHalfDb, (int)MASTER_EQ_MIN_HALF_DB, (int)MASTER_EQ_MAX_HALF_DB);
  out.lowFreqIdx  = (uint8_t)constrain((int)in.lowFreqIdx, 0, (int)MASTER_EQ_LOW_FREQ_MAX_IDX);
  out.midHalfDb   = (int8_t)constrain((int)in.midHalfDb, (int)MASTER_EQ_MIN_HALF_DB, (int)MASTER_EQ_MAX_HALF_DB);
  out.midFreqIdx  = (uint8_t)constrain((int)in.midFreqIdx, 0, (int)MASTER_EQ_MID_FREQ_MAX_IDX);
  out.highHalfDb  = (int8_t)constrain((int)in.highHalfDb, (int)MASTER_EQ_MIN_HALF_DB, (int)MASTER_EQ_MAX_HALF_DB);
  out.highFreqIdx = (uint8_t)constrain((int)in.highFreqIdx, 0, (int)MASTER_EQ_HIGH_FREQ_MAX_IDX);
  return out;
}

// [5/4] Pade approximant to tan(w) across all w in [0, pi/2) using tan(pi/2 - u) = 1 / tan(u)
// above pi/4 (24-bit float accuracy up to Nyquist; avoids pulling ~3.3 KB of newlib tanf into RAM1 ITCM).
FLASHMEM static float eqPrewarpTan(float w) {
  constexpr float kHalfPi    = 1.57079632679f;
  constexpr float kQuarterPi = 0.78539816339f;
  if (w <= 0.0f) return 0.0f;
  if (w > kHalfPi - 1e-4f) w = kHalfPi - 1e-4f;
  const bool invert = (w > kQuarterPi);
  const float u  = invert ? (kHalfPi - w) : w;
  const float u2 = u * u;
  const float u4 = u2 * u2;
  const float t  = (u * (945.0f - 105.0f * u2 + u4)) / (945.0f - 420.0f * u2 + 15.0f * u4);
  return invert ? (1.0f / t) : t;
}

FLASHMEM static void computeMasterEqBandTarget(int bIdx, const MasterEqParams &p,
                                               float &outG, float &outK,
                                               float &outM0, float &outM1, float &outM2,
                                               bool &outFlat) {
  constexpr float PI_OVER_FS = 3.14159265359f / (float)SAMPLE_RATE_HZ;
  constexpr float INV_Q_SHELF = 1.41421356237f; // 1 / Q for Butterworth S=1 (Q = 0.7071)
  constexpr float INV_Q_BELL  = 1.41421356237f; // Q = 0.7071 musical mastering bell

  if (bIdx == 0) {
    const float hz = (float)masterEqColFreqHz(MASTER_EQ_LFRQ, p.lowFreqIdx);
    if (p.lowHalfDb == 0 || hz <= 0.0f) {
      outG = (hz > 0.0f) ? eqPrewarpTan(PI_OVER_FS * hz) : 0.0f;
      outK = INV_Q_SHELF;
      outM0 = 1.0f;
      outM1 = 0.0f;
      outM2 = 0.0f;
      outFlat = true;
      return;
    }
    const float db = 0.5f * (float)p.lowHalfDb;
    const float A = expf(db * 0.0575646273f);
    outG = eqPrewarpTan(PI_OVER_FS * hz) / sqrtf(A);
    outK = INV_Q_SHELF;
    outM0 = 1.0f;
    outM1 = outK * (A - 1.0f);
    outM2 = A * A - 1.0f;
    outFlat = false;
    return;
  }

  if (bIdx == 1) {
    const float hz = (float)masterEqColFreqHz(MASTER_EQ_MFRQ, p.midFreqIdx);
    const float g = eqPrewarpTan(PI_OVER_FS * hz);
    if (p.midHalfDb == 0) {
      outG = g;
      outK = INV_Q_BELL;
      outM0 = 1.0f;
      outM1 = 0.0f;
      outM2 = 0.0f;
      outFlat = true;
      return;
    }
    const float db = 0.5f * (float)p.midHalfDb;
    const float A = expf(db * 0.0575646273f);
    outG = g;
    outK = INV_Q_BELL / A;
    outM0 = 1.0f;
    outM1 = outK * (A * A - 1.0f);
    outM2 = 0.0f;
    outFlat = false;
    return;
  }

  const float hz = (float)masterEqColFreqHz(MASTER_EQ_HFRQ, p.highFreqIdx);
  if (p.highHalfDb == 0) {
    outG = eqPrewarpTan(PI_OVER_FS * hz);
    outK = INV_Q_SHELF;
    outM0 = 1.0f;
    outM1 = 0.0f;
    outM2 = 0.0f;
    outFlat = true;
    return;
  }
  const float db = 0.5f * (float)p.highHalfDb;
  const float A = expf(db * 0.0575646273f);
  const float A2 = A * A;
  outG = eqPrewarpTan(PI_OVER_FS * hz) * sqrtf(A);
  outK = INV_Q_SHELF;
  outM0 = A2;
  outM1 = outK * (1.0f - A) * A;
  outM2 = 1.0f - A2;
  outFlat = false;
}

FLASHMEM static void snapMasterEqBandCoeffs(MasterEqBandState &b) {
  b.curG = b.tgtG;
  b.curK = b.tgtK;
  b.curM0 = b.tgtM0;
  b.curM1 = b.tgtM1;
  b.curM2 = b.tgtM2;
  b.a1 = 1.0f / (1.0f + b.curG * (b.curG + b.curK));
  b.a2 = b.curG * b.a1;
  b.a3 = b.curG * b.a2;
  b.bandOn = !b.tgtFlat;
  if (!b.bandOn) {
    b.s1[0] = b.s1[1] = 0.0f;
    b.s2[0] = b.s2[1] = 0.0f;
  }
}

FLASHMEM void setMasterEqParams(const MasterEqParams &eq, bool snap) {
  MasterEqParams clean = sanitizeMasterEqParams(eq);
  float g[3], k[3], m0[3], m1[3], m2[3];
  bool flat[3];
  for (int b = 0; b < 3; b++) {
    computeMasterEqBandTarget(b, clean, g[b], k[b], m0[b], m1[b], m2[b], flat[b]);
  }
  const bool anyNonFlat = (!flat[0] || !flat[1] || !flat[2]);

  uint32_t irq = saveIrq();
  masterEq.cfg = clean;
  const bool wasActive = masterEq.active;
  for (int b = 0; b < 3; b++) {
    MasterEqBandState &bs = masterEq.band[b];
    bs.tgtG    = g[b];
    bs.tgtK    = k[b];
    bs.tgtM0   = m0[b];
    bs.tgtM1   = m1[b];
    bs.tgtM2   = m2[b];
    bs.tgtFlat = flat[b];
    if (snap) {
      snapMasterEqBandCoeffs(bs);
      bs.s1[0] = bs.s1[1] = 0.0f;
      bs.s2[0] = bs.s2[1] = 0.0f;
    } else if (!wasActive) {
      // Wake smoothly from exact unity pass-through with pre-aligned cutoff g/k
      bs.curG  = g[b];
      bs.curK  = k[b];
      bs.curM0 = 1.0f;
      bs.curM1 = 0.0f;
      bs.curM2 = 0.0f;
      bs.a1 = 1.0f / (1.0f + bs.curG * (bs.curG + bs.curK));
      bs.a2 = bs.curG * bs.a1;
      bs.a3 = bs.curG * bs.a2;
      bs.s1[0] = bs.s1[1] = 0.0f;
      bs.s2[0] = bs.s2[1] = 0.0f;
      bs.bandOn = !flat[b];
    } else if (!flat[b] && !bs.bandOn) {
      bs.curG  = g[b];
      bs.curK  = k[b];
      bs.curM0 = 1.0f;
      bs.curM1 = 0.0f;
      bs.curM2 = 0.0f;
      bs.a1 = 1.0f / (1.0f + bs.curG * (bs.curG + bs.curK));
      bs.a2 = bs.curG * bs.a1;
      bs.a3 = bs.curG * bs.a2;
      bs.s1[0] = bs.s1[1] = 0.0f;
      bs.s2[0] = bs.s2[1] = 0.0f;
      bs.bandOn = true;
    }
  }
  if (snap) {
    masterEq.smoothing = false;
    masterEq.active = anyNonFlat;
  } else {
    masterEq.smoothing = (wasActive || anyNonFlat);
    masterEq.active = (wasActive || anyNonFlat);
  }
  restoreIrq(irq);
}

FLASHMEM void stepMasterEqCol(int col, int dx, int dy) {
  MasterEqParams p = masterEq.cfg;
  if (col == MASTER_EQ_LOW || col == MASTER_EQ_MID || col == MASTER_EQ_HIGH) {
    int step = (dx != 0) ? dx : (dy * 4);
    int8_t &tgt = (col == MASTER_EQ_LOW) ? p.lowHalfDb
                : (col == MASTER_EQ_MID) ? p.midHalfDb
                                         : p.highHalfDb;
    int next = constrain((int)tgt + step, (int)MASTER_EQ_MIN_HALF_DB, (int)MASTER_EQ_MAX_HALF_DB);
    if (next == (int)tgt) return;
    tgt = (int8_t)next;
  } else if (col == MASTER_EQ_LFRQ) {
    int step = (dx != 0) ? dx : (dy * 10);
    int next = constrain((int)p.lowFreqIdx + step, 0, (int)MASTER_EQ_LOW_FREQ_MAX_IDX);
    if (next == (int)p.lowFreqIdx) return;
    p.lowFreqIdx = (uint8_t)next;
  } else if (col == MASTER_EQ_MFRQ) {
    int step = (dx != 0) ? dx : (dy * 10);
    int next = constrain((int)p.midFreqIdx + step, 0, (int)MASTER_EQ_MID_FREQ_MAX_IDX);
    if (next == (int)p.midFreqIdx) return;
    p.midFreqIdx = (uint8_t)next;
  } else if (col == MASTER_EQ_HFRQ) {
    int step = (dx != 0) ? dx : (dy * 10);
    int next = constrain((int)p.highFreqIdx + step, 0, (int)MASTER_EQ_HIGH_FREQ_MAX_IDX);
    if (next == (int)p.highFreqIdx) return;
    p.highFreqIdx = (uint8_t)next;
  } else {
    return;
  }
  setMasterEqParams(p, false);
}

FLASHMEM void cycleMasterEqCol(int col) {
  MasterEqParams p = masterEq.cfg;
  if (col == MASTER_EQ_LOW || col == MASTER_EQ_MID || col == MASTER_EQ_HIGH) {
    int8_t &tgt = (col == MASTER_EQ_LOW) ? p.lowHalfDb
                : (col == MASTER_EQ_MID) ? p.midHalfDb
                                         : p.highHalfDb;
    int cur = (int)tgt;
    int next = 0;
    if (cur < 0) {
      next = (cur < -24) ? -24 : (cur < -12) ? -12 : (cur < -6) ? -6 : 0;
    } else {
      next = (cur < 6) ? 6 : (cur < 12) ? 12 : (cur < 24) ? 24 : (int)MASTER_EQ_MIN_HALF_DB;
    }
    tgt = (int8_t)next;
  } else if (col == MASTER_EQ_LFRQ) {
    uint8_t cur = p.lowFreqIdx;
    p.lowFreqIdx = (cur < 40u) ? 40u : (cur < 80u) ? 80u : (cur < 140u) ? 140u : (cur < 230u) ? 230u : 0u;
  } else if (col == MASTER_EQ_MFRQ) {
    uint8_t cur = p.midFreqIdx;
    p.midFreqIdx = (cur < 25u) ? 25u : (cur < 75u) ? 75u : (cur < 95u) ? 95u : (cur < 135u) ? 135u : 0u;
  } else if (col == MASTER_EQ_HFRQ) {
    uint8_t cur = p.highFreqIdx;
    p.highFreqIdx = (cur < 80u) ? 80u : (cur < 140u) ? 140u : (cur < 180u) ? 180u : (cur < 220u) ? 220u : 0u;
  } else {
    return;
  }
  setMasterEqParams(p, false);
}

FLASHMEM void resetMasterEqCol(int col) {
  MasterEqParams p = masterEq.cfg;
  switch (col) {
    case MASTER_EQ_LOW:  p.lowHalfDb   = 0; break;
    case MASTER_EQ_LFRQ: p.lowFreqIdx  = MASTER_EQ_LOW_FREQ_DEF_IDX; break;
    case MASTER_EQ_MID:  p.midHalfDb   = 0; break;
    case MASTER_EQ_MFRQ: p.midFreqIdx  = MASTER_EQ_MID_FREQ_DEF_IDX; break;
    case MASTER_EQ_HIGH: p.highHalfDb  = 0; break;
    case MASTER_EQ_HFRQ: p.highFreqIdx = MASTER_EQ_HIGH_FREQ_DEF_IDX; break;
    default: return;
  }
  setMasterEqParams(p, false);
}

FLASHMEM void bypassMasterEqGains() {
  MasterEqParams p = masterEq.cfg;
  p.lowHalfDb = 0;
  p.midHalfDb = 0;
  p.highHalfDb = 0;
  setMasterEqParams(p, false);
}

FLASHMEM static void resetMasterEqState() {
  uint32_t irq = saveIrq();
  bool anyOn = false;
  for (int b = 0; b < 3; b++) {
    MasterEqBandState &bs = masterEq.band[b];
    snapMasterEqBandCoeffs(bs);
    bs.s1[0] = bs.s1[1] = 0.0f;
    bs.s2[0] = bs.s2[1] = 0.0f;
    if (bs.bandOn) anyOn = true;
  }
  masterEq.subPhase = 0;
  masterEq.smoothing = false;
  masterEq.active = anyOn;
  restoreIrq(irq);
}

FLASHMEM __attribute__((noinline)) static void stepMasterEqSmoothingSlow() {
  constexpr float EQ_GLIDE = 0.14f; // ~1.2 ms time constant at 5.5 kHz sub-rate
  bool stillSmoothing = false;
  bool anyBandOn = false;

  for (int b = 0; b < 3; b++) {
    MasterEqBandState &bs = masterEq.band[b];
    if (!bs.bandOn && bs.tgtFlat) continue;

    float dg  = bs.tgtG  - bs.curG;
    float dk  = bs.tgtK  - bs.curK;
    float dm0 = bs.tgtM0 - bs.curM0;
    float dm1 = bs.tgtM1 - bs.curM1;
    float dm2 = bs.tgtM2 - bs.curM2;

    if (fabsf(dg) < 1e-5f && fabsf(dk) < 1e-5f &&
        fabsf(dm0) < 1e-4f && fabsf(dm1) < 1e-4f && fabsf(dm2) < 1e-4f) {
      snapMasterEqBandCoeffs(bs);
    } else {
      bs.curG  += dg  * EQ_GLIDE;
      bs.curK  += dk  * EQ_GLIDE;
      bs.curM0 += dm0 * EQ_GLIDE;
      bs.curM1 += dm1 * EQ_GLIDE;
      bs.curM2 += dm2 * EQ_GLIDE;
      bs.a1 = 1.0f / (1.0f + bs.curG * (bs.curG + bs.curK));
      bs.a2 = bs.curG * bs.a1;
      bs.a3 = bs.curG * bs.a2;
      bs.bandOn = true;
      stillSmoothing = true;
    }
    if (bs.bandOn) anyBandOn = true;
  }

  masterEq.smoothing = stillSmoothing;
  masterEq.active = anyBandOn;
}

__attribute__((noinline)) static void processMasterEqBlock(float *bufL, float *bufR, int n) {
  if (n <= 0) return;
  for (int i = 0; i < n; i++) {
    if (masterEq.smoothing && ((masterEq.subPhase++ & 7u) == 0u)) {
      stepMasterEqSmoothingSlow();
      if (!masterEq.active) return;
    }
    float xL = bufL[i];
    float xR = bufR[i];
#pragma GCC unroll 0
    for (int b = 0; b < 3; b++) {
      MasterEqBandState &bs = masterEq.band[b];
      if (!bs.bandOn) continue;
      const float a1 = bs.a1, a2 = bs.a2, a3 = bs.a3;
      const float m0 = bs.curM0, m1 = bs.curM1, m2 = bs.curM2;

      float s1L = bs.s1[0], s2L = bs.s2[0];
      float v3L = xL - s2L;
      float v1L = a1 * s1L + a2 * v3L;
      float v2L = s2L + a2 * s1L + a3 * v3L;
      bs.s1[0] = v1L + v1L - s1L;
      bs.s2[0] = v2L + v2L - s2L;
      xL = m0 * xL + m1 * v1L + m2 * v2L;

      float s1R = bs.s1[1], s2R = bs.s2[1];
      float v3R = xR - s2R;
      float v1R = a1 * s1R + a2 * v3R;
      float v2R = s2R + a2 * s1R + a3 * v3R;
      bs.s1[1] = v1R + v1R - s1R;
      bs.s2[1] = v2R + v2R - s2R;
      xR = m0 * xR + m1 * v1R + m2 * v2R;
    }
    bufL[i] = xL;
    bufR[i] = xR;
  }
}

__attribute__((noinline)) static void processMasterEqSample(float &xL, float &xR) {
  processMasterEqBlock(&xL, &xR, 1);
}

// ============================================================================
// Modular Master FX Registry & Dispatch (Chorus -> Delay -> Reverb -> Tape -> Comp)
// ============================================================================

PROGMEM static const MasterFxOps MASTER_FX_TABLE[MASTER_FX_COUNT] = {
  { MASTER_FX_CHOR, "CHOR", setMasterChorus,        resetChorusState, isChorusEnabled,        processMasterChorusSample },
  { MASTER_FX_DLAY, "DLAY", setMasterDelay,         resetDelayState,  isDelayEnabled,         processMasterDelaySample  },
  { MASTER_FX_DFB,  "D.FB", setMasterDelayFeedback, nullptr,          isDelayFeedbackActive,  nullptr                   },
  { MASTER_FX_RVRB, "RVRB", setMasterReverb,        resetReverbState, isReverbEnabled,        processMasterReverbSample },
  { MASTER_FX_TAPE, "TAPE", setMasterTape,          resetTapeState,   isTapeEnabled,          processTapeSample         },
  { MASTER_FX_COMP, "COMP", setMasterComp,          resetCompState,   isCompEnabled,          processCompSample         },
};

FLASHMEM const MasterFxOps &masterFxOpsFor(int slot) {
  int idx = constrain(slot, 0, MASTER_FX_COUNT - 1);
  return MASTER_FX_TABLE[idx];
}

FLASHMEM const char *masterFxLabel(int slot) {
  if (slot == MASTER_FX_DFB) {
    return delayFbBoxLabel(false);
  }
  if (slot == MASTER_FX_TAPE) {
    return tapeBoxLabel(false);
  }
  return masterFxOpsFor(slot).shortLabel;
}

FLASHMEM void setMasterFxSlot(int slot, uint8_t pct) {
  const MasterFxOps &ops = masterFxOpsFor(slot);
  if (ops.setAmount) {
    ops.setAmount(pct);
  }
}

FLASHMEM void resetMasterFxState() {
  uint32_t irq = saveIrq();
  dubDlyHoldPct = 0;
  dubDlyHoldFbPct = 0;
  dubDlyTailPct = 0;
  dubDlyTailFbPct = 0;
  dubDlyTailBlocks = 0;
  dubDlyTailExpired = false;
  dubVerbHoldPct = 0;
  dubVerbHoldMix = 0.0f;
  dubVerbTailPct = 0;
  dubVerbTailBlocks = 0;
  dubVerbTailExpired = false;
  masterChorAuxBoostL = masterChorAuxBoostR = 0.0f;
  masterDlyAuxBoostL = masterDlyAuxBoostR = 0.0f;
  masterVerbAuxBoostL = masterVerbAuxBoostR = 0.0f;
  restoreIrq(irq);
  if (instChorPct == 0 && trackChorPct == 0 && inChorPct == 0) resetChorusState();
  if (instDlyPct  == 0 && trackDlyPct  == 0 && inDlyPct  == 0) resetDelayState();
  if (instVerbPct == 0 && trackVerbPct == 0 && inVerbPct == 0) resetReverbState();
  resetTapeState();
  resetCompState();
  resetMasterEqState();
}

// ============================================================================
// Shared Drive Engine (Per-Instrument + Per-Audio-Track Stereo/Mono Channels)
// ============================================================================

struct DriveChanState {
  float hpState = 0.0f;
  float bodyLp = 0.0f;
  float postLp1 = 0.0f;
  float postLp2 = 0.0f;
};

struct DriveCoeffs {
  uint8_t cachedPct = 0;
  float bodyGain = 0.0f;
  float drive1 = 1.0f;
  float asym = 0.0f;
  float drive2 = 1.0f;
  float trim = 0.68f;
  float lpAlpha = 0.78f;
  float mix = 0.0f;
};

constexpr int INST_DRIVE_STATE_SLOTS = NUM_INSTRUMENTS * 2;
static DriveChanState instDriveCh[INST_DRIVE_STATE_SLOTS][2];
static DriveCoeffs instDriveCoeffs[NUM_INSTRUMENTS];
static uint16_t instDriveStereoDirtyMask = 0;

static constexpr int TRACK_DRIVE_CHANNELS = NUM_STEREO_AUDIO_TRACKS * 2 + NUM_MONO_AUDIO_TRACKS; // 12
static DriveChanState trackDrivePool[TRACK_DRIVE_CHANNELS];
static DriveCoeffs trackDriveCoeffs[NUM_AUDIO_TRACKS];

static inline int trackDriveBaseChan(int t) {
  return (t < NUM_STEREO_AUDIO_TRACKS) ? (t * 2) : (NUM_STEREO_AUDIO_TRACKS * 2 + (t - NUM_STEREO_AUDIO_TRACKS));
}

FLASHMEM __attribute__((noinline)) static void configureDriveCoeffs(DriveCoeffs &c, uint8_t drivePct) {
  uint8_t clamped = (uint8_t)constrain((int)drivePct, 0, 100);
  DriveCoeffs next;
  next.cachedPct = clamped;
  if (clamped == 0) {
    next.bodyGain = 0.0f;
    next.drive1 = 1.0f;
    next.asym = 0.0f;
    next.drive2 = 1.0f;
    next.trim = 0.68f;
    next.lpAlpha = 0.78f;
    next.mix = 0.0f;
  } else {
    float d = (float)clamped * 0.01f;
    next.bodyGain = 0.45f * d;
    next.drive1 = 1.0f + d * (3.5f + 6.5f * d);
    next.asym = 0.28f * d;
    next.drive2 = 1.0f + d * (1.2f + 1.8f * d);
    next.trim = 0.68f / (1.0f + 1.35f * d);
    next.lpAlpha = 0.78f - 0.36f * d;
    next.mix = min(1.0f, d * 2.5f);
  }
  uint32_t irq = saveIrq();
  c = next;
  restoreIrq(irq);
}

static inline float stepDriveChannelInline(DriveChanState &st, const DriveCoeffs &c, float x) {
  st.hpState += 0.0050f * (x - st.hpState);
  float clean = x - st.hpState;
  st.bodyLp += 0.0308f * (clean - st.bodyLp);
  float pre = clean + c.bodyGain * st.bodyLp;

  float s1 = warmAsymSaturate(pre, c.drive1, 1.0f, c.asym);
  float shaped = softTanhRational(s1 * c.drive2) * c.trim;

  const float lpAlpha = c.lpAlpha;
  st.postLp1 += lpAlpha * (shaped - st.postLp1);
  st.postLp2 += lpAlpha * (st.postLp1 - st.postLp2);

  const float mix = c.mix;
  return (1.0f - mix) * x + mix * st.postLp2;
}

__attribute__((noinline)) static float stepDriveChannel(DriveChanState &st, const DriveCoeffs &c, float x) {
  return stepDriveChannelInline(st, c, x);
}

FLASHMEM void resetInstDriveState(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  int capSlot = NUM_INSTRUMENTS + instIdx;
  uint32_t irq = saveIrq();
  instDriveCh[instIdx][0] = DriveChanState{};
  instDriveCh[instIdx][1] = DriveChanState{};
  instDriveCoeffs[instIdx] = DriveCoeffs{};
  instDriveCh[capSlot][0] = DriveChanState{};
  instDriveCh[capSlot][1] = DriveChanState{};
  instDriveStereoDirtyMask &= (uint16_t)~((1u << instIdx) | (1u << capSlot));
  restoreIrq(irq);
  resetInstSlotInsertState(instIdx);
}

FLASHMEM static void refreshPureInstAuxCache() {
}

FLASHMEM static void syncSharedAuxTanksSlow() {
  refreshVerbOwner();
  uint8_t effChor = max(max(effMasterChorForArb(), instChorPct), max(trackChorPct, inChorPct));
  uint8_t effDfb  = max(max(effMasterDlyTankFbPct(), instDfbPct), max(trackDfbPct, inDfbPct));
  uint8_t effDly  = max(max(effMasterDlyTankPct(),   instDlyPct), max(trackDlyPct, inDlyPct));
  uint8_t effVerb = max(max(effMasterVerbTankPct(),  instVerbPct), max(trackVerbPct, inVerbPct));

  if (effChor != chor.curPct || effChor == 0) {
    configureChorusUnit(chor, effChor, effChor == 0);
  }
  if (effDfb != dly.fbPct || effDfb == 0) {
    updateDelayUnitFeedback(dly, effDfb);
  }
  if (effDly != dly.wetPct || effDly == 0) {
    configureDelayUnit(dly, effDly, effDly == 0);
  }
  if (effVerb != verb.curPct || effVerb == 0) {
    configureReverbUnit(verb, effVerb, effVerb == 0);
  }
  refreshPureInstAuxCache();
}

FLASHMEM void setMasterDubDelayThrow(bool active, uint8_t wetPct, uint8_t fbPct) {
  uint32_t irq = saveIrq();
  if (active) {
    dubDlyHoldPct = (uint8_t)constrain((int)wetPct, 0, 100);
    dubDlyHoldFbPct = (uint8_t)constrain((int)fbPct, 0, 100);
    dubDlyTailPct = 0;
    dubDlyTailFbPct = 0;
    dubDlyTailBlocks = 0;
    dubDlyTailExpired = false;
  } else {
    if (dubDlyHoldPct > masterDlyPct) {
      dubDlyTailPct = dubDlyHoldPct;
      dubDlyTailFbPct = dubDlyHoldFbPct;
      dubDlyTailBlocks = 2000u; // ~5.8 s natural echo tail with muted new Master dry input
      dubDlyTailExpired = false;
    }
    dubDlyHoldPct = 0;
    dubDlyHoldFbPct = 0;
  }
  restoreIrq(irq);
  syncSharedAuxTanksSlow();
}

FLASHMEM void setMasterDubReverbThrow(bool active, uint8_t wetPct) {
  uint8_t clamped = (uint8_t)constrain((int)wetPct, 0, 100);
  float holdMix = active ? computeReverbMix(clamped) : 0.0f;
  uint32_t irq = saveIrq();
  if (active) {
    dubVerbHoldPct = clamped;
    dubVerbHoldMix = holdMix;
    dubVerbTailPct = 0;
    dubVerbTailBlocks = 0;
    dubVerbTailExpired = false;
  } else {
    if (dubVerbHoldPct > masterVerbPct) {
      dubVerbTailPct = dubVerbHoldPct;
      dubVerbTailBlocks = 2400u; // ~7.0 s natural reverberant wash decay
      dubVerbTailExpired = false;
    }
    dubVerbHoldPct = 0;
    dubVerbHoldMix = 0.0f;
  }
  restoreIrq(irq);
  syncSharedAuxTanksSlow();
}

FLASHMEM void serviceMasterDubFxTails() {
  if (!dubDlyTailExpired && !dubVerbTailExpired) return;
  uint32_t irq = saveIrq();
  if (dubDlyTailExpired) {
    dubDlyTailExpired = false;
    dubDlyTailPct = 0;
    dubDlyTailFbPct = 0;
  }
  if (dubVerbTailExpired) {
    dubVerbTailExpired = false;
    dubVerbTailPct = 0;
  }
  restoreIrq(irq);
  syncSharedAuxTanksSlow();
}

// Per-Instrument dedicated Tape (4 stereo slots RAM1 + 4 stereo slots DMAMEM) & Comp (8 stereo slots RAM1)
static int16_t instWowPoolRam1[8][TAPE_WOW_DELAY_LEN];
static int16_t instFlutPoolRam1[8][TAPE_FLUTTER_DELAY_LEN];
DMAMEM static int16_t instWowPoolDma[8][TAPE_WOW_DELAY_LEN];
DMAMEM static int16_t instFlutPoolDma[8][TAPE_FLUTTER_DELAY_LEN];
alignas(4) static int16_t instFirPool[NUM_INSTRUMENTS * 2][TAPE_FIR_STRIDE];
static TapeChanState instTapeChanPool[NUM_INSTRUMENTS * 2];
static CompChanState instCompChanPool[NUM_INSTRUMENTS * 2];
static TapeUnit instTape[NUM_INSTRUMENTS] = {
  { instFirPool[0],  instFirPool[1],  instWowPoolRam1[0], instWowPoolRam1[1], instFlutPoolRam1[0], instFlutPoolRam1[1], &instTapeChanPool[0]  },
  { instFirPool[2],  instFirPool[3],  instWowPoolRam1[2], instWowPoolRam1[3], instFlutPoolRam1[2], instFlutPoolRam1[3], &instTapeChanPool[2]  },
  { instFirPool[4],  instFirPool[5],  instWowPoolRam1[4], instWowPoolRam1[5], instFlutPoolRam1[4], instFlutPoolRam1[5], &instTapeChanPool[4]  },
  { instFirPool[6],  instFirPool[7],  instWowPoolRam1[6], instWowPoolRam1[7], instFlutPoolRam1[6], instFlutPoolRam1[7], &instTapeChanPool[6]  },
  { instFirPool[8],  instFirPool[9],  instWowPoolDma[0],  instWowPoolDma[1],  instFlutPoolDma[0],  instFlutPoolDma[1],  &instTapeChanPool[8]  },
  { instFirPool[10], instFirPool[11], instWowPoolDma[2],  instWowPoolDma[3],  instFlutPoolDma[2],  instFlutPoolDma[3],  &instTapeChanPool[10] },
  { instFirPool[12], instFirPool[13], instWowPoolDma[4],  instWowPoolDma[5],  instFlutPoolDma[4],  instFlutPoolDma[5],  &instTapeChanPool[12] },
  { instFirPool[14], instFirPool[15], instWowPoolDma[6],  instWowPoolDma[7],  instFlutPoolDma[6],  instFlutPoolDma[7],  &instTapeChanPool[14] }
};
static CompUnit instComp[NUM_INSTRUMENTS] = {
  { &instCompChanPool[0],  2 },
  { &instCompChanPool[2],  2 },
  { &instCompChanPool[4],  2 },
  { &instCompChanPool[6],  2 },
  { &instCompChanPool[8],  2 },
  { &instCompChanPool[10], 2 },
  { &instCompChanPool[12], 2 },
  { &instCompChanPool[14], 2 }
};
static uint8_t instTapeCfgPct[NUM_INSTRUMENTS] = {};
static uint8_t instCompCfgPct[NUM_INSTRUMENTS] = {};

FLASHMEM void resetInstSlotInsertState(int instIdx) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  instTapeCfgPct[instIdx] = 0;
  instCompCfgPct[instIdx] = 0;
  configureTapeUnit(instTape[instIdx], 0);
  clearTapeUnitBuffers(instTape[instIdx]);
  configureCompUnit(instComp[instIdx], 0);
}

FLASHMEM void syncInstSlotInsertParams(int instIdx, uint8_t tapePct, uint8_t compPct) {
  if (instIdx < 0 || instIdx >= NUM_INSTRUMENTS) return;
  uint8_t t = (tapePct > 100u) ? 100u : tapePct;
  uint8_t m = (compPct > 100u) ? 100u : compPct;
  if (t != instTapeCfgPct[instIdx] || (t > 0 && !instTape[instIdx].enabled)) {
    configureTapeUnit(instTape[instIdx], t);
    instTapeCfgPct[instIdx] = t;
  }
  if (m != instCompCfgPct[instIdx] || (m > 0 && !instComp[instIdx].enabled)) {
    configureCompUnit(instComp[instIdx], m);
    instCompCfgPct[instIdx] = m;
  }
}

FLASHMEM void resetInstFxState() {
  memset(instWowPoolDma, 0, sizeof(instWowPoolDma));
  memset(instFlutPoolDma, 0, sizeof(instFlutPoolDma));
  for (int i = 0; i < INST_DRIVE_STATE_SLOTS; i++) {
    instDriveCh[i][0] = DriveChanState{};
    instDriveCh[i][1] = DriveChanState{};
  }
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    instDriveCoeffs[i] = DriveCoeffs{};
    instTapeCfgPct[i] = 0;
    instCompCfgPct[i] = 0;
    configureTapeUnit(instTape[i], 0);
    clearTapeUnitBuffers(instTape[i]);
    configureCompUnit(instComp[i], 0);
  }
  instDriveStereoDirtyMask = 0;
  instChorPct = 0;
  instDlyPct = 0;
  instDfbPct = 0;
  instVerbPct = 0;
  syncSharedAuxTanksSlow();
  if (masterChorPct == 0 && trackChorPct == 0 && inChorPct == 0) resetChorusUnit(chor);
  if (masterDlyPct == 0  && trackDlyPct == 0  && inDlyPct == 0)  resetDelayUnit(dly);
  if (masterVerbPct == 0 && trackVerbPct == 0 && inVerbPct == 0) resetReverbUnit(verb);
}

FLASHMEM void resetInstBusFxTanks() {
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    uint32_t irq = saveIrq();
    resetTapeChanSlice(instTape[i], instTape[i].baseLpAlpha);
    restoreIrq(irq);
    clearTapeUnitBuffers(instTape[i]);
    resetCompUnit(instComp[i]);
  }
  if (masterChorPct == 0 && trackChorPct == 0 && inChorPct == 0) resetChorusUnit(chor);
  if (masterDlyPct == 0  && trackDlyPct == 0  && inDlyPct == 0)  resetDelayUnit(dly);
  if (masterVerbPct == 0 && trackVerbPct == 0 && inVerbPct == 0) resetReverbUnit(verb);
}

void processInstSlotInsertBlock(int instIdx, uint8_t tapePct, uint8_t compPct,
                                int32_t *bufL, int32_t *bufR, int numFrames) {
  if ((tapePct == 0 && compPct == 0) || instIdx < 0 || instIdx >= NUM_INSTRUMENTS || numFrames <= 0) {
    return;
  }
  if (tapePct != instTapeCfgPct[instIdx] || compPct != instCompCfgPct[instIdx] ||
      (tapePct > 0 && !instTape[instIdx].enabled) ||
      (compPct > 0 && !instComp[instIdx].enabled)) {
    syncInstSlotInsertParams(instIdx, tapePct, compPct);
  }
  float xL[AUDIO_BLOCK_SAMPLES];
  float xR[AUDIO_BLOCK_SAMPLES];
  for (int i = 0; i < numFrames; i++) {
    xL[i] = (float)bufL[i] * (1.0f / 32768.0f);
    xR[i] = (float)bufR[i] * (1.0f / 32768.0f);
  }
  if (tapePct > 0 && instTape[instIdx].enabled) {
    processTapeBlock(instTape[instIdx], xL, xR, numFrames, true);
  }
  if (compPct > 0 && instComp[instIdx].enabled) {
    processCompBlock(instComp[instIdx], xL, xR, numFrames, true);
  }
  for (int i = 0; i < numFrames; i++) {
    bufL[i] = (int32_t)(xL[i] * 32768.0f);
    bufR[i] = (int32_t)(xR[i] * 32768.0f);
  }
}

// Per-instrument DRIVE (0..100%): warm oversaturated analog distortion
float processInstDriveChannelSample(int instIdx, int ch, uint8_t drivePct, float x) {
  if (drivePct == 0 || instIdx < 0 || instIdx >= INST_DRIVE_STATE_SLOTS) {
    return x;
  }
  DriveCoeffs &c = instDriveCoeffs[instIdx & (NUM_INSTRUMENTS - 1)];
  if (c.cachedPct != drivePct) {
    configureDriveCoeffs(c, drivePct);
  }
  return stepDriveChannel(instDriveCh[instIdx][ch & 1], c, x);
}

float processInstDriveSample(int instIdx, uint8_t drivePct, float x) {
  return processInstDriveChannelSample(instIdx, 0, drivePct, x);
}

void processInstDriveBlock(int instIdx, uint8_t drivePct, int32_t *bufL, int32_t *bufR, int numFrames) {
  if (drivePct == 0 || instIdx < 0 || instIdx >= INST_DRIVE_STATE_SLOTS || numFrames <= 0) {
    return;
  }
  DriveCoeffs &c = instDriveCoeffs[instIdx & (NUM_INSTRUMENTS - 1)];
  if (c.cachedPct != drivePct) {
    configureDriveCoeffs(c, drivePct);
  }
  bool allMono = true;
  for (int i = 0; i < numFrames; i++) {
    if (bufL[i] != bufR[i]) {
      allMono = false;
      break;
    }
  }
  const uint16_t slotBit = (uint16_t)(1u << instIdx);
  DriveChanState &stL = instDriveCh[instIdx][0];
  DriveChanState &stR = instDriveCh[instIdx][1];
  if (allMono && (instDriveStereoDirtyMask & slotBit) == 0u) {
    const DriveCoeffs coeff = c;
    DriveChanState sL = stL;
    for (int i = 0; i < numFrames; i++) {
      float xL = (float)bufL[i] * (1.0f / 32768.0f);
      int32_t outS = (int32_t)(stepDriveChannelInline(sL, coeff, xL) * 32768.0f);
      bufL[i] = outS;
      bufR[i] = outS;
    }
    stL = sL;
    stR = sL;
    return;
  }
  const DriveCoeffs coeff = c;
  DriveChanState sL = stL;
  DriveChanState sR = stR;
  for (int i = 0; i < numFrames; i++) {
    float xL = (float)bufL[i] * (1.0f / 32768.0f);
    float xR = (float)bufR[i] * (1.0f / 32768.0f);
    bufL[i] = (int32_t)(stepDriveChannelInline(sL, coeff, xL) * 32768.0f);
    bufR[i] = (int32_t)(stepDriveChannelInline(sR, coeff, xR) * 32768.0f);
  }
  stL = sL;
  stR = sR;
  if (!allMono) {
    instDriveStereoDirtyMask |= slotBit;
  } else if (fabsf(stL.postLp2 - stR.postLp2) < 1e-5f && fabsf(stL.hpState - stR.hpState) < 1e-5f) {
    stR = stL;
    instDriveStereoDirtyMask &= (uint16_t)~slotBit;
  }
}

FLASHMEM __attribute__((noinline)) static void applyInstFxParamsSlow(
    uint8_t chorusPct, uint8_t delayPct, uint8_t delayFbPct, uint8_t reverbPct) {
  const bool auxChanged = (chorusPct != instChorPct || delayPct != instDlyPct ||
                           delayFbPct != instDfbPct || reverbPct != instVerbPct);
  instChorPct = chorusPct;
  instDlyPct  = delayPct;
  instDfbPct  = delayFbPct;
  instVerbPct = reverbPct;
  if (auxChanged) {
    syncSharedAuxTanksSlow();
  }
}

void setInstFxParams(uint8_t chorusPct, uint8_t delayPct, uint8_t delayFbPct, uint8_t reverbPct,
                     uint8_t tapePct, uint8_t compPct) {
  (void)tapePct;
  (void)compPct;
  uint8_t c = (chorusPct > 100u) ? 100u : chorusPct;
  uint8_t d = (delayPct > 100u) ? 100u : delayPct;
  uint8_t f = (delayFbPct > 100u) ? 100u : delayFbPct;
  uint8_t r = (reverbPct > 100u) ? 100u : reverbPct;
  if (c == instChorPct && d == instDlyPct && f == instDfbPct && r == instVerbPct) {
    return;
  }
  applyInstFxParamsSlow(c, d, f, r);
}

bool isInstFxChainEnabled() {
  return (instChorPct > 0 && masterChorPct == 0 && trackChorPct == 0 && inChorPct == 0 && chor.enabled) ||
         (instDlyPct  > 0 && masterDlyPct  == 0 && trackDlyPct  == 0 && inDlyPct  == 0 && dly.enabled)  ||
         isInstReverbBusActive();
}

bool instNeedsSharedAuxSend() {
  const bool chorDeferred = (instChorPct > 0) &&
                            !(masterChorPct == 0 && trackChorPct == 0 && inChorPct == 0 && chor.enabled) &&
                            (masterChorPct == 0 || instChorPct > masterChorPct);
  const bool dlyDeferred  = (instDlyPct > 0) &&
                            !(masterDlyPct == 0 && trackDlyPct == 0 && inDlyPct == 0 && dly.enabled) &&
                            (masterDlyPct == 0 || instDlyPct > masterDlyPct);
  const bool verbDeferred = (instVerbPct > 0) && !isInstReverbBusActive() &&
                            (masterVerbPct == 0 || instVerbPct > masterVerbPct);
  return chorDeferred || dlyDeferred || verbDeferred;
}

FLASHMEM __attribute__((noinline)) static void prepareInstAuxBlockSlow(
    InstAuxBlockCtx &ictx, uint8_t sendInstMask,
    const uint8_t chorPct[NUM_INSTRUMENTS],
    const uint8_t dlyPct[NUM_INSTRUMENTS],
    const uint8_t verbPct[NUM_INSTRUMENTS]) {
  ictx = InstAuxBlockCtx{};
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    ictx.dryTrim[i] = 1.0f;
  }

  ictx.inlineChor = (instChorPct > 0) && (masterChorPct == 0) && (trackChorPct == 0) && (inChorPct == 0) && chor.enabled;
  ictx.inlineDly  = (instDlyPct  > 0) && (masterDlyPct  == 0) && (trackDlyPct  == 0) && (inDlyPct  == 0) && dly.enabled;
  ictx.inlineVerb = isInstReverbBusActive();
  ictx.deferChor  = (instChorPct > 0) && !ictx.inlineChor;
  ictx.deferDly   = (instDlyPct  > 0) && !ictx.inlineDly;
  ictx.deferVerb  = (instVerbPct > 0) && !ictx.inlineVerb;

  if (sendInstMask == 0u) return;

  const uint8_t effChor = max(max(masterChorPct, instChorPct), max(trackChorPct, inChorPct));
  const uint8_t effDly  = max(max(masterDlyPct,  instDlyPct),  max(trackDlyPct,  inDlyPct));
  const uint8_t effVerb = max(max(masterVerbPct, instVerbPct), max(trackVerbPct, inVerbPct));
  const float effChorMix = (effChor > 0) ? ((float)effChor * 0.01f) : 1.0f;
  const float effDlyMix  = (effDly  > 0) ? ((float)effDly  * 0.01f) : 1.0f;
  const float effVerbMix = (effVerb > 0) ? computeReverbMix(effVerb) : 1.0f;

  float sumCIn = 0.0f, sumDIn = 0.0f;
  float sumCDIn = 0.0f, sumCVIn = 0.0f, sumDVIn = 0.0f;
  const float mChorF = (float)masterChorPct * 0.01f;
  const float mDlyF  = (float)masterDlyPct  * 0.01f;
  const float mVerbF = (masterVerbPct > 0) ? masterVerbTargetMix : 0.0f;

#pragma GCC unroll 1
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if ((sendInstMask & (uint8_t)(1u << i)) == 0u) continue;
    const float c = (float)chorPct[i] * 0.01f;
    const float d = (float)dlyPct[i]  * 0.01f;
    const float v = computeReverbMix(verbPct[i]);

    float dryG = 1.0f;
    if (masterChorPct == 0 && (ictx.inlineChor || ictx.deferChor) && c > 0.0f) dryG *= (1.0f - 0.25f * c);
    if (masterDlyPct  == 0 && (ictx.inlineDly  || ictx.deferDly)  && d > 0.0f) dryG *= (1.0f - 0.12f * d);
    if (masterVerbPct == 0 && (ictx.inlineVerb || ictx.deferVerb) && v > 0.0f) dryG *= (1.0f - 0.18f * v);
    ictx.dryTrim[i] = dryG;

    const float cEff = (masterChorPct == 0) ? c : max(0.0f, c - mChorF);
    const float dEff = (masterDlyPct  == 0) ? d : max(0.0f, d - mDlyF);
    const float vEff = (masterVerbPct == 0) ? v : max(0.0f, v - mVerbF);

    if (cEff > 0.0f && effChor > 0) {
      ictx.chorSend[i] = cEff / effChorMix;
      const float cd = cEff * dEff;
      const float cv = cEff * (1.0f - 0.12f * dEff) * vEff;
      if (ictx.inlineChor) {
        sumCIn += cEff;
        sumCDIn += cd;
        sumCVIn += cv;
      } else if (ictx.deferChor) {
        ictx.deferSums.sumC  += cEff;
        ictx.deferSums.sumCD += cd;
        ictx.deferSums.sumCV += cv;
      }
    }
    if (dEff > 0.0f && effDly > 0) {
      ictx.dlySend[i] = (dEff * (1.0f - 0.25f * cEff)) / effDlyMix;
      const float dv = dEff * vEff;
      if (ictx.inlineDly) {
        sumDIn += dEff;
        sumDVIn += dv;
      } else if (ictx.deferDly) {
        ictx.deferSums.sumD  += dEff;
        ictx.deferSums.sumDV += dv;
      }
    }
    if (vEff > 0.0f && effVerb > 0) {
      ictx.verbSend[i] = (vEff * (1.0f - 0.25f * cEff) * (1.0f - 0.12f * dEff)) / effVerbMix;
    }
  }

  if (sumCIn > 1e-5f && effDly > 0) {
    ictx.chorToDly = (sumCDIn / sumCIn) / effDlyMix;
  }
  if (sumCIn > 1e-5f && effVerb > 0) {
    ictx.chorToVerb = (sumCVIn / sumCIn) / effVerbMix;
  }
  if (sumDIn > 1e-5f && effVerb > 0) {
    ictx.dlyToVerb = (sumDVIn / sumDIn) / effVerbMix;
  }
}

void prepareInstAuxBlock(InstAuxBlockCtx &ictx, uint8_t sendInstMask,
                         const uint8_t chorPct[NUM_INSTRUMENTS],
                         const uint8_t dlyPct[NUM_INSTRUMENTS],
                         const uint8_t verbPct[NUM_INSTRUMENTS]) {
  if (sendInstMask == 0u && instChorPct == 0 && instDlyPct == 0 && instVerbPct == 0 &&
      !isInstReverbBusActive()) {
    ictx = InstAuxBlockCtx{};
    for (int i = 0; i < NUM_INSTRUMENTS; i++) {
      ictx.dryTrim[i] = 1.0f;
    }
    return;
  }
  prepareInstAuxBlockSlow(ictx, sendInstMask, chorPct, dlyPct, verbPct);
}

void runInstInlineAuxBlock(const InstAuxBlockCtx &ictx,
                           float *chorBufL, float *chorBufR,
                           float *dlyBufL,  float *dlyBufR,
                           float *verbBufL, float *verbBufR,
                           int numFrames,
                           int32_t *outL, int32_t *outR,
                           int32_t *capOutL, int32_t *capOutR,
                           float &outTailPeak) {
  float peak = 0.0f;
  constexpr float MASTER_BUS_NORM = 0.70794578f;

  if (ictx.inlineChor && chorBufL && chorBufR) {
    processChorusBlock(chor, chorBufL, chorBufR, numFrames, 2.0f, nullptr, nullptr, true);
    const float c2d = ictx.chorToDly * (ictx.deferDly ? MASTER_BUS_NORM : 1.0f);
    const float c2v = ictx.chorToVerb * (ictx.deferVerb ? MASTER_BUS_NORM : 1.0f);
    const bool doC2d = (c2d > 0.0f) && (dlyBufL != nullptr) && (dlyBufR != nullptr);
    const bool doC2v = (c2v > 0.0f) && (verbBufL != nullptr) && (verbBufR != nullptr);
    for (int i = 0; i < numFrames; i++) {
      const float wL = chorBufL[i];
      const float wR = chorBufR[i];
      const float absSum = fabsf(wL) + fabsf(wR);
      if (absSum > peak) peak = absSum;
      if (doC2d) {
        dlyBufL[i] += c2d * wL;
        dlyBufR[i] += c2d * wR;
      }
      if (doC2v) {
        verbBufL[i] += c2v * wL;
        verbBufR[i] += c2v * wR;
      }
      const int32_t iL = (int32_t)(wL * 32768.0f);
      const int32_t iR = (int32_t)(wR * 32768.0f);
      outL[i] += iL;
      outR[i] += iR;
      if (capOutL && capOutR) {
        capOutL[i] += iL;
        capOutR[i] += iR;
      }
      chorBufL[i] = 0.0f;
      chorBufR[i] = 0.0f;
    }
  }

  if (ictx.inlineDly && dlyBufL && dlyBufR) {
    processDelayBlock(dly, dlyBufL, dlyBufR, numFrames, 2.0f, nullptr, nullptr, true);
    const float d2v = ictx.dlyToVerb * (ictx.deferVerb ? MASTER_BUS_NORM : 1.0f);
    const bool doD2v = (d2v > 0.0f) && (verbBufL != nullptr) && (verbBufR != nullptr);
    for (int i = 0; i < numFrames; i++) {
      const float wL = dlyBufL[i];
      const float wR = dlyBufR[i];
      const float absSum = fabsf(wL) + fabsf(wR);
      if (absSum > peak) peak = absSum;
      if (doD2v) {
        verbBufL[i] += d2v * wL;
        verbBufR[i] += d2v * wR;
      }
      const int32_t iL = (int32_t)(wL * 32768.0f);
      const int32_t iR = (int32_t)(wR * 32768.0f);
      outL[i] += iL;
      outR[i] += iR;
      if (capOutL && capOutR) {
        capOutL[i] += iL;
        capOutR[i] += iR;
      }
      dlyBufL[i] = 0.0f;
      dlyBufR[i] = 0.0f;
    }
  }

  if (ictx.inlineVerb && verbBufL && verbBufR) {
    processReverbBlock(verb, verbBufL, verbBufR, numFrames, 2.0f, nullptr, nullptr, true);
    for (int i = 0; i < numFrames; i++) {
      const float wL = verbBufL[i];
      const float wR = verbBufR[i];
      const float absSum = fabsf(wL) + fabsf(wR);
      if (absSum > peak) peak = absSum;
      const int32_t iL = (int32_t)(wL * 32768.0f);
      const int32_t iR = (int32_t)(wR * 32768.0f);
      outL[i] += iL;
      outR[i] += iR;
      if (capOutL && capOutR) {
        capOutL[i] += iL;
        capOutR[i] += iR;
      }
      verbBufL[i] = 0.0f;
      verbBufR[i] = 0.0f;
    }
  }

  outTailPeak = peak;
}

FLASHMEM void processInstFxBlock(float *xL, float *xR, int numFrames,
                                 float *outPureAuxWetL,
                                 float *outPureAuxWetR,
                                 float *outAuxDryTrim) {
  if (numFrames <= 0) return;
  if (outPureAuxWetL) memcpy(outPureAuxWetL, xL, (size_t)numFrames * sizeof(float));
  if (outPureAuxWetR) memcpy(outPureAuxWetR, xR, (size_t)numFrames * sizeof(float));

  float dryTrim = 1.0f;
  if (instChorPct > 0 && masterChorPct == 0 && trackChorPct == 0 && inChorPct == 0 && chor.enabled) {
    dryTrim *= (1.0f - 0.25f * chor.curWetMix);
    processChorusBlock(chor, xL, xR, numFrames, 2.0f, nullptr, nullptr, false);
  }
  if (instDlyPct  > 0 && masterDlyPct  == 0 && trackDlyPct  == 0 && inDlyPct  == 0 && dly.enabled) {
    dryTrim *= (1.0f - 0.12f * dly.curWetMix);
    processDelayBlock(dly, xL, xR, numFrames, 2.0f, nullptr, nullptr, false);
  }
  if (isInstReverbBusActive()) {
    dryTrim *= (1.0f - 0.18f * verb.curMix);
    processReverbBlock(verb, xL, xR, numFrames, 2.0f, nullptr, nullptr, false);
  }
  if (outPureAuxWetL) {
    for (int i = 0; i < numFrames; i++) outPureAuxWetL[i] = xL[i] - dryTrim * outPureAuxWetL[i];
  }
  if (outPureAuxWetR) {
    for (int i = 0; i < numFrames; i++) outPureAuxWetR[i] = xR[i] - dryTrim * outPureAuxWetR[i];
  }
  if (outAuxDryTrim) *outAuxDryTrim = dryTrim;
}

FLASHMEM void processInstFxSample(float &xL, float &xR,
                                  float *outPureAuxWetL,
                                  float *outPureAuxWetR,
                                  float *outAuxDryTrim) {
  processInstFxBlock(&xL, &xR, 1, outPureAuxWetL, outPureAuxWetR, outAuxDryTrim);
}

// ============================================================================
// Audio Input FX Engine (Line In + USB In: Drive -> Chor -> Dly -> Verb -> Tape -> Comp)
// ============================================================================

DMAMEM static AudioTrackFxParams inputFxCfg;
static DriveChanState inputDrivePool[4]; // [0..1] = Line In L/R, [2..3] = USB In L/R
static DriveCoeffs inputDriveCoeffs;
DMAMEM static int16_t inputWowPoolDma[2][TAPE_WOW_DELAY_LEN];
DMAMEM static int16_t inputFlutPoolDma[2][TAPE_FLUTTER_DELAY_LEN];
static int16_t inputWowPoolRam1[2][TAPE_WOW_DELAY_LEN];
static int16_t inputFlutPoolRam1[2][TAPE_FLUTTER_DELAY_LEN];
alignas(4) static int16_t inputFirPool[4][TAPE_FIR_STRIDE];
static TapeChanState inputTapeChanPool[4];
static CompChanState inputCompChanPool[4];

static TapeUnit inputTape[2] = {
  { inputFirPool[0], inputFirPool[1], inputWowPoolDma[0],  inputWowPoolDma[1],  inputFlutPoolDma[0],  inputFlutPoolDma[1],  &inputTapeChanPool[0] },
  { inputFirPool[2], inputFirPool[3], inputWowPoolRam1[0], inputWowPoolRam1[1], inputFlutPoolRam1[0], inputFlutPoolRam1[1], &inputTapeChanPool[2] }
};

static CompUnit inputComp[2] = {
  { &inputCompChanPool[0], 2 },
  { &inputCompChanPool[2], 2 }
};

FLASHMEM void setTapeOxideMode(uint8_t mode) {
  uint8_t next = (mode < TAPE_OXIDE_COUNT) ? mode : (uint8_t)TAPE_OXIDE_CHROME;
  if (next == curTapeOxideMode) return;
  curTapeOxideMode = next;
  if (masterTape.curPct > 0) configureTapeUnit(masterTape, masterTape.curPct);
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (trackTape[t].curPct > 0) configureTapeUnit(trackTape[t], trackTape[t].curPct);
  }
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if (instTape[i].curPct > 0) configureTapeUnit(instTape[i], instTape[i].curPct);
  }
  for (int s = 0; s < 2; s++) {
    if (inputTape[s].curPct > 0) configureTapeUnit(inputTape[s], inputTape[s].curPct);
  }
}

FLASHMEM TapeOxideMode cycleTapeOxideMode() {
  uint8_t next = (uint8_t)((curTapeOxideMode + 1u) % TAPE_OXIDE_COUNT);
  setTapeOxideMode(next);
  return (TapeOxideMode)curTapeOxideMode;
}

static int32_t usbInputTailSamples = 0;
static uint16_t usbInputSilentBlocks = 0;
static uint8_t lastInputInlineStrip = 0; // 0 = Line In, 1 = USB Audio In
static uint8_t inputOutVolStep = VOLUME_UNITY;
static float inputOutTargetGain = 1.0f;
static float inputOutCurGain[2] = {1.0f, 1.0f}; // [0] = Line In, [1] = USB Audio In

FLASHMEM void resetAudioInputFxState() {
  uint32_t irq = saveIrq();
  for (int i = 0; i < 4; i++) {
    inputDrivePool[i] = DriveChanState{};
  }
  usbInputTailSamples = 0;
  usbInputSilentBlocks = 0;
  lastInputInlineStrip = 0;
  inputOutCurGain[0] = inputOutTargetGain;
  inputOutCurGain[1] = inputOutTargetGain;
  inChorPct = 0;
  inDlyPct = 0;
  inDfbPct = 0;
  inVerbPct = 0;
  inputSmpRecActive = false;
  restoreIrq(irq);
  resetTapeUnit(inputTape[0]);
  resetTapeUnit(inputTape[1]);
  resetCompUnit(inputComp[0]);
  resetCompUnit(inputComp[1]);
  syncSharedAuxTanksSlow();
  if (masterChorPct == 0 && instChorPct == 0 && trackChorPct == 0) resetChorusUnit(chor);
  if (masterDlyPct == 0  && instDlyPct == 0  && trackDlyPct == 0)  resetDelayUnit(dly);
  if (masterVerbPct == 0 && instVerbPct == 0 && trackVerbPct == 0) resetReverbUnit(verb);
}

FLASHMEM void setAudioInputOutGain(uint8_t volStep, float targetGain, bool snap) {
  uint32_t irq = saveIrq();
  inputOutVolStep = volStep;
  inputOutTargetGain = targetGain;
  if (snap) {
    inputOutCurGain[0] = targetGain;
    inputOutCurGain[1] = targetGain;
  }
  restoreIrq(irq);
}

FLASHMEM void syncAudioInputFxParams(const AudioTrackFxParams &fx) {
  AudioTrackFxParams clamped;
  clamped.drive         = (uint8_t)constrain((int)fx.drive, 0, 100);
  clamped.chorus        = (uint8_t)constrain((int)fx.chorus, 0, 100);
  clamped.delay         = (uint8_t)constrain((int)fx.delay, 0, 100);
  clamped.delayFeedback = (uint8_t)constrain((int)fx.delayFeedback, 0, 100);
  clamped.reverb        = (uint8_t)constrain((int)fx.reverb, 0, 100);
  clamped.tape          = (uint8_t)constrain((int)fx.tape, 0, 100);
  clamped.comp          = (uint8_t)constrain((int)fx.comp, 0, 100);

  uint32_t irq = saveIrq();
  inputFxCfg = clamped;
  restoreIrq(irq);

  configureDriveCoeffs(inputDriveCoeffs, clamped.drive);
  if (clamped.drive == 0) {
    uint32_t irq2 = saveIrq();
    for (int i = 0; i < 4; i++) {
      inputDrivePool[i] = DriveChanState{};
    }
    restoreIrq(irq2);
  }
  configureTapeUnit(inputTape[0], clamped.tape);
  configureTapeUnit(inputTape[1], clamped.tape);
  configureCompUnit(inputComp[0], clamped.comp);
  configureCompUnit(inputComp[1], clamped.comp);
}

void updateAudioInputFxTargets(bool inputBusEnabled, bool smpRecActive) {
  const AudioTrackFxParams &fx = inputFxCfg;
  uint8_t wantChor = inputBusEnabled ? fx.chorus : 0;
  uint8_t wantDly  = inputBusEnabled ? fx.delay  : 0;
  uint8_t wantDfb  = (inputBusEnabled && fx.delay > 0) ? fx.delayFeedback : 0;
  uint8_t wantVerb = inputBusEnabled ? fx.reverb : 0;
  bool wantSmpPreempt = inputBusEnabled && smpRecActive;
  if (wantChor != inChorPct || wantDly != inDlyPct || wantDfb != inDfbPct ||
      wantVerb != inVerbPct || wantSmpPreempt != inputSmpRecActive) {
    inChorPct = wantChor;
    inDlyPct  = wantDly;
    inDfbPct  = wantDfb;
    inVerbPct = wantVerb;
    inputSmpRecActive = wantSmpPreempt;
    syncSharedAuxTanksSlow();
  }
}

static inline int16_t floatToClippedInt16(float x) {
  float s = x * 32768.0f;
  if (s >= -30000.0f && s <= 30000.0f) {
    return (int16_t)((s >= 0.0f) ? (s + 0.5f) : (s - 0.5f));
  }
  float y = softKneeClip(s, 30000.0f, 32766.0f);
  return (int16_t)((y >= 0.0f) ? (y + 0.5f) : (y - 0.5f));
}

__attribute__((noinline)) static void processAudioInputFxBlockSlow(
    AudioInputFxBlockCtx &inCtx,
    const AudioTrackFxParams &fx, float tgtGain,
    bool hasInsert, bool hasOutGain, bool anyInlineTank,
    bool lineActive, int16_t *lineBufL, int16_t *lineBufR,
    bool usbStreamActive, bool usbWanted, uint32_t *usbFrames,
    bool preferLineInline, bool preferUsbInline) {
  uint32_t usbOr = 0;
  if (usbStreamActive && usbFrames) {
    for (int i = 0; i < (int)AUDIO_BLOCK_SAMPLES; i++) {
      usbOr |= usbFrames[i];
    }
  }
  const bool usbHasSignal = (usbOr != 0);

  int16_t lineOr = 0;
  if (lineActive && lineBufL && lineBufR) {
    for (int i = 0; i < (int)AUDIO_BLOCK_SAMPLES; i++) {
      lineOr |= lineBufL[i] | lineBufR[i];
    }
  }
  const bool lineHasSignal = (lineOr != 0);

  uint8_t inlineStrip = lastInputInlineStrip;
  if (preferUsbInline && usbWanted) {
    inlineStrip = 1;
  } else if (preferLineInline && lineActive) {
    inlineStrip = 0;
  } else if (!lineActive && usbWanted) {
    inlineStrip = 1;
  } else if (lineActive && !usbWanted) {
    inlineStrip = 0;
  } else if (usbHasSignal && !lineHasSignal) {
    inlineStrip = 1;
  } else if (lineHasSignal && !usbHasSignal) {
    inlineStrip = 0;
  }
  if (inlineStrip != lastInputInlineStrip) {
    if (inCtx.inlineChor) resetChorusUnit(chor);
    if (inCtx.inlineDly)  resetDelayUnit(dly);
    if (inCtx.inlineVerb) resetReverbUnit(verb);
    lastInputInlineStrip = inlineStrip;
  }

  if (usbWanted && usbHasSignal &&
      (fx.tape > 0 || (inlineStrip == 1 && (inCtx.inlineChor || inCtx.inlineDly || inCtx.inlineVerb)))) {
    int32_t dlyT = (inlineStrip == 1 && inCtx.inlineDly)
                       ? max((int32_t)(SAMPLE_RATE_HZ * (0.6f + 0.044f * (float)fx.delayFeedback)),
                             (int32_t)(dly.tgtBaseR * (float)(1u << dly.clkShift)) * 2)
                       : 0;
    int32_t revT = (inlineStrip == 1 && inCtx.inlineVerb)
                       ? (int32_t)(SAMPLE_RATE_HZ * (0.8f + 0.25f * (float)fx.reverb))
                       : 0;
    int32_t minT = (int32_t)CHORUS_BUF_LEN;
    int32_t reqT = max(minT, max(dlyT, revT));
    if (reqT > usbInputTailSamples) usbInputTailSamples = reqT;
    usbInputSilentBlocks = 0;
  } else if (usbInputTailSamples > 0) {
    if (!usbWanted || (fx.delay == 0 && fx.reverb == 0 && fx.chorus == 0 && fx.tape == 0)) {
      usbInputTailSamples = 0;
      usbInputSilentBlocks = 0;
    } else {
      usbInputTailSamples = max((int32_t)0, usbInputTailSamples - (int32_t)AUDIO_BLOCK_SAMPLES);
    }
  } else {
    usbInputSilentBlocks = 0;
  }

  const bool doLine = lineActive && lineBufL && lineBufR &&
                      (hasInsert || hasOutGain || (anyInlineTank && inlineStrip == 0));
  const bool usbHasTail = usbWanted && (usbInputTailSamples > 0);
  const bool doUsb = usbWanted && usbFrames && (usbStreamActive || usbHasTail) &&
                     (hasInsert || hasOutGain || (anyInlineTank && inlineStrip == 1));
  if (!doLine) inputOutCurGain[0] = tgtGain;
  if (!doUsb) {
    inputOutCurGain[1] = tgtGain;
    if (!usbWanted) usbInputSilentBlocks = 0;
  }

  if (fx.drive > 0 && inputDriveCoeffs.cachedPct != fx.drive) {
    configureDriveCoeffs(inputDriveCoeffs, fx.drive);
  }

  auto runStrip = [&](int stripIdx, bool runTank, bool stereoPacked, bool packedActive,
                      int16_t *bL, int16_t *bR, uint32_t *uFrames) -> float {
    constexpr float IN_GAIN_GLIDE = 1.0f - __builtin_expf(-1000.0f / (5.0f * (float)SAMPLE_RATE_HZ));
    float g = inputOutCurGain[stripIdx];
    const bool applyGain = (g != 1.0f || tgtGain != 1.0f);
    DriveChanState *drv = &inputDrivePool[stripIdx * 2];
    TapeUnit &tapeU = inputTape[stripIdx];
    CompUnit &compU = inputComp[stripIdx];
    float xBufL[AUDIO_BLOCK_SAMPLES];
    float xBufR[AUDIO_BLOCK_SAMPLES];
    if (fx.drive > 0) {
      const DriveCoeffs coeff = inputDriveCoeffs;
      DriveChanState stL = drv[0];
      DriveChanState stR = drv[1];
      for (int i = 0; i < (int)AUDIO_BLOCK_SAMPLES; i++) {
        int16_t inL0 = stereoPacked ? (packedActive ? (int16_t)(uFrames[i] & 0xFFFF) : 0) : bL[i];
        int16_t inR0 = stereoPacked ? (packedActive ? (int16_t)(uFrames[i] >> 16) : 0) : bR[i];
        xBufL[i] = stepDriveChannelInline(stL, coeff, (float)inL0 * (1.0f / 32768.0f));
        xBufR[i] = stepDriveChannelInline(stR, coeff, (float)inR0 * (1.0f / 32768.0f));
      }
      drv[0] = stL;
      drv[1] = stR;
    } else {
      for (int i = 0; i < (int)AUDIO_BLOCK_SAMPLES; i++) {
        int16_t inL0 = stereoPacked ? (packedActive ? (int16_t)(uFrames[i] & 0xFFFF) : 0) : bL[i];
        int16_t inR0 = stereoPacked ? (packedActive ? (int16_t)(uFrames[i] >> 16) : 0) : bR[i];
        xBufL[i] = (float)inL0 * (1.0f / 32768.0f);
        xBufR[i] = (float)inR0 * (1.0f / 32768.0f);
      }
    }
    if (runTank) {
      if (inCtx.inlineChor) processChorusBlock(chor, xBufL, xBufR, AUDIO_BLOCK_SAMPLES, 2.0f, nullptr, nullptr, false);
      if (inCtx.inlineDly)  processDelayBlock(dly, xBufL, xBufR, AUDIO_BLOCK_SAMPLES, 2.0f, nullptr, nullptr, false);
      if (inCtx.inlineVerb) processReverbBlock(verb, xBufL, xBufR, AUDIO_BLOCK_SAMPLES, 2.0f, nullptr, nullptr, false);
    }
    if (fx.tape > 0 && tapeU.enabled) {
      processTapeBlock(tapeU, xBufL, xBufR, AUDIO_BLOCK_SAMPLES, true);
    }
    if (fx.comp > 0 && compU.enabled) {
      processCompBlock(compU, xBufL, xBufR, AUDIO_BLOCK_SAMPLES, true);
    }
    float outPeak = 0.0f;
    for (int i = 0; i < (int)AUDIO_BLOCK_SAMPLES; i++) {
      float xL = xBufL[i];
      float xR = xBufR[i];
      if (applyGain) {
        g += (tgtGain - g) * IN_GAIN_GLIDE;
        xL *= g;
        xR *= g;
      }
      if (stereoPacked) {
        float pk = max(fabsf(xL), fabsf(xR));
        if (pk > outPeak) outPeak = pk;
        int16_t outUL = floatToClippedInt16(xL);
        int16_t outUR = floatToClippedInt16(xR);
        uFrames[i] = (uint16_t)outUL | ((uint32_t)(uint16_t)outUR << 16);
      } else {
        bL[i] = floatToClippedInt16(xL);
        bR[i] = floatToClippedInt16(xR);
      }
    }
    if (fabsf(tgtGain - g) < 1e-4f) g = tgtGain;
    inputOutCurGain[stripIdx] = g;
    return outPeak;
  };

  if (doLine) {
    runStrip(0, anyInlineTank && (inlineStrip == 0), false, false, lineBufL, lineBufR, nullptr);
  }

  if (doUsb) {
    float usbOutPeak = runStrip(1, anyInlineTank && (inlineStrip == 1), true, usbStreamActive,
                                nullptr, nullptr, usbFrames);
    if (usbHasSignal || usbOutPeak >= 1.5e-4f) {
      usbInputSilentBlocks = 0;
    } else if (usbInputTailSamples > 0) {
      uint16_t gateBlocks = (inlineStrip == 1 && (inCtx.inlineDly || inCtx.inlineVerb))
                                ? (inCtx.inlineDly ? delayMinGateBlocks() : (uint16_t)132u)
                                : (uint16_t)8u;
      if (++usbInputSilentBlocks >= gateBlocks) {
        usbInputTailSamples = 0;
        usbInputSilentBlocks = 0;
      }
    }
    inCtx.usbTailActive = usbHasTail;
  }
}

void processAudioInputFxBlock(AudioInputFxBlockCtx &inCtx,
                              bool inputBusEnabled,
                              bool lineActive, int16_t *lineBufL, int16_t *lineBufR,
                              bool usbStreamActive, bool usbWanted, uint32_t *usbFrames,
                              bool preferLineInline, bool preferUsbInline) {
  inCtx.usbTailActive = false;
  if (!inputBusEnabled) {
    usbInputTailSamples = 0;
    usbInputSilentBlocks = 0;
    inputOutCurGain[0] = inputOutTargetGain;
    inputOutCurGain[1] = inputOutTargetGain;
    return;
  }

  const AudioTrackFxParams &fx = inputFxCfg;
  const float tgtGain = inputOutTargetGain;
  const bool gainAtUnity = (inputOutVolStep == VOLUME_UNITY) &&
                           (fabsf(inputOutCurGain[0] - 1.0f) < 1e-4f) &&
                           (fabsf(inputOutCurGain[1] - 1.0f) < 1e-4f);
  const bool hasInsert = (fx.drive > 0 || fx.tape > 0 || fx.comp > 0);
  const bool hasOutGain = !gainAtUnity;
  const bool anyInlineTank = inCtx.inlineChor || inCtx.inlineDly || inCtx.inlineVerb;
  if (!hasInsert && !hasOutGain && !anyInlineTank && usbInputTailSamples <= 0) {
    inputOutCurGain[0] = 1.0f;
    inputOutCurGain[1] = 1.0f;
    return;
  }

  processAudioInputFxBlockSlow(inCtx, fx, tgtGain, hasInsert, hasOutGain, anyInlineTank,
                               lineActive, lineBufL, lineBufR,
                               usbStreamActive, usbWanted, usbFrames,
                               preferLineInline, preferUsbInline);
}

// ============================================================================
// Per-Audio-Track FX Engine (Drive -> Chorus -> Delay -> Reverb -> Tape -> Comp)
// ============================================================================

DMAMEM static AudioTrackFxParams trackFxCfg[NUM_AUDIO_TRACKS];
static bool trackFxAnyConfigured = false;
static int32_t trackChorTailSamples = 0;
static int32_t trackDlyTailSamples = 0;
static int32_t trackVerbTailSamples = 0;
static uint8_t tailHoldChorPct = 0;
static uint8_t tailHoldDlyPct = 0;
static uint8_t tailHoldDfbPct = 0;
static uint8_t tailHoldVerbPct = 0;
static float trackAuxBlockPeak = 0.0f;
static uint16_t trackAuxSilentBlocks = 0;
static bool trackAuxPeakMeasured = false;

FLASHMEM static void recomputeTrackFxAnyConfigured() {
  bool any = false;
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    const AudioTrackFxParams &fx = trackFxCfg[t];
    if (fx.drive > 0 || fx.chorus > 0 || fx.delay > 0 ||
        fx.reverb > 0 || fx.tape > 0 || fx.comp > 0) {
      any = true;
      break;
    }
  }
  trackFxAnyConfigured = any;
}

FLASHMEM bool isAudioInputAuxMonitorOnly() {
  const AudioTrackFxParams &inFx = inputFxCfg;
  if (inFx.chorus == 0 && inFx.delay == 0 && inFx.reverb == 0) {
    return false;
  }
  bool chorBusy = (masterChorPct > 0) || (trackChorPct > 0) || (instChorPct > 0);
  bool dlyBusy  = (masterDlyPct  > 0) || (trackDlyPct  > 0) || (instDlyPct  > 0);
  bool verbBusy = (masterVerbPct > 0) || (trackVerbPct > 0) || (instVerbPct > 0);

  const bool anySolo = anyTrackSolo();
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    const Track &tr = tracks[t];
    if (tr.state != TrackState::Playing || tr.recordedFrames == 0) continue;
    if (anySolo && !tr.solo) continue;
    const AudioTrackFxParams &tfx = trackFxCfg[t];
    if (tfx.chorus > 0) chorBusy = true;
    if (tfx.delay  > 0) dlyBusy  = true;
    if (tfx.reverb > 0) verbBusy = true;
  }

  uint8_t audibleInstMask = 0u;
  for (int m = 0; m < NUM_MIDI_TRACKS; m++) {
    const MidiTrack &mt = midiTracks[m];
    if (mt.muted || mt.eventCount == 0) continue;
    if (anySolo && !mt.solo) continue;
    if (mt.outChannel >= 17u && mt.outChannel < (uint8_t)(17 + NUM_INSTRUMENTS)) {
      audibleInstMask |= (uint8_t)(1u << (mt.outChannel - 17u));
    }
  }
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    if ((audibleInstMask & (uint8_t)(1u << i)) == 0u) continue;
    if (fmSynthIsSlotEmpty(i)) continue;
    const InstFxParams &ifx = fmSynthPatch(i).fx;
    if (ifx.chorus > 0) chorBusy = true;
    if (ifx.delay  > 0) dlyBusy  = true;
    if (ifx.reverb > 0) verbBusy = true;
  }

  return (inFx.chorus > 0 && chorBusy) ||
         (inFx.delay  > 0 && dlyBusy)  ||
         (inFx.reverb > 0 && verbBusy);
}

FLASHMEM void resetAudioTrackFxState(int trackIdx) {
  if (trackIdx < 0 || trackIdx >= NUM_AUDIO_TRACKS) return;
  int baseCh = trackDriveBaseChan(trackIdx);
  uint32_t irq = saveIrq();
  trackDrivePool[baseCh] = DriveChanState{};
  if (!isAudioTrackMono(trackIdx)) {
    trackDrivePool[baseCh + 1] = DriveChanState{};
  }
  restoreIrq(irq);
  resetTapeUnit(trackTape[trackIdx]);
  resetCompUnit(trackComp[trackIdx]);
}

FLASHMEM void resetAllAudioTrackFxState() {
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    resetAudioTrackFxState(t);
  }
  uint32_t irq = saveIrq();
  trackChorTailSamples = 0;
  trackDlyTailSamples = 0;
  trackVerbTailSamples = 0;
  tailHoldChorPct = 0;
  tailHoldDlyPct = 0;
  tailHoldDfbPct = 0;
  tailHoldVerbPct = 0;
  trackAuxBlockPeak = 0.0f;
  trackAuxSilentBlocks = 0;
  trackAuxPeakMeasured = false;
  trackChorPct = 0;
  trackDlyPct = 0;
  trackDfbPct = 0;
  trackVerbPct = 0;
  masterChorAuxBoostL = masterChorAuxBoostR = 0.0f;
  masterDlyAuxBoostL = masterDlyAuxBoostR = 0.0f;
  masterVerbAuxBoostL = masterVerbAuxBoostR = 0.0f;
  restoreIrq(irq);
  syncSharedAuxTanksSlow();
  if (masterChorPct == 0 && instChorPct == 0 && inChorPct == 0) resetChorusUnit(chor);
  if (masterDlyPct == 0  && instDlyPct == 0  && inDlyPct == 0)  resetDelayUnit(dly);
  if (masterVerbPct == 0 && instVerbPct == 0 && inVerbPct == 0) resetReverbUnit(verb);
  recomputeTrackFxAnyConfigured();
}

FLASHMEM void syncAudioTrackFxParams(int trackIdx, const AudioTrackFxParams &fx) {
  if (trackIdx < 0 || trackIdx >= NUM_AUDIO_TRACKS) return;
  AudioTrackFxParams clamped;
  clamped.drive         = (uint8_t)constrain((int)fx.drive, 0, 100);
  clamped.chorus        = (uint8_t)constrain((int)fx.chorus, 0, 100);
  clamped.delay         = (uint8_t)constrain((int)fx.delay, 0, 100);
  clamped.delayFeedback = (uint8_t)constrain((int)fx.delayFeedback, 0, 100);
  clamped.reverb        = (uint8_t)constrain((int)fx.reverb, 0, 100);
  clamped.tape          = (uint8_t)constrain((int)fx.tape, 0, 100);
  clamped.comp          = (uint8_t)constrain((int)fx.comp, 0, 100);

  uint32_t irq = saveIrq();
  trackFxCfg[trackIdx] = clamped;
  restoreIrq(irq);

  configureDriveCoeffs(trackDriveCoeffs[trackIdx], clamped.drive);
  if (clamped.drive == 0) {
    int baseCh = trackDriveBaseChan(trackIdx);
    uint32_t irq2 = saveIrq();
    trackDrivePool[baseCh] = DriveChanState{};
    if (!isAudioTrackMono(trackIdx)) {
      trackDrivePool[baseCh + 1] = DriveChanState{};
    }
    restoreIrq(irq2);
  }
  configureTapeUnit(trackTape[trackIdx], clamped.tape);
  configureCompUnit(trackComp[trackIdx], clamped.comp);
  recomputeTrackFxAnyConfigured();
}

FLASHMEM bool anyAudioTrackDelayOrReverbActive() {
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if (trackFxCfg[t].delay > 0 || trackFxCfg[t].reverb > 0) return true;
  }
  return trackDlyTailSamples > 0 || trackVerbTailSamples > 0 ||
         (verb.enabled && verbOwner == VERB_OWNER_TRACK);
}

FLASHMEM __attribute__((noinline)) static void updateTrackAuxTankTargets(uint8_t wantChor, uint8_t wantDly,
                                                                         uint8_t wantDfb, uint8_t wantVerb) {
  trackChorPct = wantChor;
  trackDlyPct  = wantDly;
  trackDfbPct  = wantDfb;
  trackVerbPct = wantVerb;
  syncSharedAuxTanksSlow();
}

FLASHMEM __attribute__((noinline)) static void syncAudioTrackAuxTargetsSlow(uint8_t audibleTrackMask) {
  uint8_t maxChor = 0, maxDly = 0, maxDfb = 0, maxVerb = 0;
  bool anyCfgChor = false, anyCfgDly = false, anyCfgVerb = false;
#pragma GCC unroll 1
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    const AudioTrackFxParams &fx = trackFxCfg[t];
    if (fx.chorus > 0) anyCfgChor = true;
    if (fx.delay > 0)  anyCfgDly  = true;
    if (fx.reverb > 0) anyCfgVerb = true;
    if ((audibleTrackMask & (uint8_t)(1u << t)) == 0) continue;
    if (fx.chorus > maxChor) maxChor = fx.chorus;
    if (fx.delay > maxDly)   maxDly  = fx.delay;
    if (fx.delay > 0 && fx.delayFeedback > maxDfb) maxDfb = fx.delayFeedback;
    if (fx.reverb > maxVerb) maxVerb = fx.reverb;
  }

  const bool peakMeasured = trackAuxPeakMeasured;
  const bool hasAuxSignal = (trackAuxBlockPeak >= 1.5e-4f);
  trackAuxBlockPeak = 0.0f;
  trackAuxPeakMeasured = false;
  if (!peakMeasured || hasAuxSignal) {
    trackAuxSilentBlocks = 0;
  } else if (trackAuxSilentBlocks < 0xFFFFu) {
    trackAuxSilentBlocks++;
  }

  if (!anyCfgChor) trackChorTailSamples = 0;
  if (!anyCfgDly)  trackDlyTailSamples  = 0;
  if (!anyCfgVerb) trackVerbTailSamples = 0;

  if (maxChor > 0) {
    tailHoldChorPct = maxChor;
    trackChorTailSamples = max(trackChorTailSamples, (int32_t)CHORUS_BUF_LEN);
  } else if (trackChorTailSamples > 0) {
    trackChorTailSamples = max((int32_t)0, trackChorTailSamples - (int32_t)AUDIO_BLOCK_SAMPLES);
    if (trackAuxSilentBlocks >= 8u) trackChorTailSamples = 0;
    if (trackChorTailSamples > 0) maxChor = tailHoldChorPct;
  }

  if (maxDly > 0) {
    tailHoldDlyPct = maxDly;
    tailHoldDfbPct = maxDfb;
    int32_t reqTail = max((int32_t)(SAMPLE_RATE_HZ * (0.6f + 0.044f * (float)maxDfb)),
                          (int32_t)(dly.tgtBaseR * (float)(1u << dly.clkShift)) * 2);
    if (reqTail > trackDlyTailSamples) trackDlyTailSamples = reqTail;
  } else if (trackDlyTailSamples > 0) {
    trackDlyTailSamples = max((int32_t)0, trackDlyTailSamples - (int32_t)AUDIO_BLOCK_SAMPLES);
    const uint16_t dlyGateBlocks = (uint16_t)((uint32_t)delayMinGateBlocks() + (uint32_t)tailHoldDfbPct * 6u);
    if (trackAuxSilentBlocks >= dlyGateBlocks) trackDlyTailSamples = 0;
    if (trackDlyTailSamples > 0) {
      maxDly = tailHoldDlyPct;
      maxDfb = tailHoldDfbPct;
    }
  }

  if (maxVerb > 0) {
    tailHoldVerbPct = maxVerb;
    int32_t reqTail = (int32_t)(SAMPLE_RATE_HZ * (0.8f + 0.25f * (float)maxVerb));
    if (reqTail > trackVerbTailSamples) trackVerbTailSamples = reqTail;
  } else if (trackVerbTailSamples > 0) {
    trackVerbTailSamples = max((int32_t)0, trackVerbTailSamples - (int32_t)AUDIO_BLOCK_SAMPLES);
    const uint16_t verbGateBlocks = (uint16_t)(132u + (uint32_t)tailHoldVerbPct * 9u);
    if (trackAuxSilentBlocks >= verbGateBlocks) trackVerbTailSamples = 0;
    if (trackVerbTailSamples > 0) maxVerb = tailHoldVerbPct;
  }

  if (maxChor != trackChorPct || maxDly != trackDlyPct || maxDfb != trackDfbPct || maxVerb != trackVerbPct) {
    updateTrackAuxTankTargets(maxChor, maxDly, maxDfb, maxVerb);
  }
}

void syncAudioTrackAuxTargets(uint8_t audibleTrackMask) {
  if (!trackFxAnyConfigured &&
      (trackChorPct | trackDlyPct | trackDfbPct | trackVerbPct) == 0 &&
      trackChorTailSamples <= 0 && trackDlyTailSamples <= 0 && trackVerbTailSamples <= 0) {
    trackAuxBlockPeak = 0.0f;
    trackAuxSilentBlocks = 0;
    trackAuxPeakMeasured = false;
    return;
  }
  syncAudioTrackAuxTargetsSlow(audibleTrackMask);
}

FLASHMEM __attribute__((noinline)) static void prepareAudioTrackFxBlockSlow(
    AudioTrackFxBlockCtx &ctx, uint8_t processTrackMask,
    uint8_t audibleTrackMask, uint8_t instDeferMask,
    const InstAuxCascadeSums *instDeferSums,
    AudioInputFxBlockCtx *inCtx) {
  ctx = AudioTrackFxBlockCtx{};
  if (inCtx) {
    *inCtx = AudioInputFxBlockCtx{};
    inCtx->dryTrim = 1.0f;
  }

  uint8_t maxChor = 0, maxDly = 0, maxDfb = 0, maxVerb = 0;
#pragma GCC unroll 1
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    ctx.dryTrim[t] = 1.0f;
    const AudioTrackFxParams &fx = trackFxCfg[t];
    const uint8_t bit = (uint8_t)(1u << t);
    if ((processTrackMask & bit) == 0) continue;
    if (fx.drive > 0 || fx.tape > 0 || fx.comp > 0) {
      ctx.insertMask |= bit;
    }
    if ((audibleTrackMask & bit) != 0 && (fx.chorus > 0 || fx.delay > 0 || fx.reverb > 0)) {
      ctx.auxSendMask |= bit;
      if (fx.chorus > maxChor) maxChor = fx.chorus;
      if (fx.delay > maxDly)   maxDly = fx.delay;
      if (fx.delay > 0 && fx.delayFeedback > maxDfb) maxDfb = fx.delayFeedback;
      if (fx.reverb > maxVerb) maxVerb = fx.reverb;
    }
  }

  // Tail counters are updated once per block in syncAudioTrackAuxTargets() before fmSynthRenderBlock()
  if (maxChor == 0 && trackChorTailSamples > 0) maxChor = tailHoldChorPct;
  if (maxDly == 0 && trackDlyTailSamples > 0) {
    maxDly = tailHoldDlyPct;
    maxDfb = tailHoldDfbPct;
  }
  if (maxVerb == 0 && trackVerbTailSamples > 0) maxVerb = tailHoldVerbPct;

  if (maxChor != trackChorPct || maxDly != trackDlyPct || maxDfb != trackDfbPct || maxVerb != trackVerbPct) {
    updateTrackAuxTankTargets(maxChor, maxDly, maxDfb, maxVerb);
  }

  const uint8_t mChor = effMasterChorForArb();
  const uint8_t mDly  = effMasterDlyTankPct();
  const uint8_t mVerb = effMasterVerbTankPct();

  bool inSharedChor = false, inSharedDly = false, inSharedVerb = false;
  if (inCtx) {
    inCtx->inlineChor = (inChorPct > 0) && (mChor == 0) && (maxChor == 0) && (instChorPct == 0) && chor.enabled;
    inCtx->inlineDly  = (inDlyPct  > 0) && (mDly  == 0) && (maxDly  == 0) && (instDlyPct  == 0) && dly.enabled;
    inCtx->inlineVerb = isInputReverbInlineActive() && (maxVerb == 0);
    inSharedChor = (inChorPct > 0) && !inCtx->inlineChor;
    inSharedDly  = (inDlyPct  > 0) && !inCtx->inlineDly;
    inSharedVerb = (inVerbPct > 0) && !inCtx->inlineVerb;
  }

  const bool verbFadeTrack = verb.enabled && mVerb == 0 && instVerbPct == 0 && inVerbPct == 0 &&
                             verbOwner == VERB_OWNER_TRACK;
  const bool auxChor = ((maxChor > 0) || (inSharedChor && mChor == 0)) && (mChor == 0) && chor.enabled;
  const bool auxDly  = ((maxDly  > 0) || (inSharedDly  && mDly  == 0)) && (mDly  == 0) && dly.enabled;
  const bool auxVerb = (((maxVerb > 0) || (inSharedVerb && mVerb == 0)) && (mVerb == 0) && verb.enabled) || verbFadeTrack;

  if (maxChor == 0 && maxDly == 0 && maxVerb == 0 &&
      !inSharedChor && !inSharedDly && !inSharedVerb && instDeferMask == 0u) {
    ctx.runVerbAux = verbFadeTrack;
    return;
  }

  ctx.runChorAux = auxChor;
  ctx.runDlyAux  = auxDly;
  ctx.runVerbAux = auxVerb;
  ctx.hasInstAux = (instDeferMask != 0u);

  const uint8_t effChor = max(max(mChor, instChorPct), max(maxChor, inChorPct));
  const uint8_t effDly  = max(max(mDly,  instDlyPct),  max(maxDly,  inDlyPct));
  const uint8_t effVerb = max(max(mVerb, instVerbPct), max(maxVerb, inVerbPct));
  const float effChorMix = (effChor > 0) ? ((float)effChor * 0.01f) : 1.0f;
  const float effDlyMix  = (effDly  > 0) ? ((float)effDly  * 0.01f) : 1.0f;
  const float effVerbMix = (effVerb > 0) ? computeReverbMix(effVerb) : 1.0f;

  float sumC = 0.0f, sumD = 0.0f;
  float sumCD = 0.0f, sumCV = 0.0f, sumDV = 0.0f;

#pragma GCC unroll 1
  for (int t = 0; t < NUM_AUDIO_TRACKS; t++) {
    if ((ctx.auxSendMask & (uint8_t)(1u << t)) == 0) continue;
    const AudioTrackFxParams &fx = trackFxCfg[t];
    float c = (float)fx.chorus * 0.01f;
    float d = (float)fx.delay  * 0.01f;
    float v = computeReverbMix(fx.reverb);

    // Dry trim only attenuates for Aux stages not already attenuated by Master FX
    float dryG = 1.0f;
    if (ctx.runChorAux && c > 0.0f) dryG *= (1.0f - 0.25f * c);
    if (ctx.runDlyAux  && d > 0.0f) dryG *= (1.0f - 0.12f * d);
    if (ctx.runVerbAux && v > 0.0f) dryG *= (1.0f - 0.18f * v);
    ctx.dryTrim[t] = dryG;

    float cEff = (mChor == 0) ? c : max(0.0f, c - (float)mChor * 0.01f);
    float dEff = (mDly  == 0) ? d : max(0.0f, d - (float)mDly  * 0.01f);
    float vEff = (mVerb == 0) ? v : max(0.0f, v - computeReverbMix(mVerb));

    if (cEff > 0.0f && effChor > 0) {
      ctx.chorSend[t] = cEff / effChorMix;
      sumC += cEff;
      sumCD += cEff * dEff;
      sumCV += cEff * (1.0f - 0.12f * dEff) * vEff;
    }
    if (dEff > 0.0f && effDly > 0) {
      ctx.dlySend[t] = (dEff * (1.0f - 0.25f * cEff)) / effDlyMix;
      sumD += dEff;
      sumDV += dEff * vEff;
    }
    if (vEff > 0.0f && effVerb > 0) {
      ctx.verbSend[t] = (vEff * (1.0f - 0.25f * cEff) * (1.0f - 0.12f * dEff)) / effVerbMix;
    }
  }

  // Fold per-instrument deferred cascade sums (samples are already weighted in auxChor/Dly/Verb buffers)
  if (instDeferMask != 0u && instDeferSums != nullptr) {
    sumC  += instDeferSums->sumC;
    sumD  += instDeferSums->sumD;
    sumCD += instDeferSums->sumCD;
    sumCV += instDeferSums->sumCV;
    sumDV += instDeferSums->sumDV;
  }

  // Merge any shared Audio Input FX sends when Track/Inst/Master also uses Chorus/Delay/Reverb
  if (inCtx && (inSharedChor || inSharedDly || inSharedVerb)) {
    float c = inSharedChor ? ((float)inChorPct * 0.01f) : 0.0f;
    float d = inSharedDly  ? ((float)inDlyPct  * 0.01f) : 0.0f;
    float v = inSharedVerb ? computeReverbMix(inVerbPct) : 0.0f;
    float dryG = 1.0f;
    if (ctx.runChorAux && c > 0.0f) dryG *= (1.0f - 0.25f * c);
    if (ctx.runDlyAux  && d > 0.0f) dryG *= (1.0f - 0.12f * d);
    if (ctx.runVerbAux && v > 0.0f) dryG *= (1.0f - 0.18f * v);
    inCtx->dryTrim = dryG;

    float cEff = (mChor == 0) ? c : max(0.0f, c - (float)mChor * 0.01f);
    float dEff = (mDly  == 0) ? d : max(0.0f, d - (float)mDly  * 0.01f);
    float vEff = (mVerb == 0) ? v : max(0.0f, v - computeReverbMix(mVerb));
    if (cEff > 0.0f || dEff > 0.0f || vEff > 0.0f) {
      inCtx->hasAuxSend = true;
      if (cEff > 0.0f && effChor > 0) {
        inCtx->chorSend = cEff / effChorMix;
        sumC += cEff;
        sumCD += cEff * dEff;
        sumCV += cEff * (1.0f - 0.12f * dEff) * vEff;
      }
      if (dEff > 0.0f && effDly > 0) {
        inCtx->dlySend = (dEff * (1.0f - 0.25f * cEff)) / effDlyMix;
        sumD += dEff;
        sumDV += dEff * vEff;
      }
      if (vEff > 0.0f && effVerb > 0) {
        inCtx->verbSend = (vEff * (1.0f - 0.25f * cEff) * (1.0f - 0.12f * dEff)) / effVerbMix;
      }
    }
  }

  if (sumC > 1e-5f && effDly > 0) {
    ctx.chorToDly = (sumCD / sumC) / effDlyMix;
  }
  if (sumC > 1e-5f && effVerb > 0) {
    ctx.chorToVerb = (sumCV / sumC) / effVerbMix;
  }
  if (sumD > 1e-5f && effVerb > 0) {
    ctx.dlyToVerb = (sumDV / sumD) / effVerbMix;
  }
}

void prepareAudioTrackFxBlock(AudioTrackFxBlockCtx &ctx, uint8_t processTrackMask,
                              uint8_t audibleTrackMask, uint8_t instDeferMask,
                              const InstAuxCascadeSums *instDeferSums,
                              AudioInputFxBlockCtx *inCtx) {
  if (!trackFxAnyConfigured &&
      (trackChorPct | trackDlyPct | trackDfbPct | trackVerbPct |
       inChorPct | inDlyPct | inVerbPct) == 0 &&
      trackChorTailSamples <= 0 && trackDlyTailSamples <= 0 && trackVerbTailSamples <= 0 &&
      !(verb.enabled && verbOwner == VERB_OWNER_TRACK)) {
    memset(&ctx, 0, sizeof(ctx));
    if (inCtx) {
      memset(inCtx, 0, sizeof(*inCtx));
      inCtx->dryTrim = 1.0f;
    }
    ctx.hasInstAux = (instDeferMask != 0u);
    return;
  }
  prepareAudioTrackFxBlockSlow(ctx, processTrackMask, audibleTrackMask, instDeferMask, instDeferSums, inCtx);
}

void processAudioTrackInsertBlock(int trackIdx, bool stereo, float *sl, float *sr, int numFrames) {
  if (trackIdx < 0 || trackIdx >= NUM_AUDIO_TRACKS || numFrames <= 0) return;
  const AudioTrackFxParams &fx = trackFxCfg[trackIdx];
  if (fx.drive > 0) {
    DriveCoeffs &cRef = trackDriveCoeffs[trackIdx];
    if (cRef.cachedPct != fx.drive) {
      configureDriveCoeffs(cRef, fx.drive);
    }
    const DriveCoeffs coeff = cRef;
    const int baseCh = trackDriveBaseChan(trackIdx);
    DriveChanState stL = trackDrivePool[baseCh];
    if (stereo) {
      DriveChanState stR = trackDrivePool[baseCh + 1];
      for (int i = 0; i < numFrames; i++) {
        sl[i] = stepDriveChannelInline(stL, coeff, sl[i] * (1.0f / 32768.0f));
        sr[i] = stepDriveChannelInline(stR, coeff, sr[i] * (1.0f / 32768.0f));
      }
      trackDrivePool[baseCh + 1] = stR;
    } else {
      for (int i = 0; i < numFrames; i++) {
        float y = stepDriveChannelInline(stL, coeff, sl[i] * (1.0f / 32768.0f));
        sl[i] = y;
        sr[i] = y;
      }
    }
    trackDrivePool[baseCh] = stL;
  } else if (stereo) {
    for (int i = 0; i < numFrames; i++) {
      sl[i] *= (1.0f / 32768.0f);
      sr[i] *= (1.0f / 32768.0f);
    }
  } else {
    for (int i = 0; i < numFrames; i++) {
      sl[i] *= (1.0f / 32768.0f);
    }
  }

  if (fx.tape > 0 && trackTape[trackIdx].enabled) {
    processTapeBlock(trackTape[trackIdx], sl, sr, numFrames, stereo);
  }
  if (fx.comp > 0 && trackComp[trackIdx].enabled) {
    processCompBlock(trackComp[trackIdx], sl, sr, numFrames, stereo);
  }

  if (stereo) {
    for (int i = 0; i < numFrames; i++) {
      sl[i] *= 32768.0f;
      sr[i] *= 32768.0f;
    }
  } else {
    for (int i = 0; i < numFrames; i++) {
      float y = sl[i] * 32768.0f;
      sl[i] = y;
      sr[i] = y;
    }
  }
}

void processAudioTrackAuxSample(const AudioTrackFxBlockCtx &ctx,
                                float chorInL, float chorInR,
                                float dlyInL, float dlyInR,
                                float verbInL, float verbInR,
                                float &wetOutL, float &wetOutR) {
  if (!ctx.runChorAux && !ctx.runDlyAux && !ctx.runVerbAux && ctx.auxSendMask == 0 &&
      chorInL == 0.0f && chorInR == 0.0f &&
      dlyInL == 0.0f && dlyInR == 0.0f &&
      verbInL == 0.0f && verbInR == 0.0f) {
    masterChorAuxBoostL = masterChorAuxBoostR = 0.0f;
    masterDlyAuxBoostL  = masterDlyAuxBoostR  = 0.0f;
    masterVerbAuxBoostL = masterVerbAuxBoostR = 0.0f;
    wetOutL = 0.0f;
    wetOutR = 0.0f;
    return;
  }

  float wL = 0.0f, wR = 0.0f;
  float chorWetL = 0.0f, chorWetR = 0.0f;
  if (ctx.runChorAux) {
    stepChorusTank(chor, chorInL, chorInR, chorWetL, chorWetR);
    wL += chorWetL;
    wR += chorWetR;
    dlyInL  += ctx.chorToDly  * chorWetL;
    dlyInR  += ctx.chorToDly  * chorWetR;
    verbInL += ctx.chorToVerb * chorWetL;
    verbInR += ctx.chorToVerb * chorWetR;
  } else {
    masterChorAuxBoostL = chorInL;
    masterChorAuxBoostR = chorInR;
  }

  float dlyWetL = 0.0f, dlyWetR = 0.0f;
  if (ctx.runDlyAux) {
    stepDelayTank(dly, dlyInL, dlyInR, dlyWetL, dlyWetR);
    wL += dlyWetL;
    wR += dlyWetR;
    verbInL += ctx.dlyToVerb * dlyWetL;
    verbInR += ctx.dlyToVerb * dlyWetR;
  } else {
    masterDlyAuxBoostL = dlyInL;
    masterDlyAuxBoostR = dlyInR;
  }

  if (ctx.runVerbAux) {
    float verbWetL = 0.0f, verbWetR = 0.0f;
    stepReverbTank(verb, verbInL, verbInR, verbWetL, verbWetR);
    wL += verbWetL;
    wR += verbWetR;
  } else {
    masterVerbAuxBoostL = verbInL;
    masterVerbAuxBoostR = verbInR;
  }

  if (ctx.runChorAux || ctx.runDlyAux || ctx.runVerbAux) {
    trackAuxPeakMeasured = true;
  }
  float sigAbs = max(max(fabsf(wL), fabsf(wR)),
                     max(max(fabsf(chorInL), fabsf(chorInR)),
                         max(max(fabsf(dlyInL), fabsf(dlyInR)),
                             max(fabsf(verbInL), fabsf(verbInR)))));
  if (sigAbs > trackAuxBlockPeak) trackAuxBlockPeak = sigAbs;

  wetOutL = wL * 32768.0f;
  wetOutR = wR * 32768.0f;
}

void processMasterFxBlock(float *mixL, float *mixR, int numFrames,
                          const float *chorAuxL, const float *chorAuxR,
                          const float *dlyAuxL,  const float *dlyAuxR,
                          const float *verbAuxL, const float *verbAuxR) {
  if (numFrames <= 0) return;

  // Step post-release Dub Delay / Reverb send-throw decay counters (ISR-safe, zero FLASHMEM calls)
  if (dubDlyTailBlocks > 0) {
    uint16_t rem = dubDlyTailBlocks - 1u;
    dubDlyTailBlocks = rem;
    if (rem < 64u && effMasterDlyForArb() == 0 && instDlyPct == 0 && trackDlyPct == 0 && inDlyPct == 0) {
      dly.wetMix = ((float)dubDlyTailPct * 0.01f) * ((float)rem * (1.0f / 64.0f));
    }
    if (rem == 0) {
      dubDlyTailExpired = true;
    }
  }
  if (dubVerbTailBlocks > 0) {
    uint16_t rem = dubVerbTailBlocks - 1u;
    dubVerbTailBlocks = rem;
    if (rem == 0) {
      dubVerbTailExpired = true;
      if (effMasterVerbForArb() == 0 && instVerbPct == 0 && trackVerbPct == 0 && inVerbPct == 0) {
        verb.mix = 0.0f;
      }
    }
  }

  const uint8_t mChor = effMasterChorForArb();
  const uint8_t mDlySend = effMasterDlySendForArb();
  const uint8_t mDlyTank = effMasterDlyTankPct();
  const bool doChor = (mChor > 0) && chor.enabled;
  const bool doDlay = (mDlyTank > 0) && dly.enabled;
  const bool doVerb = isMasterReverbBusActive();
  const bool doTape = masterTape.enabled;
  const bool doComp = masterComp.enabled;
  const bool doEq   = masterEq.active;
  if (!doChor && !doDlay && !doVerb && !doTape && !doComp && !doEq) {
    masterChorAuxBoostL = masterChorAuxBoostR = 0.0f;
    masterDlyAuxBoostL = masterDlyAuxBoostR = 0.0f;
    masterVerbAuxBoostL = masterVerbAuxBoostR = 0.0f;
    return;
  }

  for (int i = 0; i < numFrames; i++) {
    mixL[i] *= (1.0f / 32768.0f);
    mixR[i] *= (1.0f / 32768.0f);
  }

  if (doChor) {
    processChorusBlock(chor, mixL, mixR, numFrames, (float)mChor * 0.01f,
                       chorAuxL, chorAuxR, false);
  }
  if (doDlay) {
    processDelayBlock(dly, mixL, mixR, numFrames, (float)mDlySend * 0.01f,
                      dlyAuxL, dlyAuxR, false);
  }
  if (doVerb) {
    const float mVerbSendMix = (dubVerbHoldPct > masterVerbPct) ? dubVerbHoldMix : masterVerbTargetMix;
    processReverbBlock(verb, mixL, mixR, numFrames, mVerbSendMix,
                       verbAuxL, verbAuxR, false);
  }
  if (doTape) processTapeBlock(masterTape, mixL, mixR, numFrames, true);
  if (doComp) processCompBlock(masterComp, mixL, mixR, numFrames, true);
  if (doEq)   processMasterEqBlock(mixL, mixR, numFrames);

  masterChorAuxBoostL = masterChorAuxBoostR = 0.0f;
  masterDlyAuxBoostL = masterDlyAuxBoostR = 0.0f;
  masterVerbAuxBoostL = masterVerbAuxBoostR = 0.0f;

  for (int i = 0; i < numFrames; i++) {
    mixL[i] *= 32768.0f;
    mixR[i] *= 32768.0f;
  }
}

void processMasterFx(float &mixL, float &mixR) {
  const bool doChor = (effMasterChorForArb() > 0) && chor.enabled;
  const bool doDlay = (effMasterDlyForArb()  > 0) && dly.enabled;
  const bool doVerb = isMasterReverbBusActive();
  const bool doTape = masterTape.enabled;
  const bool doComp = masterComp.enabled;
  const bool doEq   = masterEq.active;
  if (!doChor && !doDlay && !doVerb && !doTape && !doComp && !doEq) {
    masterChorAuxBoostL = masterChorAuxBoostR = 0.0f;
    masterDlyAuxBoostL = masterDlyAuxBoostR = 0.0f;
    masterVerbAuxBoostL = masterVerbAuxBoostR = 0.0f;
    return;
  }

  float xL = mixL * (1.0f / 32768.0f);
  float xR = mixR * (1.0f / 32768.0f);

  if (doChor) processMasterChorusSample(xL, xR);
  if (doDlay) processMasterDelaySample(xL, xR);
  if (doVerb) processMasterReverbSample(xL, xR);
  if (doTape) processTapeSample(xL, xR);
  if (doComp) processCompSample(xL, xR);
  if (doEq)   processMasterEqSample(xL, xR);

  masterChorAuxBoostL = masterChorAuxBoostR = 0.0f;
  masterDlyAuxBoostL = masterDlyAuxBoostR = 0.0f;
  masterVerbAuxBoostL = masterVerbAuxBoostR = 0.0f;

  mixL = xL * 32768.0f;
  mixR = xR * 32768.0f;
}

} // namespace looper
