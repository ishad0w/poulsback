// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// Derivatives of gl_FragCoord, then per-pixel conditionals on them (flattened to selects):
// the shape of piglit fs-dfdx-accuracy and fs-dfdy-accuracy over operands that are linear in
// the window, where the one derivative a quad takes is every pixel's own.
void main()
{
    float x = gl_FragCoord.x;
    float y = gl_FragCoord.y;
    float dxdx = dFdx(x + 0.25 * y);
    float dydy = dFdy(y - 0.5 * x);
    if (distance(dxdx, 1.0) > 1.0e-3)
        gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0);
    else if (distance(dydy, 1.0) > 1.0e-3)
        gl_FragColor = vec4(0.0, 0.0, 1.0, 1.0);
    else
        gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
