#ifndef MEASURE_CORE_H
#define MEASURE_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEASURE_CORE_VERSION "0.2.0"

#define MEASURE_ALIGN_SLOTS 8
#define MEASURE_STACK_PADS  4

/* Exit codes matching measure.py */
enum {
    MEASURE_EXIT_OK          = 0,
    MEASURE_EXIT_ERROR       = 1,
    MEASURE_EXIT_NO_EFFECT   = 2,
    MEASURE_EXIT_REGRESSED   = 3,
    MEASURE_EXIT_WORKLOAD    = 4,
    MEASURE_EXIT_OUTPUT_DIFF = 5
};

typedef enum {
    MEASURE_VERDICT_IMPROVED     = 0,
    MEASURE_VERDICT_REGRESSED    = 1,
    MEASURE_VERDICT_NO_EFFECT    = 2,
    MEASURE_VERDICT_INCONCLUSIVE = 3
} measure_verdict_t;

/* -------------------------------------------------------------------------
 * Architecture assembly primitives (arch_x86_64.S / arch_arm64.S)
 * ------------------------------------------------------------------------- */

/* Fully serialized start timestamp (CPUID + RDTSCP + LFENCE on x86-64).
 * Writes logical CPU/TSC_AUX id to *aux_out if non-NULL. */
uint64_t measure_tsc_start(uint32_t *aux_out);

/* Fully serialized stop timestamp (RDTSCP + CPUID on x86-64).
 * Writes logical CPU/TSC_AUX id to *aux_out if non-NULL. */
uint64_t measure_tsc_stop(uint32_t *aux_out);

/* Lower-overhead fence-only timestamps (LFENCE + RDTSC / RDTSCP + LFENCE). */
uint64_t measure_tsc_fence_start(void);
uint64_t measure_tsc_fence_stop(uint32_t *aux_out);

/* Syscall-free userspace PMU counter read (LFENCE + RDPMC on x86-64). */
uint64_t measure_rdpmc(uint32_t counter_index);

/* CPUID capability flags on x86-64 (bitmask); 0 on non-x86. */
enum {
    MEASURE_CPU_HAS_TSC           = 1u << 0,
    MEASURE_CPU_HAS_RDTSCP        = 1u << 1,
    MEASURE_CPU_HAS_INVARIANT_TSC = 1u << 2,
    MEASURE_CPU_HAS_PERFMON       = 1u << 3
};
uint32_t measure_cpu_caps(void);

/* Architecture name string ("x86_64", "arm64", "generic"). */
const char *measure_arch_name(void);

/* Target function signature for in-process microbenchmarks.
 * Returns uint64_t sink value to prevent dead-code elimination. */
typedef uint64_t (*measure_bench_fn)(uint64_t arg);

typedef struct {
    uint64_t tsc_cycles;
    uint64_t sink;
    uint32_t aux_start;
    uint32_t aux_end;
    uint32_t migrated;
} measure_call_result_t;

/* Call fn(arg) `iters` times inside a .p2align 6 alignment-controlled slot
 * (code_slot in 0..7 => 0..56 bytes NOP offset mod 64) with explicit 16-byte
 * aligned stack cache-line padding (stack_pad in {0, 16, 32, 48}).
 * Times the entire `iters` loop with serialized TSC boundaries. */
void measure_call_aligned(measure_bench_fn fn,
                          uint64_t arg,
                          uint64_t iters,
                          uint32_t code_slot,
                          uint32_t stack_pad,
                          measure_call_result_t *out);

/* -------------------------------------------------------------------------
 * Hardware PMU (pmu.c)
 * ------------------------------------------------------------------------- */

enum {
    MEASURE_PMU_CYCLES        = 0,
    MEASURE_PMU_INSTRUCTIONS  = 1,
    MEASURE_PMU_BRANCHES      = 2,
    MEASURE_PMU_BRANCH_MISSES = 3,
    MEASURE_PMU_CACHE_MISSES  = 4,
    MEASURE_PMU_COUNT         = 5
};

typedef struct {
    bool     available;
    bool     used_rdpmc;
    bool     multiplexed;
    uint64_t cycles;
    uint64_t instructions;
    uint64_t branches;
    uint64_t branch_misses;
    uint64_t cache_misses;
    double   ipc;
    double   branch_miss_rate;
    const char *cache_event_name;
} measure_pmu_counts_t;

typedef struct measure_pmu_ctx measure_pmu_ctx_t;

