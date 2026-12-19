// Minimal test harness: no dependencies, works with any C compiler.
#pragma once
#include <math.h>
#include <stdio.h>
#include <string.h>

static int t_fail, t_count;
#define CHECK(c) do { t_count++; if (!(c)) { t_fail++; fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); t_count++; \
    if (_a != _b) { t_fail++; fprintf(stderr, "%s:%d: %s == %s failed: %lld vs %lld\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)
#define CHECK_NEAR(a, b, eps) do { double _a = (a), _b = (b); t_count++; \
    if (!(fabs(_a - _b) <= (eps))) { t_fail++; fprintf(stderr, "%s:%d: %s ~ %s failed: %g vs %g\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)
#define CHECK_STR(a, b) do { const char *_a = (a), *_b = (b); t_count++; \
    if (strcmp(_a, _b)) { t_fail++; fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, _a, _b); } } while (0)
#define RUN(fn) do { fprintf(stderr, "- %s\n", #fn); fn(); } while (0)
#define DONE() (fprintf(stderr, "%d checks, %d failed\n", t_count, t_fail), t_fail ? 1 : 0)
