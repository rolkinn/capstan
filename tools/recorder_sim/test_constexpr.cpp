// test_constexpr.cpp — Compile-time C++17 unit tests evaluated by arm-none-eabi-g++
// Validates production headers (src/config.h, src/sin_lut.h, src/sampler_file_pool.h)
// without requiring a host simulator or hardware board.
#include "../../src/config.h"
#include "../../src/sin_lut.h"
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

} // namespace

#ifndef __ARM_EABI__
int main() { return 0; }
#endif
