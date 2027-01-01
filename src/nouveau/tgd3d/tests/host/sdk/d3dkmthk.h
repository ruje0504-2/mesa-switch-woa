/* SPDX-License-Identifier: MIT
 *
 * The three thunks behind the desktop overlay query, for host builds. The
 * host has no gdi32, so the query itself always ends without an answer.
 */
#ifndef TGD3D_HOST_D3DKMTHK_H
#define TGD3D_HOST_D3DKMTHK_H

#include "host_d3dumddi.h"

struct D3DKMT_OPENADAPTERFROMLUID { LUID AdapterLuid; D3DKMT_HANDLE hAdapter; };
struct D3DKMT_CLOSEADAPTER { D3DKMT_HANDLE hAdapter; };
enum KMTQUERYADAPTERINFOTYPE : int { KMTQAITYPE_MPO3DDI_SUPPORT = 49 };
struct D3DKMT_QUERYADAPTERINFO { D3DKMT_HANDLE hAdapter; KMTQUERYADAPTERINFOTYPE Type; void *pPrivateDriverData; UINT PrivateDriverDataSize; };
struct D3DKMT_MPO3DDI_SUPPORT { BOOL Supported; };
using PFND3DKMT_OPENADAPTERFROMLUID = NTSTATUS (APIENTRY *)(D3DKMT_OPENADAPTERFROMLUID *);
using PFND3DKMT_QUERYADAPTERINFO = NTSTATUS (APIENTRY *)(const D3DKMT_QUERYADAPTERINFO *);
using PFND3DKMT_CLOSEADAPTER = NTSTATUS (APIENTRY *)(const D3DKMT_CLOSEADAPTER *);

#endif
