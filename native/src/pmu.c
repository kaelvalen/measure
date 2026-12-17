#define _GNU_SOURCE
#include "measure_core.h"

#include <errno.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

struct measure_pmu_ctx {
    int  fds[MEASURE_PMU_COUNT];
    struct perf_event_mmap_page *mmaps[MEASURE_PMU_COUNT];
    size_t page_size;
    bool is_child;
    bool has_rdpmc;
    const char *cache_event_name;
};

static long sys_perf_event_open(struct perf_event_attr *attr,
                                pid_t pid, int cpu, int group_fd,
                                unsigned long flags) {
    return syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags);
}

static void init_event_attr(struct perf_event_attr *attr,
                            uint32_t type, uint64_t config,
                            bool is_child) {
    memset(attr, 0, sizeof(*attr));
    attr->type           = type;
    attr->size           = sizeof(*attr);
    attr->config         = config;
    attr->disabled       = 1;
    attr->exclude_kernel = 1;
    attr->exclude_hv     = 1;
    if (is_child) {
        attr->inherit        = 1;
        attr->enable_on_exec = 1;
        attr->read_format    = PERF_FORMAT_TOTAL_TIME_ENABLED |
                               PERF_FORMAT_TOTAL_TIME_RUNNING;
    } else {
        attr->read_format    = PERF_FORMAT_TOTAL_TIME_ENABLED |
                               PERF_FORMAT_TOTAL_TIME_RUNNING;
    }
}

static int open_single_event(uint32_t type, uint64_t config,
                             pid_t pid, int group_fd, bool is_child) {
    struct perf_event_attr attr;
    init_event_attr(&attr, type, config, is_child);
    int fd = (int)sys_perf_event_open(&attr, pid, -1, group_fd, PERF_FLAG_FD_CLOEXEC);
    if (fd < 0 && errno == EINVAL) {
        /* Fallback without PERF_FLAG_FD_CLOEXEC on very old kernels */
        fd = (int)sys_perf_event_open(&attr, pid, -1, group_fd, 0);
    }
    return fd;
}

static int open_cache_miss_event(pid_t pid, int group_fd, bool is_child,
                                 const char **name_out) {
    uint64_t l1d_read_miss = (uint64_t)PERF_COUNT_HW_CACHE_L1D |
                             ((uint64_t)PERF_COUNT_HW_CACHE_OP_READ << 8) |
                             ((uint64_t)PERF_COUNT_HW_CACHE_RESULT_MISS << 16);
    int fd = open_single_event(PERF_TYPE_HW_CACHE, l1d_read_miss,
                               pid, group_fd, is_child);
    if (fd >= 0) {
        *name_out = "l1d_read_misses";
        return fd;
    }
    fd = open_single_event(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES,
                           pid, group_fd, is_child);
    if (fd >= 0) {
        *name_out = "llc_cache_misses";
        return fd;
    }
    *name_out = "unavailable";
    return -1;
}

