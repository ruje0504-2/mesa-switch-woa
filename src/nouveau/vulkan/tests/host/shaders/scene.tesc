/* SPDX-License-Identifier: MIT */
#version 460
layout(vertices = 3) out;
layout(location = 0) in vec4 in_uv[];
layout(location = 1) in vec4 in_color[];
layout(location = 0) out vec4 out_uv[];
layout(location = 1) out vec4 out_color[];
layout(set = 0, binding = 2, std140) uniform Material { vec4 c[32]; } material;

void main()
{
   gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
   out_uv[gl_InvocationID] = in_uv[gl_InvocationID];
   out_color[gl_InvocationID] = in_color[gl_InvocationID];
   gl_TessLevelOuter[0] = material.c[5].x;
   gl_TessLevelOuter[1] = material.c[5].y;
   gl_TessLevelOuter[2] = material.c[5].z;
   gl_TessLevelInner[0] = material.c[5].w;
}
