// sampler_file_pool.h — 128-slot deduplicated filename pool for the 8x48 WAV Sampler
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "config.h"

namespace looper {

constexpr int NUM_SAMPLER_FILE_POOL = 128;
constexpr int SAMPLER_POOL_NUM_KEYS = 48;
constexpr int SAMPLER_POOL_KEY_MAX  = 44;

// Replaces char samplerKeyFile[8][48][44] (16,896 B DTCM) with a 128-slot deduplicated
// string pool (5,632 B) + 8x48 1-byte indices (384 B) = 6,016 B (saves 10,880 B DTCM).
// Code 0 = unassigned (so BSS zero-init starts cleanly unassigned); 1..128 = pool[code - 1].
struct SamplerFilePool {
  char pool[NUM_SAMPLER_FILE_POOL][SAMPLER_POOL_KEY_MAX];
  uint8_t keyCode[NUM_INSTRUMENTS][SAMPLER_POOL_NUM_KEYS];

  static constexpr bool strEq(const char *a, const char *b) {
    for (int i = 0; i < SAMPLER_POOL_KEY_MAX; i++) {
      if (a[i] != b[i]) return false;
      if (a[i] == '\0') return true;
    }
    return true;
  }

  static constexpr void copyTruncated(char dst[SAMPLER_POOL_KEY_MAX], const char *src) {
    int i = 0;
    if (src) {
      while (i < SAMPLER_POOL_KEY_MAX - 1 && src[i] != '\0') {
        dst[i] = src[i];
        i++;
      }
    }
    while (i < SAMPLER_POOL_KEY_MAX) {
      dst[i++] = '\0';
    }
  }

  constexpr void clearAll() {
    for (int p = 0; p < NUM_SAMPLER_FILE_POOL; p++) {
      for (int c = 0; c < SAMPLER_POOL_KEY_MAX; c++) {
        pool[p][c] = '\0';
      }
    }
    for (int i = 0; i < NUM_INSTRUMENTS; i++) {
      for (int k = 0; k < SAMPLER_POOL_NUM_KEYS; k++) {
        keyCode[i][k] = 0u;
      }
    }
  }

  constexpr void clearSlot(int instIdx) {
    if ((unsigned)instIdx >= (unsigned)NUM_INSTRUMENTS) return;
    for (int k = 0; k < SAMPLER_POOL_NUM_KEYS; k++) {
      keyCode[instIdx][k] = 0u;
    }
  }

  constexpr void clearKey(int instIdx, int keyIdx) {
    if ((unsigned)instIdx >= (unsigned)NUM_INSTRUMENTS ||
        (unsigned)keyIdx >= (unsigned)SAMPLER_POOL_NUM_KEYS) {
      return;
    }
    keyCode[instIdx][keyIdx] = 0u;
  }

  constexpr void copySlot(int dstInst, int srcInst) {
    if ((unsigned)dstInst >= (unsigned)NUM_INSTRUMENTS ||
        (unsigned)srcInst >= (unsigned)NUM_INSTRUMENTS ||
        dstInst == srcInst) {
      return;
    }
    for (int k = 0; k < SAMPLER_POOL_NUM_KEYS; k++) {
      keyCode[dstInst][k] = keyCode[srcInst][k];
    }
  }

  constexpr const char *get(int instIdx, int keyIdx) const {
    if ((unsigned)instIdx >= (unsigned)NUM_INSTRUMENTS ||
        (unsigned)keyIdx >= (unsigned)SAMPLER_POOL_NUM_KEYS) {
      return "";
    }
    uint8_t code = keyCode[instIdx][keyIdx];
    if (code == 0u || code > (uint8_t)NUM_SAMPLER_FILE_POOL) return "";
    return pool[code - 1u];
  }

  constexpr bool isPoolIdxReferenced(int poolIdx) const {
    if ((unsigned)poolIdx >= (unsigned)NUM_SAMPLER_FILE_POOL) return false;
    const uint8_t code = (uint8_t)(poolIdx + 1);
    for (int i = 0; i < NUM_INSTRUMENTS; i++) {
      for (int k = 0; k < SAMPLER_POOL_NUM_KEYS; k++) {
        if (keyCode[i][k] == code) return true;
      }
    }
    return false;
  }

