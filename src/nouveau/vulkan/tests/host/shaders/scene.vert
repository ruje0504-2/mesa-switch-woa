/* SPDX-License-Identifier: MIT */
#version 460
#ifdef LAYER
#extension GL_ARB_shader_viewport_layer_array : require
#endif
/* Shaped like translated D3D shaders: vec4 arrays in uniform buffers, one
 * indexed constant range and a couple of interpolants. */
layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec4 in_uv;

#ifdef PUSH_CONSTANTS
layout(push_constant) uniform PC { vec4 c[4]; } pc;
#endif
layout(set = 0, binding = 0, std140) uniform Frame { vec4 c[64]; } frame;
layout(set = 0, binding = 1, std140) uniform Object { vec4 c[64]; } object;
#ifdef MATERIAL
layout(set = 0, binding = 2, std140) uniform Material { vec4 c[32]; } material;
#endif

#ifdef STREAM_OUT
layout(xfb_buffer = 1, xfb_stride = 48) out;
layout(location = 0, xfb_buffer = 1, xfb_offset = 16) out vec4 out_uv;
layout(location = 1, xfb_buffer = 1, xfb_offset = 32) out vec4 out_color;
#else
layout(location = 0) out vec4 out_uv;
layout(location = 1) out vec4 out_color;
#endif
#ifdef PLANES
out gl_PerVertex {
   vec4 gl_Position;
   float gl_ClipDistance[3];
   float gl_CullDistance[2];
};
#endif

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
#ifdef MATERIAL /* more often than the other two */
   for (int i = 0; i < 12; i++)
      out_color = out_color * material.c[2 * i] + material.c[2 * i + 1];
#endif
#ifdef PLANES
   gl_ClipDistance[0] = dot(frame.c[4], world);
   gl_ClipDistance[1] = dot(frame.c[5], world);
   gl_ClipDistance[2] = dot(frame.c[6], world);
   gl_CullDistance[0] = world.x;
   gl_CullDistance[1] = world.y;
#endif
#ifdef LAYER
   gl_Layer = int(frame.c[7].x);
#endif
}
