/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "fps_probe.h"
#include "fps_sample.h"
#include "version.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VERSION KTU_BUILD
#define SECOND UINT64_C(1000000000)
#define DRAIN_PERIOD (SECOND / 5)
#define EMPTY_WINDOWS 3

static volatile sig_atomic_t stopping;
static int result_only;
/* Ensure .tdata / PT_TLS start address is 64-byte aligned (skew == 0) for static ARM64 Bionic. */
static __thread unsigned int ktufps_tls_align_guard __attribute__((used, aligned(64))) = 1;
static void stop(int sig) { (void)sig; stopping = 1; }

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * SECOND + (uint64_t)t.tv_nsec;
}

static int number(const char *s, int *out)
{
    if (!*s || strspn(s, "0123456789") != strlen(s)) return -1;
    errno = 0;
    long n = strtol(s, NULL, 10);
    if (errno || n > INT_MAX) return -1;
    *out = (int)n;
    return 0;
}

static void usage(FILE *f)
{
    fprintf(f, "ktufps " VERSION "\n"
        "用法：ktufps <PID> [秒] [--tracefs | --ebpf | --auto] [--out PATH | --result]\n"
        "      ktufps --symbols [--lib PATH] | --version | --help\n"
        "--result: 有限时长，只向标准输出写一条采样结果。\n"
        "默认 tracefs；--auto 优先 eBPF，失败或连续没样本时试 tracefs。秒=0 为持续。\n"
        "--out 用于原子发布状态（例如 <模块>/run/fps）；不指定则仅输出到终端。\n");
}

enum backend { TRACEFS, EBPF };
enum mode { MODE_TRACEFS, MODE_EBPF, MODE_AUTO };
struct choice { enum backend type; int symbol; };
struct active { struct fps_trace *trace; struct fps_bpf *bpf; struct choice who; };

static const char *backend_name(enum backend b) { return b == EBPF ? "ebpf" : "tracefs"; }

static void close_probe(struct active *a)
{
    fps_trace_close(a->trace);
    fps_bpf_close(a->bpf);
    a->trace = NULL;
    a->bpf = NULL;
}

static int open_probe(struct active *a, struct choice c, pid_t pid, int procfd,
                      const char *path, const struct fps_symbol *syms)
{
    const struct fps_symbol *s = &syms[c.symbol];
    if (c.type == EBPF) a->bpf = fps_bpf_open(pid, procfd, path, s->off);
    else a->trace = fps_trace_open(procfd, path, s->off);
    if (!a->bpf && !a->trace) return -1;
    a->who = c;
    fprintf(result_only ? stderr : stdout, "attached pid=%d backend=%s off=0x%" PRIx64 " symbol=%s\n",
           (int)pid, backend_name(c.type), s->off, s->name);
    return 0;
}

static int next_probe(struct active *a, const struct choice *choices, int count,
                      int *next, pid_t pid, int procfd, const char *path,
                      const struct fps_symbol *syms)
{
    while (*next < count && !stopping) {
        struct choice c = choices[(*next)++];
        if (open_probe(a, c, pid, procfd, path, syms) == 0) return 0;
        fprintf(stderr, "ktufps: %s %s: %s\n", backend_name(c.type),
                syms[c.symbol].name, strerror(errno));
    }
    return -1;
}

static int output(const struct fps_status *out, pid_t pid, const char *backend,
                  const char *state, const struct fps_result *r)
{
    if (fps_status_write(out, pid, backend, state, r) < 0) {
        fprintf(stderr, "ktufps: %s: %s\n", out->path, strerror(errno));
        return -1;
    }
    if (r && r->samples >= FPS_MIN_SAMPLES)
        printf("state=%s fps=%.1f ev=%" PRIu64 " avg=%.2fms p95=%.0fms tid=%d samples=%u backend=%s\n",
               state, r->fps, r->events, (double)r->avg_us / 1000.0, (double)r->p95_us / 1000.0,
               (int)r->tid, r->samples, backend);
    else
        printf("state=%s fps=-- ev=%" PRIu64 " backend=%s\n", state, r ? r->events : 0, backend);
    return fflush(stdout);
}