measure_pmu_ctx_t *measure_pmu_open_self(void) {
    measure_pmu_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    for (int i = 0; i < MEASURE_PMU_COUNT; ++i) {
        ctx->fds[i]   = -1;
        ctx->mmaps[i] = MAP_FAILED;
    }
    ctx->is_child  = false;
    ctx->page_size = (size_t)sysconf(_SC_PAGESIZE);
    if (ctx->page_size == 0) ctx->page_size = 4096;
    ctx->cache_event_name = "unavailable";

    /* Open cycles as group leader so all co-scheduled counters share a PMU slice. */
    int leader = open_single_event(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES,
                                   0, -1, false);
    if (leader < 0) {
        free(ctx);
        return NULL;
    }
    ctx->fds[MEASURE_PMU_CYCLES] = leader;

    ctx->fds[MEASURE_PMU_INSTRUCTIONS] =
        open_single_event(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS,
                          0, leader, false);
    ctx->fds[MEASURE_PMU_BRANCHES] =
        open_single_event(PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_INSTRUCTIONS,
                          0, leader, false);
    ctx->fds[MEASURE_PMU_BRANCH_MISSES] =
        open_single_event(PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES,
                          0, leader, false);
    ctx->fds[MEASURE_PMU_CACHE_MISSES] =
        open_cache_miss_event(0, leader, false, &ctx->cache_event_name);

    /* If group attachment failed on some counter, try opening it standalone. */
    static const uint64_t hw_configs[4] = {
        PERF_COUNT_HW_CPU_CYCLES,
        PERF_COUNT_HW_INSTRUCTIONS,
        PERF_COUNT_HW_BRANCH_INSTRUCTIONS,
        PERF_COUNT_HW_BRANCH_MISSES
    };
    for (int i = 1; i < 4; ++i) {
        if (ctx->fds[i] < 0) {
            ctx->fds[i] = open_single_event(PERF_TYPE_HARDWARE, hw_configs[i],
                                            0, -1, false);
        }
    }
    if (ctx->fds[MEASURE_PMU_CACHE_MISSES] < 0) {
        ctx->fds[MEASURE_PMU_CACHE_MISSES] =
            open_cache_miss_event(0, -1, false, &ctx->cache_event_name);
    }

    /* mmap each event's perf_event_mmap_page for syscall-free userspace RDPMC. */
    for (int i = 0; i < MEASURE_PMU_COUNT; ++i) {
        if (ctx->fds[i] >= 0) {
            void *p = mmap(NULL, ctx->page_size, PROT_READ, MAP_SHARED,
                           ctx->fds[i], 0);
            if (p != MAP_FAILED) {
                ctx->mmaps[i] = (struct perf_event_mmap_page *)p;
            }
        }
    }

    /* Reset and enable group + any standalone fallback fds. */
    ioctl(leader, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
    ioctl(leader, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
    for (int i = 1; i < MEASURE_PMU_COUNT; ++i) {
        if (ctx->fds[i] >= 0) {
            ioctl(ctx->fds[i], PERF_EVENT_IOC_RESET, 0);
            ioctl(ctx->fds[i], PERF_EVENT_IOC_ENABLE, 0);
        }
    }

    /* Check if userspace RDPMC is advertised and active on the leader page. */
#if defined(__x86_64__)
    if (ctx->mmaps[MEASURE_PMU_CYCLES] != MAP_FAILED) {
        struct perf_event_mmap_page *pc = ctx->mmaps[MEASURE_PMU_CYCLES];
        if (pc->cap_user_rdpmc && pc->index != 0) {
            ctx->has_rdpmc = true;
        }
    }
#endif
    return ctx;
}

void measure_pmu_close(measure_pmu_ctx_t *ctx) {
    if (!ctx) return;
    for (int i = 0; i < MEASURE_PMU_COUNT; ++i) {
        if (ctx->mmaps[i] != MAP_FAILED && ctx->mmaps[i] != NULL) {
            munmap(ctx->mmaps[i], ctx->page_size);
        }
        if (ctx->fds[i] >= 0) {
            close(ctx->fds[i]);
        }
    }
    free(ctx);
}

bool measure_pmu_has_rdpmc(const measure_pmu_ctx_t *ctx) {
    return ctx ? ctx->has_rdpmc : false;
}

const char *measure_pmu_cache_event_name(const measure_pmu_ctx_t *ctx) {
    return (ctx && ctx->cache_event_name) ? ctx->cache_event_name : "unavailable";
}

/* Lockless seqlock read of a single self-process counter via RDPMC.
 * Falls back to read(fd) if cap_user_rdpmc == 0 or counter is unscheduled. */
static bool read_one_self_counter(int fd,
                                  struct perf_event_mmap_page *pc,
                                  uint64_t *val_out,
                                  bool *used_rdpmc_out) {
    if (fd < 0) {
        *val_out = 0;
        return false;
    }

#if defined(__x86_64__)
    if (pc != MAP_FAILED && pc != NULL) {
        for (int tries = 0; tries < 16; ++tries) {
            uint32_t seq = __atomic_load_n(&pc->lock, __ATOMIC_ACQUIRE);
            if (seq & 1u) {
                continue;
            }
            uint32_t idx    = pc->index;
            int64_t  offset = pc->offset;
            uint16_t width  = pc->pmc_width;
            bool     cap    = (pc->cap_user_rdpmc != 0);

            if (!cap || idx == 0) {
                break; /* fall through to read() */
            }

            uint64_t pmc = measure_rdpmc(idx - 1u);

            uint32_t seq2 = __atomic_load_n(&pc->lock, __ATOMIC_ACQUIRE);
            if (seq == seq2) {
                if (width > 0 && width < 64) {
                    uint64_t shift = 64u - (uint64_t)width;
                    int64_t spmc   = (int64_t)(pmc << shift) >> shift;
                    *val_out = (uint64_t)(offset + spmc);
                } else {
                    *val_out = (uint64_t)(offset + (int64_t)pmc);
                }
                if (used_rdpmc_out) *used_rdpmc_out = true;
                return true;
            }
        }
    }
#else
    (void)pc;
#endif

    /* Fallback: syscall read() with time_enabled / time_running scaling. */
    struct {
        uint64_t value;
        uint64_t time_enabled;
        uint64_t time_running;
    } buf = {0, 0, 0};

    ssize_t n = read(fd, &buf, sizeof(buf));
    if (n == (ssize_t)sizeof(buf)) {
        if (buf.time_running > 0 && buf.time_running < buf.time_enabled) {
            double scaled = (double)buf.value *
                            ((double)buf.time_enabled / (double)buf.time_running);
            *val_out = (uint64_t)(scaled + 0.5);
        } else {
            *val_out = buf.value;
        }
        return true;
    }
    *val_out = 0;
    return false;
}

bool measure_pmu_read_raw(const measure_pmu_ctx_t *ctx,
                          uint64_t raw_out[MEASURE_PMU_COUNT],
                          bool *used_rdpmc_out) {
    if (!ctx) return false;
    bool any_ok   = false;
    bool all_rdpmc = true;
    for (int i = 0; i < MEASURE_PMU_COUNT; ++i) {
        bool used = false;
        if (ctx->fds[i] >= 0) {
            if (read_one_self_counter(ctx->fds[i], ctx->mmaps[i], &raw_out[i], &used)) {
                any_ok = true;
                if (!used) all_rdpmc = false;
            } else {
                raw_out[i] = 0;
                all_rdpmc  = false;
            }
        } else {
            raw_out[i] = 0;
        }
    }
    if (used_rdpmc_out) *used_rdpmc_out = any_ok && all_rdpmc;
    return any_ok;
}

void measure_pmu_diff(const measure_pmu_ctx_t *ctx,
                      const uint64_t start[MEASURE_PMU_COUNT],
                      const uint64_t end[MEASURE_PMU_COUNT],
                      bool used_rdpmc,
                      measure_pmu_counts_t *out) {
    memset(out, 0, sizeof(*out));
    if (!ctx) {
        out->cache_event_name = "unavailable";
        return;
    }
    out->available        = true;
    out->used_rdpmc       = used_rdpmc;
    out->cache_event_name = ctx->cache_event_name;

    uint64_t d[MEASURE_PMU_COUNT];
    for (int i = 0; i < MEASURE_PMU_COUNT; ++i) {
        d[i] = (end[i] >= start[i]) ? (end[i] - start[i]) : 0;
    }
    out->cycles        = d[MEASURE_PMU_CYCLES];
    out->instructions  = d[MEASURE_PMU_INSTRUCTIONS];
    out->branches      = d[MEASURE_PMU_BRANCHES];
    out->branch_misses = d[MEASURE_PMU_BRANCH_MISSES];
    out->cache_misses  = d[MEASURE_PMU_CACHE_MISSES];
    out->ipc = (out->cycles > 0)
                   ? ((double)out->instructions / (double)out->cycles)
                   : 0.0;
    out->branch_miss_rate = (out->branches > 0)
                                ? ((double)out->branch_misses / (double)out->branches)
                                : 0.0;
}

/* Child-process PMU context: inherit=1 + enable_on_exec=1 (standalone fds per Linux ABI). */
measure_pmu_ctx_t *measure_pmu_open_child(int child_pid) {
    measure_pmu_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    for (int i = 0; i < MEASURE_PMU_COUNT; ++i) {
        ctx->fds[i]   = -1;
        ctx->mmaps[i] = MAP_FAILED;
    }
    ctx->is_child         = true;
    ctx->cache_event_name = "unavailable";

    ctx->fds[MEASURE_PMU_CYCLES] =
        open_single_event(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES,
                          (pid_t)child_pid, -1, true);
    if (ctx->fds[MEASURE_PMU_CYCLES] < 0) {
        free(ctx);
        return NULL;
    }
    ctx->fds[MEASURE_PMU_INSTRUCTIONS] =
        open_single_event(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS,
                          (pid_t)child_pid, -1, true);
    ctx->fds[MEASURE_PMU_BRANCHES] =
        open_single_event(PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_INSTRUCTIONS,
                          (pid_t)child_pid, -1, true);
    ctx->fds[MEASURE_PMU_BRANCH_MISSES] =
        open_single_event(PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES,
                          (pid_t)child_pid, -1, true);
    ctx->fds[MEASURE_PMU_CACHE_MISSES] =
        open_cache_miss_event((pid_t)child_pid, -1, true, &ctx->cache_event_name);
    return ctx;
}

bool measure_pmu_read_child(measure_pmu_ctx_t *ctx, measure_pmu_counts_t *out) {
    memset(out, 0, sizeof(*out));
    out->cache_event_name = "unavailable";
    if (!ctx) return false;

    uint64_t vals[MEASURE_PMU_COUNT] = {0};
    bool any_ok = false;
    bool muxed  = false;

    for (int i = 0; i < MEASURE_PMU_COUNT; ++i) {
        if (ctx->fds[i] < 0) continue;
        struct {
            uint64_t value;
            uint64_t time_enabled;
            uint64_t time_running;
        } buf = {0, 0, 0};

        if (read(ctx->fds[i], &buf, sizeof(buf)) == (ssize_t)sizeof(buf)) {
            any_ok = true;
            if (buf.time_running > 0 && buf.time_running < buf.time_enabled) {
                muxed = true;
                double scaled = (double)buf.value *
                                ((double)buf.time_enabled / (double)buf.time_running);
                vals[i] = (uint64_t)(scaled + 0.5);
            } else {
                vals[i] = buf.value;
            }
        }
    }

    if (!any_ok) return false;
    out->available        = true;
    out->used_rdpmc       = false;
    out->multiplexed      = muxed;
    out->cache_event_name = ctx->cache_event_name;
    out->cycles           = vals[MEASURE_PMU_CYCLES];
    out->instructions     = vals[MEASURE_PMU_INSTRUCTIONS];
    out->branches         = vals[MEASURE_PMU_BRANCHES];
    out->branch_misses    = vals[MEASURE_PMU_BRANCH_MISSES];
    out->cache_misses     = vals[MEASURE_PMU_CACHE_MISSES];
    out->ipc = (out->cycles > 0)
                   ? ((double)out->instructions / (double)out->cycles)
                   : 0.0;
    out->branch_miss_rate = (out->branches > 0)
                                ? ((double)out->branch_misses / (double)out->branches)
                                : 0.0;
    return true;
}
