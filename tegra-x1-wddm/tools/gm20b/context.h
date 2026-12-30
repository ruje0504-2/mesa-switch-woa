/* SPDX-License-Identifier: MIT */
#ifndef TG_NATIVE_CHECK_CONTEXT_H
#define TG_NATIVE_CHECK_CONTEXT_H
#include "kmt_native.h"

struct device_status {
   LONG query;
   uint32_t state;
   LONG page_query;
   uint32_t page_flags, page_code;
   uint64_t fault_address;
};

LONG tg_kmt_create_native_test_context(const struct tg_kmt_device *, uint32_t *);
void tg_kmt_test_status(const struct tg_kmt_device *, struct device_status *);
#endif
