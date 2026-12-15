// test_constexpr.cpp — Compile-time C++17 unit tests evaluated by arm-none-eabi-g++
// Validates production headers (src/config.h, src/sin_lut.h, src/sampler_file_pool.h)
// without requiring a host simulator or hardware board.
#include "../../src/config.h"
#include "../../src/sin_lut.h"
#include "../../src/dsp_math.h"
#include "../../src/sampler_file_pool.h"

namespace {

using looper::INST_LUT_SIZE;
using looper::MIDI_PPQN;
using looper::NUM_INSTRUMENTS;
using looper::NUM_SAMPLER_FILE_POOL;
using looper::SAMPLER_POOL_KEY_MAX;
using looper::SAMPLER_POOL_NUM_KEYS;
using looper::SamplerFilePool;
using looper::SinLutTable;

constexpr float cfabs(float x) { return (x < 0.0f) ? -x : x; }

// ---- 1. SinLutTable (P0.2) compile-time accuracy & symmetry tests ----
constexpr SinLutTable kTestSinLut{};

constexpr bool testSinLutProperties() {
  if (kTestSinLut.v[0] != 0.0f) return false;
  if (cfabs(kTestSinLut.v[INST_LUT_SIZE / 4] - 1.0f) > 5e-6f) return false;
  if (cfabs(kTestSinLut.v[INST_LUT_SIZE / 2]) > 1e-6f) return false;
  if (cfabs(kTestSinLut.v[3 * INST_LUT_SIZE / 4] + 1.0f) > 5e-6f) return false;

  // 45 deg (index 128), 30 deg (1/12 turn), 60 deg (1/6 turn)
  if (cfabs(kTestSinLut.v[INST_LUT_SIZE / 8] - 0.70710678f) > 1.5e-6f) return false;
  if (cfabs(SinLutTable::evalUnitTurn(1.0f / 12.0f) - 0.5f) > 1.5e-6f) return false;
  if (cfabs(SinLutTable::evalUnitTurn(1.0f / 6.0f) - 0.86602540f) > 1.5e-6f) return false;

  // Half-wave anti-symmetry: sin(x + pi) == -sin(x)
  for (uint32_t i = 0; i < INST_LUT_SIZE / 2; i++) {
    if (cfabs(kTestSinLut.v[i] + kTestSinLut.v[i + INST_LUT_SIZE / 2]) > 1e-6f) {
      return false;
    }
  }
  // Quarter-wave mirror symmetry & strict monotonicity on [0..256]
  for (uint32_t k = 1; k < INST_LUT_SIZE / 4; k++) {
    if (cfabs(kTestSinLut.v[INST_LUT_SIZE / 4 - k] - kTestSinLut.v[INST_LUT_SIZE / 4 + k]) > 1e-6f) {
      return false;
    }
    if (!(kTestSinLut.v[k] > kTestSinLut.v[k - 1])) {
      return false;
    }
  }
  if (!(kTestSinLut.v[INST_LUT_SIZE / 4] > kTestSinLut.v[INST_LUT_SIZE / 4 - 1])) {
    return false;
  }
  return true;
}
static_assert(testSinLutProperties(), "SinLutTable compile-time accuracy & symmetry failed");

// ---- 2. SamplerFilePool (P0.4) 128-slot dedup, COW, GC & overflow tests ----
constexpr void makeIndexedWavName(int idx, char prefix, char out[16]) {
  out[0] = prefix;
  out[1] = (char)('0' + ((idx / 100) % 10));
  out[2] = (char)('0' + ((idx / 10) % 10));
  out[3] = (char)('0' + (idx % 10));
  out[4] = '.';
  out[5] = 'w';
  out[6] = 'a';
  out[7] = 'v';
  out[8] = '\0';
}

constexpr bool testSamplerFilePoolBasicsAndCow() {
  SamplerFilePool p{};
  if (p.activeCount() != 0) return false;
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    for (int k = 0; k < SAMPLER_POOL_NUM_KEYS; k++) {
      if (p.get(i, k)[0] != '\0') return false;
    }
  }

