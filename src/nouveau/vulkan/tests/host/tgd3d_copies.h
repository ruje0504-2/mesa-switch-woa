/* SPDX-License-Identifier: MIT
 *
 * What tgd3d writes into its commands for copies and fills, see copies.h of
 * its gm20b directory.  Each function returns the number of words.
 */
#ifndef TGD3D_COPIES_H
#define TGD3D_COPIES_H

#include "vulkan/util/vk_internal_exts.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t tgd3d_copy_bytes(uint32_t *words, uint64_t to, uint64_t from, uint64_t bytes);
uint32_t tgd3d_fill_words(uint32_t *words, uint64_t to, uint64_t count, uint32_t value);
/* Between a level and a buffer at this address */
uint32_t tgd3d_copy_rows(uint32_t *words, const struct nvk_tgd3d_native_level *level, uint64_t buffer,
                         const VkBufferImageCopy *region, bool upload);
uint32_t tgd3d_copy_levels(uint32_t *words, const struct nvk_tgd3d_native_level *to,
                           const struct nvk_tgd3d_native_level *from, const VkImageCopy *region);
uint32_t tgd3d_copies_done(uint32_t *words);

struct nvk_host;
/* Compares them with what the driver would record for its own copies */
void check_copies(struct nvk_host *host, const struct nvk_tgd3d_native_api *api);

#ifdef __cplusplus
}
#endif
#endif
