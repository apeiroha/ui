/* Stack trim policy: numeric assertions.
 *
 * tests/test_stack_policy.c covers the public knobs (the setters and
 * the budget).  This file covers what the runtime actually *does* with
 * them, in numbers that must not drift:
 *
 *   - which madvise advice each policy produces,
 *   - how many madvise calls a recycle costs,
 *   - that the trim covers the committed region and, on a reused arena
 *     slot, the slot's true RW extent - and never more (the sliver
 *     regression test at the bottom of this file),
 *   - that the memory budget counts fault-driven stack depth: a goro
 *     that goes deep and unwinds before any park is accounted for by
 *     its deepest fault, not pooled at used ~= 0,
 *   - that MADV_DONTNEED gives the pages back right away while
 *     MADV_FREE only marks them reclaimable.
 *
 * The last one is the interesting distinction: MADV_DONTNEED unmaps the
 * pages at once, MADV_FREE leaves them resident until the kernel needs
 * the memory.  The resident set is what tells the two apart - a minor
 * fault count does not, because a write to a lazily freed page counts
 * as a fault too and is much cheaper than a real page allocation.
 *
 * The advice is observed through a UI_DEBUG_STACK_TRIM hook, so the
 * release build is unaffected.
 */
#include "ui.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>

static int passed, failed;

static void
check(int ok, const char *name)
{
    if (ok) { printf("  TEST: %-56s ... PASS\n", name); passed++; }
    else    { printf("  TEST: %-56s ... FAIL\n", name); failed++; }
}

/* Resident set in kB, from /proc/self/status. */
static long
rss_kb(void)
{
    FILE *f = fopen("/proc/self/status", "r");
    if (!f)
        return -1;
    char line[256];
    long kb = 0;
    while (fgets(line, sizeof(line), f))
    {
        if (!strncmp(line, "VmRSS:", 6))
        {
            kb = strtol(line + 6, NULL, 10);
            break;
        }
    }
    fclose(f);
    return kb;
}

static int spawn_done;

static void
worker(void)
{
    __sync_fetch_and_add(&spawn_done, 1);
}

/* One spawn+exit: the goroutine comes out of the pre-allocated pool,
 * runs and is recycled, which is where the trim happens. */
static void
one_spawn(void)
{
    spawn_done = 0;
    ui_Go(worker);
    ui_Run();
}

/* ── The advice each policy produces ── */

static void
check_advice(ui_StackTrimPolicy policy, int want_calls, int want_advice,
             const char *name)
{
    ui_SetStackTrimPolicy(policy);
    ui_SetStackMemoryLimit(0);
    ui_debug_trim_calls = 0;
    ui_debug_trim_advice = -1;

    if (ui_Init() != 0)
    {
        check(0, name);
        return;
    }
    one_spawn();
    ui_Fini();

    check(ui_debug_trim_calls == want_calls &&
              (want_calls == 0 || ui_debug_trim_advice == want_advice),
          name);
}

/* ── The trim covers the committed region (fresh slot: exact) ── */

static void
check_trim_bound(const char *name)
{
    ui_SetStackTrimPolicy(UI_STACK_TRIM_DONTNEED);
    ui_SetStackMemoryLimit(0);
    ui_debug_trim_calls = 0;
    ui_debug_trim_len = 0;
    ui_debug_stack_committed = 0;

    if (ui_Init() != 0)
    {
        check(0, name);
        return;
    }
    one_spawn();
    ui_Fini();

    /* A fresh (never grown, never reused) slot has slot_commit ==
     * committed, so the trim extent is exactly the committed region.
     * On reused slots the extent may be larger (stale RW from the
     * previous tenant) - see check_sliver_regression below. */
    check(ui_debug_trim_len > 0 &&
              ui_debug_trim_len <= ui_debug_stack_committed,
          name);
}

/* ── Do the pages go back, and when? ── */

#define DEEP_LEVELS 128            /* 128 * 4KB = 512KB of stack */
#define DEEP_STACK  (1024 * 1024)

static volatile char sink;

