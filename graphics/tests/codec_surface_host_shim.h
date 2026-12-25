/* codec-surface-host-test (graphics/tests/CMakeLists.txt): what bionic has and Darwin has not, for the codec core built
   for the Mac, next to buffer_queue_host_shim.h's: a condition variable's monotonic clock, and the library whose
   functions the core looks up, which are the test's own program's. */
#ifndef MINATO_CODEC_SURFACE_HOST_SHIM_H
#define MINATO_CODEC_SURFACE_HOST_SHIM_H

#include <dlfcn.h>
#include <pthread.h>
#include <time.h>

#include "buffer_queue_host_shim.h"

#define __BIONIC_AVAILABILITY_GUARD(api_level) (__ANDROID_API__ >= (api_level))

#ifdef __cplusplus
extern "C" {
#endif
void *minato_host_library(void);
int minato_host_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *until);
#ifdef __cplusplus
}
#endif

#define dlopen(name, mode) minato_host_library()
#define pthread_cond_timedwait minato_host_timedwait
#define pthread_condattr_setclock(attributes, clock) 0

#endif
