/*
 * collide.c - a bounding-sphere early-out for the scene tree's collision query.
 *
 * The engine answers "what does this move touch?" with a query that walks
 * the scene tree: vtable slot +0x34 of every node, from FUN_005fc340 down.
 * The query record (0x34 dwords, `q` below) carries a swept sphere: a
 * segment q[0x13..0x15] -> q[0x16..0x18] with radius q[0] (used when flag 2
 * is set, a plain ray otherwise), and q[1..12], the 3x4 matrix that takes
 * those points into the local frame of the node being visited (transform
 * nodes compose into it and restore it). Hits come back in q[0xd..0x1d].
 *
 * The group node's query (FUN_005f2f20, the +0x34 of a dozen classes)
 * descends into all of its children with no bounding test, though the
 * render walk (FUN_005f2d40 -> FUN_005b4670) culls the same nodes against a
 * sphere kept at node+0x14 (centre, radius; radius 0 means "no bounds").
 * Measured in a race: ~128 queries a frame visit ~20,000 nodes and ~6 hit;
 * the walk under FUN_005f1850 was 40% of the main thread's CPU.
 *
 * So the hook tests the swept sphere against the node's sphere first, in
 * the node's frame, and when they cannot touch it answers "no hit" without
 * descending. HT2_QCULL selects:
 *   0  the original, always
 *   1  cull (the default)
 *   2  verify per node: never cull, but run the original wherever the hook
 *      would have culled and report any query that hit there (a wrong
 *      cull) or left the record different (fields that a miss still writes)
 *   3  verify end to end: run every top-level query (FUN_005fc340, or a
 *      group node's query outside any other) culled and then as the
 *      original, compare the answers and records, keep the original's
 * FUN_005f2470 is a second group class (its proxy at +0x68): same cull.
 * Every 5 s with HT2_QCULL_STATS=1 (and always in modes 2 and 3) it prints counts.
 */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "recomp_types.h"

void sub_005F2F20_lifted(void);
void sub_005F2470_lifted(void);
void sub_005FC340_lifted(void);

#define Q_WORDS 0x34
/* The query's own timing and nesting bookkeeping (FUN_005f1850): a double
 * timestamp, a stats counter and the depth. Not results. */
#define Q_BOOKKEEPING_LO 0x30

static int g_mode = -1;
static int g_stats;
static uint64_t g_calls, g_tested, g_culled, g_wrong, g_ndiff;
static uint64_t g_field_diff[Q_WORDS];
/* Per thread: with HT2_PARALLEL guest threads run lifted code at the same
 * time, and each has its own query stack. */
static _Thread_local int g_depth;          /* hooked query frames on the stack */
static _Thread_local int g_cull_on = 1;    /* mode 3 turns it off for its reference run */
static uint64_t g_top, g_top_hits, g_e2e_diff, g_e2e_field[Q_WORDS];

static void *stats_thread(void *arg) {
    (void)arg;
    uint64_t pc = 0, pt = 0, pu = 0;
    for (;;) {
        struct timespec ts = { 5, 0 };
        nanosleep(&ts, NULL);
        uint64_t c = g_calls, t = g_tested, u = g_culled;
        fprintf(stderr, "[qcull] mode %d, last 5 s: %llu group queries, %llu with bounds, "
                "%llu %s (%.1f%%); total wrong %llu, record differs %llu\n",
                g_mode, (unsigned long long)(c - pc), (unsigned long long)(t - pt),
                (unsigned long long)(u - pu), g_mode == 2 ? "would cull" : "culled",
                c - pc ? 100.0 * (double)(u - pu) / (double)(c - pc) : 0.0,
                (unsigned long long)g_wrong, (unsigned long long)g_ndiff);
        if (g_mode == 3)
            fprintf(stderr, "[qcull]   end to end: %llu top-level queries, %llu hit, %llu differ\n",
                    (unsigned long long)g_top, (unsigned long long)g_top_hits,
                    (unsigned long long)g_e2e_diff);
        if (g_mode == 3 && g_e2e_diff) {
            fprintf(stderr, "[qcull]   differing fields:");
            for (int i = 0; i < Q_WORDS; i++)
                if (g_e2e_field[i]) fprintf(stderr, " q[0x%x]=%llu", i, (unsigned long long)g_e2e_field[i]);
            fputc('\n', stderr);
        }
        if (g_mode == 2 && g_ndiff) {
            fprintf(stderr, "[qcull]   differing fields:");
            for (int i = 0; i < Q_WORDS; i++)
                if (g_field_diff[i]) fprintf(stderr, " q[0x%x]=%llu", i, (unsigned long long)g_field_diff[i]);
            fputc('\n', stderr);
        }
        pc = c; pt = t; pu = u;
    }
    return NULL;
}

static void init(void) {
    const char *m = getenv("HT2_QCULL");
    g_mode = m ? atoi(m) : 1;
    g_stats = g_mode >= 2 || (getenv("HT2_QCULL_STATS") && atoi(getenv("HT2_QCULL_STATS")));
    if (g_mode != 1) fprintf(stderr, "[qcull] HT2_QCULL=%d\n", g_mode);
    if (g_stats) {
        pthread_t th;
        if (pthread_create(&th, NULL, stats_thread, NULL) == 0) pthread_detach(th);
    }
}

/* Can the query's swept sphere not touch the node's bounding sphere? Only a
 * sure "no" culls: no bounds, a degenerate value or a NaN all answer "may". */