/* A goroutine that uses half a megabyte of stack and then returns,
 * unwinding its frames on the way out.
 *
 * The trim must not depend on the goroutine being *seen* at its
 * deepest: the low-water mark is sampled when it switches out, and by
 * then the deep frames are gone.  An earlier version bounded the trim
 * with that mark, which left deep goroutines' pages resident forever
 * (measured: 364MB resident for a deep workload under MADV_DONTNEED,
 * the "lowest resident set" policy).  This workload has no yield while
 * deep on purpose - it is the regression test for that. */
static void
touch_stack(int depth)
{
    volatile char buf[4096];
    /* Volatile writes, not memset: at -O3 the compiler can see that only
     * buf[0] is ever read and shrink the touch to a single byte, which
     * would make the whole test measure one page of stack. */
    for (int i = 0; i < 4096; i += 64)
        buf[i] = (char)(depth + i);
    if (depth == 0)
    {
        sink = buf[0];
        return;
    }
    touch_stack(depth - 1);
    sink = buf[depth & 4095];      /* used after the call: no tail call */
}

static void
deep_worker(void)
{
    touch_stack(DEEP_LEVELS);
}

/* Run the deep workload and report the resident set afterwards.
 *
 * Several goroutines, not one: a single stack's pages are a rounding
 * error in the process RSS, and the point is what the *pool* keeps. */
#define DEEP_N 64

static long
resident_after_deep_run(void)
{
    if (ui_Init() != 0)
        return -1;
    spawn_done = 0;
    for (int i = 0; i < DEEP_N; i++)
        ui_GoSized(deep_worker, DEEP_STACK);
    ui_Run();
    long after = rss_kb();
    ui_Fini();
    return after;
}

static void
check_resident_deep(ui_StackTrimPolicy policy, int expect_returned,
                    const char *name)
{
    ui_SetStackTrimPolicy(UI_STACK_TRIM_NONE);
    ui_SetStackMemoryLimit(0);
    long kept_after = resident_after_deep_run();

    ui_SetStackTrimPolicy(policy);
    ui_SetStackMemoryLimit(0);
    long after = resident_after_deep_run();

    if (after < 0 || kept_after < 0)
    {
        check(0, name);
        return;
    }
    /* DEEP_N goroutines * 512KB of touched stack, in kB. */
    long deep_kb = (long)DEEP_N * (DEEP_LEVELS * 4);
    long kept = kept_after > after ? kept_after - after : 0;
    if (expect_returned)
        check(kept >= deep_kb / 2, name);
    else
        check(kept < deep_kb / 2, name);
}

static void
check_resident(ui_StackTrimPolicy policy, int expect_returned, const char *name)
{
    /* The reference: a run that keeps its pages.  The difference
     * between the two resident sets is what the policy gave back. */
    ui_SetStackTrimPolicy(UI_STACK_TRIM_NONE);
    ui_SetStackMemoryLimit(0);
    long kept_after = resident_after_deep_run();

    ui_SetStackTrimPolicy(policy);
    ui_SetStackMemoryLimit(0);
    long after = resident_after_deep_run();

    if (after < 0 || kept_after < 0)
    {
        check(0, name);
        return;
    }
    long kept = kept_after > after ? kept_after - after : 0;

    if (expect_returned)
        check(kept >= 128, name);
    else
        check(kept < 128, name);
}

/* ── Stale slot extent regression (the sliver gap) ──
 *
 * A reused arena slot keeps the previous tenant's larger RW region
 * (init skips the mprotect when slot_commit already covers it), and a
 * tenant that recurses into that stale region faults on NOTHING, so its
 * stack_committed stays small.  When the trim was bounded by
 * committed, the pages the tenant touched inside the stale extent stayed
 * resident under EVERY policy - measured: 672KB per slot under
 * MADV_DONTNEED (the "lowest RSS" policy), invisible to the memory
 * budget as well.  The fix: ui_stack_grow keeps slot_commit current and
 * the trim covers max(committed, slot extent).
 *
 * Scenario (deterministic, mirrors the field report):
 *   - budget 512KB + DONTNEED;
 *   - UI_GORO_PREALLOC deep throwaways drain the warm pool; each yields
 *     at its deepest frame so the budget's low-water mark (sampled at
 *     switch-out) records the depth -> over budget -> DESTROYED -> slot
 *     returned with the grown RW extent (~1MB) and an accurate
 *     slot_commit;
 *   - tenant S spawns in a second Run: pools are empty -> arena alloc ->
 *     ctz picks a returned slot; S commits 128KB, touches ~917KB inside
 *     the stale ~1MB RW region without faulting, and is recycled;
 *   - mincore() asserts the sliver [top-800KB, top-128KB) is gone.
 *
 * Pre-fix this fails with ~168/168 pages resident; post-fix it must be 0.
 */

