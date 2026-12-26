#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// 4.0 keeps the argument above 0 for every input that tests/unit/test_fs_nir.cpp draws.
varying vec4 color;
uniform vec4 bias;
uniform vec4 scale;
void main() { gl_FragColor = inversesqrt(4.0 + color - bias) * scale; }
