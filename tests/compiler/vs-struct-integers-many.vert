#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Forty uniform variables before a struct with an integer array: its layout is still known.
uniform float u0;
uniform float u1;
uniform float u2;
uniform float u3;
uniform float u4;
uniform float u5;
uniform float u6;
uniform float u7;
uniform float u8;
uniform float u9;
uniform float u10;
uniform float u11;
uniform float u12;
uniform float u13;
uniform float u14;
uniform float u15;
uniform float u16;
uniform float u17;
uniform float u18;
uniform float u19;
uniform float u20;
uniform float u21;
uniform float u22;
uniform float u23;
uniform float u24;
uniform float u25;
uniform float u26;
uniform float u27;
uniform float u28;
uniform float u29;
uniform float u30;
uniform float u31;
uniform float u32;
uniform float u33;
uniform float u34;
uniform float u35;
uniform float u36;
uniform float u37;
uniform float u38;
uniform float u39;
struct Level {
    int step[6];
    float scale;
};
uniform Level level;
uniform int k;
attribute vec4 position;
varying vec4 color;

void main()
{
    float sum = 0.0;
    sum += u0 + u1 + u2 + u3 + u4 + u5 + u6 + u7;
    sum += u8 + u9 + u10 + u11 + u12 + u13 + u14 + u15;
    sum += u16 + u17 + u18 + u19 + u20 + u21 + u22 + u23;
    sum += u24 + u25 + u26 + u27 + u28 + u29 + u30 + u31;
    sum += u32 + u33 + u34 + u35 + u36 + u37 + u38 + u39;
    gl_Position = position * level.scale;
    color = vec4(sum, float(level.step[k]), level.scale, 1.0);
}
