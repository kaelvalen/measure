#define _GNU_SOURCE
#include "measure_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* -------------------------------------------------------------------------
 * Minimal JSON escaping helper (zero external dependencies)
 * ------------------------------------------------------------------------- */
static void print_json_str(FILE *f, const char *s, size_t len) {
    fputc('"', f);
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  fputs("\\\"", f); break;
            case '\\': fputs("\\\\", f); break;
            case '\b': fputs("\\b", f);  break;
            case '\f': fputs("\\f", f);  break;
            case '\n': fputs("\\n", f);  break;
            case '\r': fputs("\\r", f);  break;
            case '\t': fputs("\\t", f);  break;
            default:
                if (c < 0x20) fprintf(f, "\\u%04x", c);
                else fputc((int)c, f);
        }
    }
    fputc('"', f);
}

static void print_json_cstr(FILE *f, const char *s) {
    if (!s) { fputs("null", f); return; }
    print_json_str(f, s, strlen(s));
}

static void print_json_double(FILE *f, double v) {
    if (!isfinite(v)) fputs("null", f);
    else fprintf(f, "%.12g", v);
}

static void print_summary_json(FILE *f, const measure_summary_t *s) {
    fprintf(f, "{\"n\":%zu,\"median\":", s->n);
    print_json_double(f, s->median);
    fputs(",\"mean\":", f); print_json_double(f, s->mean);
    fputs(",\"sd\":", f);   print_json_double(f, s->sd);
    fputs(",\"mad\":", f);  print_json_double(f, s->mad);
    fputs(",\"min\":", f);  print_json_double(f, s->min);
    fputs(",\"max\":", f);  print_json_double(f, s->max);
    fputs(",\"cv\":", f);   print_json_double(f, s->cv);
    fputc('}', f);
}

static void print_micro_side_json(FILE *f, const measure_micro_result_t *r) {
    fputs("{\"summary\":", f);
    print_summary_json(f, &r->summary);
    fputs(",\"tsc_summary\":", f);
    print_summary_json(f, &r->tsc_summary);
    fputs(",\"cycles_summary\":", f);
    print_summary_json(f, &r->cycles_summary);
    fputs(",\"instructions_summary\":", f);
    print_summary_json(f, &r->inst_summary);
    fputs(",\"median_ipc\":", f); print_json_double(f, r->median_ipc);
    fputs(",\"median_branch_misses_per_iter\":", f);
    print_json_double(f, r->median_branch_miss_rate);
    fputs(",\"median_cache_misses_per_iter\":", f);
    print_json_double(f, r->median_cache_misses_per_iter);
    fputs(",\"alignment_spread_pct\":", f); print_json_double(f, r->alignment_spread_pct);
    fputs(",\"stack_spread_pct\":", f);     print_json_double(f, r->stack_spread_pct);
    fputs(",\"slot_medians\":[", f);
    for (int i = 0; i < MEASURE_ALIGN_SLOTS; ++i) {
        if (i) fputc(',', f);
        if (r->slot_counts[i] > 0) print_json_double(f, r->slot_medians[i]);
        else fputs("null", f);
    }
    fputs("],\"stack_medians\":[", f);
    for (int i = 0; i < MEASURE_STACK_PADS; ++i) {
        if (i) fputc(',', f);
        if (r->stack_counts[i] > 0) print_json_double(f, r->stack_medians[i]);
        else fputs("null", f);
    }
    fprintf(f, "],\"migrations\":%llu,\"tsc_overhead_cycles\":%llu,"
               "\"pmu_available\":%s,\"used_rdpmc\":%s,\"pinned_cpu\":%d,"
               "\"cache_event\":",
            (unsigned long long)r->total_migrations,
            (unsigned long long)r->tsc_overhead_cycles,
            r->pmu_available ? "true" : "false",
            r->used_rdpmc ? "true" : "false",
            r->pinned_cpu);
    print_json_cstr(f, r->cache_event_name);
    fputc('}', f);
}

static bool parse_micro_metric(const char *s, measure_micro_metric_t *out) {
    if (strcmp(s, "tsc") == 0)           { *out = MEASURE_MICRO_METRIC_TSC; return true; }
    if (strcmp(s, "cycles") == 0)        { *out = MEASURE_MICRO_METRIC_CYCLES; return true; }
    if (strcmp(s, "instructions") == 0)  { *out = MEASURE_MICRO_METRIC_INSTRUCTIONS; return true; }
    if (strcmp(s, "ipc") == 0)           { *out = MEASURE_MICRO_METRIC_IPC; return true; }
    if (strcmp(s, "branch-misses") == 0) { *out = MEASURE_MICRO_METRIC_BRANCH_MISS; return true; }
    if (strcmp(s, "cache-misses") == 0)  { *out = MEASURE_MICRO_METRIC_CACHE_MISS; return true; }
    return false;
}

