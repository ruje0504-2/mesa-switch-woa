/* SPDX-License-Identifier: MIT
 *
 * Declarations for the contract tests which compile HLSL. The compiler is a
 * Windows component: the host runner leaves those tests out.
 */
#ifndef TGD3D_HOST_D3DCOMPILER_H
#define TGD3D_HOST_D3DCOMPILER_H

#include "host_windows.h"

struct ID3DBlob {
   void *GetBufferPointer() { return nullptr; }
   SIZE_T GetBufferSize() { return 0; }
   ULONG Release() { return 0; }
};
struct D3D_SHADER_MACRO;
struct ID3DInclude;
#define D3DCOMPILE_OPTIMIZATION_LEVEL3 (1u << 15)
using pD3DCompile = HRESULT (WINAPI *)(const void *, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
                                       ID3DBlob **, ID3DBlob **);

#endif