  // Deduplication across all 384 keys uses exactly 1 slot
  for (int i = 0; i < NUM_INSTRUMENTS; i++) {
    for (int k = 0; k < SAMPLER_POOL_NUM_KEYS; k++) {
      if (!p.set(i, k, "Kick.wav")) return false;
    }
  }
  if (p.activeCount() != 1) return false;
  if (!SamplerFilePool::strEq(p.get(7, 47), "Kick.wav")) return false;

  // Copy-on-write: mutating one slot must not corrupt shared keys in another slot
  p.clearAll();
  if (!p.set(0, 0, "Kick.wav")) return false;
  if (!p.set(0, 1, "Hat.wav")) return false;
  p.copySlot(1, 0);
  if (p.activeCount() != 2) return false;
  if (!SamplerFilePool::strEq(p.get(1, 0), "Kick.wav")) return false;
  if (!p.set(1, 0, "Snare.wav")) return false;
  if (p.activeCount() != 3) return false;
  if (!SamplerFilePool::strEq(p.get(0, 0), "Kick.wav")) return false;
  if (!SamplerFilePool::strEq(p.get(1, 0), "Snare.wav")) return false;

  // Self-aliasing: passing pointer returned by p.get() back into p.set()
  if (!p.set(2, 3, p.get(0, 0))) return false;
  if (!p.set(0, 0, p.get(0, 0))) return false;
  if (!SamplerFilePool::strEq(p.get(2, 3), "Kick.wav")) return false;
  if (!SamplerFilePool::strEq(p.get(0, 0), "Kick.wav")) return false;

  // Clearing to empty or nullptr unbinds cleanly
  if (!p.set(0, 0, "")) return false;
  if (p.get(0, 0)[0] != '\0') return false;
  if (!p.set(2, 3, nullptr)) return false;
  if (p.activeCount() != 2) return false; // Hat.wav + Snare.wav remain
  return true;
}
static_assert(testSamplerFilePoolBasicsAndCow(), "SamplerFilePool basic/COW/alias tests failed");

constexpr bool testSamplerFilePoolCapacityGcAndOverflow() {
  SamplerFilePool p{};
  char name[16] = {};

  // Fill all 128 pool slots across distinct (inst, key) pairs
  for (int idx = 0; idx < NUM_SAMPLER_FILE_POOL; idx++) {
    makeIndexedWavName(idx, 'S', name);
    int inst = idx / SAMPLER_POOL_NUM_KEYS;
    int key = idx % SAMPLER_POOL_NUM_KEYS;
    if (!p.set(inst, key, name)) return false;
  }
  if (p.activeCount() != NUM_SAMPLER_FILE_POOL) return false;

  // Sole-owner in-place overwrite at full capacity must succeed and keep activeCount == 128
  if (!p.set(0, 0, "Replaced0.wav")) return false;
  if (p.activeCount() != NUM_SAMPLER_FILE_POOL) return false;
  if (!SamplerFilePool::strEq(p.get(0, 0), "Replaced0.wav")) return false;

  // Share slot (0, 0) with (3, 0); pool is still 128 active distinct names
  if (!p.set(3, 0, p.get(0, 0))) return false;
  if (p.activeCount() != NUM_SAMPLER_FILE_POOL) return false;

  // Overflow on a shared key must fail AND preserve its existing binding untouched
  if (p.set(0, 0, "Overflow1.wav")) return false;
  if (!SamplerFilePool::strEq(p.get(0, 0), "Replaced0.wav")) return false;

  // Overflow on an empty key must fail AND leave it unassigned
  if (p.set(4, 0, "Overflow2.wav")) return false;
  if (p.get(4, 0)[0] != '\0') return false;
  if (p.activeCount() != NUM_SAMPLER_FILE_POOL) return false;

  // Reclaim 16 slots via clearKey and assign 16 new unique filenames
  for (int k = 1; k <= 16; k++) {
    p.clearKey(0, k);
  }
  if (p.activeCount() != NUM_SAMPLER_FILE_POOL - 16) return false;
  for (int n = 0; n < 16; n++) {
    makeIndexedWavName(n, 'N', name);
    if (!p.set(4, n, name)) return false;
  }
  if (p.activeCount() != NUM_SAMPLER_FILE_POOL) return false;
  if (!SamplerFilePool::strEq(p.get(4, 15), "N015.wav")) return false;

  // Out-of-bounds indices must fail safely without corrupting pool
  if (p.set(-1, 0, "Bad.wav")) return false;
  if (p.set(NUM_INSTRUMENTS, 0, "Bad.wav")) return false;
  if (p.set(0, SAMPLER_POOL_NUM_KEYS, "Bad.wav")) return false;
  if (p.get(-1, 0)[0] != '\0') return false;
  return true;
}
static_assert(testSamplerFilePoolCapacityGcAndOverflow(), "SamplerFilePool capacity/GC/overflow tests failed");

