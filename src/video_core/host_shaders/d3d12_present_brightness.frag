// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The present blit with output brightness (d3d12_output_brightness.h): the image raised to a
// power below 1, so the dark tones a TV shows as black come up while black and white stay.

#version 450 core

layout(binding = 0) uniform sampler2D tex;

layout(push_constant) uniform PushConstants {
    layout(offset = 16) float exponent;
};

layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 color;

void main() {
    const vec4 texel = textureLod(tex, texcoord, 0);
    color = vec4(pow(clamp(texel.rgb, vec3(0.0), vec3(1.0)), vec3(exponent)), texel.a);
}
