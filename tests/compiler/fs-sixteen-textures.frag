// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

// A read on each of sixteen textures, the most that a program may link with and more than the pixel
// PDS reads directly.
// instructions-at-least 1
uniform sampler2D s[16];
varying vec2 v;

void main()
{
    gl_FragColor = texture2D(s[0], v) + texture2D(s[1], v) + texture2D(s[2], v) +
                   texture2D(s[3], v) + texture2D(s[4], v) + texture2D(s[5], v) +
                   texture2D(s[6], v) + texture2D(s[7], v) + texture2D(s[8], v) +
                   texture2D(s[9], v) + texture2D(s[10], v) + texture2D(s[11], v) +
                   texture2D(s[12], v) + texture2D(s[13], v) + texture2D(s[14], v) +
                   texture2D(s[15], v);
}
