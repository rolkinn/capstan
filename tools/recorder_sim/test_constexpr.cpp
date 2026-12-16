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

constexpr bool testPhase3ScientificPitchAndTimeSig() {
  // P3.1: Scientific Pitch C-1 = 0, C2 = 36, C4 = 60, A4 = 69, B5 = 83, G9 = 127
  auto sciOct = [](uint8_t n) constexpr -> int { return ((int)n / 12) - 1; };
  if (sciOct(0) != -1) return false;
  if (sciOct(36) != 2) return false;
  if (sciOct(60) != 4) return false;
  if (sciOct(69) != 4) return false;
  if (sciOct(83) != 5) return false;
  if (sciOct(127) != 9) return false;

  // P3.1b: Chord Input 3-octave mini-keyboard centering (OCT 1..6 -> middle octave offset +12) & 6-SMPLR OCT 3 zero-shift
  for (int perfOct = 1; perfOct <= 6; perfOct++) {
    int startOct = perfOct - 1;
    if (startOct < 0) startOct = 0;
    if (startOct > 5) startOct = 5;
    int baseMidi = (startOct + 1) * 12;
    int rootMidi = (perfOct + 1) * 12;
    if ((rootMidi - baseMidi) != 12) return false; // Always starts at middle octave [12..23] of [0..35]
  }
  constexpr int defaultPerfOct = 3;
  constexpr int samplerBaseNote = 36;
  constexpr int smplrOctShiftAtDefault = (defaultPerfOct - 3) * 12;
  if (smplrOctShiftAtDefault != 0) return false;
  if (samplerBaseNote + 24 + smplrOctShiftAtDefault != 60) return false; // C4 key (24) = MIDI 60

  // P3.5: 12 curated Time Signatures & DiskSongV3::musicRootEnc high-nibble persistence
  struct TsEntry { uint8_t num, den, barEighths, pulseEighths; };
  constexpr TsEntry TS[12] = {
    {2, 4,  4, 2}, {3, 4,  6, 2}, {4, 4,  8, 2}, {5, 4, 10, 2},
    {6, 4, 12, 2}, {7, 4, 14, 2}, {3, 8,  3, 1}, {5, 8,  5, 1},
    {6, 8,  6, 3}, {7, 8,  7, 1}, {9, 8,  9, 3}, {12, 8, 12, 3}
  };
  for (uint8_t i = 0; i < 12; i++) {
    uint8_t expBarEighths = (TS[i].den == 8u) ? TS[i].num : (uint8_t)(TS[i].num * 2u);
    if (TS[i].barEighths != expBarEighths) return false;
    uint32_t barTicks = (uint32_t)TS[i].barEighths * 240u;
    if (i == 2 && barTicks != 1920u) return false; // 4/4
    if (i == 1 && barTicks != 1440u) return false; // 3/4
    if (i == 8 && barTicks != 1440u) return false; // 6/8
    if (i == 11 && barTicks != 2880u) return false; // 12/8
    // Every bar length divides evenly into 1/16T (80 ticks)
    if ((barTicks % 80u) != 0u) return false;
    // High-nibble persistence round-trip with all 12 music roots
    for (uint8_t root = 0; root < 12; root++) {
      uint8_t enc = (uint8_t)((root & 0x0Fu) | (((i + 1u) & 0x0Fu) << 4));
      uint8_t decRoot = enc & 0x0Fu;
      uint8_t tsNib = (uint8_t)(enc >> 4);
      uint8_t decTs = (tsNib >= 1u && tsNib <= 12u) ? (uint8_t)(tsNib - 1u) : 2u;
      if (decRoot != root || decTs != i) return false;
    }
  }
  // Legacy musicRootEnc with high nibble == 0 decodes to 4/4 default (index 2)
  uint8_t legacyTsNib = (uint8_t)(0x05u >> 4);
  uint8_t legacyTs = (legacyTsNib >= 1u && legacyTsNib <= 12u) ? (uint8_t)(legacyTsNib - 1u) : 2u;
  if (legacyTs != 2u) return false;
  return true;
}
static_assert(testPhase3ScientificPitchAndTimeSig(), "Phase 3 Scientific Pitch & Time Signature tests failed");