#define SLV_BUDGET       (512 * 1024)
#define SLV_THROW_LEVELS 150      /* ~627KB touched: over budget -> destroy */
#define SLV_S_LEVELS     220      /* ~917KB: inside the stale ~1MB RW extent */
#define SLV_LO_KB        800      /* mincore range [top-800KB, top-128KB) */

static void  *slv_base;
static size_t slv_reserve, slv_committed;
static int    slv_recorded;
static volatile char slv_sink;

/* Recurse like touch_stack, but yield at the deepest frame: the yield is
 * what makes the throwaway report used > budget at recycle (stack_low is
 * sampled at switch-out) so it is destroyed and its slot returned. */
static void
slv_deep_yield(int depth)
{
    volatile char buf[4096];
    for (int i = 0; i < 4096; i += 64)
        buf[i] = (char)(depth + i);
    if (depth > 0)
    {
        slv_deep_yield(depth - 1);
        slv_sink += buf[0];          /* used after the call: no tail call */
    }
    else
        ui_Yield();                  /* park at max depth */
}

static void
slv_throwaway(void)
{
    slv_deep_yield(SLV_THROW_LEVELS);
}

static void
slv_tenant(void)
{
    ui_vCPU *v = ui_this_vcpu;
    ui_Goro *g = v ? v->current : NULL;
    if (g && !slv_recorded)
    {
        slv_base = g->stack_base;
        slv_reserve = g->stack_reserve;
        slv_committed = g->stack_committed;
        slv_recorded = 1;
    }
    touch_stack(SLV_S_LEVELS);
}

static void
check_sliver_regression(void)
{
    ui_SetStackTrimPolicy(UI_STACK_TRIM_DONTNEED);
    ui_SetStackMemoryLimit(SLV_BUDGET);
    if (ui_Init() != 0)
    {
        check(0, "sliver: ui_Init");
        return;
    }

    for (int i = 0; i < UI_GORO_PREALLOC; i++)
        ui_Go(slv_throwaway);
    ui_Run();                  /* all throwaways destroyed, slots returned */

    ui_Go(slv_tenant);         /* pools empty -> arena -> stale slot */
    ui_Run();

    /* F2 direct: the last trim in this test is tenant S's recycle -
     * ui_Fini would overwrite the hook with its own hard trims, so
     * assert here, before Fini.  With the slot-extent fix the range
     * must exceed S's small committed size; without it the range
     * equals committed and this fails even if the pages happened to
     * be released some other way. */
    check(ui_debug_trim_len > ui_debug_stack_committed,
          "sliver: trim range extended beyond committed (slot extent)");

    /* Scenario precondition: S must never have faulted (committed stayed
     * at the init size); if S had grown, the trim would cover its usage
     * even without the slot-extent fix and the test would pass vacuously. */
    check(slv_recorded && slv_committed < 256 * 1024,
          "sliver scenario: tenant S never faulted (committed stayed small)");

    if (slv_recorded)
    {
        char *top = (char *)slv_base + slv_reserve;
        char *lo = top - (SLV_LO_KB * 1024);
        char *hi = top - (128 * 1024);
        size_t len = (size_t)(hi - lo);
        size_t npages = len / 4096;
        unsigned char *vec = calloc(npages, 1);
        long resident = -1;
        if (vec && mincore(lo, len, vec) == 0)
        {
            resident = 0;
            for (size_t i = 0; i < npages; i++)
                resident += (vec[i] & 1) ? 1 : 0;
        }
        free(vec);
        check(resident == 0,
              "sliver pages are released under DONTNEED (mincore == 0)");
    }
    ui_Fini();
}

