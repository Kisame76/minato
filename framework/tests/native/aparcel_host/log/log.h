// aparcel_test's stand-in for liblog's log/log.h on the host: the lines are counted, not printed, since the lying
// parcels make the parcel log on purpose; a fatal one aborts, which the test then reports.
#pragma once

#include <stdio.h>
#include <stdlib.h>

extern int aparcel_test_log_lines;

#define ALOGE(...) (++aparcel_test_log_lines)
#define ALOGW(...) (++aparcel_test_log_lines)
#define ALOGD(...) (++aparcel_test_log_lines)
#define ALOGE_IF(condition, ...) ((condition) ? ++aparcel_test_log_lines : 0)
#define LOG_ALWAYS_FATAL(...) (fprintf(stderr, __VA_ARGS__), abort())
#define LOG_ALWAYS_FATAL_IF(condition, ...) ((condition) ? (fprintf(stderr, __VA_ARGS__), abort()) : (void)0)
