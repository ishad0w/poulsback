// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Integer division (nir_lowering.h sgx535_nir_lower_idiv, the one lowering both stages run):
// exact quotients truncated toward zero for either sign, against NIR, over the fixture's random
// varyings; 49 / 7 and -49 / 7 are the reciprocal's worst cases.
// instructions-at-most 200
varying vec4 v;
void main()
{
    int a = int(v.x * 300.0), b = int(v.y * 20.0) + (v.y < 0.0 ? -1 : 1);
    int q = a / b, r = a - q * b;
    int e = 49 / int(v.z * 0.0 + 7.0), f = -49 / int(v.w * 0.0 + 7.0);
    gl_FragColor = vec4(float(q) / 512.0 + 0.5, float(r) / 64.0 + 0.5, float(e + f) + 0.25, 1.0);
}
