#include "uart_peer.h"

#define FRAME_IDLE_MS 50U

/* 只有通过帧头、版本、长度和CRC检查的帧才能到这里。 */
static void reply(const struct uart_frame *request, void *ctx)
{
    struct uart_peer *p = ctx;
    struct uart_frame response = *request;
    uint8_t out[UART_MAX_FRAME];
    size_t len;

    if (request->type == UART_PING && request->len == 0U) {
        response.type = UART_PONG;
        p->ping++;
    } else if (request->type == UART_ECHO_REQ) {
        response.type = UART_ECHO_REPLY;
        p->echo++;
#ifdef MOTION_BENCH
    } else if ((!p->recovering || request->type == MOTION_STOP) &&
               motion_handle(&p->motion, request, &response, p->last_ms)) {
        /* 超时清理中找回的旧命令不能启动或续期。 */
#endif
    } else {
        /* 不回复响应帧、未知命令或带载荷的PING，避免双方互相应答。 */
        p->ignored++;
        return;
    }

    /* 沿用序号和数据。类型已变，必须重新编码以生成新的CRC。 */
    len = uart_encode(&response, out, sizeof(out));
    if (len != 0U && peer_write(out, len) == 0)
        p->sent++;
    else {
        p->tx_errors++;
#ifdef MOTION_BENCH
        motion_disarm(&p->motion, MOTION_TX_FAULT);
#endif
    }
}

void peer_idle(struct uart_peer *p, uint32_t now_ms)
{
#ifdef MOTION_BENCH
    motion_tick(&p->motion, now_ms);
#endif
    /* 无符号减法可以处理毫秒计数回绕。坏长度后也能找回完整的下一帧。 */
    if (p->rx.used && (uint32_t)(now_ms - p->last_ms) >= FRAME_IDLE_MS) {
#ifdef MOTION_BENCH
        p->recovering = 1;
#endif
        uart_rx_expire(&p->rx, reply, p);
#ifdef MOTION_BENCH
        p->recovering = 0;
#endif
    }
}

void peer_feed(struct uart_peer *p, uint8_t byte, uint32_t now_ms)
{
    peer_idle(p, now_ms);
    p->last_ms = now_ms;
    uart_rx_feed(&p->rx, &byte, 1U, reply, p);
}

void peer_discard_partial(struct uart_peer *p)
{
    /* 硬件明确报告丢字节时，只保留统计，不能继续拼接旧半帧。 */
    p->rx.used = 0;
#ifdef MOTION_BENCH
    motion_disarm(&p->motion, MOTION_RX_FAULT);
#endif
}

#ifdef MOTION_BENCH
void peer_feed_queued(struct uart_peer *p, uint8_t byte, uint32_t received_ms,
                      uint32_t now_ms)
{
    /* 防止阻塞发包后，从积压的旧字节重新拼出一条控制命令。 */
    if ((uint32_t)(now_ms - received_ms) >= MOTION_QUEUE_MS) {
        peer_discard_partial(p);
        return;
    }
    peer_feed(p, byte, now_ms);
}
#endif
