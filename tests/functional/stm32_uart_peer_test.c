/* 本机测试直接调用固件的应答代码，用内存缓冲代替USART1。 */
#include "uart_peer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t sent_buf[UART_MAX_FRAME];
static size_t sent_len;
static int fail_next;

static void check(int ok, const char *expr, int line)
{
    if (!ok) {
        fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        exit(1);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

int peer_write(const uint8_t *data, size_t n)
{
    CHECK(n <= sizeof(sent_buf));
    if (fail_next) {
        fail_next = 0;
        return -1;
    }
    memcpy(sent_buf, data, n);
    sent_len = n;
    return 0;
}

static void inject(struct uart_peer *p, const uint8_t *s, size_t n, uint32_t tick)
{
    size_t i;

    for (i = 0; i < n; i++)
        peer_feed(p, s[i], tick);
}

static void check_vectors(void)
{
    /* 固定字节能检查类型、序号、CRC范围和校验值的字节顺序。 */
    static const uint8_t ping[] = {0xaa,0x55,1,1,0x2a,0,0x69,0x2c};
    static const uint8_t pong[] = {0xaa,0x55,1,0x81,0x2a,0,0x33,0x17};
    static const uint8_t bad_head[] = {0xaa,0x55,2,0xaa,0x55,1,2,0,65};
    static const uint8_t partial[] = {0xaa,0x55,1,2,0,64,0x32};
    struct uart_peer p = {0};
    uint8_t data[UART_MAX_FRAME];
    struct uart_frame f = {0};
    size_t n;

    inject(&p, ping, 3, 0);
    CHECK(p.sent == 0);
    inject(&p, ping + 3, sizeof(ping) - 3, 2);
    CHECK(p.sent == 1 && sent_len == sizeof(pong));
    CHECK(!memcmp(sent_buf, pong, sent_len));

    inject(&p, bad_head, sizeof(bad_head), 3);
    memcpy(data, ping, sizeof(ping));
    data[6] ^= 1;
    inject(&p, data, sizeof(ping), 4);
    CHECK(p.sent == 1 && p.rx.bad_crc == 1);
    CHECK(p.rx.bad_len == 1 && p.rx.bad_version == 1);

    /* CRC正确但消息方向、指令或长度错误时仍须保持静默。 */
    inject(&p, pong, sizeof(pong), 5);
    f.type = UART_PING;
    f.len = 1;
    n = uart_encode(&f, data, sizeof(data));
    inject(&p, data, n, 6);
    f.type = 0x73;
    n = uart_encode(&f, data, sizeof(data));
    inject(&p, data, n, 7);
    f.type = UART_ECHO_REPLY;
    n = uart_encode(&f, data, sizeof(data));
    inject(&p, data, n, 8);
    CHECK(p.ignored == 4 && p.sent == 1);

    /* 长度字段损坏时，半帧到期可以找回下一帧。跨越32位计数回绕。 */
    inject(&p, partial, sizeof(partial), UINT32_MAX - 22U);
    inject(&p, ping, sizeof(ping), UINT32_MAX - 20U);
    peer_idle(&p, 28);
    CHECK(p.sent == 1);
    peer_idle(&p, 29);
    CHECK(p.sent == 2 && p.rx.expired == 1);

    inject(&p, ping, 4, 35);
    peer_discard_partial(&p);
    inject(&p, ping + 4, 4, 36);
    CHECK(p.sent == 2 && p.rx.used == 0);
    fail_next = 1;
    inject(&p, ping, sizeof(ping), 40);
    inject(&p, ping, sizeof(ping), 41);
    CHECK(p.tx_errors == 1 && p.sent == 3 && p.ping == 4);
}

static void check_echo(void)
{
    struct uart_peer p = {0};
    struct uart_frame f = {0};
    uint8_t buf[UART_MAX_FRAME];
    unsigned len, seq, j;

    for (len = 0; len <= UART_MAX_PAYLOAD; ++len) {
        for (seq = 0; seq < 256; ++seq) {
            f.type = UART_ECHO_REQ;
            f.seq = (uint8_t)seq;
            f.len = (uint8_t)len;
            for (j = 0; j < len; ++j)
                f.data[j] = (uint8_t)(j * 17 + seq);

            size_t n = uart_encode(&f, buf, sizeof(buf));
            inject(&p, buf, n, 1);
            f.type = UART_ECHO_REPLY;
            CHECK(uart_encode(&f, buf, sizeof(buf)) == n);
            CHECK(n == sent_len && !memcmp(buf, sent_buf, n));
        }
    }
    CHECK(p.echo == 16640 && p.sent == p.echo && !p.tx_errors);
}

int main(void)
{
    check_vectors();
    check_echo();
    puts("PASS  STM32 peer: PING, 16640 ECHO, rejection, recovery, TX failure");
    return 0;
}
