// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// 31 uniform vec4 read at constant indices, each with a literal of its own: 124 dwords, the
// scale and 31 literals do not fit SA, so the dwords read least come from the draw's copy of
// the constant buffer.
uniform vec4 table[31];
uniform float scale;
varying vec4 v;
void main()
{
    vec4 sum = v * scale;
    sum += table[0] * 0.310;
    sum += table[1] * 0.323;
    sum += table[2] * 0.336;
    sum += table[3] * 0.349;
    sum += table[4] * 0.362;
    sum += table[5] * 0.375;
    sum += table[6] * 0.388;
    sum += table[7] * 0.401;
    sum += table[8] * 0.414;
    sum += table[9] * 0.427;
    sum += table[10] * 0.440;
    sum += table[11] * 0.453;
    sum += table[12] * 0.466;
    sum += table[13] * 0.479;
    sum += table[14] * 0.492;
    sum += table[15] * 0.505;
    sum += table[16] * 0.518;
    sum += table[17] * 0.531;
    sum += table[18] * 0.544;
    sum += table[19] * 0.557;
    sum += table[20] * 0.570;
    sum += table[21] * 0.583;
    sum += table[22] * 0.596;
    sum += table[23] * 0.609;
    sum += table[24] * 0.622;
    sum += table[25] * 0.635;
    sum += table[26] * 0.648;
    sum += table[27] * 0.661;
    sum += table[28] * 0.674;
    sum += table[29] * 0.687;
    sum += table[30] * 0.700;
    gl_FragColor = sum * 0.03125;
}
