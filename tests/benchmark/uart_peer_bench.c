/*
 * UART v1双板测试。只连接已烧录uart_peer应答固件的STM32。
 * 正常测时使用已有串口接口。最后三项向测试固件发送特制报文验证恢复。
 */
#define _POSIX_C_SOURCE 200809L
#include "uart_port.h"

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WARMUP 10U
#define NS_MS 1000000LL
#define LIMIT_NS (200 * NS_MS)
#define MAX_SAMPLES 100000U

static volatile sig_atomic_t stopped;

struct run {
    struct uart_port port;
    unsigned serial;       /* 保留完整序号，线上只传最低8位 */
    unsigned sent, matched, timeout, unexpected;
};

struct pending {
    struct run *run;
    const struct uart_frame *req;
    int64_t done;
};

static void stop_test(int sig)
{
    stopped = sig;
}

static int64_t now_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0)
        return -1;
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* 错序、重复包和原帧回送均不能结束计时。 */
static void on_frame(const struct uart_frame *f, void *ctx)
{
    struct pending *p = ctx;
    if (!p->done && uart_reply_matches(p->req, f)) {
        p->done = now_ns();
        return;
    }
    if (++p->run->unexpected <= 3)
        fprintf(stderr, "Unexpected type=0x%02x seq=%u len=%u\n",
                f->type, f->seq, f->len);
}

