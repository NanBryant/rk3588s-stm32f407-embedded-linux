/*
 * 100Hz定时唤醒对照。用法 ./uart_wakeup_test /dev/ttyS3 120
 * 先只等定时器，再使用项目中的UART协议做双板ECHO。参数为每轮秒数。
 * 单线程运行。不改变进程优先级、CPU亲和性或系统电源策略。
 */
#define _POSIX_C_SOURCE 200809L
#include "uart_port.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define HZ_TEST     100U
#define PERIOD_NS   10000000LL
#define TIMEOUT_NS 200000000LL
#define PROBE_LIMIT 200000LL /* 读取计数超过200us，单独标记 */

static volatile sig_atomic_t stopped;

/* 统计窗口内的时间。队列数据缺失时不能用0代替。 */
struct window {
    unsigned count, over_1ms, stalls, valid, valid_stalls, rq_5ms;
    int64_t peak_ns, peak_rq;
    unsigned peak_slot;
};

struct result {
    struct window wake, io;
    unsigned timer_ticks, late_entry, slow_probe, crossed_after_wake;
    int64_t max_probe;
    int rq_moved;
    unsigned sent, matched, timeouts, unexpected;
    unsigned late, skipped, slow;
    unsigned stalls, already_expired;
    unsigned pre_expired, pre_guard, reply_busy, timeout_busy;
    int64_t max_lag;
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

/*
 * /proc/self/schedstat第二列是累计等待CPU调度的时间，单位ns。
 * 两次取样的差值只能说明这段时间内排队多久，不能反推中断发生的时刻。
 * 若读取本身太慢，丢弃对应的排队样本，原始时间统计仍保留。
 */
static int64_t sample_queue(int fd, struct result *s)
{
    char buf[128];
    uint64_t cpu, queued, slices;
    if (fd < 0)
        return -1;
    int64_t begin = now_ns();
    ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0 || begin < 0)
        return -1;
    buf[n] = 0;
    if (sscanf(buf, "%" SCNu64 " %" SCNu64 " %" SCNu64, &cpu, &queued, &slices) != 3 ||
        queued > INT64_MAX || !slices)
        return -1;
    int64_t elapsed = now_ns() - begin;
    if (elapsed > s->max_probe)
        s->max_probe = elapsed;
    if (elapsed < 0 || elapsed > PROBE_LIMIT) {
        s->slow_probe++;
        return -1;
    }
    return (int64_t)queued;
}

static void record(struct result *s, struct window *w, unsigned slot,
                   int64_t duration, int64_t q0, int64_t q1)
{
    int64_t rq = q0 >= 0 && q1 >= q0 ? q1 - q0 : -1;
    if (rq > 0)
        s->rq_moved = 1;
    if (!w->count || duration > w->peak_ns) {
        w->peak_ns = duration;
        w->peak_slot = slot;
        w->peak_rq = rq;
    }
    w->count++;
    w->valid += rq >= 0;
    w->over_1ms += duration >= 1000000;
    if (duration >= PERIOD_NS) {
        w->stalls++;
        w->valid_stalls += rq >= 0;
        w->rq_5ms += rq >= 5000000;
    }
}

