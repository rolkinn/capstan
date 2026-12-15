// sin_lut.h — Compile-time 1024-point quarter-folded minimax sine lookup table
#pragma once
#include <stdint.h>
#include "config.h"

namespace looper {

constexpr uint32_t INST_LUT_BITS = 10;
constexpr uint32_t INST_LUT_SIZE = 1u << INST_LUT_BITS;
constexpr uint32_t INST_LUT_MASK = INST_LUT_SIZE - 1;

struct SinLutTable {
  float v[INST_LUT_SIZE];

  static constexpr float evalUnitTurn(float turn) {
    // Fold turn in [0, 1) into [-0.5, 0.5)
    float t = (turn >= 0.5f) ? (turn - 1.0f) : turn;
    if (t > 0.25f) t = 0.5f - t;
    else if (t < -0.25f) t = -0.5f - t;
    float u = t * 6.28318530718f;
    float u2 = u * u;
    return u * (1.0f + u2 * (-0.1666666664f + u2 * (0.0083333315f + u2 * (-0.0001984090f + 0.0000027526f * u2))));
  }

  constexpr SinLutTable() : v{} {
    for (uint32_t i = 0; i < INST_LUT_SIZE; i++) {
      v[i] = evalUnitTurn((float)i * (1.0f / (float)INST_LUT_SIZE));
    }
  }
};

} // namespace looper