static const char *micro_metric_name(measure_micro_metric_t m) {
    switch (m) {
        case MEASURE_MICRO_METRIC_TSC:          return "tsc";
        case MEASURE_MICRO_METRIC_CYCLES:       return "cycles";
        case MEASURE_MICRO_METRIC_INSTRUCTIONS: return "instructions";
        case MEASURE_MICRO_METRIC_IPC:          return "ipc";
        case MEASURE_MICRO_METRIC_BRANCH_MISS:  return "branch-misses";
        case MEASURE_MICRO_METRIC_CACHE_MISS:   return "cache-misses";
    }
    return "tsc";
}

/* -------------------------------------------------------------------------
 * Subcommand: probe
 * ------------------------------------------------------------------------- */
static int cmd_probe(int argc, char **argv) {
    int pin_cpu = -1;
    bool as_json = true;
    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--pin-cpu") == 0 && i + 1 < argc) {
            pin_cpu = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--text") == 0) {
            as_json = false;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        }
    }
    measure_probe_result_t p;
    measure_probe_machine(pin_cpu, &p);

    if (!as_json) {
        printf("measure-core probe (%s)\n", p.arch);
        printf("  tsc_invariant   %s (rdtscp=%s)\n",
               p.invariant_tsc ? "yes" : "no", p.has_rdtscp ? "yes" : "no");
        printf("  tsc_mhz         %.2f MHz\n", p.tsc_mhz);
        printf("  tsc_overhead    %llu cycles (cpuid+rdtscp), %llu cycles (lfence)\n",
               (unsigned long long)p.tsc_overhead_cycles,
               (unsigned long long)p.fence_overhead_cycles);
        printf("  perf_open       %s (perf_event_paranoid=%d)\n",
               p.perf_open_ok ? "ok" : "blocked", p.perf_paranoid);
        printf("  userspace_rdpmc %s (cache_event=%s)\n",
               p.rdpmc_ok ? "active" : "fallback-read", p.cache_event_name);
        printf("  cpu_pin         %s (cpu=%d)\n", p.pin_ok ? "ok" : "failed", p.pinned_cpu);
        printf("  freq_jitter     %.2f%% cv\n", p.freq_jitter_pct);
        return 0;
    }

    fputs("{\"version\":", stdout);
    print_json_cstr(stdout, MEASURE_CORE_VERSION);
    fputs(",\"arch\":", stdout);
    print_json_cstr(stdout, p.arch);
    fprintf(stdout,
            ",\"cpu_caps\":%u,\"invariant_tsc\":%s,\"has_rdtscp\":%s,"
            "\"perf_open_ok\":%s,\"rdpmc_ok\":%s,\"pin_ok\":%s,"
            "\"pinned_cpu\":%d,\"perf_event_paranoid\":%d,"
            "\"tsc_mhz\":",
            p.cpu_caps,
            p.invariant_tsc ? "true" : "false",
            p.has_rdtscp ? "true" : "false",
            p.perf_open_ok ? "true" : "false",
            p.rdpmc_ok ? "true" : "false",
            p.pin_ok ? "true" : "false",
            p.pinned_cpu,
            p.perf_paranoid);
    print_json_double(stdout, p.tsc_mhz);
    fprintf(stdout,
            ",\"tsc_overhead_cycles\":%llu,\"fence_overhead_cycles\":%llu,"
            "\"freq_jitter_pct\":",
            (unsigned long long)p.tsc_overhead_cycles,
            (unsigned long long)p.fence_overhead_cycles);
    print_json_double(stdout, p.freq_jitter_pct);
    fputs(",\"cache_event\":", stdout);
    print_json_cstr(stdout, p.cache_event_name);
    fputs(",\"error_detail\":", stdout);
    print_json_cstr(stdout, p.error_detail[0] ? p.error_detail : NULL);
    fputs("}\n", stdout);
    return 0;
}

/* -------------------------------------------------------------------------
 * Subcommand: run (executes one workload with pinning, PMU, env normalization)
 * ------------------------------------------------------------------------- */
