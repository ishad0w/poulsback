// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// dEQP-GLES2 struct.uniform.nested_struct_array_dynamic_index_fragment's body: an integer
// member of a 17-dword struct and float members at nested dynamic indexes.
// instructions-at-most 149
struct T { float a; vec2 b[2]; };
struct S { float a; T b[3]; int c; };
uniform S s[2];
uniform int ui_zero;
uniform int ui_one;
uniform int ui_two;
varying vec4 v;
void main() {
  float r = (s[0].b[ui_one].b[ui_one-1].x + s[ui_one].b[ui_two].b[ui_zero+1].y) * s[0].b[0].a;
  float g = s[ui_two-1].b[ui_two-2].b[ui_zero].y * s[0].b[ui_two].a * s[ui_one].b[2].a;
  float b = (s[ui_zero].b[ui_one+1].b[1].y + s[0].b[ui_one*ui_one].b[0].y + s[ui_one].a) * s[0].b[ui_two-ui_one].a;
  float a = float(s[ui_zero].c) + s[ui_one-ui_zero].b[ui_two].a - s[ui_zero+ui_one].b[ui_two-ui_one].a;
  gl_FragColor = vec4(r, g, b, a) * v;
}