// ---- 3. MIDI PPQN & Engine Count-In Block-Boundary Invariants ----
static_assert(MIDI_PPQN == 480, "MIDI_PPQN must remain 480");
static_assert(MIDI_PPQN % 1 == 0 && (MIDI_PPQN / 2) == 240, "1/4 and 1/8 grid exact");
static_assert(MIDI_PPQN % 3 == 0 && (MIDI_PPQN / 3) == 160, "1/8T triplet grid exact");
static_assert(MIDI_PPQN % 4 == 0 && (MIDI_PPQN / 4) == 120, "1/16 grid exact");
static_assert(MIDI_PPQN % 6 == 0 && (MIDI_PPQN / 6) == 80, "1/16T triplet grid exact");
static_assert(MIDI_PPQN % 8 == 0 && (MIDI_PPQN / 8) == 60, "1/32 grid exact");

constexpr bool willRunThisBlockModel(bool isRunning, bool isCountIn,
                                     int countInRemBeats, uint32_t sampleInBeat, uint32_t spb) {
  uint32_t safeSpb = (spb > 0u) ? spb : 1u;
  return isRunning ||
         (isCountIn && countInRemBeats <= 0 &&
          (sampleInBeat == 0u || sampleInBeat + 128u > safeSpb));
}

static_assert(willRunThisBlockModel(true, false, 0, 500, 22050), "Running always runs");
static_assert(!willRunThisBlockModel(false, false, 0, 0, 22050), "Stopped never runs");
static_assert(!willRunThisBlockModel(false, true, 1, 22040, 22050), "CountIn with remaining beat > 0 does not run");
static_assert(willRunThisBlockModel(false, true, 0, 0, 22050), "CountIn at sampleInBeat == 0 with rem==0 runs");
static_assert(!willRunThisBlockModel(false, true, 0, 22050 - 128, 22050), "Wrap on last sample starts Running on next block");
static_assert(willRunThisBlockModel(false, true, 0, 22050 - 127, 22050), "Wrap before last sample starts Running mid-block");

// ---- 4. Phase 1 Invariants (P1.1 Per-Inst Aux, P1.2 Input FX Arb, P1.5 A4 REF) ----
struct InstAuxGainsModel {
  float chorSend;
  float dlySend;
  float verbSend;
  float dryTrim;
};

