#define _GNU_SOURCE
#include "uart_sched.h"

#include <errno.h>
#include <stddef.h>

int uart_sched_leave(struct uart_sched *state)
{
    if (!state) {
        errno = EINVAL;
        return -1;
    }
    if (!state->changed)
        return 0;
    if (sched_setscheduler(0, state->saved_policy, &state->saved_param) < 0)
        return -1;
    state->changed = 0;
    return 0;
}

int uart_sched_enter(struct uart_sched *state, int priority)
{
    if (!state || priority < 0) {
        errno = EINVAL;
        return -1;
    }
    *state = (struct uart_sched){0};
    if (!priority)
        return 0;

    int lo = sched_get_priority_min(SCHED_RR);
    int hi = sched_get_priority_max(SCHED_RR);
    if (lo < 0 || hi < 0)
        return -1;
    if (priority < lo || priority > hi) {
        errno = EINVAL;
        return -1;
    }

    /* pid为0只操作调用线程。先保存原策略，不能假定调用者一定是普通调度。 */
    state->saved_policy = sched_getscheduler(0);
    if (state->saved_policy < 0 || sched_getparam(0, &state->saved_param) < 0)
        return -1;
    int base = state->saved_policy & ~SCHED_RESET_ON_FORK;
    if (base == SCHED_RR && state->saved_param.sched_priority == priority)
        return 0;

    /* deadline等策略还带有额外参数，sched_param无法完整保存和恢复。 */
    if (base != SCHED_OTHER && base != SCHED_BATCH && base != SCHED_IDLE &&
        base != SCHED_RR && base != SCHED_FIFO) {
        errno = ENOTSUP;
        return -1;
    }
    struct sched_param requested = { .sched_priority = priority };
    int policy = SCHED_RR | (state->saved_policy & SCHED_RESET_ON_FORK);
    if (sched_setscheduler(0, policy, &requested) < 0)
        return -1;
    state->changed = 1;
    return 0;
}
