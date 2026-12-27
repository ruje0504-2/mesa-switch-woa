/* SPDX-License-Identifier: MIT */
#version 460
#ifdef COVERAGE
#extension GL_ARB_post_depth_coverage : require
layout(post_depth_coverage) in;
#endif
#ifdef EARLY
layout(early_fragment_tests) in;
#endif
layout(location = 0) in vec4 in_uv;
layout(location = 1) in vec4 in_color;
layout(location = 0) out vec4 out_color;

#ifdef FRAME
layout(set = 0, binding = 0, std140) uniform Frame { vec4 c[64]; } frame;
layout(set = 0, binding = 1, std140) uniform Object { vec4 c[64]; } object;
#endif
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

#ifdef TABLE /* constant data, which the driver puts into a buffer */
const float t = TABLE;
const vec4 table[8] = vec4[8](vec4(t, 1.37, 2.21, 3.93), vec4(t, 5.61, 6.02, 7.49), vec4(t, 9.83, 8.17, 7.71),
                              vec4(t, 5.29, 4.43, 3.07), vec4(1.91, t, 2.77, 3.53), vec4(5.03, t, 6.67, 7.13),
                              vec4(9.41, t, 8.59, 7.31), vec4(5.87, t, 4.19, 3.79));
#endif

void main()
{
   vec4 a = texture(tex0, in_uv.xy);
   vec4 b = texture(tex1, in_uv.xy * material.c[0].xy);
   vec4 c = mix(a, b, material.c[1].x) * in_color;
   if (c.a < material.c[2].x)
      discard;
   out_color = c * material.c[3] + material.c[4];
#ifdef FRAME /* frame most often, material least */
   for (int i = 0; i < 6; i++)
      out_color = out_color * frame.c[4 * i] + frame.c[4 * i + 2] * object.c[i] + frame.c[4 * i + 3];
#endif
#ifdef TABLE
   out_color += table[int(in_uv.z) & 7];
#endif
#ifdef SAMPLES
   out_color *= float(gl_SampleID);
#endif
#ifdef COVERAGE
   out_color *= float(gl_SampleMaskIn[0]);
#endif
#ifdef DEPTH
   gl_FragDepth = c.z;
#endif
}