  constexpr int activeCount() const {
    uint32_t usedMask[4] = {};
    for (int i = 0; i < NUM_INSTRUMENTS; i++) {
      for (int k = 0; k < SAMPLER_POOL_NUM_KEYS; k++) {
        uint8_t c = keyCode[i][k];
        if (c > 0u && c <= (uint8_t)NUM_SAMPLER_FILE_POOL) {
          uint8_t p = (uint8_t)(c - 1u);
          usedMask[p >> 5] |= (1u << (p & 31u));
        }
      }
    }
    int count = 0;
    for (int p = 0; p < NUM_SAMPLER_FILE_POOL; p++) {
      if ((usedMask[p >> 5] & (1u << (p & 31u))) != 0u) count++;
    }
    return count;
  }

  constexpr bool set(int instIdx, int keyIdx, const char *name) {
    if ((unsigned)instIdx >= (unsigned)NUM_INSTRUMENTS ||
        (unsigned)keyIdx >= (unsigned)SAMPLER_POOL_NUM_KEYS) {
      return false;
    }
    // Copy caller string first so self-aliasing (name pointing into pool[]) is always safe
    char clean[SAMPLER_POOL_KEY_MAX] = {};
    copyTruncated(clean, name);
    if (clean[0] == '\0') {
      keyCode[instIdx][keyIdx] = 0u;
      return true;
    }

    // Temporarily release current key binding so sole-owner slots can be reclaimed in-place
    const uint8_t prevCode = keyCode[instIdx][keyIdx];
    keyCode[instIdx][keyIdx] = 0u;

    // Single pass over keyCode[8][48] to build O(1) active-reference bitmask
    uint32_t usedMask[4] = {};
    for (int i = 0; i < NUM_INSTRUMENTS; i++) {
      for (int k = 0; k < SAMPLER_POOL_NUM_KEYS; k++) {
        uint8_t c = keyCode[i][k];
        if (c > 0u && c <= (uint8_t)NUM_SAMPLER_FILE_POOL) {
          uint8_t p = (uint8_t)(c - 1u);
          usedMask[p >> 5] |= (1u << (p & 31u));
        }
      }
    }

    // 1. Deduplicate against actively referenced slots (exact case match preserves display name)
    for (int p = 0; p < NUM_SAMPLER_FILE_POOL; p++) {
      const bool ref = (usedMask[p >> 5] & (1u << (p & 31u))) != 0u;
      if (ref && pool[p][0] != '\0' && strEq(pool[p], clean)) {
        keyCode[instIdx][keyIdx] = (uint8_t)(p + 1);
        return true;
      }
    }

    // 2. Reclaim an unreferenced slot (prefer one already holding the exact string)
    int freeSlot = -1;
    for (int p = 0; p < NUM_SAMPLER_FILE_POOL; p++) {
      const bool ref = (usedMask[p >> 5] & (1u << (p & 31u))) != 0u;
      if (!ref) {
        if (pool[p][0] != '\0' && strEq(pool[p], clean)) {
          keyCode[instIdx][keyIdx] = (uint8_t)(p + 1);
          return true;
        }
        if (freeSlot < 0) freeSlot = p;
      }
    }

    if (freeSlot >= 0) {
      for (int c = 0; c < SAMPLER_POOL_KEY_MAX; c++) {
        pool[freeSlot][c] = clean[c];
      }
      keyCode[instIdx][keyIdx] = (uint8_t)(freeSlot + 1);
      return true;
    }

    // Pool genuinely full across other keys: preserve existing binding intact
    keyCode[instIdx][keyIdx] = prevCode;
    return false;
  }
};

static_assert(sizeof(SamplerFilePool) ==
                  (size_t)(NUM_SAMPLER_FILE_POOL * SAMPLER_POOL_KEY_MAX +
                           NUM_INSTRUMENTS * SAMPLER_POOL_NUM_KEYS),
              "SamplerFilePool layout must stay compact (6,016 B)");

} // namespace looper
