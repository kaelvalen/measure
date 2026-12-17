#define _GNU_SOURCE
#include "measure_core.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static double now_monotonic_raw_s(void) {
    struct timespec ts;
#ifdef CLOCK_MONOTONIC_RAW
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int make_unlinked_tmpfd(void) {
    char tmpl[] = "/tmp/measure-cap-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd >= 0) {
        unlink(tmpl);
    }
    return fd;
}

static char *slurp_fd(int fd, size_t *len_out) {
    *len_out = 0;
    if (lseek(fd, 0, SEEK_SET) < 0) return NULL;
    size_t cap = 4096;
    size_t len = 0;
    char *buf  = malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (len + 4096 + 1 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        ssize_t n = read(fd, buf + len, 4096);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return NULL;
        }
        if (n == 0) break;
        len += (size_t)n;
    }
    buf[len] = '\0';
    *len_out = len;
    return buf;
}

/* Build a normalized envp whose total byte footprint (env strings + cwd)
 * equals target_bytes + extra_align_pad, neutralizing Mytkowicz et al.
 * directory-path-length and environment-size stack shifts. */
static char **build_normalized_env(const char *cwd,
                                   size_t target_bytes,
                                   size_t extra_align_pad,
                                   size_t *pad_bytes_out) {
    *pad_bytes_out = 0;
    char abs_cwd[PATH_MAX];
    if (cwd && realpath(cwd, abs_cwd) != NULL) {
        /* resolved */
    } else if (getcwd(abs_cwd, sizeof(abs_cwd)) == NULL) {
        strcpy(abs_cwd, ".");
    }

    size_t count = 0;
    size_t total = strlen(abs_cwd) + 1;
    if (environ) {
        for (char **e = environ; *e; ++e) {
            if (strncmp(*e, "MEASURE_ALIGN_PAD=", 18) == 0) continue;
            if (strncmp(*e, "PWD=", 4) == 0) continue;
            total += strlen(*e) + 1;
            ++count;
        }
    }

    size_t pwd_len = 4 + strlen(abs_cwd);
    total += pwd_len + 1;

    if (target_bytes == 0) {
        /* Round up cleanly to at least 4096 bytes above current footprint. */
        target_bytes = ((total + 1024 + 4095) / 4096) * 4096;
    }

    size_t pad_len = 0;
    size_t base_with_key = total + 18 + 1; /* "MEASURE_ALIGN_PAD=\0" */
    if (target_bytes > base_with_key) {
        pad_len = target_bytes - base_with_key;
    }
    pad_len += extra_align_pad;
    *pad_bytes_out = pad_len;

    char **envp = calloc(count + 3, sizeof(char *));
    if (!envp) return NULL;

    size_t idx = 0;
    if (environ) {
        for (char **e = environ; *e; ++e) {
            if (strncmp(*e, "MEASURE_ALIGN_PAD=", 18) == 0) continue;
            if (strncmp(*e, "PWD=", 4) == 0) continue;
            envp[idx] = strdup(*e);
            if (!envp[idx]) goto fail;
            ++idx;
        }
    }

    char *pwd_var = malloc(pwd_len + 1);
    if (!pwd_var) goto fail;
    snprintf(pwd_var, pwd_len + 1, "PWD=%s", abs_cwd);
    envp[idx++] = pwd_var;

    char *pad_var = malloc(18 + pad_len + 1);
    if (!pad_var) goto fail;
    memcpy(pad_var, "MEASURE_ALIGN_PAD=", 18);
    memset(pad_var + 18, 'A', pad_len);
    pad_var[18 + pad_len] = '\0';
    envp[idx++] = pad_var;
    envp[idx]   = NULL;
    return envp;

fail:
    for (size_t i = 0; i < idx; ++i) free(envp[i]);
    free(envp);
    return NULL;
}

static void free_envp(char **envp) {
    if (!envp) return;
    for (char **e = envp; *e; ++e) free(*e);
    free(envp);
}

static void write_best_effort(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
}

static void read_one_byte(int fd, char *out_byte) {
    for (;;) {
        ssize_t n = read(fd, out_byte, 1);
        if (n < 0 && errno == EINTR) continue;
        break;
    }
}

