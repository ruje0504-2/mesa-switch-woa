/* SPDX-License-Identifier: MIT */
#include "serve.h"
#if !defined(__aarch64__) || defined(_M_ARM64EC)
#error This target is a standalone native ARM64 executable
#endif

int main(int argc, char **argv)
{
   return tg_serve(argc, argv, tgd3d_gm20b_compile_dxbc, 10000);
}
