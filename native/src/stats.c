#include "measure_core.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MEASURE_CI_LEVEL    0.95
#define MEASURE_BATCH_PAIRS 10

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static double median_sorted(const double *s, size_t n) {
    if (n == 0) return 0.0;
    if (n & 1u) return s[n / 2];
    return 0.5 * (s[n / 2 - 1] + s[n / 2]);
}

void measure_summarize(const double *xs, size_t n, measure_summary_t *out) {
    memset(out, 0, sizeof(*out));
    out->n = n;
    if (n == 0) return;

    double *sorted = malloc(n * sizeof(double));
    double *dev    = malloc(n * sizeof(double));
    if (!sorted || !dev) {
        free(sorted);
        free(dev);
        return;
    }

    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        sorted[i] = xs[i];
        sum += xs[i];
    }
    qsort(sorted, n, sizeof(double), cmp_double);

    double med  = median_sorted(sorted, n);
    double mean = sum / (double)n;

    double sq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double d = xs[i] - mean;
        sq += d * d;
        dev[i] = fabs(xs[i] - med);
    }
    qsort(dev, n, sizeof(double), cmp_double);

    double sd = (n > 1) ? sqrt(sq / (double)(n - 1)) : 0.0;

    out->median = med;
    out->mean   = mean;
    out->sd     = sd;
    out->mad    = median_sorted(dev, n);
    out->min    = sorted[0];
    out->max    = sorted[n - 1];
    out->cv     = (mean != 0.0) ? (sd / fabs(mean)) : 0.0;

    free(sorted);
    free(dev);
}

/* Exact P(X <= k) for X ~ Binomial(n, 1/2) via 0.5-scaled Pascal recurrence.
 * Avoids overflow for arbitrarily large n and matches Python's comb/2^n. */
double measure_binom_half_cdf(int k, int n) {
    if (k < 0) return 0.0;
    if (k >= n) return 1.0;

    double *row = calloc((size_t)(n + 1), sizeof(double));
    if (!row) return 0.0;
    row[0] = 1.0;
    for (int step = 1; step <= n; ++step) {
        for (int s = step; s >= 1; --s) {
            row[s] = 0.5 * (row[s] + row[s - 1]);
        }
        row[0] *= 0.5;
    }
    double cdf = 0.0;
    for (int i = 0; i <= k; ++i) {
        cdf += row[i];
    }
    free(row);
    return cdf;
}

int measure_median_ci_rank(int n, double level) {
    int k = 0;
    while (k < n / 2 && 2.0 * measure_binom_half_cdf(k, n) <= 1.0 - level) {
        ++k;
    }
    return k;
}

int measure_min_pairs(double level) {
    int n = 2;
    while (measure_median_ci_rank(n, level) == 0) {
        ++n;
    }
    return n;
}

static double *pair_log_gains(const double *a, const double *b, size_t n,
                              bool higher_better) {
    double *d = malloc(n * sizeof(double));
    if (!d) return NULL;
    for (size_t i = 0; i < n; ++i) {
        double ratio = higher_better ? (b[i] / a[i]) : (a[i] / b[i]);
        d[i] = log(ratio);
    }
    return d;
}

double measure_paired_gain(const double *a, const double *b, size_t n,
                           bool higher_better) {
    if (n == 0) return 1.0;
    double *d = pair_log_gains(a, b, n, higher_better);
    if (!d) return 1.0;
    qsort(d, n, sizeof(double), cmp_double);
    double med = median_sorted(d, n);
    free(d);
    return exp(med);
}

void measure_gain_ci(const double *a, const double *b, size_t n,
                     bool higher_better, double level, int rank_override,
                     double *lo_out, double *hi_out) {
    if (n == 0) {
        *lo_out = 0.0;
        *hi_out = INFINITY;
        return;
    }
    double *d = pair_log_gains(a, b, n, higher_better);
    if (!d) {
        *lo_out = 0.0;
        *hi_out = INFINITY;
        return;
    }
    qsort(d, n, sizeof(double), cmp_double);
    int k = (rank_override >= 0) ? rank_override
                                 : measure_median_ci_rank((int)n, level);
    if (k <= 0 || (size_t)k > n) {
        *lo_out = 0.0;
        *hi_out = INFINITY;
    } else {
        *lo_out = exp(d[k - 1]);
        *hi_out = exp(d[n - (size_t)k]);
    }
    free(d);
}

