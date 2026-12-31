/* SPDX-License-Identifier: MIT */
#ifndef TGD3D_GM20B_SHADER_H
#define TGD3D_GM20B_SHADER_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Where the root table of NVK in c[0] has the base vertex of a draw, or the
 * first vertex if there are no indices. */
#define TGD3D_GM20B_ROOT_BASE_VERTEX 0

/* Inline image and sampler descriptors. Verified against NVK and DDI
 * layout at compile time. Each hardware handle occupies a single word. */
#define TGD3D_GM20B_ROOT_HANDLES 768u
#define TGD3D_GM20B_PS_HANDLE 96u
#define TGD3D_GM20B_SAMPLERS 16u

/* The final 16 words follow the handles of the five graphics stages.
 * 240..253 contain the VS buffer lengths in 16-byte vectors. */
#define TGD3D_GM20B_VS_LENGTHS 240u

/* Native GM20B code. The hardware reads a 20-word SPH immediately before
 * the first scheduling word. Code storage starts at a 128-byte boundary. */
struct tgd3d_gm20b_program {
   uint32_t vertex;
   uint32_t inputs, outputs;
   /* Register plus one, or zero if unused. Position is the output of a
    * VS or the window-space input of a PS. */
   uint32_t vertex_id, position;
   uint8_t input_mask[16], output_mask[16];
   /* D3D b0..b13 use c[2]..c[15] on Maxwell.
    * Sizes are in 16-byte vectors. A zero denotes an unused binding. */
   uint16_t cb_vectors[14];
   uint32_t gprs;
   uint32_t code_bytes, instructions;
   uint32_t sph[20];
   uint16_t images, samplers;   /* Regular Texture2D and sampler slots read by a PS. */
   uint64_t code[512];
};

/* tokens is the DDI tokenized program (SHDR or SHEX payload). A miss
 * leaves output unchanged. The caller retains ownership of all buffers. */
bool tgd3d_gm20b_compile_dxbc(const uint32_t *tokens, uint32_t count,
                              bool vertex, struct tgd3d_gm20b_program *output);

#ifdef __cplusplus
}
#endif
#endif
