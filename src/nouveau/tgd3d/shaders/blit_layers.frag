// SPDX-License-Identifier: MIT
#version 450
layout(location = 0) in vec3 texcoord;
layout(location = 1) flat in float level;
layout(location = 0) out vec4 color;
// tgd3d_blit.cpp puts the bindings of slot 0 in the place of these.
layout(set = 1, binding = 0) uniform sampler source_sampler;
layout(set = 1, binding = 1) uniform texture2DArray source_image;
void main()
{
   color = textureLod(sampler2DArray(source_image, source_sampler), texcoord, level);
}
