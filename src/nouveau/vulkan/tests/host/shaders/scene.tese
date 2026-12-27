/* SPDX-License-Identifier: MIT */
#version 460
#ifdef ODD
layout(triangles, fractional_odd_spacing, cw) in;
#else
layout(triangles, equal_spacing, ccw) in;
#endif
layout(location = 0) in vec4 in_uv[];
layout(location = 1) in vec4 in_color[];
layout(location = 0) out vec4 out_uv;
layout(location = 1) out vec4 out_color;
layout(set = 0, binding = 0, std140) uniform Frame { vec4 c[64]; } frame;

#define AT(v) (gl_TessCoord.x * v[0] + gl_TessCoord.y * v[1] + gl_TessCoord.z * v[2])

void main()
{
   const vec4 pos = gl_TessCoord.x * gl_in[0].gl_Position + gl_TessCoord.y * gl_in[1].gl_Position +
                    gl_TessCoord.z * gl_in[2].gl_Position;
   gl_Position = pos + frame.c[8];
   out_uv = AT(in_uv);
   out_color = AT(in_color);
}