static int cannot_touch(uint32_t node, uint32_t q) {
    float r = MEMF(node + 0x20);
    if (!(r > 0.0f) || !isfinite(r)) return 0;
    g_tested++;
    double m[13];
    for (int i = 1; i <= 12; i++) m[i] = MEMF(q + 4u * i);
    double p[2][3], l[2][3];
    for (int k = 0; k < 2; k++)
        for (int j = 0; j < 3; j++) p[k][j] = MEMF(q + 4u * (0x13 + 3 * k + j));
    /* The leaves' own transform (FUN_005f8a40): x' = x*m1 + y*m4 + z*m7 + m10. */
    for (int k = 0; k < 2; k++)
        for (int j = 0; j < 3; j++)
            l[k][j] = p[k][0] * m[1 + j] + p[k][1] * m[4 + j] + p[k][2] * m[7 + j] + m[10 + j];
    double c[3] = { MEMF(node + 0x14), MEMF(node + 0x18), MEMF(node + 0x1c) };
    double d[3], ac[3], dd = 0, t = 0;
    for (int j = 0; j < 3; j++) {
        d[j] = l[1][j] - l[0][j];
        ac[j] = c[j] - l[0][j];
        dd += d[j] * d[j];
        t += ac[j] * d[j];
    }
    t = dd > 0 ? t / dd : 0;
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    double dist2 = 0;
    for (int j = 0; j < 3; j++) {
        double e = c[j] - (l[0][j] + t * d[j]);
        dist2 += e * e;
    }
    /* A margin for the x87's 80-bit sums against these doubles, and for
     * spheres that a loader rounded. */
    double reach = ((double)r + fabs((double)MEMF(q))) * 1.01 + 0.01;
    if (!isfinite(dist2) || !isfinite(reach)) return 0;
    return dist2 > reach * reach;
}


/* Mode 2: never cull, but check that the original found nothing where the
 * hook would have culled, and that the record came back the same. */
static void verify_node(uint32_t node, uint32_t q, recomp_func_t lifted) {
    uint32_t before[Q_WORDS];
    for (int i = 0; i < Q_WORDS; i++) before[i] = MEM32(q + 4u * i);
    lifted();
    if (g_eax != 0 && g_wrong++ < 20)
        fprintf(stderr, "[qcull] WRONG: node 0x%08X (r %.3f) hit, eax %u\n",
                node, MEMF(node + 0x20), g_eax);
    int diff = 0;
    for (int i = 0; i < Q_BOOKKEEPING_LO; i++)
        if (MEM32(q + 4u * i) != before[i]) { g_field_diff[i]++; diff = 1; }
    g_ndiff += diff;
}

/* Mode 3, at a top-level query: run it culled, then again from the same
 * record and stack as the original, compare, and keep the original's
 * answer. The query writes only its record and the engine's query
 * statistics, so running it twice changes nothing else. */
static void verify_top(uint32_t q, recomp_func_t lifted) {
    uint32_t esp0 = g_esp, ecx0 = g_ecx, before[Q_WORDS], culled[Q_WORDS];
    uint32_t args[3] = { MEM32(esp0), MEM32(esp0 + 4), MEM32(esp0 + 8) };
    for (int i = 0; i < Q_WORDS; i++) before[i] = MEM32(q + 4u * i);
    g_cull_on = 1;
    lifted();
    uint32_t eax1 = g_eax;
    for (int i = 0; i < Q_WORDS; i++) culled[i] = MEM32(q + 4u * i);
    for (int i = 0; i < Q_WORDS; i++) MEM32(q + 4u * i) = before[i];
    g_esp = esp0; g_ecx = ecx0;
    for (int i = 0; i < 3; i++) MEM32(esp0 + 4u * i) = args[i];
    g_cull_on = 0;
    lifted();
    g_cull_on = 1;
    g_top++;
    if (g_eax) g_top_hits++;
    int diff = eax1 != g_eax;
    for (int i = 0; i < Q_BOOKKEEPING_LO; i++)
        if (MEM32(q + 4u * i) != culled[i]) { g_e2e_field[i]++; diff = 1; }
    if (diff && g_e2e_diff++ < 20)
        fprintf(stderr, "[qcull] E2E DIFF: query 0x%08X eax culled %u, original %u\n",
                q, eax1, g_eax);
}

/* A group node's query: uint __thiscall (node, uint flags, query *q), ret 8. */
static void group_query(recomp_func_t lifted) {
    if (g_mode < 0) init();
    uint32_t node = g_ecx;
    uint32_t q = MEM32(g_esp + 8);
    g_calls++;
    if (g_mode == 3 && g_depth == 0) {
        g_depth++;
        verify_top(q, lifted);
        g_depth--;
        return;
    }
    if (g_mode == 0 || !g_cull_on || (MEM8(node + 0x28) & 1) || !cannot_touch(node, q)) {
        g_depth++;
        lifted();
        g_depth--;
        return;
    }
    g_culled++;
    if (g_mode == 2) {
        g_depth++;
        verify_node(node, q, lifted);
        g_depth--;
        return;
    }
    g_eax = 0;
    g_esp += 12;
}

void ht2_hook_005F2F20(void) { group_query(sub_005F2F20_lifted); }
void ht2_hook_005F2470(void) { group_query(sub_005F2470_lifted); }

/* FUN_005fc340: the scene's query entry (uint __thiscall (scene, flags, q)),
 * hooked only to know where a query starts, for mode 3. */
void ht2_hook_005FC340(void) {
    if (g_mode < 0) init();
    if (g_mode == 3 && g_depth == 0) {
        g_depth++;
        verify_top(MEM32(g_esp + 8), sub_005FC340_lifted);
        g_depth--;
        return;
    }
    g_depth++;
    sub_005FC340_lifted();
    g_depth--;
}
