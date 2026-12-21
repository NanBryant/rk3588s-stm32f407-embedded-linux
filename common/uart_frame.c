#include "uart_frame.h"
#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

#define SYNC_A 0xaa
#define SYNC_B 0x55
#define HEADER_SIZE 6

/* CRC-16/IBM-3740，常用别名CRC-16/CCITT-FALSE。 */
uint16_t uart_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xffff;

    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (unsigned bit = 0; bit < 8; bit++) {
            if (crc & 0x8000)
                crc = (uint16_t)((crc << 1) ^ 0x1021);
            else
                crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

size_t uart_encode(const struct uart_frame *f, uint8_t *out, size_t capacity)
{
    if (!f || !out || f->len > UART_MAX_PAYLOAD)
        return 0;

    size_t total = UART_OVERHEAD + f->len;
    if (capacity < total)
        return 0;

    out[0] = SYNC_A;
    out[1] = SYNC_B;
    out[2] = UART_VERSION;
    out[3] = f->type;
    out[4] = f->seq;
    out[5] = f->len;
    memcpy(out + HEADER_SIZE, f->data, f->len);

    /* 从版本字段算到载荷末尾。发送CRC时低字节在前。 */
    uint16_t crc = uart_crc16(out + 2, 4 + f->len);
    out[total - 2] = (uint8_t)crc;
    out[total - 1] = (uint8_t)(crc >> 8);
    return total;
}

static void consume(struct uart_rx *rx, size_t n)
{
    rx->used -= n;
    if (rx->used)
        memmove(rx->buf, rx->buf + n, rx->used);
}

/*
 * 错误后只跳过一个字节再找帧头，避免漏掉紧跟在损坏帧后的好帧。
 * 长度合法但当前数据不足时等待后续字节，载荷中也允许出现AA 55。
 */
static void parse(struct uart_rx *rx, uart_frame_fn deliver, void *ctx)
{
    const uint8_t *b = rx->buf;

    while (rx->used) {
        if (b[0] != SYNC_A || (rx->used >= 2 && b[1] != SYNC_B)) {
            consume(rx, 1);
            continue;
        }
        if (rx->used < 3)
            return;
        if (b[2] != UART_VERSION) {
            rx->bad_version++;
            consume(rx, 1);
            continue;
        }
        if (rx->used < HEADER_SIZE)
            return;
        if (b[5] > UART_MAX_PAYLOAD) {
            rx->bad_len++;
            consume(rx, 1);
            continue;
        }

        size_t total = UART_OVERHEAD + b[5];
        if (rx->used < total)
            return;

        uint16_t crc = (uint16_t)(b[total - 2] | ((uint16_t)b[total - 1] << 8));
        if (uart_crc16(b + 2, 4 + b[5]) != crc) {
            rx->bad_crc++;
            consume(rx, 1);
            continue;
        }

        struct uart_frame f = {.type = b[3], .seq = b[4], .len = b[5]};
        memcpy(f.data, b + HEADER_SIZE, f.len);
        consume(rx, total);
        deliver(&f, ctx);
    }
}

void uart_rx_feed(struct uart_rx *rx, const uint8_t *data, size_t len,
                  uart_frame_fn deliver, void *ctx)
{
    if (!rx || !data || !deliver)
        return;

    for (size_t i = 0; i < len; i++) {
        /* 满72字节时parse一定处理完整帧或丢弃无效前缀。 */
        rx->buf[rx->used++] = data[i];
        parse(rx, deliver, ctx);
    }
}

void uart_rx_expire(struct uart_rx *rx, uart_frame_fn deliver, void *ctx)
{
    if (!rx || !deliver || !rx->used)
        return;

    /* 损坏的长度可能把下一帧包在半帧里。丢掉旧帧头并搜索剩余内容。 */
    rx->expired++;
    while (rx->used) {
        consume(rx, 1);
        parse(rx, deliver, ctx);
    }
}

int uart_reply_matches(const struct uart_frame *req, const struct uart_frame *resp)
{
    if (!req || !resp || req->seq != resp->seq ||
        req->len > UART_MAX_PAYLOAD || req->len != resp->len)
        return 0;

    if (req->type == UART_PING)
        return req->len == 0 && resp->type == UART_PONG;
    if (req->type == UART_ECHO_REQ)
        return resp->type == UART_ECHO_REPLY &&
               memcmp(req->data, resp->data, req->len) == 0;
    return 0;
}