static int cmd_run(int argc, char **argv) {
    measure_run_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.pin_cpu     = -1;
    opts.collect_pmu = true;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--cwd") == 0 && i + 1 < argc) {
            opts.cwd = argv[++i];
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            opts.timeout_s = atof(argv[++i]);
        } else if (strcmp(argv[i], "--pin-cpu") == 0 && i + 1 < argc) {
            opts.pin_cpu = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--no-pmu") == 0) {
            opts.collect_pmu = false;
        } else if (strcmp(argv[i], "--normalize-env") == 0) {
            opts.normalize_env = true;
        } else if (strcmp(argv[i], "--env-target") == 0 && i + 1 < argc) {
            opts.normalize_env  = true;
            opts.env_pad_target = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--align-pad") == 0 && i + 1 < argc) {
            opts.extra_align_pad = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--") == 0 && i + 1 < argc) {
            opts.cmd = argv[i + 1];
            break;
        }
    }
    if (!opts.cmd) {
        fprintf(stderr, "measure-core run: missing command after --\n");
        return MEASURE_EXIT_ERROR;
    }

    measure_run_result_t res;
    if (measure_run_command(&opts, &res) != 0) {
        fprintf(stderr, "measure-core run: failed to spawn command\n");
        return MEASURE_EXIT_ERROR;
    }

    fputs("{\"wall_s\":", stdout);
    print_json_double(stdout, res.wall_s);
    fprintf(stdout,
            ",\"tsc_cycles\":%llu,\"rss_mib\":",
            (unsigned long long)res.tsc_cycles);
    print_json_double(stdout, res.rss_mib);
    fprintf(stdout,
            ",\"returncode\":%d,\"timed_out\":%s,\"pinned_cpu\":%d,"
            "\"env_pad_bytes\":%zu,\"pmu\":{\"available\":%s,\"multiplexed\":%s,"
            "\"cycles\":%llu,\"instructions\":%llu,\"branches\":%llu,"
            "\"branch_misses\":%llu,\"cache_misses\":%llu,\"ipc\":",
            res.returncode,
            res.timed_out ? "true" : "false",
            res.pinned_cpu,
            res.env_pad_bytes,
            res.pmu.available ? "true" : "false",
            res.pmu.multiplexed ? "true" : "false",
            (unsigned long long)res.pmu.cycles,
            (unsigned long long)res.pmu.instructions,
            (unsigned long long)res.pmu.branches,
            (unsigned long long)res.pmu.branch_misses,
            (unsigned long long)res.pmu.cache_misses);
    print_json_double(stdout, res.pmu.ipc);
    fputs(",\"branch_miss_rate\":", stdout);
    print_json_double(stdout, res.pmu.branch_miss_rate);
    fputs(",\"cache_event\":", stdout);
    print_json_cstr(stdout, res.pmu.cache_event_name);
    fputs("},\"stdout\":", stdout);
    print_json_str(stdout, res.stdout_buf ? res.stdout_buf : "", res.stdout_len);
    fputs(",\"stderr\":", stdout);
    print_json_str(stdout, res.stderr_buf ? res.stderr_buf : "", res.stderr_len);
    fputs("}\n", stdout);

    measure_run_result_free(&res);
    return 0;
}

/* -------------------------------------------------------------------------
 * Subcommand: micro
 * ------------------------------------------------------------------------- */
