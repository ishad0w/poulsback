// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A read-only array read in a loop NIR unrolls: constant memory, not trees.
varying vec4 v;
void main()
{
    vec4 pal[16];
    pal[0] = vec4(0.00, 0.10, 0.20, 1.0);
    pal[1] = vec4(0.05, 0.15, 0.25, 0.9);
    pal[2] = vec4(0.10, 0.20, 0.30, 0.8);
    pal[3] = vec4(0.15, 0.25, 0.35, 0.7);
    pal[4] = vec4(0.20, 0.30, 0.40, 0.6);
    pal[5] = vec4(0.25, 0.35, 0.45, 0.5);
    pal[6] = vec4(0.30, 0.40, 0.50, 0.4);
    pal[7] = vec4(0.35, 0.45, 0.55, 0.3);
    pal[8] = vec4(0.40, 0.50, 0.60, 0.2);
    pal[9] = vec4(0.45, 0.55, 0.65, 0.1);
    pal[10] = vec4(0.50, 0.60, 0.70, 0.0);
    pal[11] = vec4(0.55, 0.65, 0.75, 0.1);
    pal[12] = vec4(0.60, 0.70, 0.80, 0.2);
    pal[13] = vec4(0.65, 0.75, 0.85, 0.3);
    pal[14] = vec4(0.70, 0.80, 0.90, 0.4);
    pal[15] = vec4(0.75, 0.85, 0.95, 0.5);
    int base = int(clamp(v.x, 0.0, 1.0) * 12.0);
    vec4 c = vec4(0.0);
    for (int k = 0; k < 4; k++)
        c += pal[base + k];
    gl_FragColor = c * 0.25;
}
