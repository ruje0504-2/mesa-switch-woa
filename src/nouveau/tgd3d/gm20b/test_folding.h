/* SPDX-License-Identifier: MIT */
#ifndef TG_GM20B_FOLDING_H
#define TG_GM20B_FOLDING_H

#include <stdint.h>

/* SM4, no refactoring. For a 32x32 target use v1.xy = (pixel + 0.5)/32.
 * The reference colors are independent of the compiler under test.
 *
 * RGBA = (x < 16 || y == 8, y < 16, y > x, 0). The red channel negates
 * a compound condition. Green reads a comparison mask as a float. Blue
 * uses both source modifiers, alpha checks constant MAD saturation.
 */
static const uint32_t folding_ps[] = {
   0x00000040u, 132,
   // dcl_input_ps linear v1.xy
   0x03001062u, 0x00101032u, 1,
   // dcl_output o0.xyzw
   0x03000065u, 0x001020f2u, 0,
   // dcl_temps 4
   0x02000068u, 4,
   // ge r0.x v1.x 0.5
   0x0700001du, 0x00100012u, 0, 0x0010100au, 1, 0x00004001u, 0x3f000000u,
   // ne r0.y v1.y 0.265625
   0x07000039u, 0x00100022u, 0, 0x0010101au, 1, 0x00004001u, 0x3e880000u,
   // and r0.x r0.x r0.y
   0x07000001u, 0x00100012u, 0, 0x0010000au, 0, 0x0010001au, 0,
   // and r0.x r0.x 1
   0x07000001u, 0x00100012u, 0, 0x0010000au, 0, 0x00004001u, 0x3f800000u,
   // ge r0.z 0 r0.x
   0x0700001du, 0x00100042u, 0, 0x00004001u, 0, 0x0010000au, 0,
   // and o0.x r0.z 1
   0x07000001u, 0x00102012u, 0, 0x0010002au, 0, 0x00004001u, 0x3f800000u,
   // ge r1.x v1.y 0.5
   0x0700001du, 0x00100012u, 1, 0x0010101au, 1, 0x00004001u, 0x3f000000u,
   // ge r1.y r1.x 0
   0x0700001du, 0x00100022u, 1, 0x0010000au, 1, 0x00004001u, 0,
   // and o0.y r1.y 1
   0x07000001u, 0x00102022u, 0, 0x0010001au, 1, 0x00004001u, 0x3f800000u,
   // add r2.x v1.x -1
   0x07000000u, 0x00100012u, 2, 0x0010100au, 1, 0x00004001u, 0xbf800000u,
   // mov r2.y -|r2.x|
   0x06000036u, 0x00100022u, 2, 0x8010000au, 0x000000c1u, 2,
   // add r2.z v1.y -r2.y
   0x08000000u, 0x00100042u, 2, 0x0010101au, 1, 0x8010001au, 0x00000041u, 2,
   // ge r2.w r2.z 1.015625
   0x0700001du, 0x00100082u, 2, 0x0010002au, 2, 0x00004001u, 0x3f820000u,
   // and o0.z r2.w 1
   0x07000001u, 0x00102042u, 0, 0x0010003au, 2, 0x00004001u, 0x3f800000u,
   // mad_sat r3.x 2 1 0
   0x09002032u, 0x00100012u, 3, 0x00004001u, 0x40000000u, 0x00004001u, 0x3f800000u, 0x00004001u, 0,
   // ne r3.y r3.x 1
   0x07000039u, 0x00100022u, 3, 0x0010000au, 3, 0x00004001u, 0x3f800000u,
   // and o0.w r3.y 1
   0x07000001u, 0x00102082u, 0, 0x0010001au, 3, 0x00004001u, 0x3f800000u,
   // ret
   0x0100003eu,
};

/* RGBA = (0, 0, x >= 16, x < 16). Red and green read the raw bits of a
 * product and a sum as integers to make a lost denormal flush visible.
 * Blue checks infinity times zero. Alpha distinguishes 0/0 from 0/1.
 */
static const uint32_t strict_ps[] = {
   0x00000040u, 105,
   // dcl_input_ps linear v1.xy
   0x03001062u, 0x00101032u, 1,
   // dcl_output o0.xyzw
   0x03000065u, 0x001020f2u, 0,
   // dcl_temps 4
   0x02000068u, 4,
   // ge r0.x v1.x 0.5
   0x0700001du, 0x00100012u, 0, 0x0010100au, 1, 0x00004001u, 0x3f000000u,
   // and r0.y r0.x #00000001
   0x07000001u, 0x00100022u, 0, 0x0010000au, 0, 0x00004001u, 1,
   // mul r1.x r0.y 1
   0x07000038u, 0x00100012u, 1, 0x0010001au, 0, 0x00004001u, 0x3f800000u,
   // utof o0.x r1.x
   0x05000056u, 0x00102012u, 0, 0x0010000au, 1,
   // add r1.y r0.y 0
   0x07000000u, 0x00100022u, 1, 0x0010001au, 0, 0x00004001u, 0,
   // utof o0.y r1.y
   0x05000056u, 0x00102022u, 0, 0x0010001au, 1,
   // and r2.x r0.x #7f800000
   0x07000001u, 0x00100012u, 2, 0x0010000au, 0, 0x00004001u, 0x7f800000u,
   // mul r2.y r2.x 0
   0x07000038u, 0x00100022u, 2, 0x0010000au, 2, 0x00004001u, 0,
   // ne r2.z r2.y r2.y
   0x07000039u, 0x00100042u, 2, 0x0010001au, 2, 0x0010001au, 2,
   // and o0.z r2.z 1
   0x07000001u, 0x00102042u, 0, 0x0010002au, 2, 0x00004001u, 0x3f800000u,
   // and r3.x r0.x 1
   0x07000001u, 0x00100012u, 3, 0x0010000au, 0, 0x00004001u, 0x3f800000u,
   // div r3.y 0 r3.x
   0x0700000eu, 0x00100022u, 3, 0x00004001u, 0, 0x0010000au, 3,
   // ne r3.z r3.y r3.y
   0x07000039u, 0x00100042u, 3, 0x0010001au, 3, 0x0010001au, 3,
   // and o0.w r3.z 1
   0x07000001u, 0x00102082u, 0, 0x0010002au, 3, 0x00004001u, 0x3f800000u,
   // ret
   0x0100003eu,
};

#endif
