// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// Loops of a uniform bound inside a per-pixel guard: the ordinary lowering refuses the guard, and
// the program compiles with the guard as per-pixel flow. instructions-at-most 53
uniform int n;
void main() {
  vec4 v = vec4(1.0, 2.0, 3.0, 4.0);
  if (gl_TexCoord[0].x > 0.0) {
    for (int i = 0; i < n; ++i)
      for (int j = 0; j < n; ++j) {
        float a = v.x; v.x = v.y; v.y = a; v.z += 1.0;
      }
  }
  gl_FragColor = v;
}
