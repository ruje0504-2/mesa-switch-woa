/* SPDX-License-Identifier: MIT
 * Real-WDK fault ISR fixture. Normal RAM lacks the Tegra write-one aliases.
 * Substitute only those aliases on the explicitly registered LIC aperture, and
 * PFIFO_INTR_0, which clears the written ones, on a registered GPU aperture.
 */
#include "../windows/fault_isr.h"
#include "../platform/t214_resources.h"

static PULONG lic, gpu;
static BOOLEAN drop_set, drop_clear, drop_ack;
BOOLEAN TgTestDropNextFirClear;
PULONG TgTestStuckRegister; /* keeps its value whatever is written */
BOOLEAN TgTestIerEnabled, TgTestPmcEnabled;
BOOLEAN TgTestLostEventRead, TgTestGpuReprobed, TgTestLoseOnAck;
BOOLEAN TgTestOpenGateMasked; /* the nonstall mask changed behind an open gate */

void TgTestFaultLic(PULONG registers, BOOLEAN ignore_set, BOOLEAN ignore_clear)
{
    lic = registers;
    drop_set = ignore_set;
    drop_clear = ignore_clear;
}

void TgTestFaultFifo(PULONG registers, BOOLEAN ignore_ack)
{
    gpu = registers;
    drop_ack = ignore_ack;
}

static void write_fault_register(PULONG reg, ULONG value)
{
    if (gpu && TgTestLostEventRead && ((ULONG_PTR)reg - (ULONG_PTR)gpu) < 0x40150u)
        TgTestGpuReprobed = TRUE;
    if (gpu && reg == gpu + 0x144 / 4 && value)
        TgTestPmcEnabled = TRUE;
    if (lic && reg == lic + 16 / 4 && (value & T214_GPU_LIC_NONSTALL))
        TgTestIerEnabled = TRUE;
    if (reg == TgTestStuckRegister)
        return;
    if (gpu && reg == gpu + 0x2100 / 4) {
        if (TgTestLoseOnAck)
            *reg = MAXULONG;
        else if (!drop_ack)
            *reg &= ~value;
        return;
    }
    if (gpu && reg == gpu + 0x644 / 4 && gpu[0x144 / 4])
        TgTestOpenGateMasked = TRUE;
    WRITE_REGISTER_ULONG(reg, value);
    if (lic) {
        if (reg == lic + 16 / 4 && !drop_set)
            lic[12 / 4] |= value;
        else if (reg == lic + 20 / 4 && !drop_clear)
            lic[12 / 4] &= ~value;
        else if (reg == lic + 8 / 4) {
            if (!TgTestDropNextFirClear)
                lic[0] &= ~value;
            TgTestDropNextFirClear = FALSE;
        }
    }
}

/* A single failed class read after fault routing has been verified. */
UINT TgTestBadClassRead;
static ULONG read_fault_register(PULONG reg)
{
    if (gpu && TgTestLostEventRead && ((ULONG_PTR)reg - (ULONG_PTR)gpu) < 0x40150u)
        TgTestGpuReprobed = TRUE;
    if (gpu && reg == gpu + 0x2100 / 4 && *reg == MAXULONG)
        TgTestLostEventRead = TRUE;
    if (lic && reg == lic + 24 / 4 && TgTestBadClassRead && !--TgTestBadClassRead)
        return MAXULONG;
    return READ_REGISTER_ULONG(reg);
}

#undef READ_REGISTER_ULONG
#define READ_REGISTER_ULONG(reg) read_fault_register(reg)
#undef WRITE_REGISTER_ULONG
#define WRITE_REGISTER_ULONG(reg, value) write_fault_register((reg), (value))
#include "../windows/fault_isr.c"