constexpr bool testPhase3TripletQuantizeDelayAndChoke() {
  // P3.6: Triplet detection (480 PPQN: straight % 3 == 0, triplet % 3 != 0) + Strength & Swing
  constexpr uint16_t STRAIGHT[4] = {480u, 240u, 120u, 60u};
  constexpr uint16_t TRIPLET[3]  = {320u, 160u, 80u};
  for (int i = 0; i < 4; i++) {
    if ((STRAIGHT[i] % 3u) != 0u) return false;
  }
  for (int i = 0; i < 3; i++) {
    if ((TRIPLET[i] % 3u) == 0u) return false;
  }

  auto qTick = [](uint32_t rawTick, uint32_t grid, uint8_t strengthPct, uint8_t swingPct,
                  uint32_t firstGrid, uint32_t lastGrid) constexpr -> uint32_t {
    uint32_t nearest = ((rawTick + (grid / 2u)) / grid) * grid;
    if (nearest < firstGrid) nearest = firstGrid;
    if (nearest > lastGrid)  nearest = lastGrid;
    bool isTriplet = (grid % 3u) != 0u;
    uint32_t target = nearest;
    if (!isTriplet && swingPct > 50u) {
      uint32_t stepIdx = nearest / grid;
      if ((stepIdx & 1u) != 0u) {
        uint32_t shift = (grid * (uint32_t)(swingPct - 50u)) / 50u;
        target = nearest + shift;
        if (target > lastGrid) target = lastGrid;
      }
    }
    int32_t diff = (int32_t)target - (int32_t)rawTick;
    int32_t blended = (int32_t)rawTick + (diff * (int32_t)strengthPct) / 100;
    if (blended < (int32_t)firstGrid) blended = (int32_t)firstGrid;
    if (blended > (int32_t)lastGrid)  blended = (int32_t)lastGrid;
    return (uint32_t)blended;
  };

  // Straight 1/16 offbeat with 66% swing & 100% strength shifts by +38 ticks (120 -> 158)
  if (qTick(120u, 120u, 100u, 66u, 0u, 1919u) != 158u) return false;
  // Triplet 1/8T suppresses swing even at 75%
  if (qTick(160u, 160u, 100u, 75u, 0u, 1919u) != 160u) return false;
  // 50% strength blends halfway (100 -> 120 yields 110)
  if (qTick(100u, 120u, 50u, 50u, 0u, 1919u) != 110u) return false;

  // P3.7a: BPM-locked bar loop exact tick scaling (1 bar 4/4 = 1920 ticks: 120 BPM -> 90 BPM)
  constexpr uint32_t f120 = 88200u; // 4 beats at 120 BPM
  constexpr uint32_t ticks = (uint32_t)(((double)f120 * 120.0 * 480.0) / (44100.0 * 60.0) + 0.5);
  if (ticks != 1920u) return false;
  constexpr uint32_t f90 = (uint32_t)(((double)ticks * 44100.0 * 60.0) / (480.0 * 90.0) + 0.5);
  if (f90 != 117600u) return false; // 4 beats at 90 BPM

  // P3.7b: Tempo-Synced Delay BBD clock divider (1x/2x/4x/8x <= 14416 samples) + Nyquist clamp + nibble pack
  constexpr float SUBDIV_BEATS[5] = {0.25f, 1.0f / 3.0f, 0.5f, 0.75f, 1.0f};
  constexpr float BPMS[7] = {40.0f, 60.0f, 80.0f, 100.0f, 120.0f, 160.0f, 240.0f};
  for (int si = 0; si < 5; si++) {
    for (int bi = 0; bi < 7; bi++) {
      float target44k = (60.0f / BPMS[bi]) * SUBDIV_BEATS[si] * 44100.0f;
      uint8_t shift = 0u;
      while (shift < 3u && (target44k / (float)(1u << shift)) > 14416.0f) {
        shift++;
      }
      float div = (float)(1u << shift);
      float baseDelay = target44k / div;
      if (baseDelay > 14416.0f || baseDelay < 16.0f) return false;
      float effSr = 44100.0f / div;
      float rawFc = 2200.0f;
      float clampedFc = (rawFc < 0.42f * effSr) ? rawFc : (0.42f * effSr);
      if (clampedFc >= 0.5f * effSr) return false;
    }
  }
  for (uint8_t sc = 0; sc < 15; sc++) {
    for (uint8_t sd = 0; sd < 6; sd++) {
      uint8_t enc = (uint8_t)((sc & 0x0Fu) | ((sd & 0x0Fu) << 4));
      if ((enc & 0x0Fu) != sc || ((enc >> 4) & 0x0Fu) != sd) return false;
    }
  }

  // P3.7c: Sampler 48-key nibble-packed Choke Groups (0..4 in 24 bytes)
  uint8_t nib[24] = {};
  for (uint8_t k = 0; k < 48; k++) {
    uint8_t g = k % 5u;
    uint8_t &b = nib[k >> 1];
    if (k & 1u) b = (uint8_t)((b & 0x0Fu) | ((g & 0x0Fu) << 4));
    else        b = (uint8_t)((b & 0xF0u) | (g & 0x0Fu));
  }
  for (uint8_t k = 0; k < 48; k++) {
    uint8_t b = nib[k >> 1];
    uint8_t got = (k & 1u) ? (uint8_t)((b >> 4) & 0x0Fu) : (uint8_t)(b & 0x0Fu);
    if (got != (k % 5u)) return false;
  }
  return true;
}
static_assert(testPhase3TripletQuantizeDelayAndChoke(), "Phase 3 Triplet Quantize, BBD Delay & Choke tests failed");

