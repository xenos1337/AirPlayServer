#include "compat.h"

#ifdef WIN32
int
cond_wait_ms(cond_handle_t *cond, mutex_handle_t *mutex, unsigned int timeout_ms)
{
    DWORD result;

    /* The condition is an auto-reset event, so a signal that arrives between
     * the release and the wait is not lost. */
    ReleaseMutex(*mutex);
    result = WaitForSingleObject(*cond, timeout_ms);
    WaitForSingleObject(*mutex, INFINITE);
    return result == WAIT_OBJECT_0 ? 0 : 1;
}
#else
#include <time.h>

int
cond_wait_ms(cond_handle_t *cond, mutex_handle_t *mutex, unsigned int timeout_ms)
{
    struct timespec deadline;

    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(cond, mutex, &deadline) == 0 ? 0 : 1;
}
#endif
