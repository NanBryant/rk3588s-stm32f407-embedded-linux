#define _POSIX_C_SOURCE 200809L
#include "uart_port.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUEST_MS 200

static volatile sig_atomic_t stopped;

static void stop_test(int sig)
{
    stopped = sig;
}

struct test {
    struct uart_frame request;
    int loopback;
    int matched;
    unsigned unexpected;
    unsigned reflected;
};

/* 两种模式严格分开。短接返回原帧，双板通信必须返回对应的响应类型。 */
static void check_frame(const struct uart_frame *f, void *ctx)
{
    struct test *test = ctx;
    const struct uart_frame *req = &test->request;

    int same = f->seq == req->seq && f->type == req->type &&
               f->len == req->len && !memcmp(f->data, req->data, req->len);
    int valid = test->loopback ? same : uart_reply_matches(req, f);

    if (valid && !test->matched) {
        test->matched = 1;
        return;
    }
    if (!test->loopback && same)
        test->reflected++;
    if (++test->unexpected <= 3)
        fprintf(stderr, "Unexpected frame: type=0x%02X seq=%u len=%u\n",
                f->type, f->seq, f->len);
}

static void make_request(struct uart_frame *req, unsigned i)
{
    /* 偶数次PING，奇数次ECHO。序号每次加1，255之后回到0。 */
    req->seq = (uint8_t)i;
    req->type = (i & 1) ? UART_ECHO_REQ : UART_PING;
    req->len = 0;
    if (req->type == UART_PING)
        return;

    /* 长度从64递减到0，检查帧头、换行和软件流控字符能否原样传输。 */
    static const uint8_t special[] = {0x00, 0x0a, 0x0d, 0x11, 0x13, 0xaa, 0x55, 0xff};
    req->len = (uint8_t)(UART_MAX_PAYLOAD - (i / 2) % (UART_MAX_PAYLOAD + 1));
    for (unsigned j = 0; j < req->len; j++)
        req->data[j] = j < sizeof(special) ? special[j] : (uint8_t)(i + j);
}

static unsigned number(const char *s)
{
    char *end;

    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (errno || *s < '0' || *s > '9' || *end || n < 1 || n > 1000000)
        return 0;
    return (unsigned)n;
}

int main(int argc, char **argv)
{
    if (argc != 5 || (strcmp(argv[3], "loopback") && strcmp(argv[3], "peer"))) {
        fprintf(stderr, "Usage: %s DEVICE BAUD loopback|peer COUNT\n", argv[0]);
        return 2;
    }
    unsigned baud = number(argv[2]);
    unsigned count = number(argv[4]);
    if (!baud || !count) {
        fprintf(stderr, "Invalid baud or count (count: 1..1000000)\n");
        return 2;
    }

    struct sigaction sa = {.sa_handler = stop_test};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0) {
        perror("sigaction");
        return 1;
    }

    struct uart_port port;
    if (uart_port_open(&port, argv[1], baud) < 0) {
        perror(argv[1]);
        return 1;
    }

    struct test test = {.loopback = !strcmp(argv[3], "loopback")};
    unsigned sent = 0, matched = 0, timeouts = 0;
    int err = 0;
    printf("UART %s %u 8N1 | %s | count=%u timeout=%dms\n",
           argv[1], baud, argv[3], count, REQUEST_MS);
    fflush(stdout);

    for (unsigned i = 0; i < count && !stopped; i++) {
        make_request(&test.request, i);
        test.matched = 0;

        /* 发送、分段接收和过滤其他帧共用200ms，不因收到杂讯而重新计时。 */
        int64_t end = uart_deadline_ms(REQUEST_MS);
        if (end < 0 || uart_send_frame(&port, &test.request, end) < 0) {
            err = errno;
            break;
        }
        sent++;
        while (!test.matched && !stopped) {
            if (uart_receive(&port, end, check_frame, &test) < 0) {
                err = errno;
                break;
            }
        }
        if (err || stopped)
            break;
        matched++;
    }

    /* 第一笔超时就停。忘记短接时无需等待1000次超时。 */
    if (err && !stopped) {
        timeouts = err == ETIMEDOUT;
        fprintf(stderr, "%s failed: seq=%u type=0x%02X (%s)\n",
                sent == matched ? "TX" : "RX", test.request.seq,
                test.request.type, strerror(err));
        if (test.reflected)
            fprintf(stderr, "Received own request in peer mode. Check TX/RX jumper.\n");
    }

    int closed = uart_port_close(&port);
    if (closed < 0)
        perror("uart_port_close");

    const struct uart_rx *rx = &port.rx;
    printf("TX=%u matched=%u timeout=%u unexpected=%u\n",
           sent, matched, timeouts, test.unexpected);
    printf("CRC=%" PRIu32 " length=%" PRIu32 " version=%" PRIu32
           " expired=%" PRIu32 " pending=%zu\n",
           rx->bad_crc, rx->bad_len, rx->bad_version, rx->expired, rx->used);

    if (stopped) {
        puts("Interrupted");
        return 128 + stopped;
    }
    int ok = !err && closed == 0 && matched == count && !test.unexpected &&
             !rx->bad_crc && !rx->bad_len && !rx->bad_version &&
             !rx->expired && !rx->used;
    printf("%s  %s\n", ok ? "PASS" : "FAIL", argv[3]);
    return ok ? 0 : 1;
}
