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

/* Native GM20B code. The hardware reads a 20-word SPH immediately before
 * the first scheduling word. Code storage starts at a 128-byte boundary. */
struct tgd3d_gm20b_program {
   uint32_t vertex;
   uint32_t inputs, outputs;
   uint32_t vertex_id, position; /* Register plus one, or zero if unused. */
   uint8_t input_mask[16], output_mask[16];
   /* Statically indexed D3D b0..b13 use c[2]..c[15] on Maxwell.
    * Sizes are in 16-byte vectors. A zero denotes an unused binding. */
   uint16_t cb_vectors[14];
   uint32_t gprs;
   uint32_t code_bytes, instructions;
   uint32_t sph[20];
   uint32_t reserved; /* Fixed offset for the first 64-bit word on all ABIs. */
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
