// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Integer and Boolean tables cannot be fetched (the copy holds the buffer's raw bits, the upload
// converts only SA words): selects among direct reads of the elements.
uniform int steps[8];
uniform bool flags[6];
uniform int k;
varying vec4 v;
void main()
{
    vec4 c = v * float(steps[k]);
    if (flags[k])
        c = c.wzyx;
    gl_FragColor = c;
}