constexpr InstAuxGainsModel computeInstAuxGains(uint8_t instChor, uint8_t instDly, uint8_t instVerb,
                                                uint8_t masterChor, uint8_t masterDly, uint8_t masterVerb) {
  int effChor = (int)instChor - (int)masterChor;
  if (effChor < 0) effChor = 0;
  int effDly = (int)instDly - (int)masterDly;
  if (effDly < 0) effDly = 0;
  int effVerb = (int)instVerb - (int)masterVerb;
  if (effVerb < 0) effVerb = 0;

  float c = (effChor > 0) ? ((float)effChor * 0.01f) : 0.0f;
  float d = (effDly > 0) ? ((float)effDly * 0.01f) : 0.0f;
  float v = (effVerb > 0) ? ((float)effVerb * 0.01f) : 0.0f;
  float dry = 1.0f;
  if (effChor > 0) dry *= (1.0f - 0.50f * c);
  if (effVerb > 0) dry *= (1.0f - 0.30f * v);
  return InstAuxGainsModel{c, d, v, dry};
}

constexpr bool testPhase1InstAuxIsolation() {
  // Dry instrument (0% Aux) remains strictly isolated (0.0 sends, 1.0 dryTrim) even with Master FX or wet sibling
  constexpr InstAuxGainsModel dryInst = computeInstAuxGains(0, 0, 0, 20, 30, 40);
  if (dryInst.chorSend != 0.0f || dryInst.dlySend != 0.0f || dryInst.verbSend != 0.0f) return false;
  if (cfabs(dryInst.dryTrim - 1.0f) > 1e-6f) return false;

  // Wet sibling (0% Chor, 60% Dly, 80% Verb) with 0% Master FX gets full weighted sends
  constexpr InstAuxGainsModel wetInst = computeInstAuxGains(0, 60, 80, 0, 0, 0);
  if (wetInst.chorSend != 0.0f) return false;
  if (cfabs(wetInst.dlySend - 0.60f) > 1e-6f) return false;
  if (cfabs(wetInst.verbSend - 0.80f) > 1e-6f) return false;
  if (cfabs(wetInst.dryTrim - (1.0f - 0.30f * 0.80f)) > 1e-6f) return false;

  // Master excess subtraction: inst <= master clamps excess to 0, inst > master sends difference
  constexpr InstAuxGainsModel excessInst = computeInstAuxGains(50, 40, 80, 50, 60, 30);
  if (excessInst.chorSend != 0.0f || excessInst.dlySend != 0.0f) return false;
  if (cfabs(excessInst.verbSend - 0.50f) > 1e-6f) return false;
  if (cfabs(excessInst.dryTrim - (1.0f - 0.30f * 0.50f)) > 1e-6f) return false;
  return true;
}
static_assert(testPhase1InstAuxIsolation(), "Phase 1 per-instrument Aux isolation & excess subtraction failed");

constexpr int selectInputInlineStripModel(bool preferLineInline, bool preferUsbInline,
                                          bool lineActive, bool usbActive) {
  if (preferLineInline) return 0;
  if (preferUsbInline) return 1;
  if (lineActive) return 0;
  return usbActive ? 1 : 0;
}

constexpr uint8_t effMasterForArbModel(uint8_t masterPct, bool smpRecActive, uint8_t inputPct) {
  return (smpRecActive && inputPct > 0u) ? 0u : masterPct;
}

static_assert(selectInputInlineStripModel(true, false, false, true) == 0, "LIN/smpRec pins inlineStrip to 0 even if USB active");
static_assert(selectInputInlineStripModel(false, true, true, true) == 1, "USB pins inlineStrip to 1 even if Line active");
static_assert(selectInputInlineStripModel(false, false, false, true) == 1, "Unpinned USB-only selects strip 1");
static_assert(effMasterForArbModel(75u, true, 40u) == 0u, "Stopped smpRec with active Input Aux preempts Master tank");
static_assert(effMasterForArbModel(75u, true, 0u) == 75u, "Stopped smpRec with 0% Input Aux preserves Master tank");
static_assert(effMasterForArbModel(75u, false, 40u) == 75u, "Non-smpRec respects active Master tank");

