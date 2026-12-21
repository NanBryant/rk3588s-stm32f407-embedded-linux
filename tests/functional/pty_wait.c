/*
 * 仅链接到短时伪终端功能测试程序。部分虚拟机的睡眠会持续约 20 ms，
 * 导致所有 10 ms 周期在发送前就已过期。保留真实单调时钟和原期限，
 * 等待时主动让出 CPU。不能用本程序评估定时唤醒或硬件时延。
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <sched.h>
#include <stddef.h>
#include <time.h>

int __wrap_clock_nanosleep(clockid_t id, int flags,
                           const struct timespec *end, struct timespec *rem)
{
    struct timespec now;

    if (id != CLOCK_MONOTONIC || flags != TIMER_ABSTIME || rem || !end)
        return EINVAL;
    for (;;) {
        if (clock_gettime(id, &now))
            return errno;
        if (now.tv_sec > end->tv_sec ||
            (now.tv_sec == end->tv_sec && now.tv_nsec >= end->tv_nsec))
            return 0;
        if (sched_yield())
            return errno;
    }
}