static int try_pidfd_open(pid_t pid) {
#ifdef __NR_pidfd_open
    return (int)syscall(__NR_pidfd_open, pid, 0U);
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

int measure_run_command(const measure_run_opts_t *opts, measure_run_result_t *out) {
    memset(out, 0, sizeof(*out));
    out->pinned_cpu = -1;
    out->pmu.cache_event_name = "unavailable";
    if (!opts || !opts->cmd) return -1;

    int out_fd = make_unlinked_tmpfd();
    int err_fd = make_unlinked_tmpfd();
    if (out_fd < 0 || err_fd < 0) {
        if (out_fd >= 0) close(out_fd);
        if (err_fd >= 0) close(err_fd);
        return -1;
    }

    /* Two pipes:
     *   ready_pipe: child signals parent after setsid/pinning/chdir (before exec)
     *   go_pipe:    parent signals child after attaching perf_event_open(enable_on_exec) */
    int ready_pipe[2] = {-1, -1};
    int go_pipe[2]    = {-1, -1};
    if (pipe2(ready_pipe, O_CLOEXEC) != 0 || pipe2(go_pipe, O_CLOEXEC) != 0) {
        close(out_fd);
        close(err_fd);
        if (ready_pipe[0] >= 0) { close(ready_pipe[0]); close(ready_pipe[1]); }
        if (go_pipe[0] >= 0) { close(go_pipe[0]); close(go_pipe[1]); }
        return -1;
    }

    char **custom_env = NULL;
    if (opts->normalize_env || opts->extra_align_pad > 0) {
        custom_env = build_normalized_env(opts->cwd, opts->env_pad_target,
                                          opts->extra_align_pad, &out->env_pad_bytes);
    }

    pid_t pid = fork();
    if (pid < 0) {
        free_envp(custom_env);
        close(out_fd); close(err_fd);
        close(ready_pipe[0]); close(ready_pipe[1]);
        close(go_pipe[0]); close(go_pipe[1]);
        return -1;
    }

    if (pid == 0) {
        /* Child process */
        setsid();
        close(ready_pipe[0]);
        close(go_pipe[1]);

        if (opts->pin_cpu >= 0) {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(opts->pin_cpu, &set);
            (void)sched_setaffinity(0, sizeof(set), &set);
        }

        if (opts->cwd && chdir(opts->cwd) != 0) {
            int saved = errno;
            char msg[256];
            int n = snprintf(msg, sizeof(msg), "measure-core: chdir(%s) failed: %s\n",
                             opts->cwd, strerror(saved));
            if (n > 0) write_best_effort(err_fd, msg, (size_t)n);
            _exit(126);
        }

        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > 2) close(devnull);
        }
        dup2(out_fd, STDOUT_FILENO);
        dup2(err_fd, STDERR_FILENO);
        if (out_fd > 2) close(out_fd);
        if (err_fd > 2) close(err_fd);

        /* Tell parent we are ready for PMU attachment, then wait for go token. */
        char tok = 'R';
        write_best_effort(ready_pipe[1], &tok, 1);
        close(ready_pipe[1]);

        read_one_byte(go_pipe[0], &tok);
        close(go_pipe[0]);

        char *argv_sh[4] = { (char *)"/bin/sh", (char *)"-c", (char *)opts->cmd, NULL };
        execve("/bin/sh", argv_sh, custom_env ? custom_env : environ);
        _exit(127);
    }

    /* Parent process */
    close(ready_pipe[1]);
    close(go_pipe[0]);

    char tok = 0;
    read_one_byte(ready_pipe[0], &tok);
    close(ready_pipe[0]);

    out->pinned_cpu = opts->pin_cpu;

    measure_pmu_ctx_t *pmu = NULL;
    if (opts->collect_pmu) {
        pmu = measure_pmu_open_child((int)pid);
    }

    int pidfd = (opts->timeout_s > 0.0) ? try_pidfd_open(pid) : -1;

    /* Start serialized timer and release child into execve. */
    double t0 = now_monotonic_raw_s();
    uint64_t tsc0 = measure_tsc_start(NULL);
    tok = 'G';
    write_best_effort(go_pipe[1], &tok, 1);
    close(go_pipe[1]);

    int status = 0;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));

    if (opts->timeout_s > 0.0) {
        if (pidfd >= 0) {
            int timeout_ms = (int)(opts->timeout_s * 1000.0);
            if (timeout_ms < 1) timeout_ms = 1;
            struct pollfd pfd = { .fd = pidfd, .events = POLLIN, .revents = 0 };
            int pr;
            do {
                pr = poll(&pfd, 1, timeout_ms);
            } while (pr < 0 && errno == EINTR);
            close(pidfd);
            if (pr == 0) {
                out->timed_out = true;
                kill(-pid, SIGKILL);
            }
            while (wait4(pid, &status, 0, &ru) < 0 && errno == EINTR) {}
        } else {
            double deadline = t0 + opts->timeout_s;
            for (;;) {
                pid_t w = wait4(pid, &status, WNOHANG, &ru);
                if (w == pid) break;
                if (w < 0 && errno != EINTR) break;
                if (now_monotonic_raw_s() >= deadline) {
                    out->timed_out = true;
                    kill(-pid, SIGKILL);
                    while (wait4(pid, &status, 0, &ru) < 0 && errno == EINTR) {}
                    break;
                }
                struct timespec nap = { .tv_sec = 0, .tv_nsec = 2000000L }; /* 2 ms */
                nanosleep(&nap, NULL);
            }
        }
    } else {
        while (wait4(pid, &status, 0, &ru) < 0 && errno == EINTR) {}
    }

    uint64_t tsc1 = measure_tsc_stop(NULL);
    double t1     = now_monotonic_raw_s();

    out->wall_s     = (t1 >= t0) ? (t1 - t0) : 0.0;
    out->tsc_cycles = (tsc1 >= tsc0) ? (tsc1 - tsc0) : 0;
    out->rss_mib    = (double)ru.ru_maxrss / 1024.0; /* Linux ru_maxrss is in KiB */

    if (WIFEXITED(status)) {
        out->returncode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        out->returncode = -WTERMSIG(status);
    } else {
        out->returncode = 1;
    }

    if (pmu) {
        (void)measure_pmu_read_child(pmu, &out->pmu);
        measure_pmu_close(pmu);
    }

    out->stdout_buf = slurp_fd(out_fd, &out->stdout_len);
    out->stderr_buf = slurp_fd(err_fd, &out->stderr_len);
    close(out_fd);
    close(err_fd);
    free_envp(custom_env);
    return 0;
}

void measure_run_result_free(measure_run_result_t *res) {
    if (!res) return;
    free(res->stdout_buf);
    free(res->stderr_buf);
    res->stdout_buf = NULL;
    res->stderr_buf = NULL;
    res->stdout_len = 0;
    res->stderr_len = 0;
}