constexpr float tunerRefRatioModel(uint16_t tenths) {
  uint16_t c = (tenths < 4000u) ? 4000u : ((tenths > 4800u) ? 4800u : tenths);
  return (c == 4400u) ? 1.0f : ((float)c * (1.0f / 4400.0f));
}

constexpr float sf2TunerMultiplierModel(uint16_t tenths, int16_t scaleTuning) {
  return (scaleTuning > 0) ? tunerRefRatioModel(tenths) : 1.0f;
}

static_assert(tunerRefRatioModel(4400u) == 1.0f, "A4=440.0 Hz produces exact 1.0f ratio");
static_assert(cfabs(tunerRefRatioModel(4320u) - (432.0f / 440.0f)) < 1e-6f, "A4=432.0 Hz ratio accurate");
static_assert(cfabs(tunerRefRatioModel(4420u) - (442.0f / 440.0f)) < 1e-6f, "A4=442.0 Hz ratio accurate");
static_assert(cfabs(tunerRefRatioModel(3500u) - (400.0f / 440.0f)) < 1e-6f, "A4 REF clamps below 400.0 Hz");
static_assert(cfabs(tunerRefRatioModel(5200u) - (480.0f / 440.0f)) < 1e-6f, "A4 REF clamps above 480.0 Hz");
static_assert(sf2TunerMultiplierModel(4320u, 0) == 1.0f, "SF2 unpitched zone (scaleTuning == 0) stays at 1.0x");
static_assert(cfabs(sf2TunerMultiplierModel(4320u, 100) - (432.0f / 440.0f)) < 1e-6f, "SF2 pitched zone scales with A4 REF");

// ---- 5. Phase 2 Invariants (P2.1 Hermite/Decim, P2.2 Reverse Beat Grid, P2.6 PolyBLEP/LUT/FLT) ----
constexpr bool testPhase2HermiteAndDecim() {
  using looper::hermite4;
  using looper::preDecim3Tap;
  using looper::varispeedDecimWeight;

  // Identity at t = 0
  if (hermite4(-123.0f, 456.0f, 789.0f, -321.0f, 0.0f) != 456.0f) return false;
  // Exact linear ramp reproduction at quarter-steps
  for (int q = 1; q <= 3; q++) {
    float t = (float)q * 0.25f;
    float got = hermite4(60.0f, 100.0f, 140.0f, 180.0f, t);
    float exp = 100.0f + 40.0f * t;
    if (cfabs(got - exp) > 1e-4f) return false;
  }
  // Smooth cubic interpolation on low-frequency sine wave
  float ym1 = SinLutTable::evalUnitTurn(0.05f);
  float y0  = SinLutTable::evalUnitTurn(0.10f);
  float y1  = SinLutTable::evalUnitTurn(0.15f);
  float y2  = SinLutTable::evalUnitTurn(0.20f);
  float mid = hermite4(ym1, y0, y1, y2, 0.5f);
  float midExact = SinLutTable::evalUnitTurn(0.125f);
  if (cfabs(mid - midExact) > 5e-4f) return false;

  // Pre-decimation 3-tap kernel: exact unity for |speed| <= 1.00x, exact Nyquist null at 2.00x
  if (varispeedDecimWeight(4u) != 0.0f) return false;
  if (cfabs(varispeedDecimWeight(8u) - 0.25f) > 1e-6f) return false;
  if (preDecim3Tap(1.0f, -1.0f, 1.0f, 0.0f) != -1.0f) return false;
  if (cfabs(preDecim3Tap(1.0f, -1.0f, 1.0f, 0.25f)) > 1e-6f) return false;
  return true;
}
static_assert(testPhase2HermiteAndDecim(), "Phase 2 Hermite4 / pre-decimation tests failed");

