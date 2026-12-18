/* Host test for Sprint 62 PERF stats (golden vectors V1–V3). */
#include "perf_stats.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

static int
near(double a, double b)
{
    double d = a - b;
    if (d < 0) d = -d;
    return d <= 0.02;
}

static void
test_vectors(void)
{
    perf_stats_t st;
    double v1[] = {16, 16, 17, 20, 100};
    CHECK(perf_stats_compute(v1, 5, &st) == 1);
    CHECK(st.frames == 5);
    CHECK(near(st.avg_ms, 33.80));
    CHECK(near(st.p50_ms, 17.00));
    CHECK(near(st.p95_ms, 100.00));
    CHECK(near(st.p99_ms, 100.00));
    CHECK(near(st.max_ms, 100.00));
    CHECK(near(st.fps_avg, 29.59));
    CHECK(near(st.fps_1pct_low, 10.00));
    CHECK(near(st.fps_0_1pct_low, 10.00));

    double v2[200];
    for (int i = 0; i < 198; i++) v2[i] = 16.0;
    v2[198] = 50.0; v2[199] = 50.0;
    CHECK(perf_stats_compute(v2, 200, &st) == 1);
    CHECK(st.frames == 200);
    CHECK(near(st.avg_ms, 16.34));
    CHECK(near(st.p50_ms, 16.00));
    CHECK(near(st.p95_ms, 16.00));
    CHECK(near(st.p99_ms, 16.00));
    CHECK(near(st.max_ms, 50.00));
    CHECK(near(st.fps_avg, 61.20));
    CHECK(near(st.fps_1pct_low, 20.00));
    CHECK(near(st.fps_0_1pct_low, 20.00));

    double v3[300];
    for (int i = 0; i < 300; i++) v3[i] = 16.0;
    CHECK(perf_stats_compute(v3, 300, &st) == 1);
    CHECK(st.frames == 300);
    CHECK(near(st.avg_ms, 16.00));
    CHECK(near(st.p50_ms, 16.00));
    CHECK(near(st.p95_ms, 16.00));
    CHECK(near(st.p99_ms, 16.00));
    CHECK(near(st.max_ms, 16.00));
    CHECK(near(st.fps_avg, 62.50));
    CHECK(near(st.fps_1pct_low, 62.50));
    CHECK(near(st.fps_0_1pct_low, 62.50));

    CHECK(perf_stats_compute(v1, 0, &st) == 0);
    double invalid[] = {0.0, -1.0, 70000.0};
    CHECK(perf_stats_compute(invalid, 3, &st) == 0);
}

static void
test_window(void)
{
    perf_window_t w;
    perf_stats_t st;
    long long wms = 0;

    perf_window_init(&w, 1000);
    perf_window_add(&w, 1000); /* first timestamp: no interval */
    for (int i = 1; i <= 10; i++)
        perf_window_add(&w, 1000 + (long long)i * 16);
    CHECK(perf_window_tick(&w, 5999, &st, &wms) == 0);
    CHECK(perf_window_tick(&w, 6000, &st, &wms) == 1);
    CHECK(wms == 5000);
    CHECK(st.frames == 10);
    CHECK(near(st.avg_ms, 16.00));
    CHECK(perf_window_tick(&w, 6001, &st, &wms) == 0);

    /* Idle gaps >60000 ms are ignored intervals; empty windows emit nothing. */
    perf_window_init(&w, 0);
    perf_window_add(&w, 100);
    perf_window_add(&w, 100 + 70000);
    CHECK(perf_window_tick(&w, 6000, &st, &wms) == 0);
    CHECK(perf_window_tick(&w, 12000, &st, &wms) == 0);

    /* An empty window must not carry a stale previous timestamp forward. */
    perf_window_init(&w, 0);
    perf_window_add(&w, 100);
    CHECK(perf_window_tick(&w, 5000, &st, &wms) == 0);
    perf_window_add(&w, 60000);
    perf_window_add(&w, 60016);
    CHECK(perf_window_tick(&w, 10000, &st, &wms) == 1);
    CHECK(st.frames == 1);
    CHECK(near(st.max_ms, 16.00));
}

static void
test_format(void)
{
    perf_stats_t st;
    char line[1024];
    double v[] = {16, 16, 17, 20, 100};
    perf_stats_compute(v, 5, &st);
    int len = perf_format_record(line, sizeof(line), "shell", "shell",
                                 123456, 5002, &st);
    CHECK(len > 0);
    CHECK((size_t)len < sizeof(line));
    CHECK(strncmp(line, "PERF {\"v\":1,", 12) == 0);
    CHECK(strstr(line, "\"origin\":\"shell\"") != NULL);
    CHECK(strstr(line, "\"role\":\"shell\"") != NULL);
    CHECK(strstr(line, "\"frames\":5") != NULL);
    CHECK(strstr(line, "\"p95\":100.00") != NULL);
    CHECK(strstr(line, "\"fps_1pct\":10.00") != NULL);
    CHECK(line[len - 1] == '\n');
    CHECK(perf_format_record(line, 16, "shell", "shell", 1, 5000, &st) == -1);
}

int
main(void)
{
    test_vectors();
    test_window();
    test_format();
    if (failures)
        return 1;
    printf("PASS: perf_stats golden vectors and window/format checks\n");
    return 0;
}