/* Exact sequential DP matching measure.py::null_exclusion_rate. */
double measure_null_exclusion_rate(const int *looks, const int *ranks,
                                   size_t n_looks) {
    if (n_looks == 0) return 0.0;
    int max_n = looks[n_looks - 1];
    double *dist = calloc((size_t)(max_n + 2), sizeof(double));
    double *next = calloc((size_t)(max_n + 2), sizeof(double));
    if (!dist || !next) {
        free(dist);
        free(next);
        return 0.0;
    }
    dist[0] = 1.0;
    int n = 0;
    double total = 0.0;

    for (size_t i = 0; i < n_looks; ++i) {
        int target = looks[i];
        int k      = ranks[i];
        while (n < target) {
            int next_len = n + 2;
            for (int s = 0; s < next_len; ++s) {
                double a = (s <= n) ? dist[s] : 0.0;
                double b = (s > 0) ? dist[s - 1] : 0.0;
                next[s] = 0.5 * (a + b);
            }
            memcpy(dist, next, (size_t)next_len * sizeof(double));
            ++n;
        }
        if (k > 0) {
            for (int s = 0; s <= n; ++s) {
                if (s <= k - 1 || s >= n - k + 1) {
                    total += dist[s];
                    dist[s] = 0.0;
                }
            }
        }
    }
    free(dist);
    free(next);
    return total;
}

size_t measure_look_schedule(int runs, int max_runs, bool until_conclusive,
                             int *looks_out, size_t cap) {
    if (cap == 0) return 0;
    size_t count = 0;
    looks_out[count++] = runs;
    if (until_conclusive) {
        while (looks_out[count - 1] < max_runs && count < cap) {
            int next = looks_out[count - 1] + MEASURE_BATCH_PAIRS;
            if (next > max_runs) next = max_runs;
            looks_out[count++] = next;
        }
    }
    return count;
}

double measure_look_level(size_t i, size_t n_looks) {
    if (n_looks == 0 || i == n_looks - 1) return MEASURE_CI_LEVEL;
    return 1.0 - (1.0 - MEASURE_CI_LEVEL) / (double)n_looks;
}

void measure_look_ranks(const int *looks, size_t n_looks, int *ranks_out) {
    if (n_looks == 0) return;
    for (size_t i = 0; i < n_looks; ++i) {
        ranks_out[i] = measure_median_ci_rank(looks[i],
                                              measure_look_level(i, n_looks));
    }
    while (ranks_out[n_looks - 1] > 0 &&
           measure_null_exclusion_rate(looks, ranks_out, n_looks) >
               (1.0 - MEASURE_CI_LEVEL)) {
        ranks_out[n_looks - 1] -= 1;
    }
}

measure_verdict_t measure_decide(double lo, double hi, double min_effect) {
    double up   = 1.0 + min_effect;
    double down = 1.0 / up;
    if (lo > up) return MEASURE_VERDICT_IMPROVED;
    if (hi < down) return MEASURE_VERDICT_REGRESSED;
    if (lo >= down && hi <= up) return MEASURE_VERDICT_NO_EFFECT;
    return MEASURE_VERDICT_INCONCLUSIVE;
}

const char *measure_verdict_str(measure_verdict_t v) {
    switch (v) {
        case MEASURE_VERDICT_IMPROVED:     return "IMPROVED";
        case MEASURE_VERDICT_REGRESSED:    return "REGRESSED";
        case MEASURE_VERDICT_NO_EFFECT:    return "NO_EFFECT";
        case MEASURE_VERDICT_INCONCLUSIVE: return "INCONCLUSIVE";
    }
    return "INCONCLUSIVE";
}