int main(int argc, char **argv)
{
    (void)*(const volatile unsigned int *)&ktufps_tls_align_guard;
    struct fps_symbol syms[FPS_MAX_SYM];
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) { usage(stdout); return 0; }
    if (argc == 2 && !strcmp(argv[1], "--version")) { puts(VERSION); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "--symbols")) {
        const char *path = FPS_DEFAULT_LIB;
        if (argc == 4 && !strcmp(argv[2], "--lib")) path = argv[3];
        else if (argc != 2) { usage(stderr); return 2; }
        int n = fps_symbols(path, syms, FPS_MAX_SYM);
        if (n <= 0) {
            fprintf(stderr, "ktufps: %s: %s\n", path, n ? strerror(errno) : "没有匹配的帧提交符号");
            return 1;
        }
        for (int i = 0; i < n; ++i)
            printf("%3d 0x%08" PRIx64 " %s\n", syms[i].score, syms[i].off, syms[i].name);
        return 0;
    }
    int id, seconds = 0, have_seconds = 0, have_mode = 0;
    enum mode mode = MODE_TRACEFS;
    const char *out_path = NULL;
    if (argc < 2 || number(argv[1], &id) < 0 || !id) { usage(stderr); return 2; }
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--out") && !out_path && i + 1 < argc) {
            out_path = argv[++i];
        } else if (!result_only && !strcmp(argv[i], "--result")) {
            result_only = 1;
        } else if (!have_mode && (!strcmp(argv[i], "--auto") || !strcmp(argv[i], "--ebpf") ||
                                  !strcmp(argv[i], "--tracefs"))) {
            mode = !strcmp(argv[i], "--auto") ? MODE_AUTO :
                   !strcmp(argv[i], "--ebpf") ? MODE_EBPF : MODE_TRACEFS;
            have_mode = 1;
        } else if (!have_seconds && number(argv[i], &seconds) == 0) {
            have_seconds = 1;
        } else { usage(stderr); return 2; }
    }
    if (result_only && (seconds < 1 || seconds > 15 || out_path)) { usage(stderr); return 2; }
    struct sigaction sa = {.sa_handler = stop};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN); /* a closed consumer still needs ordinary cleanup */

    pid_t pid = (pid_t)id;
    struct fps_status status;
    if (fps_status_open(&status, out_path) < 0) {
        fprintf(stderr, "ktufps: %s: %s\n", out_path, strerror(errno));
        return 1;
    }
    struct active probe = {0};
    struct fps_stats *stats = NULL;
    struct fps_result best = {0};
    const char *state = "unavailable", *backend = "none";
    int r = 1, procfd = -1;
    if (fps_status_write(&status, pid, backend, "starting", NULL) < 0) {
        fprintf(stderr, "ktufps: %s: %s\n", out_path, strerror(errno));
        goto done;
    }
    if ((procfd = fps_proc_open(pid)) < 0) {
        state = errno == ENOENT || errno == ESRCH ? "exited" : "unavailable";
        fprintf(stderr, "ktufps: PID %d: %s\n", id, strerror(errno));
        goto done;
    }
    char path[PATH_MAX];
    if (fps_libgui(procfd, path, sizeof path) < 0) {
        fprintf(stderr, "ktufps: PID %d 无可确认的系统 libgui 映射：%s\n", id, strerror(errno));
        goto done;
    }
    int n = fps_symbols(path, syms, FPS_MAX_SYM);
    if (n <= 0) {
        fprintf(stderr, "ktufps: %s: %s\n", path, n ? strerror(errno) : "没有匹配的帧提交符号");
        goto done;
    }
    stats = fps_stats_new();
    if (!stats) { perror("ktufps: stats"); goto done; }
    struct choice choices[FPS_MAX_SYM + 1];
    int count = 0, next = 0;
    if (mode == MODE_AUTO) choices[count++] = (struct choice){EBPF, 0};
    for (int i = 0; i < n; ++i)
        choices[count++] = (struct choice){mode == MODE_EBPF ? EBPF : TRACEFS, i};
    if (next_probe(&probe, choices, count, &next, pid, procfd, path, syms) < 0) goto done;
    backend = backend_name(probe.who.type);
    if (!result_only && output(&status, pid, backend, "warming_up", NULL) < 0) goto done;

    uint64_t start = now_ns(), window = start + SECOND;
    uint64_t until = seconds ? start + (uint64_t)seconds * SECOND : UINT64_MAX;
    unsigned int empty = 0;
    int has_sample = 0;
    r = 0;
    state = "stopped";
    while (!stopping) {
        int got = probe.bpf ? fps_bpf_drain(probe.bpf, fps_stats_event, stats)
                            : fps_trace_drain(probe.trace, fps_stats_event, stats);
        if (got < 0) { perror("ktufps: sample"); state = "unavailable"; r = 1; break; }
        uint64_t now = now_ns();
        if (now >= window || now >= until) {
            if (!fps_has_tid(procfd, pid)) { state = "exited"; break; }
            struct fps_result data;
            fps_stats_window(stats, &data);
            has_sample |= data.samples >= FPS_MIN_SAMPLES;
            empty = data.samples >= FPS_MIN_SAMPLES ? 0 : empty + 1;
            if (result_only) {
                if (data.samples >= best.samples) best = data;
                state = best.samples >= FPS_MIN_SAMPLES ? "ok" : "no_data";
            } else if (output(&status, pid, backend, data.samples >= FPS_MIN_SAMPLES ? "ok" : "no_data", &data) < 0) {
                r = 1;
                break;
            }
            if (now >= until || stopping) break;
            int refresh = probe.bpf ? fps_bpf_refresh(probe.bpf) : fps_trace_refresh(probe.trace);
            unsigned int empty_cutoff = result_only && probe.bpf ? 1U : EMPTY_WINDOWS;
            if ((refresh < 0 || (!has_sample && empty >= empty_cutoff)) && next < count) {
                struct choice old = probe.who;
                close_probe(&probe);
                if (next_probe(&probe, choices, count, &next, pid, procfd, path, syms) < 0) {
                    if (stopping) break;
                    if (open_probe(&probe, old, pid, procfd, path, syms) < 0) {
                        state = "unavailable"; r = 1; break;
                    }
                }
                backend = backend_name(probe.who.type);
                fps_stats_reset(stats);
                if (result_only) { best = (struct fps_result){0}; state = "no_data"; }
                has_sample = 0;
                empty = 0;
                now = now_ns();
                window = now;
                if (!result_only && output(&status, pid, backend, "warming_up", NULL) < 0) { r = 1; break; }
            } else if (refresh < 0) {
                perror("ktufps: refresh"); state = "unavailable"; r = 1; break;
            }
            do { window += SECOND; } while (now >= window);
        }
        uint64_t wake = now + DRAIN_PERIOD;
        if (wake > window) wake = window;
        if (wake > until) wake = until;
        struct timespec t = {(time_t)(wake / SECOND), (long)(wake % SECOND)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    }
done:
    close_probe(&probe);
    if (procfd >= 0) close(procfd);
    fps_stats_free(stats);
    if (result_only) {
        char body[640];
        if (stopping) { state = "stopped"; r = 1; }
        if (!strcmp(state, "exited")) r = 1;
        if (fps_report(body, sizeof body, pid, backend, state, &best) < 0 || fputs(body, stdout) < 0 || fflush(stdout)) r = 1;
    } else if (output(&status, pid, backend, state, NULL) < 0) r = 1;
    fps_status_close(&status);
    return r;
}
