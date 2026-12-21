/*
 * UART v1双板诊断。每10ms安排一次ECHO，错过发送时刻后不追发。
 * ./uart_100hz_diag /dev/ttyS3 921600 72 180 8
 * 先跑180秒，再增加8个计算进程跑180秒。省略最后一个参数只跑第一轮。
 */
#define _POSIX_C_SOURCE 200809L
#include "uart_port.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HZ_TEST     100U
#define PERIOD_NS   10000000LL
#define TIMEOUT_NS 200000000LL
#define MAX_WORKERS 8U

static volatile sig_atomic_t stopped;

struct result {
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

static int phase(const char *path, unsigned baud, unsigned bytes, unsigned seconds)
{
    unsigned total = seconds * HZ_TEST;
    struct result s = {0};
    s.rtt = calloc(total, sizeof(*s.rtt));
    if (!s.rtt) {
        perror("calloc");
        return 1;
    }
    struct uart_port port;
    if (uart_port_open(&port, path, baud) < 0) {
        perror(path);
        free(s.rtt);
        return 1;
    }
    printf("UART %u 8N1 | 100 Hz | %u bytes/frame | %u s | %u slots\n",
           baud, bytes, seconds, total);
    struct cpu_sample first = read_cpu();
    int rc = run(&port, &s, bytes, total);
    if (rc < 0 && !stopped)
        perror("UART test");
    struct cpu_sample last = read_cpu();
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
    printf("Skip: pre_expired=%u pre_guard=%u reply_busy=%u timeout_busy=%u\n",
           s.pre_expired, s.pre_guard, s.reply_busy, s.timeout_busy);
    printf("Pre-send: stalls=%u already_expired=%u max_lag=%.3f ms\n",
           s.stalls, s.already_expired, s.max_lag / 1e6);
    if (first.total && last.total > first.total && last.idle >= first.idle) {
        uint64_t delta = last.total - first.total;
        if (last.idle - first.idle <= delta)
            printf("CPU busy: %.1f%%\n", 100.0 * (delta - (last.idle - first.idle)) / delta);
    }
    if (s.skipped != s.pre_expired + s.pre_guard + s.reply_busy + s.timeout_busy ||
        (!rc && !stopped && total != n + s.skipped + s.timeouts)) {
        fputs("Slot accounting error\n", stderr);
        rc = -1;
    }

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

/* 在两轮之间启动，避免负载进程继承已打开的串口。父进程异常退出也会停止。 */
static void worker(pid_t parent, unsigned seconds)
{
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent)
        _exit(1);
    alarm(seconds + 10);
    volatile uint32_t x = 1;
    while (!stopped)
        x = x * 1664525U + 1013904223U;
    _exit(0);
}

int main(int argc, char **argv)
{
    unsigned baud = argc >= 5 ? number(argv[2], 921600) : 0;
    unsigned bytes = argc >= 5 ? number(argv[3], UART_MAX_FRAME) : 0;
    unsigned seconds = argc >= 5 ? number(argv[4], 86400) : 0;
    unsigned workers = argc == 6 ? number(argv[5], MAX_WORKERS) : 0;
    if (!baud || bytes < UART_OVERHEAD + 4 || !seconds ||
        (argc != 5 && (argc != 6 || !workers))) {
        fprintf(stderr, "Usage: %s DEVICE BAUD FRAME_BYTES(12..72) SECONDS(1..86400) [WORKERS(1..8)]\n", argv[0]);
        return 64;
    }
    struct sigaction sa = {.sa_handler = stop_test};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGTERM, &sa, NULL)) {
        perror("sigaction");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    puts("=== A: baseline ===");
    int a = phase(argv[1], baud, bytes, seconds);
    /* 退出码2仅表示错过10ms期限，仍应继续对照。链路出错则先停止排查。 */
    if (!workers || stopped || (a != 0 && a != 2))
        return stopped ? 128 + stopped : a;

    pid_t parent = getpid(), children[MAX_WORKERS];
    unsigned count = 0;
    int b = 1;
    printf("=== B: CPU load (%u workers) ===\n", workers);
    while (count < workers && !stopped) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            break;
        }
        if (!pid)
            worker(parent, seconds);
        children[count++] = pid;
    }
    if (count == workers && !stopped) {
        sleep(1);  /* 让计算进程先运行，启动时间不计入第二轮 */
        if (!stopped)
            b = phase(argv[1], baud, bytes, seconds);
    }

    /* 仅停止自己创建的进程。串口测试出错或按Ctrl+C也走这里。 */
    for (unsigned i = 0; i < count; i++)
        kill(children[i], SIGTERM);
    for (unsigned i = 0; i < count; i++) {
        int status;
        pid_t pid;
        do {
            pid = waitpid(children[i], &status, 0);
        } while (pid < 0 && errno == EINTR);
        if (pid < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) {
            fputs("CPU worker failed; discard phase B\n", stderr);
            b = 1;
        }
    }
    if (stopped)
        return 128 + stopped;
    return b ? b : a;
}
