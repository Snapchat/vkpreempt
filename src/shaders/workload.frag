/*
 * Copyright 2025 Snap Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#version 450

#extension GL_GOOGLE_include_directive : enable

#include "common.glsl"

layout(push_constant) uniform PushConstants {
    uint cell_count;
    uint loop_count;
    float time;
    float width;
    float height;
} pc;

layout(location = 0) out vec4 color;

void main() {
  color = vec4(
    vec3(compute_val(
      gl_FragCoord.xy / vec2(pc.width, pc.height),
      pc.time,
      pc.loop_count
    )),
    1.0);
}
