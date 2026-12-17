#include "measure_core.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t local_add_kernel(uint64_t x) {
    uint64_t acc = x;
    for (uint64_t i = 0; i < 32; ++i) {
        acc = acc * 33ULL + i;
    }
    return acc;
}

static void test_tsc_and_caps(void) {
    uint32_t caps = measure_cpu_caps();
    assert((caps & MEASURE_CPU_HAS_TSC) != 0);

    uint32_t a0 = 0xdeadbeefu, a1 = 0xdeadbeefu;
    uint64_t t0 = measure_tsc_start(&a0);
    volatile uint64_t s = 0;
    for (int i = 0; i < 1000; ++i) s += (uint64_t)i;
    uint64_t t1 = measure_tsc_stop(&a1);
    (void)s;
    assert(t1 > t0);

    uint64_t f0 = measure_tsc_fence_start();
    uint32_t fa = 0;
    uint64_t f1 = measure_tsc_fence_stop(&fa);
    assert(f1 >= f0);
    printf("  [ok] tsc_and_caps (caps=0x%x, delta=%llu cyc)\n",
           caps, (unsigned long long)(t1 - t0));
}

static void test_alignment_trampolines(void) {
    /* Exercise all 8 code alignment slots x 4 stack pads = 32 combinations. */
    uint64_t expected_sink = 0;
    for (uint64_t i = 0; i < 10; ++i) {
        expected_sink ^= local_add_kernel(42);
    }

    for (uint32_t slot = 0; slot < MEASURE_ALIGN_SLOTS; ++slot) {
        for (uint32_t sp = 0; sp < MEASURE_STACK_PADS; ++sp) {
            measure_call_result_t r;
            measure_call_aligned(local_add_kernel, 42, 10, slot, sp * 16u, &r);
            assert(r.tsc_cycles > 0);
            assert(r.sink == expected_sink);
        }
    }

    /* Zero-iteration boundary test */
    measure_call_result_t zr;
    measure_call_aligned(local_add_kernel, 42, 0, 3, 32, &zr);
    assert(zr.tsc_cycles == 0);
    assert(zr.sink == 0);
    printf("  [ok] alignment_trampolines (32/32 code x stack slots verified)\n");
}

static void test_probe_and_rdpmc(void) {
    measure_probe_result_t p;
    assert(measure_probe_machine(-1, &p) == 0);
    assert(p.tsc_mhz > 100.0);
    assert(p.pin_ok);
    printf("  [ok] probe (arch=%s, tsc=%.1f MHz, overhead=%llu/%llu cyc, perf=%d, rdpmc=%d, jitter=%.2f%%)\n",
           p.arch, p.tsc_mhz,
           (unsigned long long)p.tsc_overhead_cycles,
           (unsigned long long)p.fence_overhead_cycles,
           p.perf_open_ok, p.rdpmc_ok, p.freq_jitter_pct);
}

static void test_stats_exact_parity(void) {
    /* Exact sign-test ranks matching tests/test_measure.py */
    assert(measure_median_ci_rank(15, 0.95) == 4);
    assert(measure_median_ci_rank(5, 0.95) == 0);
    assert(measure_min_pairs(0.95) == 6);

    /* Default sequential schedule: [15, 25, 35, 45, 55, 60] => FP = 3.76% */
    int looks[16], ranks[16];
    size_t nl = measure_look_schedule(15, 60, true, looks, 16);
    assert(nl == 6);
    assert(looks[0] == 15 && looks[5] == 60);
    measure_look_ranks(looks, nl, ranks);
    double fp = measure_null_exclusion_rate(looks, ranks, nl);
    assert(fp > 0.037 && fp < 0.038);

    /* Verdict boundaries */
    assert(measure_decide(1.03, 1.10, 0.02) == MEASURE_VERDICT_IMPROVED);
    assert(measure_decide(1.00, 1.03, 0.02) == MEASURE_VERDICT_INCONCLUSIVE);
    assert(measure_decide(0.99, 1.01, 0.02) == MEASURE_VERDICT_NO_EFFECT);
    assert(measure_decide(0.90, 0.97, 0.02) == MEASURE_VERDICT_REGRESSED);
    printf("  [ok] stats_exact_parity (default FP=%.4f%%)\n", fp * 100.0);
}

