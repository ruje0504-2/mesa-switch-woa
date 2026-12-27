/* SPDX-License-Identifier: MIT */
/* Actual production header writer/validator. Portable CPU test; not a Windows
 * SDK or GPU execution test. test-win32-sync.c has the queue which puts the
 * payloads together.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
   fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); \
} } while (0)

#include "native_payload.h"

static void
test_wire_validation(void)
{
   uint8_t storage[128];
   uint8_t *data = storage + 1; /* The wire validator must tolerate unaligned input. */
   uint32_t allocations[17];
   for (unsigned i = 0; i < 17; i++) allocations[i] = 100 + i;
   const struct tg_gpu_submit_indirect indirect = {.address = 0x200000, .bytes = 12, .suffix_offset = 4};
   for (unsigned version = 1; version <= 2; version++) {
      memset(storage, 0, sizeof(storage));
      const uint32_t size = tg_native_payload_write_header(data, 16, version == 2 ? &indirect : NULL);
      for (unsigned count = 0; count <= 16; count++)
         CHECK(tg_native_payload_command_bytes(9, 0x100000, data, size, count, allocations, 16) == 16);
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 17, allocations, 16));
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 1, NULL, 16));
      allocations[0] = 0;
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 1, allocations, 16));
      allocations[0] = allocations[1];
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 2, allocations, 16));
      allocations[0] = 100;
      CHECK(!tg_native_payload_command_bytes(0, 0x100000, data, size, 0, NULL, 16));
      CHECK(!tg_native_payload_command_bytes(9, 0, data, size, 0, NULL, 16));
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, NULL, size, 0, NULL, 16));
      for (unsigned short_size = 0; short_size < size; short_size++)
         CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, short_size, 0, NULL, 16));
      CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size + 4, 0, NULL, 16));

      struct tg_gpu_submit_request request;
      memcpy(&request, data, sizeof(request));
      for (unsigned bad = 0; bad < 7; bad++) {
         struct tg_gpu_submit_request broken = request;
         if (bad == 0) broken.reserved = 1;
         if (bad == 1) broken.version = 3;
         if (bad == 2) broken.command_bytes = 0;
         if (bad == 3) broken.command_bytes = 15;
         if (bad == 4) broken.command_bytes = TG_GPU_SUBMIT_MAX_BYTES + 4;
         if (bad == 5) broken.command_bytes = UINT32_MAX;
         if (bad == 6) broken.size = UINT32_MAX;
         memcpy(data, &broken, sizeof(broken));
         CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 0, NULL, 16));
      }
      memcpy(data, &request, sizeof(request));
      if (version == 2) {
         for (unsigned bad = 0; bad < 8; bad++) {
            struct tg_gpu_submit_indirect broken = indirect;
            if (bad == 0) broken.address = 0;
            if (bad == 1) broken.address++;
            if (bad == 2) broken.bytes = 0;
            if (bad == 3) broken.bytes++;
            if (bad == 4) broken.bytes = TG_GPU_SUBMIT_MAX_BYTES + 4;
            if (bad == 5) broken.suffix_offset = 16;
            if (bad == 6) broken.suffix_offset++;
            if (bad == 7) broken.suffix_offset = UINT32_MAX;
            memcpy(data + sizeof(request), &broken, sizeof(broken));
            CHECK(!tg_native_payload_command_bytes(9, 0x100000, data, size, 0, NULL, 16));
         }
      }
   }
}

/* An independent serialization, with the exact zero reserved field */
static void
test_wire_header(void)
{
   const struct tg_gpu_submit_indirect indirect = {.address = 0x200000, .bytes = 12, .suffix_offset = 4};
   for (unsigned version = 1; version <= 2; version++) {
      const uint32_t header_bytes = version == 2 ? TG_GPU_INDIRECT_HEADER_BYTES : 16;
      const struct tg_gpu_submit_request request = {version, header_bytes + 64, 64, 0};
      uint8_t expected[48], data[48];
      memset(expected, 0xcd, sizeof(expected));
      memcpy(expected, &request, sizeof(request));
      if (version == 2)
         memcpy(expected + 16, &indirect, sizeof(indirect));
      memset(data, 0xcd, sizeof(data)); /* Nothing behind the header is written to. */
      CHECK(tg_native_payload_write_header(data, 64, version == 2 ? &indirect : NULL) == header_bytes + 64);
      CHECK(!memcmp(expected, data, sizeof(data)));
   }
}

int
main(void)
{
   test_wire_header();
   test_wire_validation();
   puts("PASS: actual payload header writer/validator; exact bytes, spans, 64KiB/written limits (CPU only)");
   return 0;
}
