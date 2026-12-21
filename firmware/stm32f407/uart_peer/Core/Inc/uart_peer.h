#ifndef F407_UART_PEER_H
#define F407_UART_PEER_H

#include "uart_frame.h"
#ifdef MOTION_BENCH
#include "motion_control.h"
#endif

/* 首次使用时清零。所有函数都由主循环调用，不在中断里解析协议。 */
struct uart_peer {
    struct uart_rx rx;
    uint32_t last_ms;
    uint32_t ping;
    uint32_t echo;
    uint32_t ignored;
    uint32_t sent;
    uint32_t tx_errors;
#ifdef MOTION_BENCH
    struct motion_control motion;
    uint8_t recovering;
#endif
};

void peer_feed(struct uart_peer *p, uint8_t byte, uint32_t now_ms);
void peer_idle(struct uart_peer *p, uint32_t now_ms);
void peer_discard_partial(struct uart_peer *p);
#ifdef MOTION_BENCH
void peer_feed_queued(struct uart_peer *p, uint8_t byte, uint32_t received_ms,
                      uint32_t now_ms);
#endif

/* 硬件层实现。返回0表示整帧发完，函数返回后缓冲区即可复用。 */
int peer_write(const uint8_t *data, size_t size);

#endif
