#version 120
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

varying vec3 across;
void main()
{
    gl_FragColor = vec4(across, 1.0);
}
