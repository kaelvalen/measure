#define _GNU_SOURCE
#include "measure_core.h"

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Deterministic SplitMix64 PRNG for reproducible schedules and alignment shuffles. */
static uint64_t splitmix64(uint64_t *state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static uint64_t noop_calib_kernel(uint64_t x) {
    return x ^ 0x55aaULL;
}

static bool metric_is_higher_better(measure_micro_metric_t m) {
    return m == MEASURE_MICRO_METRIC_IPC;
}

static double extract_micro_metric(const measure_micro_sample_t *s,
                                   measure_micro_metric_t m) {
    switch (m) {
        case MEASURE_MICRO_METRIC_TSC:          return s->tsc_per_iter;
        case MEASURE_MICRO_METRIC_CYCLES:       return s->cycles_per_iter;
        case MEASURE_MICRO_METRIC_INSTRUCTIONS: return s->instructions_per_iter;
        case MEASURE_MICRO_METRIC_IPC:          return s->ipc;
        case MEASURE_MICRO_METRIC_BRANCH_MISS:  return s->branch_misses_per_iter;
        case MEASURE_MICRO_METRIC_CACHE_MISS:   return s->cache_misses_per_iter;
    }
    return s->tsc_per_iter;
}

static int resolve_kernel(const char *lib_path, const char *sym_name,
                          measure_bench_fn direct_fn,
                          void **dl_handle_out, measure_bench_fn *fn_out,
                          char *err_buf, size_t err_cap) {
    *dl_handle_out = NULL;
    if (direct_fn) {
        *fn_out = direct_fn;
        return 0;
    }
    if (!lib_path || !sym_name) {
        snprintf(err_buf, err_cap, "missing library path or symbol name");
        return -1;
    }
    void *h = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        snprintf(err_buf, err_cap, "dlopen(%s) failed: %s", lib_path, dlerror());
        return -1;
    }
    dlerror();
    void *sym = dlsym(h, sym_name);
    const char *derr = dlerror();
    if (derr != NULL || sym == NULL) {
        snprintf(err_buf, err_cap, "dlsym(%s, %s) failed: %s",
                 lib_path, sym_name, derr ? derr : "NULL symbol");
        dlclose(h);
        return -1;
    }
    *dl_handle_out = h;
    union { void *p; measure_bench_fn f; } u = { .p = sym };
    *fn_out = u.f;
    return 0;
}

static uint64_t calibrate_call_overhead(void) {
    uint64_t min_cyc = UINT64_MAX;
    measure_call_result_t r;
    for (int i = 0; i < 64; ++i) {
        measure_call_aligned(noop_calib_kernel, 1, 1, 0, 0, &r);
        if (!r.migrated && r.tsc_cycles < min_cyc) {
            min_cyc = r.tsc_cycles;
        }
    }
    return (min_cyc == UINT64_MAX) ? 0 : min_cyc;
}

static void run_one_sample(measure_bench_fn fn,
                           uint64_t arg,
                           uint64_t iters,
                           uint32_t code_slot,
                           uint32_t stack_pad,
                           measure_pmu_ctx_t *pmu,
                           measure_micro_metric_t metric,
                           measure_micro_sample_t *out,
                           bool *used_rdpmc_out) {
    memset(out, 0, sizeof(*out));
    out->code_slot = code_slot;
    out->stack_pad = stack_pad;

    uint32_t migrations = 0;
    measure_call_result_t call_res;
    measure_pmu_counts_t  pmu_delta;
    memset(&pmu_delta, 0, sizeof(pmu_delta));

    for (int attempt = 0; attempt < 4; ++attempt) {
        uint64_t p0[MEASURE_PMU_COUNT] = {0};
        uint64_t p1[MEASURE_PMU_COUNT] = {0};
        bool u0 = false, u1 = false;
        bool pmu_ok = false;

        if (pmu) {
            pmu_ok = measure_pmu_read_raw(pmu, p0, &u0);
        }
        measure_call_aligned(fn, arg, iters, code_slot, stack_pad, &call_res);
        if (pmu && pmu_ok) {
            pmu_ok = measure_pmu_read_raw(pmu, p1, &u1);
            if (pmu_ok) {
                measure_pmu_diff(pmu, p0, p1, u0 && u1, &pmu_delta);
                if (used_rdpmc_out && (u0 && u1)) *used_rdpmc_out = true;
            }
        }
        if (!call_res.migrated) {
            break;
        }
        ++migrations;
    }

    double denom = (iters > 0) ? (double)iters : 1.0;
    out->migrations             = migrations;
    out->tsc_per_iter           = (double)call_res.tsc_cycles / denom;
    if (pmu_delta.available) {
        out->cycles_per_iter        = (double)pmu_delta.cycles / denom;
        out->instructions_per_iter  = (double)pmu_delta.instructions / denom;
        out->ipc                    = pmu_delta.ipc;
        out->branch_misses_per_iter = (double)pmu_delta.branch_misses / denom;
        out->cache_misses_per_iter  = (double)pmu_delta.cache_misses / denom;
    } else {
        out->cycles_per_iter = out->tsc_per_iter;
    }
    out->metric_value = extract_micro_metric(out, metric);
    /* Prevent zero/negative values on ratio metrics when branch/cache misses == 0 */
    if (out->metric_value <= 0.0 &&
        (metric == MEASURE_MICRO_METRIC_BRANCH_MISS ||
         metric == MEASURE_MICRO_METRIC_CACHE_MISS)) {
        out->metric_value = 1e-9;
    }
}

