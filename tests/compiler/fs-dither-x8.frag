#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A video player's output pass (mpv's second pass with its default dither): the converted
// picture read from an FBO, alpha set to one, then an ordered dither from a 64x64 threshold
// texture at the window position before the rounding to 8 bits. On a window without alpha
// (an X8 target) no epilogue reads the alpha, so the alpha-dead body skips its dither (a sum,
// the floor's two instructions and the scale) and keeps R, G and B bit for bit.
// instructions-at-most 32
// alpha-dead-saves-at-least 4
varying vec2 texcoord0;
uniform sampler2D picture;
uniform sampler2D threshold;

void main()
{
    vec4 colour = texture2D(picture, texcoord0);
    colour.a = 1.0;
    vec2 at = vec2(gl_FragCoord.x, 800.0 - gl_FragCoord.y) / 64.0;
    float t = texture2D(threshold, at).r;
    gl_FragColor = floor(colour * 255.0 + t + 0.5 / 4096.0) / 255.0;
}
