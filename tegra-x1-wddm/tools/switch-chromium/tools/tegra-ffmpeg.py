#!/usr/bin/env python3
"""Adapt only the deprecated H.264 VLD slot in our private FFmpeg build.

Leave the modern D3D11VA2 path and original FFmpeg source tree intact.
"""
import sys,hashlib
from pathlib import Path
source=Path(sys.argv[1])/'libavcodec/dxva2_h264.c'
if hashlib.sha256(source.read_bytes()).hexdigest()!='9f6cd1f6930bfb4df5677170f9cbaf15351dda385a9d6cef833f7a8b91bb1fa1':
    raise SystemExit('Expected pristine FFmpeg 7.1.6 dxva2_h264.c')
s=source.read_text()
a=s.index('#if CONFIG_H264_D3D11VA_HWACCEL')
b=s.index('#if CONFIG_H264_D3D11VA2_HWACCEL',a)
s=s[:a]+'#include "tegra-accel.inc"\n\n'+s[b:]
# Preserve the regular DXVA surface lookup for D3D11VA2. VLD output
# belongs to the native client, so it has no D3D11 output view.
for name,flag in [('r->f','0'),('current_picture->f','1')]:
    prev=f'ff_dxva2_get_surface_index(avctx, ctx, {name}, {flag})'
    s=s.replace(prev,f'(avctx->pix_fmt == AV_PIX_FMT_D3D11VA_VLD ? tegra_index({name}) : {prev})',1)
s=s.replace('struct dxva2_picture_context {','static unsigned tegra_index(const AVFrame *);\nstruct dxva2_picture_context {',1)
Path(sys.argv[2]).write_text(s)
