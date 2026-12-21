#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uart_frame.h"

/* 检查失败时直接打印出错的行号和条件，方便定位。 */
static void check(int ok, const char *expr, int line)
{
    if (!ok) {
        fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        exit(EXIT_FAILURE);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

/* 固定样例单独核算过CRC，避免用同一套代码自证正确。 */
static const uint8_t ping[] = {0xaa, 0x55, 1, 0x01, 0x2a, 0, 0x69, 0x2c};
static const uint8_t pong[] = {0xaa, 0x55, 1, 0x81, 0x2a, 0, 0x33, 0x17};
static const uint8_t echo[] = {
    0xaa, 0x55, 1, 0x02, 1, 4, 0x00, 0x0a, 0xff, 0x55, 0xc6, 0x14
};

struct received {
    unsigned count;
    struct uart_frame frame[3];
};

/* 保存回调收到的帧，检查数量、顺序和内容。 */
static void save(const struct uart_frame *frame, void *ctx)
{
    struct received *r = ctx;
    CHECK(r->count < 3);
    r->frame[r->count++] = *frame;
}

static void test_vectors(void)
{
    uint8_t buf[UART_MAX_FRAME];
    struct uart_frame f = {.type = UART_PING, .seq = 0x2a};
    struct uart_rx rx = {0};
    struct received r = {0};

    CHECK(uart_crc16((const uint8_t *)"123456789", 9) == 0x29b1);
    CHECK(uart_encode(&f, buf, sizeof(buf)) == sizeof(ping));
    CHECK(!memcmp(buf, ping, sizeof(ping)));

    f.type = UART_PONG;
    CHECK(uart_encode(&f, buf, sizeof(buf)) == sizeof(pong));
    CHECK(!memcmp(buf, pong, sizeof(pong)));

    uart_rx_feed(&rx, echo, sizeof(echo), save, &r);
    CHECK(r.count == 1);
    f = r.frame[0];
    CHECK(f.type == UART_ECHO_REQ && f.seq == 1 && f.len == 4);
    CHECK(!memcmp(f.data, echo + 6, 4));
    CHECK(uart_encode(&f, buf, sizeof(buf)) == sizeof(echo));
    CHECK(!memcmp(buf, echo, sizeof(echo)));
}

/* 每种载荷长度都尝试所有拆分位置，包含帧头和CRC被拆开的情况。 */
static void test_splits(void)
{
    struct uart_frame f = {.type = UART_ECHO_REQ, .seq = 255};
    uint8_t buf[UART_MAX_FRAME];
    const uint8_t pattern[] = {0xaa, 0x55, 0x00, 0xff, 0x0a, 0x0d};

    for (unsigned i = 0; i < UART_MAX_PAYLOAD; i++)
        f.data[i] = pattern[i % sizeof(pattern)];

    for (unsigned len = 0; len <= UART_MAX_PAYLOAD; len++) {
        f.len = (uint8_t)len;
        size_t n = uart_encode(&f, buf, sizeof(buf));
        CHECK(n == UART_OVERHEAD + len);
        CHECK(uart_encode(&f, buf, n - 1) == 0);

        for (size_t split = 0; split <= n; split++) {
            struct uart_rx rx = {0};
            struct received r = {0};

            uart_rx_feed(&rx, buf, split, save, &r);
            CHECK(r.count == (unsigned)(split == n));
            uart_rx_feed(&rx, buf + split, n - split, save, &r);
            CHECK(r.count == 1 && rx.used == 0);
            CHECK(r.frame[0].seq == f.seq && r.frame[0].type == f.type);
            CHECK(r.frame[0].len == len && !memcmp(r.frame[0].data, f.data, len));
            CHECK(!rx.bad_len && !rx.bad_version && !rx.bad_crc);
        }
    }
    f.len = UART_MAX_PAYLOAD + 1;
    CHECK(uart_encode(&f, buf, sizeof(buf)) == 0);
}

static void test_stream(void)
{
    /* 模拟噪声、重叠的AA和三帧粘在同一次read里。 */
    uint8_t buf[3 + sizeof(ping) + sizeof(echo) + sizeof(pong)] = {0, 0x55, 0xaa};
    struct uart_rx rx = {0};
    struct received r = {0};
    memcpy(buf + 3, ping, sizeof(ping));
    memcpy(buf + 3 + sizeof(ping), echo, sizeof(echo));
    memcpy(buf + 3 + sizeof(ping) + sizeof(echo), pong, sizeof(pong));
    uart_rx_feed(&rx, buf, sizeof(buf), save, &r);
    CHECK(r.count == 3 && rx.used == 0);
    CHECK(r.frame[0].type == UART_PING && r.frame[1].type == UART_ECHO_REQ);
    CHECK(uart_reply_matches(&r.frame[0], &r.frame[2]));

    /* 同一段数据逐字节送入，结果应当相同。 */
    r.count = 0;
    for (size_t i = 0; i < sizeof(buf); i++)
        uart_rx_feed(&rx, buf + i, 1, save, &r);
    CHECK(r.count == 3 && rx.used == 0);
    CHECK(r.frame[1].type == UART_ECHO_REQ);
    CHECK(uart_reply_matches(&r.frame[0], &r.frame[2]));
}

static void test_recovery(void)
{
    struct uart_rx rx = {0};
    struct received r = {0};
    uint8_t broken[sizeof(echo)];

    memcpy(broken, echo, sizeof(echo));
    broken[6] ^= 1;  /* 翻转一个数据位，保留原CRC。 */
    uart_rx_feed(&rx, broken, sizeof(broken), save, &r);
    CHECK(rx.bad_crc == 1 && !r.count);

    uint8_t bad_header[] = {0xaa, 0x55, 2, 0xaa, 0x55, 1, 2, 7, 65};
    uart_rx_feed(&rx, bad_header, sizeof(bad_header), save, &r);
    CHECK(rx.bad_version == 1 && rx.bad_len == 1 && !r.count);
    uart_rx_feed(&rx, pong, sizeof(pong), save, &r);
    CHECK(r.count == 1 && r.frame[0].type == UART_PONG);

    /* 长度64本身合法，但发送方中途停了。超时后找回后续完整帧。 */
    uint8_t partial[] = {0xaa, 0x55, 1, 2, 7, 64, 0x12};
    uart_rx_feed(&rx, partial, sizeof(partial), save, &r);
    uart_rx_feed(&rx, ping, sizeof(ping), save, &r);
    CHECK(r.count == 1 && rx.used != 0);
    uart_rx_expire(&rx, save, &r);
    CHECK(r.count == 2 && r.frame[1].type == UART_PING && rx.used == 0);
    CHECK(rx.expired == 1);
    uart_rx_expire(&rx, save, &r);
    CHECK(rx.expired == 1);
}

/* 短接TX/RX只会收到原请求。即使CRC通过，也不能算对端应答。 */
static void test_reply(void)
{
    struct uart_frame req = {.type = UART_PING, .seq = 255};
    struct uart_frame resp = req;
    CHECK(!uart_reply_matches(&req, &resp));
    resp.type = UART_PONG;
    CHECK(uart_reply_matches(&req, &resp));

    req.seq = 0;  /* 上一个序号255的迟到响应应被丢弃。 */
    CHECK(!uart_reply_matches(&req, &resp));
    resp.seq = 0;
    CHECK(uart_reply_matches(&req, &resp));
    req.len = resp.len = 1;
    CHECK(!uart_reply_matches(&req, &resp));

    req.type = UART_ECHO_REQ;
    resp.type = UART_ECHO_REPLY;
    req.data[0] = resp.data[0] = 0xaa;
    CHECK(uart_reply_matches(&req, &resp));
    resp.data[0] ^= 1;
    CHECK(!uart_reply_matches(&req, &resp));
    resp.len = 0;
    CHECK(!uart_reply_matches(&req, &resp));
}

int main(void)
{
    test_vectors();
    test_splits();
    test_stream();
    test_recovery();
    test_reply();
    puts("PASS  UART v1: CRC, framing, stream, recovery, reply matching");
    return 0;
}
