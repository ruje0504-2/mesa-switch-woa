/* SPDX-License-Identifier: MIT */
#version 460
/* More uniform buffers than there are hardware slots. */
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform B0 { vec4 v; } b0;
#define MORE(n) layout(set = 0, binding = n, std140) uniform B##n { vec4 v; } b##n;
MORE(1) MORE(2) MORE(3) MORE(4) MORE(5) MORE(6) MORE(7) MORE(8)
MORE(9) MORE(10) MORE(11) MORE(12) MORE(13) MORE(14) MORE(15) MORE(16) MORE(17)

void main()
{
   out_color = b0.v + b1.v * b2.v + b3.v * b4.v + b5.v * b6.v + b7.v * b8.v +
               b9.v * b10.v + b11.v * b12.v + b13.v * b14.v + b15.v * b16.v + b17.v;
}
