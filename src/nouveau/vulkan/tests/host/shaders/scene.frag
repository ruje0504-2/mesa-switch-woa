/* SPDX-License-Identifier: MIT */
#version 460
layout(location = 0) in vec4 in_uv;
layout(location = 1) in vec4 in_color;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 2, std140) uniform Material { vec4 c[32]; } material;
#ifdef SEPARATE
layout(set = 1, binding = 0) uniform sampler samp0;
layout(set = 1, binding = 1) uniform sampler samp1;
layout(set = 1, binding = 2) uniform texture2D img0;
layout(set = 1, binding = 3) uniform texture2D img1;
#define tex0 sampler2D(img0, samp0)
#define tex1 sampler2D(img1, samp1)
#else
layout(set = 1, binding = 0) uniform sampler2D tex0;
layout(set = 1, binding = 1) uniform sampler2D tex1;
#endif

void main()
{
   vec4 a = texture(tex0, in_uv.xy);
   vec4 b = texture(tex1, in_uv.xy * material.c[0].xy);
   vec4 c = mix(a, b, material.c[1].x) * in_color;
   if (c.a < material.c[2].x)
      discard;
   out_color = c * material.c[3] + material.c[4];
}
