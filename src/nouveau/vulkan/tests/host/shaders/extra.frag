/* SPDX-License-Identifier: MIT */
#version 460
/* Reads nothing of the sets which all other shaders share.  What is bound to
 * them meanwhile only matters to the shader after this one. */
layout(location = 0) in vec4 in_uv;
layout(location = 1) in vec4 in_color;
layout(location = 0) out vec4 out_color;

#ifdef ARRAY /* no buffer has a hardware slot because the index is not known */
layout(push_constant) uniform PC { vec4 c[4]; } pc;
layout(set = 2, binding = 0, std140) uniform Array { vec4 c[4]; } array[2];
#endif
#ifdef IMAGE
layout(set = 2, binding = 1) uniform sampler2D image;
#endif

void main()
{
   out_color = in_color;
#ifdef ARRAY
   out_color += array[int(pc.c[0].w) & 1].c[0] * pc.c[2];
#endif
#ifdef IMAGE
   out_color *= texture(image, in_uv.xy);
#endif
}