/* Self-process PMU context for in-process rdpmc microbenchmarking. */
measure_pmu_ctx_t *measure_pmu_open_self(void);
void               measure_pmu_close(measure_pmu_ctx_t *ctx);
bool               measure_pmu_has_rdpmc(const measure_pmu_ctx_t *ctx);
const char        *measure_pmu_cache_event_name(const measure_pmu_ctx_t *ctx);
bool               measure_pmu_read_raw(const measure_pmu_ctx_t *ctx,
                                        uint64_t raw_out[MEASURE_PMU_COUNT],
                                        bool *used_rdpmc_out);
void               measure_pmu_diff(const measure_pmu_ctx_t *ctx,
                                    const uint64_t start[MEASURE_PMU_COUNT],
                                    const uint64_t end[MEASURE_PMU_COUNT],
                                    bool used_rdpmc,
                                    measure_pmu_counts_t *out);

/* Child-process PMU group (enable_on_exec + inherit) for external commands. */
measure_pmu_ctx_t *measure_pmu_open_child(int child_pid);
bool               measure_pmu_read_child(measure_pmu_ctx_t *ctx,
                                          measure_pmu_counts_t *out);

/* -------------------------------------------------------------------------
 * Hardware probe & calibration (probe.c)
 * ------------------------------------------------------------------------- */

typedef struct {
    const char *arch;
    uint32_t    cpu_caps;
    bool        invariant_tsc;
    bool        has_rdtscp;
    bool        perf_open_ok;
    bool        rdpmc_ok;
    bool        pin_ok;
    int         pinned_cpu;
    int         perf_paranoid;
    double      tsc_mhz;
    uint64_t    tsc_overhead_cycles;
    uint64_t    fence_overhead_cycles;
    double      freq_jitter_pct;
    const char *cache_event_name;
    char        error_detail[256];
} measure_probe_result_t;

int measure_probe_machine(int pin_cpu, measure_probe_result_t *out);
int measure_pin_to_cpu(int cpu_id, int *actual_cpu_out);

/* -------------------------------------------------------------------------
 * Process runner (runner.c)
 * ------------------------------------------------------------------------- */

typedef struct {
    const char *cmd;
    const char *cwd;
    double      timeout_s;
    int         pin_cpu;          /* < 0 means no pinning */
    bool        collect_pmu;
    bool        normalize_env;    /* equalize env+cwd byte footprint */
    size_t      env_pad_target;   /* target bytes when normalize_env is true (0 => auto 4096) */
    size_t      extra_align_pad;  /* extra stack/env shift bytes (0..4080) */
} measure_run_opts_t;

typedef struct {
    double               wall_s;
    uint64_t             tsc_cycles;
    double               rss_mib;
    int                  returncode;
    bool                 timed_out;
    int                  pinned_cpu;
    size_t               env_pad_bytes;
    measure_pmu_counts_t pmu;
    char                *stdout_buf;
    size_t               stdout_len;
    char                *stderr_buf;
    size_t               stderr_len;
} measure_run_result_t;

int  measure_run_command(const measure_run_opts_t *opts, measure_run_result_t *out);
void measure_run_result_free(measure_run_result_t *res);

/* -------------------------------------------------------------------------
 * Statistics (stats.c) — exact parity with measure.py
 * ------------------------------------------------------------------------- */

typedef struct {
    size_t n;
    double median;
    double mean;
    double sd;
    double mad;
    double min;
    double max;
    double cv;
} measure_summary_t;

void   measure_summarize(const double *xs, size_t n, measure_summary_t *out);
double measure_binom_half_cdf(int k, int n);
int    measure_median_ci_rank(int n, double level);
int    measure_min_pairs(double level);
double measure_paired_gain(const double *a, const double *b, size_t n, bool higher_better);
void   measure_gain_ci(const double *a, const double *b, size_t n,
                       bool higher_better, double level, int rank_override,
                       double *lo_out, double *hi_out);
double measure_null_exclusion_rate(const int *looks, const int *ranks, size_t n_looks);
size_t measure_look_schedule(int runs, int max_runs, bool until_conclusive,
                             int *looks_out, size_t cap);
double measure_look_level(size_t i, size_t n_looks);
void   measure_look_ranks(const int *looks, size_t n_looks, int *ranks_out);
measure_verdict_t measure_decide(double lo, double hi, double min_effect);
const char *measure_verdict_str(measure_verdict_t v);

