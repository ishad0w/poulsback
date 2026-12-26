// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A loop that runs while its float counter equals a per-pixel value, so for one round at most,
// under a per-pixel if. It unrolls to that round (fs_nir.c bound_one_body); left a loop, the
// program is refused for its per-pixel branch.
// instructions-at-most 25
varying vec4 v;
void main()
{
    vec4 colour = v;
    float level = floor(v.x * 2.0);
    if (v.y > 0.0) {
        for (float i = 0.0; i == level; i += 1.0)
            colour = colour * v.wzyx + 0.25;
    }
    gl_FragColor = colour;
}
