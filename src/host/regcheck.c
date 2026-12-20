/*
 * regcheck.c - reports for a lifted build with RECOMP_REGS_CHECK
 * (CMake HT2_REGS_CHECK, pcrecomp recomp_types.h).
 *
 * A lifted function writes back only the registers it assigns
 * (RECOMP_REGS_W, from run_lift.py regs_written), and hands the flags back
 * only if it sets one (RECOMP_FLAGS_W, flags_written). The check build writes
 * them all, and compares each one the normal build skips: a difference
 * means the set was wrong for that function, and the normal build would
 * hand its caller a stale register there. Each (function, register) is
 * printed once.
 */
#include <stdint.h>
#include <stdio.h>

void recomp_regs_check_fail(uint32_t func, int reg, uint32_t local, uint32_t global);

#define SEEN 4096
static uint64_t g_seen[SEEN];
static unsigned g_nseen;

void recomp_regs_check_fail(uint32_t func, int reg, uint32_t local, uint32_t global) {
    static const char *const names[9] = {"eax", "ecx", "edx", "ebx", "esp", "esi", "edi", "ebp", "flags"};
    uint64_t key = (uint64_t)func << 8 | (uint64_t)reg;
    for (unsigned i = 0; i < g_nseen; i++)
        if (g_seen[i] == key) return;
    if (g_nseen < SEEN) g_seen[g_nseen++] = key;
    fprintf(stderr, "[regcheck] write-back skipped in 0x%08X: %s local 0x%08X, global 0x%08X\n",
            func, names[reg <= 8 ? reg : 8], local, global);
}
