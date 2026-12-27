/*
 * Copyright © 2022 Collabora, Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "util/double.h"
#include "util/half_float.h"
#include "util/memstream.h"
#include "rust_helpers.h"
#include "nir.h"

/* For a check in nir.rs: bindgen has none for members without a name. */
static const unsigned rust_shader_info_stage_offset =
   offsetof(struct shader_info, tess);