static int cmd_micro(int argc, char **argv) {
    measure_micro_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.iters       = 10000;
    opts.runs        = 32;
    opts.warmup      = 4;
    opts.pin_cpu     = -1;
    opts.seed        = (uint32_t)time(NULL);
    opts.align_sweep = true;
    opts.metric      = MEASURE_MICRO_METRIC_CYCLES;
    bool metric_explicit = false;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc)         opts.lib_path = argv[++i];
        else if (strcmp(argv[i], "--sym") == 0 && i + 1 < argc)    opts.sym_name = argv[++i];
        else if (strcmp(argv[i], "--arg") == 0 && i + 1 < argc)    opts.arg = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc)  opts.iters = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--runs") == 0 && i + 1 < argc)   opts.runs = atoi(argv[++i]);
        else if (strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) opts.warmup = atoi(argv[++i]);
        else if (strcmp(argv[i], "--pin-cpu") == 0 && i + 1 < argc) opts.pin_cpu = atoi(argv[++i]);
        else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc)   opts.seed = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--no-align-sweep") == 0)         opts.align_sweep = false;
        else if (strcmp(argv[i], "--metric") == 0 && i + 1 < argc) {
            if (!parse_micro_metric(argv[++i], &opts.metric)) {
                fprintf(stderr, "invalid --metric: %s\n", argv[i]);
                return MEASURE_EXIT_ERROR;
            }
            metric_explicit = true;
        }
    }

    /* Fall back cleanly to TSC if caller didn't force a PMU metric and PMU is unavailable. */
    if (!metric_explicit) {
        measure_pmu_ctx_t *probe_pmu = measure_pmu_open_self();
        if (!probe_pmu) {
            opts.metric = MEASURE_MICRO_METRIC_TSC;
        } else {
            measure_pmu_close(probe_pmu);
        }
    }

    char err[256] = {0};
    measure_micro_result_t res;
    if (measure_micro_bench(&opts, &res, err, sizeof(err)) != 0) {
        fprintf(stderr, "measure-core micro: %s\n", err);
        return MEASURE_EXIT_ERROR;
    }

    fputs("{\"kind\":\"micro\",\"arch\":", stdout);
    print_json_cstr(stdout, measure_arch_name());
    fputs(",\"lib\":", stdout); print_json_cstr(stdout, opts.lib_path);
    fputs(",\"sym\":", stdout); print_json_cstr(stdout, opts.sym_name);
    fputs(",\"metric\":", stdout); print_json_cstr(stdout, micro_metric_name(opts.metric));
    fprintf(stdout,
            ",\"iters\":%llu,\"runs\":%d,\"warmup\":%d,\"seed\":%u,\"align_sweep\":%s,\"result\":",
            (unsigned long long)opts.iters, opts.runs, opts.warmup, opts.seed,
            opts.align_sweep ? "true" : "false");
    print_micro_side_json(stdout, &res);
    fputs("}\n", stdout);

    measure_micro_result_free(&res);
    return 0;
}

/* -------------------------------------------------------------------------
 * Subcommand: micro-compare
 * ------------------------------------------------------------------------- */
