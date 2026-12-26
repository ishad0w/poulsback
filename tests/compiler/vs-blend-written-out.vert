// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT
/* A size that grows from 1 and a place blended as a * (1 - t) + b * t, both of which Mesa turns into
 * flrp: 21 instructions while only the adapter lowers flrp, and 23 when the state tracker's options
 * have lower_flrp32 too. So its options and the adapter's are two sets (vertex_nir_adapter.c). */
// vertex-instructions-at-most 21
uniform vec2 from, to, grown;
uniform float t;
varying vec4 v;
void main()
{
    v = gl_MultiTexCoord0;
    vec2 size = 1.0 + (grown - 1.0) * t;
    vec2 place = from * (1.0 - t) + to * t;
    gl_Position = vec4(gl_Vertex.xy * size + place, gl_Vertex.zw);
}