static void aggregate_micro_samples(const measure_micro_sample_t *samples,
                                    size_t n,
                                    measure_micro_result_t *out) {
    if (n == 0) return;

    double *mvals = malloc(n * sizeof(double));
    double *tvals = malloc(n * sizeof(double));
    double *cvals = malloc(n * sizeof(double));
    double *ivals = malloc(n * sizeof(double));
    double *ipcs  = malloc(n * sizeof(double));
    double *bvals = malloc(n * sizeof(double));
    double *cmiss = malloc(n * sizeof(double));

    double *slot_buf[MEASURE_ALIGN_SLOTS]  = {0};
    double *stack_buf[MEASURE_STACK_PADS]  = {0};
    for (int s = 0; s < MEASURE_ALIGN_SLOTS; ++s) {
        slot_buf[s] = malloc(n * sizeof(double));
        out->slot_counts[s] = 0;
    }
    for (int p = 0; p < MEASURE_STACK_PADS; ++p) {
        stack_buf[p] = malloc(n * sizeof(double));
        out->stack_counts[p] = 0;
    }

    uint64_t total_mig = 0;
    for (size_t i = 0; i < n; ++i) {
        mvals[i] = samples[i].metric_value;
        tvals[i] = samples[i].tsc_per_iter;
        cvals[i] = samples[i].cycles_per_iter;
        ivals[i] = samples[i].instructions_per_iter;
        ipcs[i]  = samples[i].ipc;
        bvals[i] = samples[i].branch_misses_per_iter;
        cmiss[i] = samples[i].cache_misses_per_iter;
        total_mig += samples[i].migrations;

        uint32_t sl = samples[i].code_slot & 7u;
        slot_buf[sl][out->slot_counts[sl]++] = samples[i].metric_value;

        uint32_t sp = (samples[i].stack_pad >> 4) & 3u;
        stack_buf[sp][out->stack_counts[sp]++] = samples[i].metric_value;
    }

    out->total_migrations = total_mig;
    measure_summarize(mvals, n, &out->summary);
    measure_summarize(tvals, n, &out->tsc_summary);
    measure_summarize(cvals, n, &out->cycles_summary);
    measure_summarize(ivals, n, &out->inst_summary);

    measure_summary_t tmp;
    measure_summarize(ipcs, n, &tmp);
    out->median_ipc = tmp.median;
    measure_summarize(bvals, n, &tmp);
    out->median_branch_miss_rate = tmp.median;
    measure_summarize(cmiss, n, &tmp);
    out->median_cache_misses_per_iter = tmp.median;

    /* Per-code-alignment-slot medians and spread% */
    double min_slot = INFINITY, max_slot = 0.0;
    int active_slots = 0;
    for (int s = 0; s < MEASURE_ALIGN_SLOTS; ++s) {
        if (out->slot_counts[s] > 0) {
            measure_summarize(slot_buf[s], out->slot_counts[s], &tmp);
            out->slot_medians[s] = tmp.median;
            if (tmp.median < min_slot) min_slot = tmp.median;
            if (tmp.median > max_slot) max_slot = tmp.median;
            ++active_slots;
        }
        free(slot_buf[s]);
    }
    if (active_slots >= 2 && min_slot > 0.0 && isfinite(min_slot)) {
        out->alignment_spread_pct = ((max_slot - min_slot) / min_slot) * 100.0;
    }

    /* Per-stack-pad medians and spread% */
    double min_stack = INFINITY, max_stack = 0.0;
    int active_stacks = 0;
    for (int p = 0; p < MEASURE_STACK_PADS; ++p) {
        if (out->stack_counts[p] > 0) {
            measure_summarize(stack_buf[p], out->stack_counts[p], &tmp);
            out->stack_medians[p] = tmp.median;
            if (tmp.median < min_stack) min_stack = tmp.median;
            if (tmp.median > max_stack) max_stack = tmp.median;
            ++active_stacks;
        }
        free(stack_buf[p]);
    }
    if (active_stacks >= 2 && min_stack > 0.0 && isfinite(min_stack)) {
        out->stack_spread_pct = ((max_stack - min_stack) / min_stack) * 100.0;
    }

    free(mvals); free(tvals); free(cvals); free(ivals);
    free(ipcs);  free(bvals); free(cmiss);
}