constexpr bool testPhase2ReverseBeatPhase() {
  using looper::computeSampleInBeat;
  constexpr uint32_t SPB = 22050u;
  if (computeSampleInBeat(0u, SPB, false) != 0u) return false;
  if (computeSampleInBeat(SPB - 1u, SPB, false) != SPB - 1u) return false;

  // Reverse loop wrap at punchOutFrame - 1 = 4 * SPB - 1 = 88199 starts at sampleInBeat == 0
  constexpr uint32_t WRAP_TF = 4u * SPB - 1u;
  if (computeSampleInBeat(WRAP_TF, SPB, true) != 0u) return false;

  // Stepping backward across one full beat visits sampleInBeat 0..22049 and fires all 24 0xF8 ticks
  int ticksFired = 0;
  uint32_t nextTickAt = 0u;
  for (uint32_t s = 0u; s < SPB; s++) {
    uint32_t sib = computeSampleInBeat(WRAP_TF - s, SPB, true);
    if (sib != s) return false;
    while (ticksFired < 24 && sib >= nextTickAt) {
      ticksFired++;
      nextTickAt = (uint32_t)ticksFired * SPB / 24u;
    }
  }
  if (ticksFired != 24) return false;

  // Bar-line accent aligns on (beat + 1) % 4 == 0 in reverse (WRAP_TF / SPB == 3 -> (3+1)%4 == 0)
  int32_t revBeat = (int32_t)(WRAP_TF / SPB);
  if (((revBeat + 1) % 4) != 0) return false;
  return true;
}
static_assert(testPhase2ReverseBeatPhase(), "Phase 2 reverse beat-phase & 24-tick continuity tests failed");

constexpr bool testPhase2InstDspMath() {
  using looper::instEffectiveFltMod;
  using looper::instPolyBlep;
  using looper::instSinLutPhase32FromTable;

  // FLT AMT decoupling: AMT=1.0 -> exact fltEnv (legacy parity), AMT=0.0 -> 1.0 (open bypass)
  if (cfabs(instEffectiveFltMod(1.0f, 0.25f) - 0.25f) > 1e-6f) return false;
  if (cfabs(instEffectiveFltMod(1.0f, 0.0f) - 0.0f) > 1e-6f) return false;
  if (cfabs(instEffectiveFltMod(0.0f, 0.0f) - 1.0f) > 1e-6f) return false;
  if (cfabs(instEffectiveFltMod(0.0f, 0.42f) - 1.0f) > 1e-6f) return false;

  // Linear-interpolated 32-bit phase sine LUT midpoint accuracy (< 2e-5 vs ~3e-3 ZOH)
  uint32_t halfBinPhase = 1u << (32 - looper::INST_LUT_BITS - 1); // 0.5 / 1024 turn
  float interpMid = instSinLutPhase32FromTable(kTestSinLut, halfBinPhase);
  float exactMid = SinLutTable::evalUnitTurn(0.5f / (float)INST_LUT_SIZE);
  if (cfabs(interpMid - exactMid) > 2e-5f) return false;

  // PolyBLEP sawtooth discontinuity cancellation & support boundaries
  constexpr uint32_t STEP = 42949673u; // ~441 Hz at 44.1 kHz
  constexpr float INV_STEP = 1.0f / (float)STEP;
  if (cfabs(instPolyBlep(0u, STEP, INV_STEP) - (-1.0f)) > 1e-6f) return false; // -1 - (-1) == 0 midpoint
  if (instPolyBlep(STEP, STEP, INV_STEP) != 0.0f) return false;
  if (instPolyBlep(0u - STEP, STEP, INV_STEP) != 0.0f) return false;
  float justBefore = instPolyBlep(0xFFFFFFFFu, STEP, INV_STEP);
  if (cfabs(justBefore - 1.0f) > 1e-4f) return false; // +1 - (+1) == 0 midpoint
  return true;
}
static_assert(testPhase2InstDspMath(), "Phase 2 FLT/SinLUT/PolyBLEP tests failed");

} // namespace

#ifndef __ARM_EABI__
int main() { return 0; }
#endif
