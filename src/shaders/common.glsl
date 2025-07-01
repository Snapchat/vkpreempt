/*
 * Copyright 2025 Snap Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#include "simplexnoise.glsl"

float compute_val(vec2 uv, float time, uint iterations) {
  float result = 0.0;
  float amplitude = 0.5;
  float frequency = 2.0;
  for (int i = 0; i < iterations; ++i) {
    result += snoise((uv + time) * 10.0 * frequency) * amplitude; 
    amplitude *= 0.5;
    frequency *= 2.0;
  }
  return result;
}