static void build_alignment_order(uint64_t *rng_state,
                                  uint32_t order_out[MEASURE_ALIGN_SLOTS * MEASURE_STACK_PADS]) {
    enum { GRID = MEASURE_ALIGN_SLOTS * MEASURE_STACK_PADS };
    for (uint32_t i = 0; i < GRID; ++i) order_out[i] = i;
    for (uint32_t i = GRID - 1; i > 0; --i) {
        uint32_t j = (uint32_t)(splitmix64(rng_state) % (i + 1));
        uint32_t tmp = order_out[i];
        order_out[i] = order_out[j];
        order_out[j] = tmp;
    }
}

int measure_micro_bench(const measure_micro_opts_t *opts, measure_micro_result_t *out,
                        char *err_buf, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    out->pinned_cpu = -1;
    out->cache_event_name = "unavailable";

    if (!opts || opts->runs < 1 || opts->iters < 1) {
        snprintf(err_buf, err_cap, "micro bench requires runs >= 1 and iters >= 1");
        return -1;
    }

    void *dl_handle = NULL;
    measure_bench_fn fn = NULL;
    if (resolve_kernel(opts->lib_path, opts->sym_name, opts->direct_fn,
                       &dl_handle, &fn, err_buf, err_cap) != 0) {
        return -1;
    }

    int pinned_cpu = -1;
    (void)measure_pin_to_cpu(opts->pin_cpu, &pinned_cpu);
    out->pinned_cpu = pinned_cpu;

    measure_pmu_ctx_t *pmu = measure_pmu_open_self();
    if (pmu) {
        out->pmu_available    = true;
        out->used_rdpmc       = measure_pmu_has_rdpmc(pmu);
        out->cache_event_name = measure_pmu_cache_event_name(pmu);
    } else if (opts->metric != MEASURE_MICRO_METRIC_TSC) {
        snprintf(err_buf, err_cap,
                 "requested hardware PMU metric requires perf_event_open (check perf_event_paranoid)");
        if (dl_handle) dlclose(dl_handle);
        return -1;
    }

    out->tsc_overhead_cycles = calibrate_call_overhead();

    /* Warmup */
    for (int w = 0; w < opts->warmup; ++w) {
        measure_micro_sample_t dummy;
        run_one_sample(fn, opts->arg, opts->iters, (uint32_t)(w & 7),
                       (uint32_t)((w & 3) * 16), pmu, opts->metric, &dummy, NULL);
    }

    out->samples = calloc((size_t)opts->runs, sizeof(measure_micro_sample_t));
    if (!out->samples) {
        if (pmu) measure_pmu_close(pmu);
        if (dl_handle) dlclose(dl_handle);
        snprintf(err_buf, err_cap, "out of memory");
        return -1;
    }
    out->sample_count = (size_t)opts->runs;

    uint64_t rng = (opts->seed != 0) ? (uint64_t)opts->seed : 0x123456789abcdef0ULL;
    uint32_t grid[MEASURE_ALIGN_SLOTS * MEASURE_STACK_PADS];
    build_alignment_order(&rng, grid);

    bool saw_rdpmc = false;
    for (int i = 0; i < opts->runs; ++i) {
        uint32_t slot = 0, spad = 0;
        if (opts->align_sweep) {
            uint32_t g = grid[(size_t)i % (MEASURE_ALIGN_SLOTS * MEASURE_STACK_PADS)];
            slot = g & 7u;
            spad = ((g >> 3) & 3u) * 16u;
        }
        run_one_sample(fn, opts->arg, opts->iters, slot, spad, pmu,
                       opts->metric, &out->samples[i], &saw_rdpmc);
    }
    out->used_rdpmc = saw_rdpmc;

    aggregate_micro_samples(out->samples, out->sample_count, out);

    if (pmu) measure_pmu_close(pmu);
    if (dl_handle) dlclose(dl_handle);
    return 0;
}

