/* 用已有UART v1固件做100Hz双板长测。一个周期只发一个ECHO，不补发。 */
#define _POSIX_C_SOURCE 200809L
#include "uart_port.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define HZ_TEST     100U
#define PERIOD_NS   10000000LL
#define TIMEOUT_NS 200000000LL

static volatile sig_atomic_t stopped;

struct result {
    unsigned sent, matched, timeouts, unexpected;
    unsigned late, skipped, slow;
    unsigned worst_slot;
    int64_t worst_finish, worst_start_lag;
    int64_t *rtt;
};

struct request {
    struct uart_frame frame;
    int64_t received;
    struct result *stats;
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

/* 使用绝对时间，避免把每次收发耗时累加到下一次的发送时间。 */
static int wait_until(int64_t when)
{
    struct timespec t = {.tv_sec = (time_t)(when / 1000000000LL),
                         .tv_nsec = (long)(when % 1000000000LL)};
    int rc;
    do {
        rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    } while (rc == EINTR && !stopped);
    if (rc) {
        errno = rc;
        return -1;
    }
    return 0;
}

/* 过滤迟到、重复或内容不一致的应答。只有第一次完整匹配才结束计时。 */
static void receive_frame(const struct uart_frame *reply, void *ctx)
{
    struct request *q = ctx;
    if (!q->received && uart_reply_matches(&q->frame, reply))
        q->received = now_ns();
    else
        q->stats->unexpected++;
}

static void prepare(struct request *q, unsigned slot, unsigned bytes)
{
    q->received = 0;
    q->frame.type = UART_ECHO_REQ;
    q->frame.seq = (uint8_t)slot;
    q->frame.len = (uint8_t)(bytes - UART_OVERHEAD);

    /* 前四个载荷字节保留周期编号，8位序号回绕后仍能识别旧应答。 */
    for (unsigned j = 0; j < q->frame.len; j++)
        q->frame.data[j] = j < 4 ? (uint8_t)(slot >> (8 * j))
                                 : (uint8_t)(slot + j * 37U);
}

/* 正常返回0。等待应答达到200ms时返回1，系统错误和发送失败返回-1。 */
static int exchange(struct uart_port *port, struct request *q, int64_t start)
{
    int64_t end = start + TIMEOUT_NS;
    if (uart_send_frame(port, &q->frame, end) < 0)
        return -1;
    q->stats->sent++;
    while (!q->received) {
        if (uart_receive(port, end, receive_frame, q) < 0)
            return errno == ETIMEDOUT ? 1 : -1;
    }
    if (q->received < 0)
        return -1;
    return q->received >= end ? 1 : 0;
}

/* 计划时刻、实际发送时刻和匹配时刻分开记录，区分启动延迟与通信耗时。 */
static int run(struct uart_port *port, struct result *s, unsigned bytes,
               unsigned total)
{
    struct request q = {.stats = s};
    unsigned slot = 0, consecutive = 0, next_log = 60 * HZ_TEST;
    int64_t base = now_ns();
    if (base < 0)
        return -1;
    base += PERIOD_NS;

    while (slot < total && !stopped) {
        int64_t due = base + slot * PERIOD_NS;
        prepare(&q, slot, bytes);
        if (wait_until(due) < 0)
            return -1;
        if (stopped)
            break;

        int64_t start = now_ns();
        if (start < 0)
            return -1;
        int64_t finish = start;
        if (start >= due + PERIOD_NS) {
            /* 进程恢复时整个周期已过，不能用一串突发报文追赶。 */
            s->skipped++;
        } else {
            int rc = exchange(port, &q, start);
            if (rc < 0)
                return -1;
            if (rc == 1) {
                s->timeouts++;
                if (++consecutive >= 3) {
                    errno = ETIMEDOUT;
                    return -1;
                }
                finish = now_ns();
                if (finish < 0)
                    return -1;
            } else {
                consecutive = 0;
                finish = q.received;
                int64_t rtt = finish - start;
                s->rtt[s->matched++] = rtt;
                if (rtt > PERIOD_NS)
                    s->slow++;
                if (finish > due + PERIOD_NS)
                    s->late++;
                if (finish - due > s->worst_finish) {
                    s->worst_finish = finish - due;
                    s->worst_start_lag = start - due;
                    s->worst_slot = slot;
                }
            }
        }

        /* 上一条未处理完时经过的发送时刻计为跳过，不再补发。 */
        slot++;
        while (slot < total && base + slot * PERIOD_NS < finish) {
            s->skipped++;
            slot++;
        }
        if (slot >= next_log && slot < total) {
            printf("Progress %us: matched=%u late=%u skipped=%u timeout=%u\n",
                   slot / HZ_TEST, s->matched, s->late, s->skipped, s->timeouts);
            next_log += 60 * HZ_TEST;
        }
    }
    return 0;
}

static int cmp_ns(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static unsigned number(const char *str, unsigned max)
{
    char *end;
    errno = 0;
    unsigned long n = strtoul(str, &end, 10);
    if (errno || *str < '0' || *str > '9' || *end || n > max)
        return 0;
    return (unsigned)n;
}

int main(int argc, char **argv)
{
    unsigned baud = argc == 5 ? number(argv[2], 921600) : 0;
    unsigned bytes = argc == 5 ? number(argv[3], UART_MAX_FRAME) : 0;
    unsigned seconds = argc == 5 ? number(argv[4], 86400) : 0;
    if (!baud || bytes < UART_OVERHEAD + 4 || !seconds) {
        fprintf(stderr, "Usage: %s DEVICE BAUD FRAME_BYTES(12..72) SECONDS(1..86400)\n", argv[0]);
        return 64;
    }
    struct sigaction sa = {.sa_handler = stop_test};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGTERM, &sa, NULL)) {
        perror("sigaction");
        return 1;
    }
    unsigned total = seconds * HZ_TEST;
    struct result s = {0};
    s.rtt = calloc(total, sizeof(*s.rtt));
    if (!s.rtt) {
        perror("calloc");
        return 1;
    }
    struct uart_port port;
    if (uart_port_open(&port, argv[1], baud) < 0) {
        perror(argv[1]);
        free(s.rtt);
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("UART %u 8N1 | 100 Hz | %u bytes/frame | %u s | %u slots\n",
           baud, bytes, seconds, total);
    int rc = run(&port, &s, bytes, total);
    if (rc < 0 && !stopped)
        perror("UART test");
    if (uart_port_close(&port) < 0) {
        perror("uart_port_close");
        rc = -1;
    }

    unsigned n = s.matched;
    const struct uart_rx *rx = &port.rx;
    printf("TX=%u matched=%u timeout=%u unexpected=%u\n",
           s.sent, n, s.timeouts, s.unexpected);
    printf("CRC=%" PRIu32 " length=%" PRIu32 " version=%" PRIu32
           " expired=%" PRIu32 " pending=%zu\n",
           rx->bad_crc, rx->bad_len, rx->bad_version, rx->expired, rx->used);
    printf("Slots: planned=%u on_time=%u late=%u skipped=%u timeout=%u\n",
           total, n - s.late, s.late, s.skipped, s.timeouts);

    if (n) {
        int64_t sum = 0;
        for (unsigned i = 0; i < n; i++)
            sum += s.rtt[i];
        qsort(s.rtt, n, sizeof(*s.rtt), cmp_ns);
        printf("RTT ms: mean=%.3f P50=%.3f P99=%.3f max=%.3f >10ms=%u\n",
               sum / 1e6 / n, s.rtt[(50*n-1)/100] / 1e6,
               s.rtt[(99*n-1)/100] / 1e6, s.rtt[n-1] / 1e6, s.slow);
        printf("Worst matched slot %u: start_lag=%.3f ms RTT=%.3f ms total=%.3f ms\n",
               s.worst_slot, s.worst_start_lag / 1e6,
               (s.worst_finish - s.worst_start_lag) / 1e6, s.worst_finish / 1e6);
    }
    free(s.rtt);
    if (stopped) {
        puts("Interrupted");
        return 128 + stopped;
    }
    int link = !rc && n && s.sent == n && !s.timeouts && !s.unexpected &&
               !rx->bad_crc && !rx->bad_len && !rx->bad_version &&
               !rx->expired && !rx->used;
    int timing = !rc && n == total && !s.late;
    printf("Link=%s 10ms=%s\n", link ? "PASS" : "FAIL",
           rc ? "INCOMPLETE" : timing ? "PASS" : "MISS");
    return !link ? 1 : timing ? 0 : 2;
}
