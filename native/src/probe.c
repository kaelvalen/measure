#define _GNU_SOURCE
#include "measure_core.h"

#include <errno.h>
#include <math.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_monotonic_raw_ns(void) {
    struct timespec ts;
#ifdef CLOCK_MONOTONIC_RAW
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t ua = *(const uint64_t *)a;
    uint64_t ub = *(const uint64_t *)b;
    return (ua > ub) - (ua < ub);
}

int measure_pin_to_cpu(int cpu_id, int *actual_cpu_out) {
    int target = cpu_id;
    if (target < 0) {
        target = sched_getcpu();
        if (target < 0) target = 0;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(target, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        if (actual_cpu_out) *actual_cpu_out = sched_getcpu();
        return -1;
    }
    if (actual_cpu_out) *actual_cpu_out = target;
    return 0;
}

static int read_perf_paranoid(void) {
    FILE *f = fopen("/proc/sys/kernel/perf_event_paranoid", "r");
    if (!f) return 999;
    int val = 999;
    if (fscanf(f, "%d", &val) != 1) val = 999;
    fclose(f);
    return val;
}

static uint64_t calibrate_tsc_overhead(bool fence_only) {
    enum { SAMPLES = 512 };
    uint64_t deltas[SAMPLES];
    /* Warmup */
    for (int i = 0; i < 64; ++i) {
        uint32_t aux = 0;
        if (fence_only) {
            (void)measure_tsc_fence_start();
            (void)measure_tsc_fence_stop(&aux);
        } else {
            (void)measure_tsc_start(&aux);
            (void)measure_tsc_stop(&aux);
        }
    }
    for (int i = 0; i < SAMPLES; ++i) {
        uint32_t a0 = 0, a1 = 0;
        uint64_t t0, t1;
        if (fence_only) {
            t0 = measure_tsc_fence_start();
            t1 = measure_tsc_fence_stop(&a1);
        } else {
            t0 = measure_tsc_start(&a0);
            t1 = measure_tsc_stop(&a1);
        }
        deltas[i] = (t1 >= t0) ? (t1 - t0) : 0;
    }
    qsort(deltas, SAMPLES, sizeof(uint64_t), cmp_u64);
    /* Return 10th percentile (floor overhead without interrupt spikes) */
    return deltas[SAMPLES / 10];
}

static void busy_spin_iters(uint64_t n) {
    volatile uint64_t acc = 1;
    for (uint64_t i = 0; i < n; ++i) {
        acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
    }
    (void)acc;
}

int measure_probe_machine(int pin_cpu, measure_probe_result_t *out) {
    memset(out, 0, sizeof(*out));
    out->arch          = measure_arch_name();
    out->cpu_caps      = measure_cpu_caps();
    out->has_rdtscp    = (out->cpu_caps & MEASURE_CPU_HAS_RDTSCP) != 0;
    out->invariant_tsc = (out->cpu_caps & MEASURE_CPU_HAS_INVARIANT_TSC) != 0;
    out->perf_paranoid = read_perf_paranoid();
    out->pinned_cpu    = -1;
    out->cache_event_name = "unavailable";

    int actual_cpu = -1;
    if (measure_pin_to_cpu(pin_cpu, &actual_cpu) == 0) {
        out->pin_ok     = true;
        out->pinned_cpu = actual_cpu;
    } else {
        out->pin_ok     = false;
        out->pinned_cpu = actual_cpu;
    }

    /* Calibrate serialized and fence-only TSC overhead. */
    out->tsc_overhead_cycles   = calibrate_tsc_overhead(false);
    out->fence_overhead_cycles = calibrate_tsc_overhead(true);

    /* Calibrate TSC frequency against CLOCK_MONOTONIC_RAW (~20 ms). */
    uint64_t ns0 = now_monotonic_raw_ns();
    uint64_t c0  = measure_tsc_start(NULL);
    while (now_monotonic_raw_ns() - ns0 < 20000000ULL) {
        busy_spin_iters(5000);
    }
    uint64_t c1  = measure_tsc_stop(NULL);
    uint64_t ns1 = now_monotonic_raw_ns();
    if (ns1 > ns0 && c1 > c0) {
        /* (cycles / ns) * 1000 = MHz */
        out->tsc_mhz = ((double)(c1 - c0) / (double)(ns1 - ns0)) * 1000.0;
    }

    /* Probe self-process perf_event_open + userspace RDPMC + clock jitter. */
    measure_pmu_ctx_t *pmu = measure_pmu_open_self();
    if (pmu) {
        out->perf_open_ok     = true;
        out->cache_event_name = measure_pmu_cache_event_name(pmu);

        uint64_t r0[MEASURE_PMU_COUNT], r1[MEASURE_PMU_COUNT];
        bool u0 = false, u1 = false;
        bool ok0 = measure_pmu_read_raw(pmu, r0, &u0);
        busy_spin_iters(50000);
        bool ok1 = measure_pmu_read_raw(pmu, r1, &u1);
        out->rdpmc_ok = ok0 && ok1 && u0 && u1 &&
                        (r1[MEASURE_PMU_CYCLES] > r0[MEASURE_PMU_CYCLES]);

        /* Measure core frequency jitter across 8 short bursts using HW cycles / ns. */
        double ghz_samples[8];
        int valid = 0;
        for (int b = 0; b < 8; ++b) {
            uint64_t s0[MEASURE_PMU_COUNT], s1[MEASURE_PMU_COUNT];
            uint64_t t0 = now_monotonic_raw_ns();
            measure_pmu_read_raw(pmu, s0, NULL);
            busy_spin_iters(200000);
            measure_pmu_read_raw(pmu, s1, NULL);
            uint64_t t1 = now_monotonic_raw_ns();
            if (t1 > t0 && s1[MEASURE_PMU_CYCLES] > s0[MEASURE_PMU_CYCLES]) {
                ghz_samples[valid++] = (double)(s1[MEASURE_PMU_CYCLES] - s0[MEASURE_PMU_CYCLES]) /
                                       (double)(t1 - t0);
            }
        }
        if (valid >= 2) {
            measure_summary_t s;
            measure_summarize(ghz_samples, (size_t)valid, &s);
            out->freq_jitter_pct = s.cv * 100.0;
        }
        measure_pmu_close(pmu);
    } else {
        out->perf_open_ok = false;
        out->rdpmc_ok     = false;
        snprintf(out->error_detail, sizeof(out->error_detail),
                 "perf_event_open failed (errno=%d: %s, perf_event_paranoid=%d)",
                 errno, strerror(errno), out->perf_paranoid);
    }
    return 0;
}