void measure_micro_result_free(measure_micro_result_t *res) {
    if (!res) return;
    free(res->samples);
    res->samples = NULL;
    res->sample_count = 0;
}

int measure_micro_compare(const measure_micro_compare_opts_t *opts,
                          measure_micro_compare_result_t *out,
                          char *err_buf, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    out->a.pinned_cpu = -1;
    out->b.pinned_cpu = -1;
    out->a.cache_event_name = "unavailable";
    out->b.cache_event_name = "unavailable";

    if (!opts || opts->runs < 2 || opts->iters < 1) {
        snprintf(err_buf, err_cap, "micro compare requires runs >= 2 and iters >= 1");
        return -1;
    }

    void *dl_a = NULL, *dl_b = NULL;
    measure_bench_fn fn_a = NULL, fn_b = NULL;
    if (resolve_kernel(opts->lib_a, opts->sym_a, opts->fn_a,
                       &dl_a, &fn_a, err_buf, err_cap) != 0) {
        return -1;
    }
    if (resolve_kernel(opts->lib_b, opts->sym_b, opts->fn_b,
                       &dl_b, &fn_b, err_buf, err_cap) != 0) {
        if (dl_a) dlclose(dl_a);
        return -1;
    }

    int pinned_cpu = -1;
    (void)measure_pin_to_cpu(opts->pin_cpu, &pinned_cpu);
    out->a.pinned_cpu = pinned_cpu;
    out->b.pinned_cpu = pinned_cpu;

    measure_pmu_ctx_t *pmu = measure_pmu_open_self();
    if (pmu) {
        out->a.pmu_available    = out->b.pmu_available    = true;
        out->a.used_rdpmc       = out->b.used_rdpmc       = measure_pmu_has_rdpmc(pmu);
        out->a.cache_event_name = out->b.cache_event_name = measure_pmu_cache_event_name(pmu);
    } else if (opts->metric != MEASURE_MICRO_METRIC_TSC) {
        snprintf(err_buf, err_cap,
                 "requested hardware PMU metric requires perf_event_open (check perf_event_paranoid)");
        if (dl_a) dlclose(dl_a);
        if (dl_b) dlclose(dl_b);
        return -1;
    }

    uint64_t ov = calibrate_call_overhead();
    out->a.tsc_overhead_cycles = ov;
    out->b.tsc_overhead_cycles = ov;

    /* Warmup both sides interleaved. */
    for (int w = 0; w < opts->warmup; ++w) {
        measure_micro_sample_t dummy;
        uint32_t sl = (uint32_t)(w & 7);
        uint32_t sp = (uint32_t)((w & 3) * 16);
        run_one_sample(fn_a, opts->arg, opts->iters, sl, sp, pmu, opts->metric, &dummy, NULL);
        run_one_sample(fn_b, opts->arg, opts->iters, sl, sp, pmu, opts->metric, &dummy, NULL);
    }

    int max_runs = (opts->max_runs > opts->runs) ? opts->max_runs : opts->runs;
    int looks[32], ranks[32];
    size_t n_looks = measure_look_schedule(opts->runs, max_runs,
                                           opts->until_conclusive, looks, 32);
    measure_look_ranks(looks, n_looks, ranks);
    out->null_fp_bound = measure_null_exclusion_rate(looks, ranks, n_looks);

    measure_micro_sample_t *sa = calloc((size_t)max_runs, sizeof(measure_micro_sample_t));
    measure_micro_sample_t *sb = calloc((size_t)max_runs, sizeof(measure_micro_sample_t));
    double *va                 = calloc((size_t)max_runs, sizeof(double));
    double *vb                 = calloc((size_t)max_runs, sizeof(double));
    char   *sched              = calloc((size_t)max_runs * 2 + 1, sizeof(char));
    if (!sa || !sb || !va || !vb || !sched) {
        free(sa); free(sb); free(va); free(vb); free(sched);
        if (pmu) measure_pmu_close(pmu);
        if (dl_a) dlclose(dl_a);
        if (dl_b) dlclose(dl_b);
        snprintf(err_buf, err_cap, "out of memory");
        return -1;
    }

    uint64_t rng_sched = (opts->seed != 0) ? (uint64_t)opts->seed : 0x243f6a8885a308d3ULL;
    uint64_t rng_align = rng_sched ^ 0xa5a5a5a55a5a5a5aULL;
    uint32_t grid[MEASURE_ALIGN_SLOTS * MEASURE_STACK_PADS];
    build_alignment_order(&rng_align, grid);

    out->higher_better = metric_is_higher_better(opts->metric);

    int done = 0;
    bool rdpmc_a = false, rdpmc_b = false;
    measure_verdict_t verdict = MEASURE_VERDICT_INCONCLUSIVE;
    double lo = 0.0, hi = INFINITY, level = 0.95;
    int used_rank = 0;

    for (size_t li = 0; li < n_looks; ++li) {
        int target = looks[li];
        for (int pair = done; pair < target; ++pair) {
            bool b_first = (splitmix64(&rng_sched) & 1ULL) != 0;
            sched[pair * 2]     = b_first ? 'B' : 'A';
            sched[pair * 2 + 1] = b_first ? 'A' : 'B';

            uint32_t slot = 0, spad = 0;
            if (opts->align_sweep) {
                uint32_t g = grid[(size_t)pair % (MEASURE_ALIGN_SLOTS * MEASURE_STACK_PADS)];
                slot = g & 7u;
                spad = ((g >> 3) & 3u) * 16u;
            }

            if (b_first) {
                run_one_sample(fn_b, opts->arg, opts->iters, slot, spad, pmu,
                               opts->metric, &sb[pair], &rdpmc_b);
                run_one_sample(fn_a, opts->arg, opts->iters, slot, spad, pmu,
                               opts->metric, &sa[pair], &rdpmc_a);
            } else {
                run_one_sample(fn_a, opts->arg, opts->iters, slot, spad, pmu,
                               opts->metric, &sa[pair], &rdpmc_a);
                run_one_sample(fn_b, opts->arg, opts->iters, slot, spad, pmu,
                               opts->metric, &sb[pair], &rdpmc_b);
            }
            va[pair] = sa[pair].metric_value;
            vb[pair] = sb[pair].metric_value;
        }
        done = target;
        level     = measure_look_level(li, n_looks);
        used_rank = ranks[li];
        measure_gain_ci(va, vb, (size_t)done, out->higher_better,
                        level, used_rank, &lo, &hi);
        verdict = measure_decide(lo, hi, opts->min_effect);

        out->looks[out->look_count++] = (measure_look_record_t){
            .pairs    = done,
            .ci_level = level,
            .ci_rank  = used_rank,
            .ci_lo    = lo,
            .ci_hi    = hi,
            .verdict  = verdict
        };
        if (verdict != MEASURE_VERDICT_INCONCLUSIVE) {
            break;
        }
    }

    sched[done * 2] = '\0';
    out->verdict          = verdict;
    out->gain             = measure_paired_gain(va, vb, (size_t)done, out->higher_better);
    out->ci_lo            = lo;
    out->ci_hi            = hi;
    out->ci_level         = level;
    out->ci_rank          = used_rank;
    out->pairs            = done;
    out->budget_exhausted = opts->until_conclusive && (verdict == MEASURE_VERDICT_INCONCLUSIVE);
    out->schedule         = sched;

    out->a.samples      = sa;
    out->a.sample_count = (size_t)done;
    out->a.used_rdpmc   = rdpmc_a;
    out->b.samples      = sb;
    out->b.sample_count = (size_t)done;
    out->b.used_rdpmc   = rdpmc_b;

    aggregate_micro_samples(sa, (size_t)done, &out->a);
    aggregate_micro_samples(sb, (size_t)done, &out->b);

    double threshold_pct = opts->min_effect * 100.0;
    out->alignment_warning =
        (out->a.alignment_spread_pct > threshold_pct) ||
        (out->b.alignment_spread_pct > threshold_pct) ||
        (out->a.stack_spread_pct > threshold_pct) ||
        (out->b.stack_spread_pct > threshold_pct);

    free(va);
    free(vb);
    if (pmu) measure_pmu_close(pmu);
    if (dl_a) dlclose(dl_a);
    if (dl_b) dlclose(dl_b);
    return 0;
}

void measure_micro_compare_result_free(measure_micro_compare_result_t *res) {
    if (!res) return;
    measure_micro_result_free(&res->a);
    measure_micro_result_free(&res->b);
    free(res->schedule);
    res->schedule = NULL;
}
