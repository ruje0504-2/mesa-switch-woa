/*
 * Copyright © 2022 Collabora, Ltd.
 * SPDX-License-Identifier: MIT
 */
#ifndef NVK_PRIVATE_H
#define NVK_PRIVATE_H 1

#include <assert.h>

#include "util/detect_os.h"
#include "vk_log.h"
#include "vk_util.h"

/* The GM20B WDDM KMD validates every push word against a fixed grammar, so the
 * Windows driver emits slightly different packets.  Host tests select the same
 * shapes to run the KMD validator on real driver output without a device.
 */
#ifndef NVK_WDDM_STREAM
#define NVK_WDDM_STREAM DETECT_OS_WINDOWS
#endif

/* That driver gets the commands of a submission by value and runs a copy of
 * its own.  They are recorded in ordinary memory there, which the CPU reads
 * back fast and which takes nothing from the memory of the GPU.
 */
#define NVK_HOST_PUSH DETECT_OS_WINDOWS

#define NVK_MAX_SETS 32
#define NVK_MAX_PUSH_SIZE 256
#define NVK_MAX_DYNAMIC_BUFFERS 64
#define NVK_MAX_RTS 8
#define NVK_MAX_SAMPLES 8
#define NVK_MIN_TEXEL_BUFFER_ALIGNMENT 16
#define NVK_MIN_UBO_ALIGNMENT 64
#define NVK_MAX_VIEWPORTS 16
// This constant tracks the biggest descriptor size, it must be conservative
// From Maxwell we only use much smaller descriptors.
#define NVK_MAX_DESCRIPTOR_SIZE 32
#define NVK_MAX_PUSH_DESCRIPTORS 32
#define NVK_MAX_DESCRIPTOR_SET_SIZE (1u << 30)
#define NVK_MAX_INLINE_UNIFORM_BLOCK_SIZE (1u << 16)
#define NVK_MAX_DESCRIPTORS (1 << 20)
/* Room for the pushed descriptors of any client, and for the constant buffers
 * of all graphics stages of the tgd3d frontend (5 stages with 14 slots).
 */
#define NVK_PUSH_DESCRIPTOR_SET_SIZE 1280
static_assert(NVK_PUSH_DESCRIPTOR_SET_SIZE >=
              NVK_MAX_PUSH_DESCRIPTORS * NVK_MAX_DESCRIPTOR_SIZE,
              "Push descriptor sets must fit");
/* Uniform buffer descriptors which a set keeps a CPU copy of */
#define NVK_MAX_CBUF_DESCRIPTORS 128
#define NVK_SSBO_BOUNDS_CHECK_ALIGNMENT 4
#define NVK_MAX_MULTIVIEW_VIEW_COUNT 32
#define NVK_MAX_DISCARD_RECTANGLES 8

#define NVK_SPARSE_ADDR_SPACE_SIZE (1ull << 39)
#define NVK_MAX_BUFFER_SIZE (1ull << 32)
#define NVK_MAX_SHARED_SIZE (48 * 1024)

/* Max size of a bound cbuf */
#define NVK_MAX_CBUF_SIZE (1u << 16)

#define NVK_MAX_IMAGE_PLANES 3
#define NVK_MAX_SAMPLER_PLANES 2

#define NVK_HW_ROOT_TABLE_SIZE 256
#define NVK_HW_ROOT_TABLE_FIRST_CB 24
#define NVK_HW_ROOT_TABLE_COUNT 8

/* Device Generated Commands */
#define NVK_DGC_ALIGN 0x100

#endif
