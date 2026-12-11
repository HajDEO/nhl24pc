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
    float hdr_gain;
    float hdr_peak;
} pp;

const float cutoff = 0.0031308, a = 1.055, b = 0.055, d = 12.92;
vec3 gamma(vec3 rgb) {
    return mix(
        a * pow(rgb, vec3(1.0 / (2.4 + 1.0 - pp.gamma))) - b,
        d * rgb / pp.gamma,
        lessThan(rgb, vec3(cutoff))
    );
}

// Exact inverse of gamma() at unit gamma, for buffers that are sRGB encoded but must be sampled
// through a UNORM view because Vulkan has no sRGB variant of the 10-bit format.
vec3 degamma(vec3 rgb) {
    return mix(
        pow(max(rgb + b, 0.0) / a, vec3(2.4)),
        rgb / d,
        lessThan(rgb, vec3(d * cutoff))
    );
}

// SMPTE ST 2084 (PQ), 1.0 = 10000 nits.
const float m1 = 0.1593017578125, m2 = 78.84375;
const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
vec3 pq_to_linear(vec3 pq) {
    vec3 p = pow(clamp(pq, 0.0, 1.0), vec3(1.0 / m2));
    return pow(max(p - c1, 0.0) / (c2 - c3 * p), vec3(1.0 / m1));
}
vec3 linear_to_pq(vec3 lin) {
    vec3 y = pow(clamp(lin, 0.0, 1.0), vec3(m1));
    return pow((c1 + c2 * y) / (1.0 + c3 * y), vec3(m2));
}

// Rolls highlights above 65% of the display peak off towards the peak (a shoulder with unit
// slope at the knee), scaling the colour by its brightest channel so the hue is kept.
vec3 roll_off(vec3 nits, float peak) {
    float m = max(nits.r, max(nits.g, nits.b));
    float knee = 0.65 * peak;
    if (m <= knee) {
        return nits;
    }
    float room = peak - knee;
    float x = m - knee;
    return nits * ((knee + room * x / (x + room)) / m);
}

void main() {
    vec4 color_linear = texture(texSampler, uv);
    if (pp.hdr) {
        // HDR frames are already PQ encoded; the brightness gain scales them in linear light,
        // then highlights are fitted to the display's peak.
        if (pp.hdr_gain != 1.0 || pp.hdr_peak > 0.0) {
            vec3 nits = pq_to_linear(color_linear.rgb) * (10000.0 * pp.hdr_gain);
            if (pp.hdr_peak > 0.0) {
                nits = roll_off(nits, pp.hdr_peak);
            }
            color_linear.rgb = linear_to_pq(nits / 10000.0);
        }
        color = color_linear;
    } else {
        if (pp.srgb_input) color_linear.rgb = degamma(color_linear.rgb);
        color = vec4(gamma(color_linear.rgb), color_linear.a);
    }
}