// ---- 7. Phase 4 Portable Character Features (P4.1 Varispeed, P4.2 Motor, P4.5 Declick & Bit-Pack) ----
constexpr bool testPhase4VarispeedMotorAndDeclick() {
  // Exact octave & unity 16.16 fixed-point ratios
  if (looper::semitoneCentsToSpeedFp(0, 0, false) != 65536) return false;
  if (looper::semitoneCentsToSpeedFp(0, 0, true)  != -65536) return false;
  if (looper::semitoneCentsToSpeedFp(-12, 0, false) != 32768) return false;
  if (looper::semitoneCentsToSpeedFp(12, 0, false)  != 131072) return false;
  if (looper::semitoneCentsToSpeedFp(-12, 0, true)  != -32768) return false;
  if (looper::semitoneCentsToSpeedFp(12, 0, true)   != -131072) return false;

  // Strict monotonicity across -12..+12 semitones & fifth (+7 st = 2^(7/12) ~= 1.4983071)
  int32_t prev = 0;
  for (int st = -12; st <= 12; st++) {
    int32_t cur = looper::semitoneCentsToSpeedFp(st, 0, false);
    if (cur <= prev) return false;
    prev = cur;
  }
  float fifthRatio = (float)looper::semitoneCentsToSpeedFp(7, 0, false) * (1.0f / 65536.0f);
  if (cfabs(fifthRatio - 1.4983071f) > 2e-4f) return false;

  // Armed recording speed validation (+/-0.50x, +/-1.00x, +/-2.00x only)
  if (!looper::isValidRecordingSpeedFp(32768)  || !looper::isValidRecordingSpeedFp(-32768)) return false;
  if (!looper::isValidRecordingSpeedFp(65536)  || !looper::isValidRecordingSpeedFp(-65536)) return false;
  if (!looper::isValidRecordingSpeedFp(131072) || !looper::isValidRecordingSpeedFp(-131072)) return false;
  if (looper::isValidRecordingSpeedFp(0) || looper::isValidRecordingSpeedFp(49152)) return false;
  if (looper::isValidRecordingSpeedFp(196608) || looper::isValidRecordingSpeedFp(looper::semitoneCentsToSpeedFp(5, 0, false))) return false;

  // Continuous anti-alias pre-decimation weight
  if (looper::varispeedDecimWeightFp(32768u)  != 0.0f) return false;
  if (looper::varispeedDecimWeightFp(65536u)  != 0.0f) return false;
  if (cfabs(looper::varispeedDecimWeightFp(98304u)  - 0.125f) > 1e-6f) return false;
  if (cfabs(looper::varispeedDecimWeightFp(131072u) - 0.25f)  > 1e-6f) return false;
  if (cfabs(looper::varispeedDecimWeightFp(262144u) - 0.25f)  > 1e-6f) return false;

  // Capstan motor slew & zero-overshoot convergence
  if (looper::motorSlewStepPerSample(0u) != 0) return false;
  if (looper::motorSlewStepPerSample(1u) != 23) return false;
  if (looper::motorSlewStepPerSample(2u) != 7) return false;
  if (looper::motorSlewStepPerSample(3u) != 4) return false;
  if (looper::stepMotorSpeedFp(65536, 0, 0) != 0) return false;
  if (looper::stepMotorSpeedFp(10, 0, 23) != 0) return false;
  if (looper::stepMotorSpeedFp(-10, 0, 23) != 0) return false;
  if (looper::stepMotorSpeedFp(100, 0, 23) != 77) return false;

  // 32-sample linear step-residual micro-splice declicker
  if (looper::applySpliceDeclickResidual(3200, 32u) != 3200) return false;
  if (looper::applySpliceDeclickResidual(3200, 16u) != 1600) return false;
  if (looper::applySpliceDeclickResidual(-3200, 16u) != -1600) return false;
  if (looper::applySpliceDeclickResidual(3200, 0u) != 0) return false;

  // DiskSongV3 high-nibble bit-packing round-trip (selectedAudioTrack & selectedMidiTrack)
  for (uint8_t row = 0; row < 10; row++) {
    for (uint8_t link = 0; link < 2; link++) {
      for (uint8_t mot = 0; mot < 4; mot++) {
        uint8_t encA = (uint8_t)((row & 0x0Fu) | ((link & 1u) << 4) | ((mot & 3u) << 5));
        if ((encA & 0x0Fu) != row || ((encA >> 4) & 1u) != link || ((encA >> 5) & 3u) != mot) {
          return false;
        }
      }
    }
    for (uint8_t ox = 0; ox < 3; ox++) {
      uint8_t encM = (uint8_t)((row & 0x0Fu) | ((ox & 3u) << 4));
      if ((encM & 0x0Fu) != row || ((encM >> 4) & 3u) != ox) {
        return false;
      }
    }
  }
  return true;
}
static_assert(testPhase4VarispeedMotorAndDeclick(), "Phase 4 varispeed, motor inertia, declick & bit-pack tests failed");