/* -------------------------------------------------------------------------
 * In-process alignment-controlled microbenchmarking (micro.c)
 * ------------------------------------------------------------------------- */

typedef enum {
    MEASURE_MICRO_METRIC_TSC          = 0,
    MEASURE_MICRO_METRIC_CYCLES       = 1,
    MEASURE_MICRO_METRIC_INSTRUCTIONS = 2,
    MEASURE_MICRO_METRIC_IPC          = 3,
    MEASURE_MICRO_METRIC_BRANCH_MISS  = 4,
    MEASURE_MICRO_METRIC_CACHE_MISS   = 5
} measure_micro_metric_t;

typedef struct {
    const char            *lib_path;
    const char            *sym_name;
    measure_bench_fn       direct_fn;   /* optional direct fn ptr (used by C tests) */
    uint64_t               arg;
    uint64_t               iters;       /* calls per sample */
    int                    runs;        /* sample count */
    int                    warmup;
    int                    pin_cpu;     /* < 0 => auto pin to current CPU */
    uint32_t               seed;
    bool                   align_sweep; /* sweep code_slot 0..7 & stack_pad 0..48 */
    measure_micro_metric_t metric;
} measure_micro_opts_t;

typedef struct {
    uint32_t             code_slot;
    uint32_t             stack_pad;
    double               tsc_per_iter;
    double               cycles_per_iter;
    double               instructions_per_iter;
    double               ipc;
    double               branch_misses_per_iter;
    double               cache_misses_per_iter;
    double               metric_value;
    uint32_t             migrations;
} measure_micro_sample_t;

typedef struct {
    measure_summary_t       summary;
    measure_summary_t       tsc_summary;
    measure_summary_t       cycles_summary;
    measure_summary_t       inst_summary;
    double                  median_ipc;
    double                  median_branch_miss_rate;
    double                  median_cache_misses_per_iter;
    double                  slot_medians[MEASURE_ALIGN_SLOTS];
    size_t                  slot_counts[MEASURE_ALIGN_SLOTS];
    double                  stack_medians[MEASURE_STACK_PADS];
    size_t                  stack_counts[MEASURE_STACK_PADS];
    double                  alignment_spread_pct;
    double                  stack_spread_pct;
    uint64_t                total_migrations;
    uint64_t                tsc_overhead_cycles;
    double                  tsc_mhz;
    bool                    pmu_available;
    bool                    used_rdpmc;
    int                     pinned_cpu;
    const char             *cache_event_name;
    measure_micro_sample_t *samples;
    size_t                  sample_count;
} measure_micro_result_t;

typedef struct {
    const char            *lib_a;
    const char            *sym_a;
    measure_bench_fn       fn_a;
    const char            *lib_b;
    const char            *sym_b;
    measure_bench_fn       fn_b;
    uint64_t               arg;
    uint64_t               iters;
    int                    runs;
    int                    max_runs;
    int                    warmup;
    bool                   until_conclusive;
    double                 min_effect;
    int                    pin_cpu;
    uint32_t               seed;
    bool                   align_sweep;
    measure_micro_metric_t metric;
} measure_micro_compare_opts_t;

typedef struct {
    int               pairs;
    double            ci_level;
    int               ci_rank;
    double            ci_lo;
    double            ci_hi;
    measure_verdict_t verdict;
} measure_look_record_t;

typedef struct {
    measure_verdict_t      verdict;
    double                 gain;
    double                 ci_lo;
    double                 ci_hi;
    double                 ci_level;
    int                    ci_rank;
    double                 null_fp_bound;
    int                    pairs;
    bool                   budget_exhausted;
    bool                   higher_better;
    bool                   alignment_warning;
    measure_micro_result_t a;
    measure_micro_result_t b;
    measure_look_record_t  looks[32];
    size_t                 look_count;
    char                  *schedule; /* length = pairs * 2 ("ABBA...") */
} measure_micro_compare_result_t;

int  measure_micro_bench(const measure_micro_opts_t *opts, measure_micro_result_t *out,
                         char *err_buf, size_t err_cap);
void measure_micro_result_free(measure_micro_result_t *res);

int  measure_micro_compare(const measure_micro_compare_opts_t *opts,
                           measure_micro_compare_result_t *out,
                           char *err_buf, size_t err_cap);
void measure_micro_compare_result_free(measure_micro_compare_result_t *res);

#ifdef __cplusplus
}
#endif

#endif /* MEASURE_CORE_H */
