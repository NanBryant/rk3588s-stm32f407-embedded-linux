#ifndef RK_UART_SCHED_H
#define RK_UART_SCHED_H

#include <sched.h>

/* 每个通信线程单独保存一份。进入和退出必须由同一个线程调用。 */
struct uart_sched {
    int saved_policy;
    struct sched_param saved_param;
    int changed;
};

/* priority为0时沿用当前策略。申请实时调度失败时返回-1，保留errno。 */
int uart_sched_enter(struct uart_sched *state, int priority);
int uart_sched_leave(struct uart_sched *state);

#endif
