// SPDX-License-Identifier: MIT
#pragma once
#include <libavutil/frame.h>
int tegra_readback(const AVFrame *frame,AVFrame *out);
