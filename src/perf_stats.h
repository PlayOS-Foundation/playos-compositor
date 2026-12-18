/*
 * perf_stats.h — rendered-frame interval statistics for Sprint 62 PERF records.
 *
 * Pure C99, no libplayos/wlroots dependency so host tests can build it alone.
 * SPDX-License-Identifier: MIT
 */
#ifndef PLAYOS_PERF_STATS_H
#define PLAYOS_PERF_STATS_H

#include <stddef.h>

#define PERF_STATS_RING_CAP  2048
#define PERF_STATS_WINDOW_MS 5000

typedef struct {
    int    frames;
    double avg_ms;
    double p50_ms;
    double p95_ms;
    double p99_ms;
    double max_ms;
    double fps_avg;
    double fps_1pct_low;
    double fps_0_1pct_low;
} perf_stats_t;

typedef struct {
    double    samples[PERF_STATS_RING_CAP];
    int       n;
    int       initialized;
    long long window_start_ms;
    long long last_ts_ms;
    int       have_last;
} perf_window_t;

void perf_window_init(perf_window_t *w, long long now_ms);
void perf_window_add(perf_window_t *w, long long ts_ms);
int  perf_stats_compute(const double *intervals_ms, int n, perf_stats_t *out);
int  perf_window_tick(perf_window_t *w, long long now_ms,
                      perf_stats_t *out, long long *window_ms);
int  perf_format_record(char *buf, size_t bufsize,
                        const char *origin, const char *role,
                        long long ts_ms, long long window_ms,
                        const perf_stats_t *st);

#endif /* PLAYOS_PERF_STATS_H */