static void test_runner_pin_pmu_env(void) {
    measure_run_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.cmd           = "printf '%s' \"$MEASURE_ALIGN_PAD\" | wc -c";
    opts.pin_cpu       = 0;
    opts.collect_pmu   = true;
    opts.normalize_env = true;
    opts.env_pad_target = 16384;

    measure_run_result_t res;
    assert(measure_run_command(&opts, &res) == 0);
    assert(!res.timed_out);
    assert(res.returncode == 0);
    assert(res.wall_s > 0.0);
    assert(res.tsc_cycles > 0);
    assert(res.env_pad_bytes > 0);
    assert((size_t)atoi(res.stdout_buf) == res.env_pad_bytes);

    printf("  [ok] runner (wall=%.2fms, pad=%zu B, pmu=%d, cycles=%llu, ipc=%.2f)\n",
           res.wall_s * 1000.0, res.env_pad_bytes, res.pmu.available,
           (unsigned long long)res.pmu.cycles, res.pmu.ipc);
    measure_run_result_free(&res);

    /* Timeout test */
    memset(&opts, 0, sizeof(opts));
    opts.cmd       = "sleep 5";
    opts.timeout_s = 0.15;
    opts.pin_cpu   = -1;
    assert(measure_run_command(&opts, &res) == 0);
    assert(res.timed_out);
    measure_run_result_free(&res);
    printf("  [ok] runner timeout kill verified\n");
}

static void test_micro_dlopen_and_verdicts(void) {
    const char *lib = "./native/tests/test_kernels.so";
    char err[256] = {0};

    /* 1. Stack alignment verification across all 32 slots */
    measure_micro_opts_t mopts;
    memset(&mopts, 0, sizeof(mopts));
    mopts.lib_path    = lib;
    mopts.sym_name    = "kernel_stack_align_check";
    mopts.arg         = 7;
    mopts.iters       = 200;
    mopts.runs        = 32;
    mopts.warmup      = 4;
    mopts.pin_cpu     = 0;
    mopts.seed        = 42;
    mopts.align_sweep = true;
    mopts.metric      = MEASURE_MICRO_METRIC_TSC;

    measure_micro_result_t mres;
    assert(measure_micro_bench(&mopts, &mres, err, sizeof(err)) == 0);
    assert(mres.summary.median > 0.0);
    measure_micro_result_free(&mres);

    /* 2. Real speedup: hash_slow vs hash_fast => IMPROVED */
    measure_micro_compare_opts_t copts;
    memset(&copts, 0, sizeof(copts));
    copts.lib_a            = lib;
    copts.sym_a            = "kernel_hash_slow";
    copts.lib_b            = lib;
    copts.sym_b            = "kernel_hash_fast";
    copts.arg              = 128;
    copts.iters            = 100;
    copts.runs             = 16;
    copts.max_runs         = 32;
    copts.warmup           = 4;
    copts.until_conclusive = true;
    copts.min_effect       = 0.02;
    copts.pin_cpu          = 0;
    copts.seed             = 101;
    copts.align_sweep      = true;
    copts.metric           = MEASURE_MICRO_METRIC_TSC;

    measure_micro_compare_result_t cres;
    assert(measure_micro_compare(&copts, &cres, err, sizeof(err)) == 0);
    assert(cres.verdict == MEASURE_VERDICT_IMPROVED);
    assert(cres.gain > 1.5);
    printf("  [ok] micro_compare slow vs fast => %s (gain=%.2fx [%.2f, %.2f], rdpmc=%d)\n",
           measure_verdict_str(cres.verdict), cres.gain, cres.ci_lo, cres.ci_hi,
           cres.a.used_rdpmc);
    measure_micro_compare_result_free(&cres);

    /* 3. Branchy vs branchless on PMU branch-misses (if PMU available) */
    measure_pmu_ctx_t *pmu = measure_pmu_open_self();
    if (pmu) {
        measure_pmu_close(pmu);
        copts.sym_a  = "kernel_branchy";
        copts.sym_b  = "kernel_branchless";
        copts.arg    = 256;
        copts.iters  = 80;
        copts.runs   = 16;
        copts.metric = MEASURE_MICRO_METRIC_BRANCH_MISS;
        assert(measure_micro_compare(&copts, &cres, err, sizeof(err)) == 0);
        assert(cres.verdict == MEASURE_VERDICT_IMPROVED);
        printf("  [ok] micro_compare branchy vs branchless (rdpmc branch-misses) => %s (gain=%.1fx, ipc %.2f -> %.2f)\n",
               measure_verdict_str(cres.verdict), cres.gain,
               cres.a.median_ipc, cres.b.median_ipc);
        measure_micro_compare_result_free(&cres);
    }
}

int main(void) {
    printf("Running measure-core native C+asm tests...\n");
    test_tsc_and_caps();
    test_alignment_trampolines();
    test_probe_and_rdpmc();
    test_stats_exact_parity();
    test_runner_pin_pmu_env();
    test_micro_dlopen_and_verdicts();
    printf("All native C+asm tests passed!\n");
    return 0;
}
