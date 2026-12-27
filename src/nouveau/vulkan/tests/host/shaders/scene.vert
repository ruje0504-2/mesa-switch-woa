/* SPDX-License-Identifier: MIT */
#version 460
/* Shaped like translated D3D shaders: vec4 arrays in uniform buffers, one
 * indexed constant range and a couple of interpolants. */
layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec4 in_uv;

#ifdef PUSH_CONSTANTS
layout(push_constant) uniform PC { vec4 c[4]; } pc;
#endif
layout(set = 0, binding = 0, std140) uniform Frame { vec4 c[64]; } frame;
layout(set = 0, binding = 1, std140) uniform Object { vec4 c[64]; } object;

layout(location = 0) out vec4 out_uv;
layout(location = 1) out vec4 out_color;

void main()
{
   vec4 world = vec4(dot(object.c[0], in_pos), dot(object.c[1], in_pos),
                     dot(object.c[2], in_pos), 1.0);
   gl_Position = vec4(dot(frame.c[0], world), dot(frame.c[1], world),
                      dot(frame.c[2], world), dot(frame.c[3], world));
   out_uv = in_uv * object.c[4] + object.c[5];
   out_color = object.c[6 + (int(in_uv.w) & 7)];
#ifdef PUSH_CONSTANTS
   out_color += pc.c[0];
#endif
}
