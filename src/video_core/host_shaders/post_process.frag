// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

layout (location = 0) in vec2 uv;
layout (location = 0) out vec4 color;

layout (binding = 0) uniform sampler2D texSampler;

layout (push_constant) uniform settings {
    float gamma;
    bool hdr;
    bool srgb_input;
} pp;

// ---------------------------------------------------------------------------
// Transfer function derived from PS4 DCE decompilation:
//   - gamma is clamped to [0.1, 2.0]
//   - encode: a = g / 2.4, x0 = 0.0031308  (sRGB-exact path)
//   - offset computed for C1 continuity at x0, not hardcoded 0.055
//   - piecewise: linear below x0 (slope = y0/x0), power above
// ---------------------------------------------------------------------------

float transfer_offset(float a, float x0) {
    if (a >= 1.0) {
        return (a - 1.0) * x0;
    }
    return 1.0 / (1.0 / ((1.0 - a) * pow(x0, a)) - 1.0);
}

float transfer_y0(float a, float x0, float off) {
    if (a >= 1.0) {
        return pow((x0 + off) / (off + 1.0), a);
    }
    return (off + 1.0) * pow(x0, a) - off;
}

vec3 transfer(float a, float x0, vec3 x) {
    float off = transfer_offset(a, x0);
    float y0  = transfer_y0(a, x0, off);
    float slope = y0 / x0;

    vec3 xc = max(x, 0.0);          // guard pow() from negative/NaN
    vec3 lo = slope * xc;

    vec3 hi;
    if (a >= 1.0) {
        hi = pow((xc + off) / (off + 1.0), vec3(a));
    } else {
        hi = (off + 1.0) * pow(xc, vec3(a)) - off;
    }

    return mix(lo, hi, greaterThanEqual(xc, vec3(x0)));
}

// linear -> display-encoded (REGA MMA)
vec3 gamma_encode(vec3 rgb) {
    float g = clamp(pp.gamma, 0.1, 2.0);
    // sRGB-exact path: a = g / 2.4, threshold on linear input
    return transfer(g / 2.4, 0.0031308, rgb);
}

// sRGB-encoded -> linear (DEGAMMA, inverse of encode at unit gamma)
vec3 gamma_decode(vec3 rgb) {
    // a = 2.4 > 1, threshold on encoded side ? 12.92 * 0.0031308
    return transfer(2.4, 0.04045, rgb);
}

void main() {
    vec4 color_linear = texture(texSampler, uv);
    if (pp.hdr) {
        color = color_linear;
    } else {
        if (pp.srgb_input) color_linear.rgb = gamma_decode(color_linear.rgb);
        color = vec4(gamma_encode(color_linear.rgb), color_linear.a);
    }
}
