#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A video player's conversion pass (mpv's default NV12 pass): two planes read at the two
// halves of one varying, as the linker packs two vec2 coordinates, then a 3x3 colour matrix
// and an offset. Each product only feeds a sum, so each is one FMAD with it; z and w iterate
// as a slot of their own, so both reads are the pixel PDS's and no wait remains (25
// instructions before both, 14 with one wait before the split).
// instructions-at-most 12
// waits-at-most 0
varying vec4 texcoord;
uniform sampler2D luma, chroma;
uniform mat3 colormatrix;
uniform vec3 colormatrix_c;

void main()
{
    vec3 yuv = vec3(texture2D(luma, texcoord.xy).r, texture2D(chroma, texcoord.zw).rg);
    gl_FragColor = vec4(colormatrix * yuv + colormatrix_c, 1.0);
}
