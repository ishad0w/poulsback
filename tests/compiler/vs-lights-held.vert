#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A loop that an array ends, a longer array read before it, and, with 82 values held for the
// varying alone, a pair read, whose fetch has no four temporaries in a row left: a program that
// links only with both arrays as selects.
// vertex-instructions-at-most 265
uniform bool second;
uniform float limit[4];
uniform float scale[16];
uniform float pair[2];
attribute vec4 position;
varying vec4 color;

void main()
{
    int at = second ? 1 : 0;
    float x = position.x, step = position.y, sum = position.z * scale[at], rounds = 0.0;
    float k0, k1, k2, k3, k4, k5, k6, k7, k8, k9, k10, k11, k12, k13, k14,
        k15, k16, k17, k18, k19, k20, k21, k22, k23, k24, k25, k26, k27, k28, k29, k30, k31,
        k32, k33, k34, k35, k36, k37, k38, k39, k40, k41, k42, k43, k44, k45, k46, k47, k48,
        k49, k50, k51, k52, k53, k54, k55, k56, k57, k58, k59, k60, k61, k62, k63, k64, k65,
        k66, k67, k68, k69, k70, k71, k72, k73, k74, k75, k76, k77, k78, k79, k80, k81;
    for (int i = 0; i < 64; i++) {
        if (rounds >= limit[at])
            break;
        rounds += 1.0;
    }
    x *= step, k0 = x;
    x *= step, k1 = x;
    x *= step, k2 = x;
    x *= step, k3 = x;
    x *= step, k4 = x;
    x *= step, k5 = x;
    x *= step, k6 = x;
    x *= step, k7 = x;
    x *= step, k8 = x;
    x *= step, k9 = x;
    x *= step, k10 = x;
    x *= step, k11 = x;
    x *= step, k12 = x;
    x *= step, k13 = x;
    x *= step, k14 = x;
    x *= step, k15 = x;
    x *= step, k16 = x;
    x *= step, k17 = x;
    x *= step, k18 = x;
    x *= step, k19 = x;
    x *= step, k20 = x;
    x *= step, k21 = x;
    x *= step, k22 = x;
    x *= step, k23 = x;
    x *= step, k24 = x;
    x *= step, k25 = x;
    x *= step, k26 = x;
    x *= step, k27 = x;
    x *= step, k28 = x;
    x *= step, k29 = x;
    x *= step, k30 = x;
    x *= step, k31 = x;
    x *= step, k32 = x;
    x *= step, k33 = x;
    x *= step, k34 = x;
    x *= step, k35 = x;
    x *= step, k36 = x;
    x *= step, k37 = x;
    x *= step, k38 = x;
    x *= step, k39 = x;
    x *= step, k40 = x;
    x *= step, k41 = x;
    x *= step, k42 = x;
    x *= step, k43 = x;
    x *= step, k44 = x;
    x *= step, k45 = x;
    x *= step, k46 = x;
    x *= step, k47 = x;
    x *= step, k48 = x;
    x *= step, k49 = x;
    x *= step, k50 = x;
    x *= step, k51 = x;
    x *= step, k52 = x;
    x *= step, k53 = x;
    x *= step, k54 = x;
    x *= step, k55 = x;
    x *= step, k56 = x;
    x *= step, k57 = x;
    x *= step, k58 = x;
    x *= step, k59 = x;
    x *= step, k60 = x;
    x *= step, k61 = x;
    x *= step, k62 = x;
    x *= step, k63 = x;
    x *= step, k64 = x;
    x *= step, k65 = x;
    x *= step, k66 = x;
    x *= step, k67 = x;
    x *= step, k68 = x;
    x *= step, k69 = x;
    x *= step, k70 = x;
    x *= step, k71 = x;
    x *= step, k72 = x;
    x *= step, k73 = x;
    x *= step, k74 = x;
    x *= step, k75 = x;
    x *= step, k76 = x;
    x *= step, k77 = x;
    x *= step, k78 = x;
    x *= step, k79 = x;
    x *= step, k80 = x;
    x *= step, k81 = x;
    sum *= pair[at];
    sum = (sum + k81) * step;
    sum = (sum + k80) * step;
    sum = (sum + k79) * step;
    sum = (sum + k78) * step;
    sum = (sum + k77) * step;
    sum = (sum + k76) * step;
    sum = (sum + k75) * step;
    sum = (sum + k74) * step;
    sum = (sum + k73) * step;
    sum = (sum + k72) * step;
    sum = (sum + k71) * step;
    sum = (sum + k70) * step;
    sum = (sum + k69) * step;
    sum = (sum + k68) * step;
    sum = (sum + k67) * step;
    sum = (sum + k66) * step;
    sum = (sum + k65) * step;
    sum = (sum + k64) * step;
    sum = (sum + k63) * step;
    sum = (sum + k62) * step;
    sum = (sum + k61) * step;
    sum = (sum + k60) * step;
    sum = (sum + k59) * step;
    sum = (sum + k58) * step;
    sum = (sum + k57) * step;
    sum = (sum + k56) * step;
    sum = (sum + k55) * step;
    sum = (sum + k54) * step;
    sum = (sum + k53) * step;
    sum = (sum + k52) * step;
    sum = (sum + k51) * step;
    sum = (sum + k50) * step;
    sum = (sum + k49) * step;
    sum = (sum + k48) * step;
    sum = (sum + k47) * step;
    sum = (sum + k46) * step;
    sum = (sum + k45) * step;
    sum = (sum + k44) * step;
    sum = (sum + k43) * step;
    sum = (sum + k42) * step;
    sum = (sum + k41) * step;
    sum = (sum + k40) * step;
    sum = (sum + k39) * step;
    sum = (sum + k38) * step;
    sum = (sum + k37) * step;
    sum = (sum + k36) * step;
    sum = (sum + k35) * step;
    sum = (sum + k34) * step;
    sum = (sum + k33) * step;
    sum = (sum + k32) * step;
    sum = (sum + k31) * step;
    sum = (sum + k30) * step;
    sum = (sum + k29) * step;
    sum = (sum + k28) * step;
    sum = (sum + k27) * step;
    sum = (sum + k26) * step;
    sum = (sum + k25) * step;
    sum = (sum + k24) * step;
    sum = (sum + k23) * step;
    sum = (sum + k22) * step;
    sum = (sum + k21) * step;
    sum = (sum + k20) * step;
    sum = (sum + k19) * step;
    sum = (sum + k18) * step;
    sum = (sum + k17) * step;
    sum = (sum + k16) * step;
    sum = (sum + k15) * step;
    sum = (sum + k14) * step;
    sum = (sum + k13) * step;
    sum = (sum + k12) * step;
    sum = (sum + k11) * step;
    sum = (sum + k10) * step;
    sum = (sum + k9) * step;
    sum = (sum + k8) * step;
    sum = (sum + k7) * step;
    sum = (sum + k6) * step;
    sum = (sum + k5) * step;
    sum = (sum + k4) * step;
    sum = (sum + k3) * step;
    sum = (sum + k2) * step;
    sum = (sum + k1) * step;
    sum = (sum + k0) * step;
    gl_Position = vec4(rounds, position.yzw);
    color = vec4(sum, sum, sum, x);
}