// ---- 8. Instrument Resonant TPT SVF (TYPE LP/HP, CUT 0..100 Option A, RES 0..100) & MIDI Map Bijection ----
constexpr looper::SvfGLutTable kTestSvfGLut{};

constexpr float softLimitSvfModel(float x) {
  float ax = (x < 0.0f) ? -x : x;
  if (ax <= 1.8f) return x;
  float u = ax - 1.8f;
  float y = 1.8f + (0.7f * u) / (0.7f + u);
  return (x >= 0.0f) ? y : -y;
}

constexpr bool testInstrumentTptSvfAndMap() {
  // 1. SvfGLutTable strict monotonicity and endpoint prewarped tan(pi * fc / 44100) accuracy
  if (cfabs(kTestSvfGLut.v[0] - 0.00128228f) > 5e-5f) return false;       // 18 Hz
  if (cfabs(kTestSvfGLut.v[64] - 0.04057f) > 5e-4f) return false;         // ~569.2 Hz
  if (cfabs(kTestSvfGLut.v[128] - 3.36933f) > 5e-3f) return false;        // 18 kHz
  for (uint32_t k = 1; k <= looper::SVF_G_LUT_STEPS; k++) {
    if (!(kTestSvfGLut.v[k] > kTestSvfGLut.v[k - 1])) return false;
  }

  // 2. Damping k = 1/Q and Q headroom compensation bounds
  if (cfabs(looper::instFilterDampingK(0u) - 1.41421356f) > 1e-5f) return false;
  if (cfabs(looper::instFilterDampingK(100u) - 0.07f) > 1e-5f) return false;
  if (!(looper::instFilterDampingK(50u) < looper::instFilterDampingK(0u) &&
        looper::instFilterDampingK(100u) < looper::instFilterDampingK(50u))) return false;
  if (cfabs(looper::instFilterQComp(0u) - 1.0f) > 1e-6f) return false;
  if (!(looper::instFilterQComp(100u) > 0.70f && looper::instFilterQComp(100u) < 0.80f)) return false;

  // 3. TPT SVF steady-state LP vs HP response at mid cutoff (index 64 ~569 Hz, RES=0)
  const float g = kTestSvfGLut.v[64];
  const float k = looper::instFilterDampingK(0u);
  const float a1 = 1.0f / (1.0f + g * (g + k));
  const float a2 = g * a1;
  const float a3 = g * a2;

  // DC step input (+1.0): LP converges to ~1.0, HP converges to ~0.0
  float s1 = 0.0f, s2 = 0.0f, lpOut = 0.0f, hpOut = 0.0f;
  for (int n = 0; n < 400; n++) {
    float x = 1.0f;
    float v3 = x - s2;
    float v1 = softLimitSvfModel(a1 * s1 + a2 * v3);
    float v2 = s2 + a2 * s1 + a3 * v3;
    s1 = (v1 + v1) - s1;
    s2 = (v2 + v2) - s2;
    lpOut = v2;
    hpOut = x - k * v1 - v2;
  }
  if (cfabs(lpOut - 1.0f) > 0.02f) return false;
  if (cfabs(hpOut) > 0.02f) return false;

  // Nyquist alternating input (+1, -1, ...): LP attenuates to ~0.0, HP passes ~1.0
  s1 = 0.0f; s2 = 0.0f;
  float maxLpNyq = 0.0f, maxHpNyq = 0.0f;
  for (int n = 0; n < 200; n++) {
    float x = (n & 1) ? -1.0f : 1.0f;
    float v3 = x - s2;
    float v1 = softLimitSvfModel(a1 * s1 + a2 * v3);
    float v2 = s2 + a2 * s1 + a3 * v3;
    s1 = (v1 + v1) - s1;
    s2 = (v2 + v2) - s2;
    if (n >= 160) {
      float aLp = cfabs(v2);
      float aHp = cfabs(x - k * v1 - v2);
      if (aLp > maxLpNyq) maxLpNyq = aLp;
      if (aHp > maxHpNyq) maxHpNyq = aHp;
    }
  }
  if (maxLpNyq > 0.05f) return false;
  if (maxHpNyq < 0.90f) return false;

  // 4. Max resonance (RES=100) bounded stability under full-scale square wave
  const float kMax = looper::instFilterDampingK(100u);
  const float a1r = 1.0f / (1.0f + g * (g + kMax));
  const float a2r = g * a1r;
  const float a3r = g * a2r;
  s1 = 0.0f; s2 = 0.0f;
  for (int n = 0; n < 300; n++) {
    float x = ((n / 38) & 1) ? -1.0f : 1.0f;
    float v3 = x - s2;
    float v1 = softLimitSvfModel(a1r * s1 + a2r * v3);
    float v2 = s2 + a2r * s1 + a3r * v3;
    s1 = (v1 + v1) - s1;
    s2 = (v2 + v2) - s2;
    if (!(v2 > -10.0f && v2 < 10.0f)) return false;
  }

  // 5. Per-instrument shared MIDI CC slot bijection (21 display rows -> unique storage slots 0..20, legacy 0..17 preserved)
  uint32_t seenMask = 0u;
  for (int sharedIdx = 0; sharedIdx < 21; sharedIdx++) {
    int slotOff = (sharedIdx <= 4)  ? sharedIdx
                : (sharedIdx <= 7)  ? (18 + (sharedIdx - 5))
                : (sharedIdx <= 17) ? (sharedIdx - 3)
                : (sharedIdx == 18) ? 16
                : (sharedIdx == 19) ? 17
                                    : 15;
    if (slotOff < 0 || slotOff >= 21) return false;
    if ((seenMask & (1u << slotOff)) != 0u) return false;
    seenMask |= (1u << slotOff);
  }
  if (seenMask != ((1u << 21) - 1u)) return false;
  return true;
}
static_assert(testInstrumentTptSvfAndMap(), "Instrument TPT SVF & MIDI map bijection tests failed");

} // namespace

#ifndef __ARM_EABI__
int main() { return 0; }
#endif
