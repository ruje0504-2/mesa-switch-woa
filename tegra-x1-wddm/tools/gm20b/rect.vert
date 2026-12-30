#version 460 core
// SPDX-License-Identifier: MIT
out gl_PerVertex { vec4 gl_Position; };

void main()
{
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    // Exercise all four components of position without a depth buffer.
    float w = 1.0 + float(gl_VertexID) * 0.125;
    gl_Position = vec4((p * 2.0 - 1.0) * w, 0.5 * w, w);
}
