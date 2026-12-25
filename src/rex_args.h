#ifndef REX_ARGS_H
#define REX_ARGS_H

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

/* argv[argc] is NULL, so a missing last value follows the same failure path
 * as an invalid one. Do not let atoi("typo") silently disable a listener. */
static inline int rex_int_arg(const char *option, const char *value,
                              int min, int max, int *out) {
    char *end;
    errno = 0;
    long n = value ? strtol(value, &end, 10) : 0;
    if (!value || end == value || *end || errno || n < min || n > max) {
        fprintf(stderr, "%s requires an integer between %d and %d\n", option, min, max);
        return 0;
    }
    *out = (int)n;
    return 1;
}

static inline int rex_seconds_arg(const char *option, const char *value, double *out) {
    char *end;
    errno = 0;
    double n = value ? strtod(value, &end) : 0;
    if (!value || end == value || *end || errno || !isfinite(n * 1000) || n < 0) {
        fprintf(stderr, "%s requires a nonnegative number of seconds\n", option);
        return 0;
    }
    *out = n;
    return 1;
}

#endif