/* 正常接口会自动生成正确CRC，只有异常测试需要直接写入指定字节。 */
static int write_probe(int fd, const uint8_t *buf, size_t len, int64_t end)
{
    struct pollfd item = {.fd = fd, .events = POLLOUT};
    while (len && !stopped) {
        int64_t now = now_ns();
        if (now < 0)
            return -1;
        if (now >= end) {
            errno = ETIMEDOUT;
            return -1;
        }
        int rc = poll(&item, 1, (int)((end - now + NS_MS - 1) / NS_MS));
        if (!rc || (rc < 0 && errno == EINTR))
            continue;
        if (rc < 0)
            return -1;
        if (item.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            errno = EIO;
            return -1;
        }
        ssize_t n = write(fd, buf, len);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0) {
            if (!n)
                errno = EIO;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    if (stopped) {
        errno = EINTR;
        return -1;
    }
    return 0;
}

/* 从提交请求前测到首条应答通过校验和匹配。所有片段共用一个截止时间。 */
static int64_t exchange(struct run *r, const struct uart_frame *req,
                        const uint8_t *probe, size_t bytes)
{
    struct pending wait = {.run = r, .req = req};
    int64_t start = now_ns();
    if (start < 0)
        return -1;
    int64_t end = start + LIMIT_NS;
    int rc = probe ? write_probe(r->port.fd, probe, bytes, end)
                   : uart_send_frame(&r->port, req, end);
    if (rc < 0)
        return -1;
    while (!wait.done && !stopped) {
        if (uart_receive(&r->port, end, on_frame, &wait) < 0)
            return -1;
    }
    if (stopped) {
        errno = EINTR;
        return -1;
    }
    if (wait.done < 0)
        return -1;
    if (wait.done >= end) {
        errno = ETIMEDOUT;
        return -1;
    }
    return wait.done - start;
}

static int compare_ns(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* 用最近秩法取分位值。只计算收到匹配应答的正式样本，超时单独列出。 */
static void report(unsigned baud, unsigned size, int64_t *ns, unsigned n,
                   unsigned timeouts)
{
    double wire = 20000.0 * size / baud;   /* 8N1，每字节10位，往返两帧 */
    printf("%5u %6u %5u %8.3f", size, n, timeouts, wire);
    if (n == 0) {
        puts("   no valid sample");
        return;
    }
    int64_t sum = 0;
    unsigned over = 0;
    for (unsigned i = 0; i < n; i++) {
        sum += ns[i];
        if (ns[i] > 10 * NS_MS)
            over++;
    }
    qsort(ns, n, sizeof(*ns), compare_ns);
    printf(" %8.3f %8.3f %8.3f %8.3f %8.3f %8.3f %6u\n",
           ns[0] / 1e6, sum / 1e6 / n, ns[(50*n-1)/100] / 1e6,
           ns[(95*n-1)/100] / 1e6, ns[(99*n-1)/100] / 1e6,
           ns[n-1] / 1e6, over);
}

static int measure(struct run *r, unsigned baud, unsigned size,
                   unsigned samples, int64_t *ns)
{
    struct uart_frame f = {0};
    unsigned n = 0, timeouts = 0, consecutive = 0;
    f.len = (uint8_t)(size - UART_OVERHEAD);
    f.type = f.len ? UART_ECHO_REQ : UART_PING;

    for (unsigned i = 0; i < samples + WARMUP && !stopped; i++) {
        unsigned id = r->serial++;
        f.seq = (uint8_t)id;
        /* 载荷包含完整计数，序号回绕后仍能区分不同轮次的ECHO。 */
        for (unsigned j = 0; j < f.len; j++)
            f.data[j] = j < 4 ? (uint8_t)(id >> (8*j)) : (uint8_t)(id + 37*j);

        int64_t dt = exchange(r, &f, NULL, 0);
        if (dt < 0 && errno != ETIMEDOUT)
            return -1;
        r->sent++;
        if (dt < 0) {
            r->timeout++;
            if (i >= WARMUP)
                timeouts++;
            if (r->timeout <= 3)
                fprintf(stderr, "Timeout: bytes=%u seq=%u phase=%s\n",
                        size, f.seq, i < WARMUP ? "warmup" : "sample");
            if (++consecutive >= 3) {
                report(baud, size, ns, n, timeouts);
                errno = ETIMEDOUT;
                return -1;
            }
            continue;
        }
        consecutive = 0;
        r->matched++;
        if (i >= WARMUP)
            ns[n++] = dt;
    }
    report(baud, size, ns, n, timeouts);
    return 0;
}

static int clean(const struct run *r)
{
    const struct uart_rx *rx = &r->port.rx;
    return !r->timeout && !r->unexpected && !rx->bad_crc && !rx->bad_version &&
           !rx->bad_len && !rx->expired && !rx->used;
}

/* 异常请求与正常PING使用不同序号。应答必须只对应后一个请求。 */
enum probe_kind { BAD_CRC, BAD_LEN, PARTIAL };

static int recovery(struct run *r, enum probe_kind kind)
{
    static const char *const names[] = {"bad-crc", "length-65", "partial"};
    uint8_t buf[UART_MAX_FRAME + 1 + UART_OVERHEAD] = {0};
    struct uart_frame bad = {.type = UART_PING, .seq = (uint8_t)r->serial++};
    struct uart_frame good = {.type = UART_PING, .seq = (uint8_t)r->serial++};
    size_t n = uart_encode(&bad, buf, sizeof(buf));
    if (kind == BAD_CRC) {
        buf[n-1] ^= 1U;
    } else if (kind == BAD_LEN) {
        /* 发送65字节全零载荷，并按实际内容重算CRC，单独检查长度限制。 */
        buf[3] = UART_ECHO_REQ;
        buf[5] = UART_MAX_PAYLOAD + 1;
        buf[6] = buf[7] = 0;
        n = UART_OVERHEAD + buf[5];
        uint16_t crc = uart_crc16(buf + 2, n - 4);
        buf[n-2] = (uint8_t)crc;
        buf[n-1] = (uint8_t)(crc >> 8);
    } else {
        /* 声明64字节，只送1字节载荷。后面的PING会暂时落入这个半帧。 */
        buf[3] = UART_ECHO_REQ;
        buf[5] = UART_MAX_PAYLOAD;
        buf[6] = 0x33;
        n = 7;
    }
    size_t k = uart_encode(&good, buf + n, sizeof(buf) - n);
    if (k != UART_OVERHEAD) {
        errno = EINVAL;
        return -1;
    }
    int64_t dt = exchange(r, &good, buf, n + k);
    if (dt < 0) {
        printf("%-12s FAIL  no matching PONG\n", names[kind]);
        return -1;
    }

    /* 额外观察60ms，捕获重复应答。该时间不计入恢复用时。 */
    struct pending guard = {.run = r, .req = &good, .done = 1};
    int64_t end = uart_deadline_ms(60);
    if (end < 0)
        return -1;
    while (!stopped) {
        if (uart_receive(&r->port, end, on_frame, &guard) < 0) {
            if (errno == ETIMEDOUT)
                break;
            return -1;
        }
    }
    int ok = !stopped && clean(r);
    printf("%-12s %s  PONG after %.3f ms\n",
           names[kind], ok ? "PASS" : "FAIL", dt / 1e6);
    if (!ok) {
        errno = EPROTO;
        return -1;
    }
    return 0;
}

static unsigned number(const char *s, unsigned max)
{
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    return !errno && *s >= '0' && *s <= '9' && !*end && n <= max ? (unsigned)n : 0;
}

int main(int argc, char **argv)
{
    const unsigned sizes[] = {8, 32, 64, 72};
    unsigned baud = argc == 4 ? number(argv[2], 921600) : 0;
    unsigned count = argc == 4 ? number(argv[3], MAX_SAMPLES) : 0;
    if (!baud || !count) {
        fprintf(stderr, "Usage: %s DEVICE BAUD SAMPLES_PER_SIZE (1..100000)\n", argv[0]);
        return 2;
    }
    struct sigaction sa = {.sa_handler = stop_test};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0) {
        perror("sigaction");
        return 1;
    }

    struct run r = {0};
    int64_t *ns = calloc(count, sizeof(*ns));
    if (!ns) {
        perror("calloc");
        return 1;
    }
    if (uart_port_open(&r.port, argv[1], baud) < 0) {
        perror(argv[1]);
        free(ns);
        return 1;
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("UART peer %u 8N1 | %u samples + %u warmups/size | RTT ms\n",
           baud, count, WARMUP);
    puts("Bytes     OK    TO     Wire      Min     Mean      P50      P95      P99      Max  >10ms");
    int err = 0;
    for (size_t i = 0; i < sizeof(sizes)/sizeof(sizes[0]) && !stopped; i++) {
        if (measure(&r, baud, sizes[i], count, ns) < 0) {
            err = errno;
            break;
        }
    }
    printf("Normal incl. warmup: attempts=%u matched=%u timeout=%u\n",
           r.sent, r.matched, r.timeout);
    int ok = !err && !stopped && clean(&r) && r.matched == 4U * (count + WARMUP);
    if (ok) {
        puts("Recovery checks (excluded from RTT)");
        if (recovery(&r, BAD_CRC) || recovery(&r, BAD_LEN) || recovery(&r, PARTIAL)) {
            err = errno;
            ok = 0;
        }
    } else {
        puts("Recovery checks skipped");
    }
    if (err && !stopped)
        fprintf(stderr, "Stopped: %s\n", strerror(err));
    const struct uart_rx *rx = &r.port.rx;
    printf("Linux RX: unexpected=%u CRC=%" PRIu32 " length=%" PRIu32
           " version=%" PRIu32 " expired=%" PRIu32 " pending=%zu\n",
           r.unexpected, rx->bad_crc, rx->bad_len, rx->bad_version, rx->expired, rx->used);
    if (uart_port_close(&r.port) < 0) {
        perror("uart_port_close");
        ok = 0;
    }
    free(ns);
    if (stopped) {
        puts("Interrupted");
        return 128 + stopped;
    }
    puts(ok ? "PASS  peer benchmark" : "FAIL  peer benchmark");
    return ok ? 0 : 1;
}