static int cmd_micro_compare(int argc, char **argv) {
    measure_micro_compare_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.iters            = 10000;
    opts.runs             = 32;
    opts.max_runs         = 64;
    opts.warmup           = 4;
    opts.until_conclusive = false;
    opts.min_effect       = 0.02;
    opts.pin_cpu          = -1;
    opts.seed             = (uint32_t)time(NULL);
    opts.align_sweep      = true;
    opts.metric           = MEASURE_MICRO_METRIC_CYCLES;
    bool metric_explicit  = false;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--lib-a") == 0 && i + 1 < argc)        opts.lib_a = argv[++i];
        else if (strcmp(argv[i], "--sym-a") == 0 && i + 1 < argc)   opts.sym_a = argv[++i];
        else if (strcmp(argv[i], "--lib-b") == 0 && i + 1 < argc)   opts.lib_b = argv[++i];
        else if (strcmp(argv[i], "--sym-b") == 0 && i + 1 < argc)   opts.sym_b = argv[++i];
        else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc)     { opts.lib_a = opts.lib_b = argv[++i]; }
        else if (strcmp(argv[i], "--arg") == 0 && i + 1 < argc)     opts.arg = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc)   opts.iters = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--runs") == 0 && i + 1 < argc)    opts.runs = atoi(argv[++i]);
        else if (strcmp(argv[i], "--max-runs") == 0 && i + 1 < argc) opts.max_runs = atoi(argv[++i]);
        else if (strcmp(argv[i], "--warmup") == 0 && i + 1 < argc)  opts.warmup = atoi(argv[++i]);
        else if (strcmp(argv[i], "--until-conclusive") == 0)        opts.until_conclusive = true;
        else if (strcmp(argv[i], "--min-effect") == 0 && i + 1 < argc) opts.min_effect = atof(argv[++i]);
        else if (strcmp(argv[i], "--pin-cpu") == 0 && i + 1 < argc) opts.pin_cpu = atoi(argv[++i]);
        else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc)    opts.seed = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--no-align-sweep") == 0)          opts.align_sweep = false;
        else if (strcmp(argv[i], "--metric") == 0 && i + 1 < argc) {
            if (!parse_micro_metric(argv[++i], &opts.metric)) {
                fprintf(stderr, "invalid --metric: %s\n", argv[i]);
                return MEASURE_EXIT_ERROR;
            }
            metric_explicit = true;
        }
    }

    if (!metric_explicit) {
        measure_pmu_ctx_t *probe_pmu = measure_pmu_open_self();
        if (!probe_pmu) {
            opts.metric = MEASURE_MICRO_METRIC_TSC;
        } else {
            measure_pmu_close(probe_pmu);
        }
    }

    char err[256] = {0};
    measure_micro_compare_result_t res;
    if (measure_micro_compare(&opts, &res, err, sizeof(err)) != 0) {
        fprintf(stderr, "measure-core micro-compare: %s\n", err);
        return MEASURE_EXIT_ERROR;
    }

    fputs("{\"kind\":\"micro-compare\",\"arch\":", stdout);
    print_json_cstr(stdout, measure_arch_name());
    fputs(",\"verdict\":", stdout);
    print_json_cstr(stdout, measure_verdict_str(res.verdict));
    fputs(",\"metric\":", stdout);
    print_json_cstr(stdout, micro_metric_name(opts.metric));
    fputs(",\"higher_better\":", stdout);
    fputs(res.higher_better ? "true" : "false", stdout);
    fputs(",\"gain\":", stdout);      print_json_double(stdout, res.gain);
    fputs(",\"ci\":[", stdout);       print_json_double(stdout, res.ci_lo);
    fputc(',', stdout);               print_json_double(stdout, res.ci_hi);
    fputs("],\"ci_level\":", stdout); print_json_double(stdout, res.ci_level);
    fprintf(stdout, ",\"ci_rank\":%d,\"null_false_positive_bound\":", res.ci_rank);
    print_json_double(stdout, res.null_fp_bound);
    fprintf(stdout,
            ",\"pairs\":%d,\"iters\":%llu,\"min_effect\":",
            res.pairs, (unsigned long long)opts.iters);
    print_json_double(stdout, opts.min_effect);
    fprintf(stdout,
            ",\"seed\":%u,\"align_sweep\":%s,\"alignment_warning\":%s,"
            "\"budget_exhausted\":%s,\"schedule\":",
            opts.seed,
            opts.align_sweep ? "true" : "false",
            res.alignment_warning ? "true" : "false",
            res.budget_exhausted ? "true" : "false");
    print_json_cstr(stdout, res.schedule);
    fputs(",\"looks\":[", stdout);
    for (size_t i = 0; i < res.look_count; ++i) {
        if (i) fputc(',', stdout);
        fprintf(stdout, "{\"pairs\":%d,\"ci_level\":", res.looks[i].pairs);
        print_json_double(stdout, res.looks[i].ci_level);
        fprintf(stdout, ",\"ci_rank\":%d,\"ci\":[", res.looks[i].ci_rank);
        print_json_double(stdout, res.looks[i].ci_lo);
        fputc(',', stdout);
        print_json_double(stdout, res.looks[i].ci_hi);
        fputs("],\"verdict\":", stdout);
        print_json_cstr(stdout, measure_verdict_str(res.looks[i].verdict));
        fputc('}', stdout);
    }
    fputs("],\"a\":", stdout); print_micro_side_json(stdout, &res.a);
    fputs(",\"b\":", stdout); print_micro_side_json(stdout, &res.b);
    fputs("}\n", stdout);

    int exit_code = MEASURE_EXIT_NO_EFFECT;
    if (res.verdict == MEASURE_VERDICT_IMPROVED)  exit_code = MEASURE_EXIT_OK;
    if (res.verdict == MEASURE_VERDICT_REGRESSED) exit_code = MEASURE_EXIT_REGRESSED;

    measure_micro_compare_result_free(&res);
    return exit_code;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "measure-core %s (%s)\n"
                "usage: measure-core <probe|run|micro|micro-compare> [options]\n",
                MEASURE_CORE_VERSION, measure_arch_name());
        return MEASURE_EXIT_ERROR;
    }
    if (strcmp(argv[1], "probe") == 0)         return cmd_probe(argc - 2, argv + 2);
    if (strcmp(argv[1], "run") == 0)           return cmd_run(argc - 2, argv + 2);
    if (strcmp(argv[1], "micro") == 0)         return cmd_micro(argc - 2, argv + 2);
    if (strcmp(argv[1], "micro-compare") == 0) return cmd_micro_compare(argc - 2, argv + 2);
    if (strcmp(argv[1], "--version") == 0) {
        printf("measure-core %s (%s)\n", MEASURE_CORE_VERSION, measure_arch_name());
        return 0;
    }
    fprintf(stderr, "measure-core: unknown subcommand '%s'\n", argv[1]);
    return MEASURE_EXIT_ERROR;
}
