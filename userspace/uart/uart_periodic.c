/*
 * 定期向STM32发送ECHO，每10ms最多发起一次请求，跳过的周期不追发。
 * 示例  uart_periodic /dev/ttyS3 921600 72 1800 --rr 1
 * 不带--rr时保留启动时的调度策略。
 * --samples FILE 将单调时钟时间保存在内存中，恢复串口后再写新文件。
 */
#define _GNU_SOURCE
#include "uart_port.h"
#include "uart_sched.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define HZ_TEST     100U
#define PERIOD_NS   10000000LL
#define TIMEOUT_NS 200000000LL

static volatile sig_atomic_t stopped;

struct sample {
    int64_t due, start, submit, finish;
    unsigned slot;
    int timeout;
};

struct result {
    unsigned sent, matched, timeouts, unexpected;
    unsigned late, skipped, slow;
    unsigned stalls, already_expired;
    unsigned pre_expired, pre_guard, reply_busy, timeout_busy;
    int64_t max_lag;
    unsigned worst_slot;
    int64_t worst_finish, worst_start_lag;
    unsigned slowest_slot;
    int64_t max_rtt, submit_ns;
    int64_t *rtt;
    struct sample *samples;
    unsigned recorded;
};

struct request {
    struct uart_frame frame;
    int64_t submitted, received;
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
    /* 这里仅表示整帧已交给Linux。物理串口发送结束的时刻还未知。 */
    q->stats->sent++;
    q->submitted = now_ns();
    if (q->submitted < 0)
        return -1;
    while (!q->received && !stopped) {
        if (uart_receive(port, end, receive_frame, q) < 0)
            return errno == ETIMEDOUT ? 1 : -1;
    }
    if (stopped) {
        errno = EINTR;
        return -1;
    }
    if (q->received < 0)
        return -1;
    return q->received >= end ? 1 : 0;
}

/*
 * 保持原长测的跳过规则。finish刚好落在下个发送时刻时，下个周期仍可用。
 * 若发送前已经迟了10.1ms，原周期已过期，第二个周期刚开始也会跳过。
 * 此时只发生了一次停顿，却少发了两帧。
 */
static unsigned advance(struct result *s, unsigned slot, unsigned total,
                        int64_t elapsed, int expired, int timed_out)
{
    unsigned next = slot + 1;
    while (next < total && (next - slot) * PERIOD_NS < elapsed)
        next++;

    if (expired) {
        unsigned span = next - slot;
        int64_t full = elapsed / PERIOD_NS;
        unsigned lost = full < span ? (unsigned)full : span;
        s->stalls++;
        s->pre_expired += lost;       /* 恢复时已经结束的周期 */
        s->pre_guard += span - lost;  /* 尚未结束，但程序选择等下一次 */
        s->skipped += span;
    } else {
        unsigned missed = next - slot - 1; /* 本次已发送，只数后续错过的周期 */
        if (timed_out)
            s->timeout_busy += missed;
        else
            s->reply_busy += missed;
        s->skipped += missed;
    }
    return next;
}