/* Wake统计绝对期限到程序恢复执行的差值，IO统计收发函数的耗时。 */
static int run(struct uart_port *port, struct result *s, unsigned bytes,
               unsigned total, int statfd)
{
    struct request q = {.stats = s};
    unsigned slot = 0, consecutive = 0;
    int64_t base = now_ns();
    if (base < 0)
        return -1;
    base += PERIOD_NS;

    while (slot < total && !stopped) {
        int64_t due = base + slot * PERIOD_NS;
        if (port)
            prepare(&q, slot, bytes);
        int64_t q0 = sample_queue(statfd, s);
        int64_t before_wait = now_ns();
        if (before_wait < 0)
            return -1;
        if (wait_until(due) < 0)
            return -1;
        if (stopped)
            break;

        int64_t woke = now_ns();
        if (woke < 0)
            return -1;
        int64_t q1 = sample_queue(statfd, s);
        /* 等待前已经过了计划时刻的样本单独计数，以免当成定时唤醒延迟。 */
        if (before_wait >= due)
            s->late_entry++;
        else
            record(s, &s->wake, slot, woke - due, q0, q1);
        /* 两组使用同一发送判定时刻，测量额外开销也计入10ms预算。 */
        int64_t start = now_ns();
        if (start < 0)
            return -1;
        int64_t finish = start;
        int expired = start >= due + PERIOD_NS;
        int timed_out = 0;
        if (start - due > s->max_lag)
            s->max_lag = start - due;
        if (expired) {
            if (woke < due + PERIOD_NS)
                s->crossed_after_wake++;
            /* 进入定时等待前就已过期，说明延迟发生得更早。 */
            if (before_wait >= due + PERIOD_NS)
                s->already_expired++;
        } else if (!port) {
            s->timer_ticks++;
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
                int64_t q2 = sample_queue(statfd, s);
                record(s, &s->io, slot, rtt, q1, q2);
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

        slot = advance(s, slot, total, finish - due, expired, timed_out);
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

/* 只在每轮开始和结束时读一次，确认两轮的整机CPU占用确实不同。 */
struct cpu_sample {
    uint64_t total, idle;
};

static struct cpu_sample read_cpu(void)
{
    struct cpu_sample cpu = {0};
    FILE *f = fopen("/proc/stat", "r");
    if (!f)
        return cpu;
    uint64_t v[8];
    if (fscanf(f, "cpu %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64
                  " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64,
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8) {
        for (unsigned i = 0; i < 8; i++)
            cpu.total += v[i];
        cpu.idle = v[3] + v[4]; /* idle与iowait不计入忙碌时间 */
    }
    fclose(f);
    return cpu;
}

/*
 * RunQ是窗口里排队等CPU的时间。5ms只用来统计显著排队，
 * 没有排队计数也可能是内核没有启用相关统计。
 */
static void print_window(const char *name, const struct window *w, int moved)
{
    if (!w->count)
        return;
    printf("%s: n=%u >=1ms=%u >=10ms=%u max=%.3f ms slot=%u\n",
           name, w->count, w->over_1ms, w->stalls, w->peak_ns / 1e6, w->peak_slot);
    if (!moved || !w->valid)
        return;
    printf("  RunQ: valid=%u/%u, stalls_valid=%u, stalls_rq_ge_5ms=%u, at_max=",
           w->valid, w->count, w->valid_stalls, w->rq_5ms);
    if (w->peak_rq >= 0)
        printf("%.3f ms\n", w->peak_rq / 1e6);
    else
        puts("n/a");
}

static int phase(const char *path, unsigned seconds)
{
    unsigned total = seconds * HZ_TEST;
    struct result s = {0};
    struct uart_port port = {0};
    if (path) {
        s.rtt = calloc(total, sizeof(*s.rtt));
        if (!s.rtt) {
            perror("calloc");
            return 1;
        }
        if (uart_port_open(&port, path, 921600) < 0) {
            perror(path);
            free(s.rtt);
            return 1;
        }
    }

    printf("=== %s | 100 Hz | %u s | %u slots ===\n",
           path ? "UART 921600 8N1 72 bytes" : "TIMER ONLY", seconds, total);
    /* 内核没有这个接口时照样测时延，避免把缺数据当作零延迟。 */
    int statfd = open("/proc/self/schedstat", O_RDONLY | O_CLOEXEC);
    struct cpu_sample first = read_cpu();
    int rc = run(path ? &port : NULL, &s, 72, total, statfd);
    if (rc < 0 && !stopped)
        perror("test");
    struct cpu_sample last = read_cpu();
    if (statfd >= 0)
        close(statfd);
    if (path && uart_port_close(&port) < 0) {
        perror("uart_port_close");
        rc = -1;
    }
    if (first.total && last.total > first.total && last.idle >= first.idle) {
        uint64_t delta = last.total - first.total;
        if (last.idle - first.idle <= delta)
            printf("CPU busy: %.1f%%\n", 100.0 * (delta - (last.idle - first.idle)) / delta);
    }

    printf("schedstat=%s probe_slow=%u probe_max=%.3f ms\n",
           s.rq_moved ? "active" : "unavailable_or_unchanged", s.slow_probe, s.max_probe / 1e6);
    print_window("Wake", &s.wake, s.rq_moved);
    printf("Before wait: past_due=%u already_expired=%u\n", s.late_entry, s.already_expired);
    printf("Start: stalls=%u crossed_after_wake=%u max_lag=%.3f ms\n",
           s.stalls, s.crossed_after_wake, s.max_lag / 1e6);
    print_window("IO", &s.io, s.rq_moved);
    unsigned n = path ? s.matched : s.timer_ticks;
    printf("Slots: planned=%u on_time=%u late=%u skipped=%u timeout=%u\n",
           total, n - s.late, s.late, s.skipped, s.timeouts);
    printf("Skip: pre_expired=%u pre_guard=%u reply_busy=%u timeout_busy=%u\n",
           s.pre_expired, s.pre_guard, s.reply_busy, s.timeout_busy);
    if (s.skipped != s.pre_expired + s.pre_guard + s.reply_busy + s.timeout_busy ||
        (!rc && !stopped && total != n + s.skipped + s.timeouts)) {
        fputs("Slot accounting error\n", stderr);
        rc = -1;
    }
    if (path) {
        const struct uart_rx *rx = &port.rx;
        printf("TX=%u matched=%u unexpected=%u CRC=%" PRIu32 " length=%" PRIu32
               " version=%" PRIu32 " expired=%" PRIu32 " pending=%zu\n",
               s.sent, n, s.unexpected, rx->bad_crc, rx->bad_len, rx->bad_version,
               rx->expired, rx->used);
        if (n) {
            qsort(s.rtt, n, sizeof(*s.rtt), cmp_ns);
            printf("RTT ms: P50=%.3f P99=%.3f max=%.3f >10ms=%u\n",
                   s.rtt[(50*n-1)/100] / 1e6, s.rtt[(99*n-1)/100] / 1e6,
                   s.rtt[n-1] / 1e6, s.slow);
            printf("Worst matched slot %u: start_lag=%.3f ms RTT=%.3f ms total=%.3f ms\n",
                   s.worst_slot, s.worst_start_lag / 1e6,
                   (s.worst_finish - s.worst_start_lag) / 1e6, s.worst_finish / 1e6);
        }
        free(s.rtt);
        if (!n || s.sent != n || s.timeouts || s.unexpected || rx->bad_crc ||
            rx->bad_len || rx->bad_version || rx->expired || rx->used)
            rc = -1;
    }
    if (stopped) {
        puts("Interrupted");
        return 128 + stopped;
    }
    if (path)
        printf("Link=%s ", rc ? "FAIL" : "PASS");
    int missed = n != total || s.late;
    printf("10ms=%s\n", rc ? "INCOMPLETE" : missed ? "MISS" : "PASS");
    return rc ? 1 : missed ? 2 : 0;
}

int main(int argc, char **argv)
{
    unsigned seconds = argc == 3 ? number(argv[2], 3600) : 0;
    if (!seconds) {
        fprintf(stderr, "Usage: %s DEVICE SECONDS_PER_PHASE(1..3600)\n", argv[0]);
        return 64;
    }
    struct sigaction sa = {.sa_handler = stop_test};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGTERM, &sa, NULL)) {
        perror("sigaction");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    int a = phase(NULL, seconds);
    /* 第一轮若仅超出周期预算，继续完成UART对照。 */
    if (stopped || (a != 0 && a != 2))
        return stopped ? 128 + stopped : a;
    int b = phase(argv[1], seconds);
    return b ? b : a;
}
