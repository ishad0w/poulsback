// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Floats beside an integer, an ivec2 and a Boolean array of their struct, all read at one index: the
// integer selects reach the floats too, whose own reads stay floats.
struct Cell {
    float before;
    int step[4];
    ivec2 pair[4];
    bool lit[4];
    vec2 after;
};
uniform Cell cell;
uniform int k;
varying vec4 v;
void main()
{
    int at = int(clamp(float(k), 0.0, 3.0));
    vec4 c = v * cell.before + vec4(float(cell.step[at]), vec2(cell.pair[at]), cell.after.y);
    gl_FragColor = cell.lit[at] ? c : c * cell.after.x;
}