/* start是进入收发函数前的用户态时间，不能当成TX引脚上的起始位时间。 */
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
        int64_t before_wait = now_ns();
        if (before_wait < 0)
            return -1;
        if (wait_until(due) < 0)
            return -1;
        if (stopped)
            break;

        int64_t start = now_ns();
        if (start < 0)
            return -1;
        int64_t finish = start;
        int expired = start >= due + PERIOD_NS;
        int timed_out = 0;
        if (start - due > s->max_lag)
            s->max_lag = start - due;
        if (expired) {
            /* 进入定时等待前就已过期，说明延迟发生得更早。 */
            if (before_wait >= due + PERIOD_NS)
                s->already_expired++;
        } else {
            int rc = exchange(port, &q, start);
            if (rc < 0)
                return -1;
            if (rc == 1) {
                timed_out = 1;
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
                if (rtt > s->max_rtt) {
                    s->max_rtt = rtt;
                    s->slowest_slot = slot;
                    s->submit_ns = q.submitted - start;
                }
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

        if (s->samples) {
            s->samples[s->recorded++] = (struct sample) {
                .due = due, .start = start, .submit = expired ? 0 : q.submitted,
                .finish = finish, .slot = slot, .timeout = timed_out
            };
        }
        slot = advance(s, slot, total, finish - due, expired, timed_out);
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

/* 跳过的周期可以由相邻 slot 和完成时间复算。未发出的停顿不沿用上一帧的提交时间。 */
static int write_samples(FILE *file, const struct result *s)
{
    int failed = fputs("slot,due_ns,start_ns,submit_ns,finish_ns,status\n", file) == EOF;
    for (unsigned i = 0; !failed && i < s->recorded; i++) {
        const struct sample *p = &s->samples[i];
        failed = fprintf(file, "%u,%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%s\n",
                         p->slot, p->due, p->start, p->submit, p->finish,
                         !p->submit ? "expired" : p->timeout ? "timeout" : "matched") < 0;
    }
    if (fclose(file) || failed) {
        fputs("Cannot save complete samples\n", stderr);
        return -1;
    }
    return 0;
}

/* 读取实际生效的策略，避免申请失败后把普通调度结果误标为实时调度。 */
static int verify_policy(unsigned priority)
{
    struct sched_param param;
    int policy = sched_getscheduler(0);
    if (policy < 0 || sched_getparam(0, &param) < 0)
        return -1;
    policy &= ~SCHED_RESET_ON_FORK;
    const char *name = policy == SCHED_RR ? "SCHED_RR" :
                       policy == SCHED_OTHER ? "SCHED_OTHER" :
                       policy == SCHED_FIFO ? "SCHED_FIFO" : "OTHER_POLICY";
    printf("Scheduler: %s priority=%d (%s)\n", name, param.sched_priority,
           priority ? "requested" : "inherited");
    if (priority && (policy != SCHED_RR || param.sched_priority != (int)priority)) {
        errno = EIO;
        return -1;
    }
    return 0;
}

/* 单独显示严格的10ms期限和准时率目标，不能用平均RTT代替其中任何一项。 */
static int report(struct result *s, const struct uart_rx *rx, unsigned total, int rc)
{
    unsigned n = s->matched;
    unsigned on_time = n - s->late;
    printf("TX=%u matched=%u timeout=%u unexpected=%u\n",
           s->sent, n, s->timeouts, s->unexpected);
    printf("CRC=%" PRIu32 " length=%" PRIu32 " version=%" PRIu32
           " expired=%" PRIu32 " pending=%zu\n",
           rx->bad_crc, rx->bad_len, rx->bad_version, rx->expired, rx->used);
    printf("Slots: planned=%u on_time=%u late=%u skipped=%u timeout=%u\n",
           total, on_time, s->late, s->skipped, s->timeouts);
    printf("Skip: pre_expired=%u pre_guard=%u reply_busy=%u timeout_busy=%u\n",
           s->pre_expired, s->pre_guard, s->reply_busy, s->timeout_busy);
    printf("Pre-send: stalls=%u already_expired=%u max_lag=%.3f ms\n",
           s->stalls, s->already_expired, s->max_lag / 1e6);

    if (n) {
        int64_t sum = 0;
        for (unsigned i = 0; i < n; i++)
            sum += s->rtt[i];
        qsort(s->rtt, n, sizeof(*s->rtt), cmp_ns);
        printf("RTT ms: mean=%.3f P50=%.3f P99=%.3f max=%.3f >10ms=%u\n",
               sum / 1e6 / n, s->rtt[(50*n-1)/100] / 1e6,
               s->rtt[(99*n-1)/100] / 1e6, s->rtt[n-1] / 1e6, s->slow);
        printf("Worst matched slot %u: start_lag=%.3f ms RTT=%.3f ms total=%.3f ms\n",
               s->worst_slot, s->worst_start_lag / 1e6,
               (s->worst_finish - s->worst_start_lag) / 1e6, s->worst_finish / 1e6);
        /* 最慢的收发和最晚完成的周期可能并非同一帧。 */
        printf("Slowest RTT slot %u: submit=%.3f ms after_submit=%.3f ms\n",
               s->slowest_slot, s->submit_ns / 1e6, (s->max_rtt - s->submit_ns) / 1e6);
    }
    if (stopped) {
        puts("Interrupted");
        return 128 + stopped;
    }
    if (!rc && (n + s->skipped + s->timeouts != total ||
                s->skipped != s->pre_expired + s->pre_guard + s->reply_busy + s->timeout_busy)) {
        fputs("Slot accounting error\n", stderr);
        rc = -1;
    }
    int link = !rc && n && s->sent == n && !s->timeouts && !s->unexpected &&
               !rx->bad_crc && !rx->bad_len && !rx->bad_version &&
               !rx->expired && !rx->used;
    if (rc) {
        puts("Link=FAIL 10ms=INCOMPLETE");
        return 1;
    }

    unsigned missed = total - on_time;
    unsigned allowed = total / 10000U;
    printf("On-time=%.5f%% missed=%u allowed=%u target(99.99%%)=%s\n",
           100.0 * on_time / total, missed, allowed, missed <= allowed ? "PASS" : "MISS");
    printf("Link=%s 10ms=%s\n", link ? "PASS" : "FAIL", missed ? "MISS" : "PASS");
    return !link ? 1 : missed ? 2 : 0;
}

int main(int argc, char **argv)
{
    unsigned baud = argc >= 5 ? number(argv[2], 921600) : 0;
    unsigned bytes = argc >= 5 ? number(argv[3], UART_MAX_FRAME) : 0;
    unsigned seconds = argc >= 5 ? number(argv[4], 86400) : 0;
    unsigned priority = 0;
    const char *output = NULL;
    int arg = 5;
    for (; arg + 1 < argc; arg += 2) {
        if (!strcmp(argv[arg], "--rr") && !priority) {
            priority = number(argv[arg+1], 99);
            if (!priority)
                break;
        } else if (!strcmp(argv[arg], "--samples") && !output && *argv[arg+1]) {
            output = argv[arg+1];
        } else {
            break;
        }
    }
    if (!baud || bytes < UART_OVERHEAD + 4 || !seconds || arg != argc) {
        fprintf(stderr, "Usage: %s DEVICE BAUD FRAME_BYTES(12..72) SECONDS(1..86400) [--rr 1..99] [--samples NEW.csv]\n",
                argv[0]);
        return 64;
    }

    struct sigaction sa = {.sa_handler = stop_test};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGTERM, &sa, NULL) ||
        sigaction(SIGHUP, &sa, NULL) || sigaction(SIGPIPE, &sa, NULL)) {
        perror("sigaction");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    unsigned total = seconds * HZ_TEST;
    struct result s = {0};
    s.rtt = calloc(total, sizeof(*s.rtt));
    if (!s.rtt) {
        perror("calloc");
        return 1;
    }

    FILE *file = NULL;
    if (output) {
        s.samples = calloc(total, sizeof(*s.samples));
        if (!s.samples || !(file = fopen(output, "wx"))) {
            perror(output);
            free(s.samples);
            free(s.rtt);
            return 1;
        }
    }
    struct uart_port port;
    if (uart_port_open(&port, argv[1], baud) < 0) {
        perror(argv[1]);
        if (file)
            fclose(file);
        free(s.samples);
        free(s.rtt);
        return 1;
    }

    /* 调度策略只在通信阶段生效。串口恢复、排序和汇总放到退出实时调度后。 */
    int rc = -1;
    struct uart_sched schedule = {0};
    if (uart_sched_enter(&schedule, (int)priority) < 0) {
        perror("Cannot enable SCHED_RR");
    } else if (verify_policy(priority) < 0) {
        perror("Cannot verify scheduler");
    } else {
        printf("UART %u 8N1 | 100 Hz | %u bytes/frame | %u s | %u slots\n",
               baud, bytes, seconds, total);
        rc = run(&port, &s, bytes, total);
        if (rc < 0 && !stopped)
            perror("UART test");
    }

    if (uart_sched_leave(&schedule) < 0) {
        perror("Cannot restore scheduler");
        rc = -1;
    }
    if (uart_port_close(&port) < 0) {
        perror("uart_port_close");
        rc = -1;
    }
    if (file && write_samples(file, &s) < 0)
        rc = -1;
    int status = report(&s, &port.rx, total, rc);
    free(s.samples);
    free(s.rtt);
    return status;
}
