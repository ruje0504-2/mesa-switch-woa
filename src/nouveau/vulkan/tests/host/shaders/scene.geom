/* SPDX-License-Identifier: MIT */
#version 460
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) in vec4 in_uv[];
layout(location = 1) in vec4 in_color[];
layout(location = 0) out vec4 out_uv;
layout(location = 1) out vec4 out_color;
layout(set = 0, binding = 1, std140) uniform Object { vec4 c[64]; } object;

void main()
{
   for (int i = 0; i < 3; i++) {
      gl_Position = gl_in[i].gl_Position + object.c[16];
      out_uv = in_uv[i];
      out_color = in_color[i];
#ifdef LAYER
      gl_Layer = int(object.c[17].x);
#endif
      EmitVertex();
   }
   EndPrimitive();
}