/* ── F3: the budget accounts for fault-driven stack depth ──
 *
 * stack_low is sampled at switch-out, which misses goroutines that go
 * deep and unwind before any park: the frames are gone by the time they
 * switch out, so switch-out sampling alone reports used ~= 0 and the
 * budget would POOL a stack that actually consumed ~900KB.  Fix F3
 * (ui_stack_grow) records the fault address, so the depth is captured
 * at fault time and the budget sees it.
 *
 * Behavioral assertion: one goroutine touches ~917KB (default 128KB
 * commit -> guaranteed fault/grow: 128K->260K->524K->1052K, no yield
 * while deep), then exits and unwinds.  Under a 384KB budget:
 *   with F3:    used ~= 524-528KB (deepest fault boundary) > budget
 *               -> DESTROYED -> per-vCPU pool stays empty;
 *   without F3: used ~= 4KB (exit-time rsp near the stack top)
 *               -> POOLED -> pool count 1.
 * Runs LAST: it pins UI_NVCPUS=1 through the process environment. */

#define F3_BUDGET (384 * 1024)
#define F3_LEVELS 220            /* ~917KB touched: faults, grows, unwinds */

static void
f3_worker(void)
{
    touch_stack(F3_LEVELS);
}

static void
check_f3_budget_accounting(void)
{
    setenv("UI_NVCPUS", "1", 1);
    ui_SetStackTrimPolicy(UI_STACK_TRIM_NONE);
    ui_SetStackMemoryLimit(F3_BUDGET);
    if (ui_Init() != 0)
    {
        check(0, "f3: ui_Init");
        return;
    }
    ui_Go(f3_worker);
    ui_Run();

    check(g_ui_sched.vcpus[0].goro_pool_count == 0,
          "f3: deep-then-unwound goro is destroyed, not pooled");
    check(ui_stack_pool_bytes == 0,
          "f3: pool byte accounting sees nothing (stack was dropped)");
    ui_Fini();
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== UI stack trim policy (numeric) tests ===\n");

#ifndef UI_DEBUG_STACK_TRIM
    printf("  TEST: built without UI_DEBUG_STACK_TRIM ... FAIL\n");
    printf("\n=== Results: 0 passed, 1 failed ===\n");
    return 1;
#else
    check_advice(UI_STACK_TRIM_NONE, 0, -1,
                 "UI_STACK_TRIM_NONE performs no madvise at all");
    check_advice(UI_STACK_TRIM_FREE, 1, MADV_FREE,
                 "UI_STACK_TRIM_FREE asks for MADV_FREE");
    check_advice(UI_STACK_TRIM_DONTNEED, 1, MADV_DONTNEED,
                 "UI_STACK_TRIM_DONTNEED asks for MADV_DONTNEED");
    check_trim_bound("the trim never reaches past the committed region");

    /* The pages: MADV_DONTNEED unmaps them at once, so they are gone
     * from the resident set right after the recycle.  MADV_FREE only
     * marks them reclaimable - the kernel gives them back when it
     * needs the memory, not before - so they are still resident. */
    check_resident(UI_STACK_TRIM_DONTNEED, 1,
                   "MADV_DONTNEED returns the pages right away");
    check_resident(UI_STACK_TRIM_FREE, 0,
                   "MADV_FREE keeps the pages resident until pressure");
    check_resident(UI_STACK_TRIM_NONE, 0,
                   "keeping the pages returns nothing to the kernel");

    /* The deep goroutine's pages are returned too.  This is the
     * regression test for the low-water bound: the goroutine recurses
     * to 512KB and returns without ever yielding while deep, so a trim
     * driven by "the deepest address we have seen" would leave every
     * one of those pages resident. */
    check_resident_deep(UI_STACK_TRIM_DONTNEED, 1,
                        "a goroutine that recursed deep has its pages returned");

    check_sliver_regression();
    check_f3_budget_accounting();

    printf("\n=== Results: %d passed, %d failed ===\n", passed, failed);
    return failed ? 1 : 0;
#endif
}
