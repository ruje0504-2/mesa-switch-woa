// SPDX-License-Identifier: MIT
#version 450
#extension GL_ARB_shader_viewport_layer_array : require
// As blit.vert for passes which tgd3d records itself, see native_blit(). Which
// level and layers of the source they read comes with the numbers of the draw:
// only what part of it that is takes a constant buffer.
layout(constant_id = 0) const uint rotation = 0;
layout(location = 0) out vec3 texcoord;
layout(location = 1) flat out float level;
layout(set = 0, binding = 0) uniform SourceRegion { vec4 uv; } source;
void main()
{
   int corner = gl_VertexIndex & 3, n = gl_InstanceIndex & 2047;
   vec2 p = vec2((corner << 1) & 2, corner & 2);
   gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
   gl_Layer = n;
   level = float(gl_VertexIndex >> 2);
   vec2 at = p;
   if (rotation == 1) at = vec2(1.0 - p.y, p.x);
   else if (rotation == 2) at = vec2(1.0 - p.x, 1.0 - p.y);
   else if (rotation == 3) at = vec2(p.y, 1.0 - p.x);
   texcoord = vec3(source.uv.xy + at * source.uv.zw, float((gl_InstanceIndex >> 11) + n));
}
