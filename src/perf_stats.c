/*
 * perf_stats.c — rendered-frame interval statistics (Sprint 62).
 *
 * Formulas are normative in playos-spec/src/performance-metrics.md.
 * SPDX-License-Identifier: MIT
 */
#include "perf_stats.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

static int
pct_index(int n, int pct)
{
    int idx = (pct * n + 99) / 100 - 1;
    if (idx < 0)
        idx = 0;
    if (idx >= n)
        idx = n - 1;
    return idx;
}

void
perf_window_init(perf_window_t *w, long long now_ms)
{
    if (!w)
        return;
    w->n = 0;
    w->initialized = 1;
    w->window_start_ms = now_ms;
    w->last_ts_ms = 0;
    w->have_last = 0;
}

void
perf_window_add(perf_window_t *w, long long ts_ms)
{
    if (!w)
        return;
    if (!w->initialized)
        perf_window_init(w, ts_ms);

    if (w->have_last) {
        long long delta = ts_ms - w->last_ts_ms;
        if (delta > 0 && delta <= 60000) {
            double ms = (double)delta;
            if (w->n >= PERF_STATS_RING_CAP) {
                memmove(&w->samples[0], &w->samples[1],
                        (size_t)(PERF_STATS_RING_CAP - 1) * sizeof(double));
                w->n = PERF_STATS_RING_CAP - 1;
            }
            w->samples[w->n++] = ms;
        }
    }
    w->last_ts_ms = ts_ms;
    w->have_last = 1;
}

int
perf_stats_compute(const double *intervals_ms, int n, perf_stats_t *out)
{
    if (!out)
        return -1;
    memset(out, 0, sizeof(*out));
    if (!intervals_ms || n <= 0)
        return 0;
    if (n > PERF_STATS_RING_CAP)
        n = PERF_STATS_RING_CAP;

    double sorted[PERF_STATS_RING_CAP];
    double sum = 0.0;
    int used = 0;
    for (int i = 0; i < n; i++) {
        double v = intervals_ms[i];
        if (!(v > 0.0 && v <= 60000.0))
            continue;
        sorted[used++] = v;
        sum += v;
    }
    if (used == 0)
        return 0;

    qsort(sorted, (size_t)used, sizeof(double), cmp_double);

    out->frames = used;
    out->avg_ms = sum / (double)used;
    out->p50_ms = sorted[pct_index(used, 50)];
    out->p95_ms = sorted[pct_index(used, 95)];
    out->p99_ms = sorted[pct_index(used, 99)];
    out->max_ms = sorted[used - 1];
    out->fps_avg = out->avg_ms > 0.0 ? 1000.0 / out->avg_ms : 0.0;

    int k1 = (used + 99) / 100;
    if (k1 < 1)
        k1 = 1;
    int k0 = (used + 999) / 1000;
    if (k0 < 1)
        k0 = 1;

    double slow1 = 0.0, slow0 = 0.0;
    for (int i = 0; i < k1; i++)
        slow1 += sorted[used - 1 - i];
    for (int i = 0; i < k0; i++)
        slow0 += sorted[used - 1 - i];
    double mean1 = slow1 / (double)k1;
    double mean0 = slow0 / (double)k0;
    out->fps_1pct_low = mean1 > 0.0 ? 1000.0 / mean1 : 0.0;
    out->fps_0_1pct_low = mean0 > 0.0 ? 1000.0 / mean0 : 0.0;
    return 1;
}

int
perf_window_tick(perf_window_t *w, long long now_ms,
                 perf_stats_t *out, long long *window_ms)
{
    if (!w)
        return 0;
    if (!w->initialized)
        perf_window_init(w, now_ms);
    if (now_ms < w->window_start_ms) {
        w->window_start_ms = now_ms;
        return 0;
    }
    long long elapsed = now_ms - w->window_start_ms;
    if (elapsed < PERF_STATS_WINDOW_MS)
        return 0;

    int emitted = 0;
    if (w->n > 0 && out) {
        if (perf_stats_compute(w->samples, w->n, out) == 1) {
            if (window_ms)
                *window_ms = elapsed;
            emitted = 1;
        }
    }
    w->n = 0;
    w->window_start_ms = now_ms;
    if (!emitted)
        w->have_last = 0;  /* do not carry a stale gap into the next window */
    return emitted;
}

int
perf_format_record(char *buf, size_t bufsize,
                   const char *origin, const char *role,
                   long long ts_ms, long long window_ms,
                   const perf_stats_t *st)
{
    if (!buf || bufsize == 0 || !origin || !role || !st)
        return -1;
    int len = snprintf(buf, bufsize,
                       "PERF {\"v\":1,\"kind\":\"perf\",\"ts_ms\":%lld,"
                       "\"origin\":\"%s\",\"role\":\"%s\",\"window_ms\":%lld,"
                       "\"frames\":%d,\"fps_avg\":%.2f,"
                       "\"frame_ms\":{\"avg\":%.2f,\"p50\":%.2f,\"p95\":%.2f,"
                       "\"p99\":%.2f,\"max\":%.2f},"
                       "\"lows\":{\"fps_1pct\":%.2f,\"fps_0_1pct\":%.2f}}\n",
                       ts_ms, origin, role, window_ms, st->frames,
                       st->fps_avg, st->avg_ms, st->p50_ms, st->p95_ms,
                       st->p99_ms, st->max_ms, st->fps_1pct_low,
                       st->fps_0_1pct_low);
    if (len < 0 || (size_t)len >= bufsize)
        return -1;
    return len;
}
