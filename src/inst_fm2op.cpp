// inst_fm2op.cpp — Modular 2-Operator FM Synthesizer Instrument Engine
#include "inst_fm2op.h"
#include "tuner.h"
#include <Arduino.h>
#include <math.h>
#include <stdio.h>

namespace looper {

PROGMEM static const char *const FM_WAVE_NAMES[NUM_FM_WAVES] = {
  "Sine", "Tri", "Saw", "Square", "Noise"
};

// Default 2-Op FM Patch in PROGMEM
// op[0] = Operator A, op[1] = Operator B
// algorithm: 0 = FmAlgo::Parallel ([A] [B]), 1 = FmAlgo::Fm ([B] > [A])
// FmOpParams:   { wave, level, ratioX100, feedback, {0, 0, 0} }
// InstEnvParams:{ amt, attack, decay, sustain, release } (0..127)
// InstFxParams: { drive, chorus, delay, delayFeedback, reverb } (0..100)
PROGMEM static const FmPatch FM_DEFAULT_PATCH = {
  "FM_01", (uint8_t)InstType::Fm2Op, 0, (uint8_t)FmAlgo::Fm, {
    {(uint8_t)FmWave::Sine,     82,  100,  0, {0, 0, 0}},
    {(uint8_t)FmWave::Sine,     28,  200,  4, {0, 0, 0}}
  },
  {127,  2, 42,  68, 26},
  { 34,  2, 34,  56, 26},
  {0, 0, 0, 0, 0}, 0
};

FLASHMEM const char *fmSynthWaveName(uint8_t wave) {
  return FM_WAVE_NAMES[constrain((int)wave, 0, NUM_FM_WAVES - 1)];
}

float fmSynthRatioFloat(uint16_t ratioX100) {
  return (float)constrain((int)ratioX100, (int)FM_RATIO_MIN, (int)FM_RATIO_MAX) / 100.0f;
}

FLASHMEM static const FmPatch &fm2OpDefaultPatch() {
  return FM_DEFAULT_PATCH;
}

FLASHMEM static void fm2OpValidatePatch(FmPatch &p) {
  p.algorithm = (uint8_t)constrain((int)p.algorithm, 0, NUM_FM_ALGOS - 1);
  for (int k = 0; k < 2; k++) {
    p.op[k].wave = (uint8_t)constrain((int)p.op[k].wave, 0, NUM_FM_WAVES - 1);
    p.op[k].level = (uint8_t)constrain((int)p.op[k].level, 0, 100);
    p.op[k].ratioX100 = (uint16_t)constrain((int)p.op[k].ratioX100, (int)FM_RATIO_MIN, (int)FM_RATIO_MAX);
    p.op[k].feedback = (uint8_t)constrain((int)p.op[k].feedback, 0, 100);
  }
}

FLASHMEM static void fm2OpFormatMainCell(const FmPatch &p, int opIdx, int col,
                                         const char *&outLabel, char *outVal, size_t valSz,
                                         int &outBarVal, int &outBarMax) {
  const FmOpParams &op = p.op[constrain(opIdx, 0, 1)];
  if (col == 0) {
    outLabel = "WAVE";
    snprintf(outVal, valSz, "%s", fmSynthWaveName(op.wave));
    outBarVal = (int)op.wave + 1;
    outBarMax = NUM_FM_WAVES;
  } else if (col == 1) {
    outLabel = "RATIO";
    uint16_t r100 = constrain((int)op.ratioX100, (int)FM_RATIO_MIN, (int)FM_RATIO_MAX);
    snprintf(outVal, valSz, "%u.%02u", (unsigned)(r100 / 100), (unsigned)(r100 % 100));
    outBarVal = r100;
    outBarMax = FM_RATIO_MAX;
  } else if (col == 2) {
    outLabel = "LEVEL";
    snprintf(outVal, valSz, "%u", (unsigned)op.level);
    outBarVal = op.level;
    outBarMax = 100;
  } else {
    outLabel = "FDBK";
    snprintf(outVal, valSz, "%u", (unsigned)op.feedback);
    outBarVal = op.feedback;
    outBarMax = 100;
  }
}

FLASHMEM static void fm2OpAdjustMainCell(FmPatch &p, int opIdx, int col, int dx, int dy, int delta, int step) {
  FmOpParams &op = p.op[constrain(opIdx, 0, 1)];
  if (col == 0) {
    op.wave = (uint8_t)(((int)op.wave + delta + NUM_FM_WAVES) % NUM_FM_WAVES);
  } else if (col == 1) {
    int rStep = (dy != 0) ? (dy * 100) : dx;
    op.ratioX100 = (uint16_t)constrain((int)op.ratioX100 + rStep, (int)FM_RATIO_MIN, (int)FM_RATIO_MAX);
  } else if (col == 2) {
    op.level = (uint8_t)constrain((int)op.level + step, 0, 100);
  } else if (col == 3) {
    op.feedback = (uint8_t)constrain((int)op.feedback + step, 0, 100);
  }
}

FLASHMEM static void fm2OpResetMainCell(FmPatch &p, const FmPatch &defPatch, int opIdx, int col) {
  int k = constrain(opIdx, 0, 1);
  FmOpParams &op = p.op[k];
  const FmOpParams &dOp = defPatch.op[k];
  if (col == 0) op.wave = dOp.wave;
  else if (col == 1) op.ratioX100 = dOp.ratioX100;
  else if (col == 2) op.level = dOp.level;
  else if (col == 3) op.feedback = dOp.feedback;
}

// Evaluate FM oscillator waveform at 32-bit unsigned phase (returns -1.0f .. +1.0f)
static inline float evalOscWave(uint8_t wave, uint32_t phase, uint32_t step, float invStep) {
  switch (wave) {
    case (uint8_t)FmWave::Sine:
    default:
      return instSinLutPhase32(phase);

    case (uint8_t)FmWave::Triangle: {
      uint32_t p = phase >> 16; // 0..65535
      return (p < 32768u) ? ((float)p / 16384.0f - 1.0f)
                          : (3.0f - (float)p / 16384.0f);
    }

    case (uint8_t)FmWave::Saw: {
      float naive = ((float)(phase >> 8) * (1.0f / 8388608.0f)) - 1.0f;
      return naive - instPolyBlep(phase, step, invStep);
    }

    case (uint8_t)FmWave::Square: {
      float naive = (phase < 0x80000000u) ? 1.0f : -1.0f;
      return naive + instPolyBlep(phase, step, invStep)
                   - instPolyBlep(phase - 0x80000000u, step, invStep);
    }

    case (uint8_t)FmWave::Noise:
      return instNextWhiteNoise();
  }
}

// Convert unbounded phase-modulation offset in full cycles into 32-bit modular phase
// without ever saturating ARM VCVT.S32.F32 at +/-0.5 cycles (+/-pi).
static inline uint32_t cyclesToPhase32(float cycles) {
  int32_t whole = (int32_t)(cycles + ((cycles >= 0.0f) ? 0.5f : -0.5f));
  float frac = cycles - (float)whole;
  return (uint32_t)((int32_t)(frac * 4294967040.0f));
}

static void fm2OpRenderVoice(FmVoice &v, const FmPatch &p, const FmInstRuntime &rt,
                             int32_t *__restrict__ outL, int32_t *__restrict__ outR, int numFrames) {
  const FmInstEnvRates &er = instCachedEnvRates((int)v.instIdx);
  const float pitchMul = rt.pitchBendRatio * tunerRefRatio() * instVarispeedPitchRatio;
  float aRatio = fmSynthRatioFloat(p.op[0].ratioX100) * pitchMul;
  float bRatio = fmSynthRatioFloat(p.op[1].ratioX100) * pitchMul;
  uint32_t aStep = (uint32_t)((float)v.baseStep * aRatio);
  uint32_t bStep = (uint32_t)((float)v.baseStep * bRatio);
  const float aInvStep = (aStep > 0u) ? (1.0f / (float)aStep) : 0.0f;
  const float bInvStep = (bStep > 0u) ? (1.0f / (float)bStep) : 0.0f;

  float opALvl = constrain((int)p.op[0].level, 0, 100) / 100.0f;
  float opBLvl = constrain((int)p.op[1].level, 0, 100) / 100.0f;

  // Self-feedback phase scale (in full 2*pi cycles) for Operator A (op[0]) and Operator B (op[1])
  float fbANorm = constrain((int)p.op[0].feedback, 0, 100) / 100.0f;
  float fbBNorm = constrain((int)p.op[1].feedback, 0, 100) / 100.0f;
  float fbACycles = (fbANorm * fbANorm) * 0.18f;
  float fbBCycles = (fbBNorm * fbBNorm) * 0.18f;

  const uint8_t algo = p.algorithm;

  // Algorithm 2 ([B] > [A]): Operator B modulates Operator A
  // Algorithm 3 ([A] > [B]): Operator A modulates Operator B
  float modBaseLvl = (algo == (uint8_t)FmAlgo::FmAB) ? opALvl : opBLvl;
  float effModLvl = min(1.25f, modBaseLvl * v.velScale + rt.modWheelBoost * 0.35f);
  float modCycles = effModLvl * 1.1f;

  // Algorithm 1 ([A] [B]): Both Operator A and Operator B are independent carriers
  static constexpr float FM_VOICE_BASE_GAIN = 4500.0f;
  float sumLvl = opALvl + opBLvl;
  float invSum = (sumLvl > 0.0001f) ? (1.0f / sumLvl) : 0.0f;
  float parallelCarLvl = sumLvl / (1.0f + 0.75f * min(opALvl, opBLvl));
  float carLvl = (algo == (uint8_t)FmAlgo::Fm)   ? opALvl
               : (algo == (uint8_t)FmAlgo::FmAB) ? opBLvl
                                                 : parallelCarLvl;
  float voiceGain = FM_VOICE_BASE_GAIN * carLvl * v.velScale;

  int startIdx = (v.startSampleOffset < (uint8_t)numFrames) ? (int)v.startSampleOffset : 0;
  v.startSampleOffset = 0;
  for (int i = startIdx; i < numFrames; i++) {
    // 1. Advance shared General FLT and AMP envelopes
    if (!instAdvanceVoiceEnvelopesWithRates(v, er)) {
      break;
    }

    float rawOut = 0.0f;
    const float effFlt = instEffectiveFltMod(er.fltAmt, v.fltEnv);
    if (algo == (uint8_t)FmAlgo::FmAB) {
      // Algorithm 3 ([A] > [B]): Operator A is modulator, Operator B is carrier
      uint32_t fbAOffset = cyclesToPhase32(v.opPrev[0] * fbACycles);
      float opARaw = evalOscWave(p.op[0].wave, v.opPhase[0] + fbAOffset, aStep, aInvStep);
      v.opPrev[0] = 0.5f * (v.opPrev[0] + opARaw);
      v.opPhase[0] += aStep;

      float modSignal = opARaw * effFlt;
      uint32_t pmOffset = cyclesToPhase32(modSignal * modCycles);
      uint32_t fbBOffset = cyclesToPhase32(v.opPrev[1] * fbBCycles);
      float opBRaw = evalOscWave(p.op[1].wave, v.opPhase[1] + pmOffset + fbBOffset, bStep, bInvStep);
      v.opPrev[1] = 0.5f * (v.opPrev[1] + opBRaw);
      v.opPhase[1] += bStep;

      rawOut = opBRaw;
    } else {
      // Operator B (op[1]) with 1-sample averaged self-feedback
      uint32_t fbBOffset = cyclesToPhase32(v.opPrev[1] * fbBCycles);
      float opBRaw = evalOscWave(p.op[1].wave, v.opPhase[1] + fbBOffset, bStep, bInvStep);
      v.opPrev[1] = 0.5f * (v.opPrev[1] + opBRaw);
      v.opPhase[1] += bStep;

      // Operator A (op[0]):
      //   - Algorithm 1 ([A] [B]): Pure carrier + OpA self-feedback, mixed with Operator B carrier
      //   - Algorithm 2 ([B] > [A]): Carrier phase-modulated by Operator B (shaped by FLT env) + OpA feedback
      uint32_t pmOffset = 0;
      if (algo == (uint8_t)FmAlgo::Fm) {
        float modSignal = opBRaw * effFlt;
        pmOffset = cyclesToPhase32(modSignal * modCycles);
      }
      uint32_t fbAOffset = cyclesToPhase32(v.opPrev[0] * fbACycles);
      float opARaw = evalOscWave(p.op[0].wave, v.opPhase[0] + pmOffset + fbAOffset, aStep, aInvStep);
      v.opPrev[0] = 0.5f * (v.opPrev[0] + opARaw);
      v.opPhase[0] += aStep;

      rawOut = (algo == (uint8_t)FmAlgo::Fm) ? opARaw : ((opALvl * opARaw + opBLvl * opBRaw) * invSum);
    }

    float sample = instApplyVoiceFilterAndAmpWithRates(v, er, rawOut, voiceGain);
    int32_t sInt = (int32_t)sample;
    outL[i] += sInt;
    outR[i] += sInt;
  }
}

PROGMEM static const InstEngineOps FM2OP_ENGINE_OPS = {
  InstType::Fm2Op,
  "2-OP FM",
  "2OP",
  "FM",
  "OPERATOR A",
  "OPERATOR B",
  nullptr,
  fm2OpDefaultPatch,
  fm2OpValidatePatch,
  fm2OpFormatMainCell,
  fm2OpAdjustMainCell,
  fm2OpResetMainCell,
  fm2OpRenderVoice
};

const InstEngineOps &instFm2OpEngine() {
  return FM2OP_ENGINE_OPS;
}

}  // namespace looper
