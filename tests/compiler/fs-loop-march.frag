// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
// A march along a ray to a sphere in 24 steps at most, each as long as the way that is free. A
// pixel leaves at the surface or far behind it: it stays a loop. instructions-at-most 60
varying vec4 v;
void main()
{
    vec3 ray = normalize(vec3(v.xy, 1.5));
    float way = 0.0;
    for (int i = 0; i < 24; i++) {
        float free = length(ray * way - vec3(0.0, 0.0, 3.0)) - 1.0;
        if (free < 0.01 || way > 8.0)
            break;
        way += free;
    }
    gl_FragColor = vec4(way * 0.125, ray.xy, 1.0);
}
