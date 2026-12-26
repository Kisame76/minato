// aparcel_test's prelude on the host (-include): the NDK headers' availability macro, which bionic's sys/cdefs.h
// defines, and TEMP_FAILURE_RETRY, which bionic's unistd.h defines and macOS's lacks.
#pragma once

#include <errno.h>

#define __INTRODUCED_IN(api_level)
#define TEMP_FAILURE_RETRY(exp)                \
    ({                                         \
        __typeof__(exp) _rc;                   \
        do {                                   \
            _rc = (exp);                       \
        } while (_rc == -1 && errno == EINTR); \
        _rc;                                   \
    })
