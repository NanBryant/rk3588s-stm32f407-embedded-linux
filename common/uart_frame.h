#ifndef RK_UART_FRAME_H
#define RK_UART_FRAME_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define UART_VERSION     0x01
#define UART_MAX_PAYLOAD 64
#define UART_OVERHEAD    8
#define UART_MAX_FRAME   (UART_OVERHEAD + UART_MAX_PAYLOAD)

enum uart_type {
    UART_PING       = 0x01,
    UART_ECHO_REQ   = 0x02,
    UART_PONG       = 0x81,
    UART_ECHO_REPLY = 0x82
};

/* 只在程序内部使用。线上字节由uart_encode逐项写入。 */
struct uart_frame {
    uint8_t type;
    uint8_t seq;
    uint8_t len;
    uint8_t data[UART_MAX_PAYLOAD];
};

/* 每个串口各用一个接收器，首次使用时清零。 */
struct uart_rx {
    uint8_t buf[UART_MAX_FRAME];
    size_t used;
    uint32_t bad_crc;
    uint32_t bad_len;
    uint32_t bad_version;
    uint32_t expired;
};

/* frame只在回调期间有效。如需保留，复制内容后再返回。 */
typedef void (*uart_frame_fn)(const struct uart_frame *frame, void *ctx);

uint16_t uart_crc16(const uint8_t *data, size_t len);

/* 成功返回编码长度，参数错误或输出空间不足返回0。 */
size_t uart_encode(const struct uart_frame *frame, uint8_t *out, size_t capacity);

/* 每次传入实际收到的字节数。一次调用可产生零帧、一帧或多帧。 */
void uart_rx_feed(struct uart_rx *rx, const uint8_t *data, size_t len,
                  uart_frame_fn deliver, void *ctx);

/* 仅在上层确认字节流长时间中断时调用。正常分段之间不要调用。 */
void uart_rx_expire(struct uart_rx *rx, uart_frame_fn deliver, void *ctx);

/* 仅匹配当前待应答请求。返回1表示响应有效，0表示不匹配。 */
int uart_reply_matches(const struct uart_frame *req, const struct uart_frame *resp);

#endif
