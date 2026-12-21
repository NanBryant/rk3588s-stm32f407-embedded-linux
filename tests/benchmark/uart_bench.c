/* UART物理回环测速。运行前只连接同一串口的TX和RX，断开外部设备。 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SAMPLES     500
#define WARMUP       10
#define STREAM_SIZE (256 * 1024)
#define WINDOW      2048
#define TIMEOUT_MS  2000

static const struct {
    const char *name;
    speed_t speed;
    unsigned int baud;
} rates[] = {
    {"115200", B115200, 115200},
    {"230400", B230400, 230400},
    {"460800", B460800, 460800},
    {"921600", B921600, 921600},
};

static unsigned char data[STREAM_SIZE];
static volatile sig_atomic_t stopped;

static void stop_test(int sig)
{
    stopped = sig;
}

/* 单调时钟不受系统校时影响。 */
static int64_t now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return -1;
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int configure(int fd, speed_t speed, const struct termios *saved)
{
    struct termios cfg = *saved;

    /* 8N1原始模式，保留0x00、换行、XON/XOFF等二进制数据。 */
    cfmakeraw(&cfg);
    cfg.c_cflag &= ~(CSTOPB | CRTSCTS);
    cfg.c_cflag |= CLOCAL | CREAD;
    cfg.c_iflag &= ~(IXON | IXOFF | IXANY);
    cfg.c_cc[VMIN] = 1;
    cfg.c_cc[VTIME] = 0;

    if (cfsetspeed(&cfg, speed) < 0 || tcsetattr(fd, TCSANOW, &cfg) < 0 ||
        tcflush(fd, TCIOFLUSH) < 0 || tcgetattr(fd, &cfg) < 0)
        return -1;

    /* 设置成功后再回读，避免带着错误的串口参数测速。 */
    if (cfgetispeed(&cfg) != speed || cfgetospeed(&cfg) != speed ||
        (cfg.c_cflag & (CSIZE | PARENB | CSTOPB | CRTSCTS)) != CS8 ||
        (cfg.c_lflag & (ICANON | ECHO)) ||
        (cfg.c_iflag & (IXON | IXOFF | IXANY))) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

/*
 * 短帧每次调用只发一帧。连续传输时限制未回读的数据量，
 * 避免先写完整个大缓冲区，导致接收队列溢出。
 */
static int transfer(int fd, const unsigned char *tx, size_t len, int64_t *ns)
{
    unsigned char rx[WINDOW];
    size_t sent = 0, received = 0;
    struct pollfd p = {.fd = fd};
    int64_t start = now_ns();
    if (start < 0)
        return -1;
    int64_t deadline = start + TIMEOUT_MS * 1000000LL;

    while (received < len) {
        int64_t now = now_ns();
        if (now < 0)
            return -1;
        if (stopped) {
            errno = EINTR;
            return -1;
        }
        if (now >= deadline) {
            errno = ETIMEDOUT;
            goto fail;
        }

        p.events = POLLIN;
        if (sent < len && sent - received < WINDOW)
            p.events |= POLLOUT;

        int ms = (int)((deadline - now + 999999) / 1000000);
        int ready = poll(&p, 1, ms);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            goto fail;
        if (!ready) {
            errno = ETIMEDOUT;
            goto fail;
        }
        if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            errno = EIO;
            goto fail;
        }

        /* 收发同时就绪时先读。只有收到新数据才延长超时时间。 */
        if (p.revents & POLLIN) {
            ssize_t n = read(fd, rx, sizeof(rx));
            if (n < 0 && (errno == EAGAIN || errno == EINTR))
                continue;
            if (n < 0)
                goto fail;
            if (!n) {
                errno = EIO;
                goto fail;
            }

            int64_t arrived = now_ns();
            if (arrived < 0)
                return -1;
            if ((size_t)n > sent - received) {
                errno = EPROTO;
                goto fail;
            }

            for (ssize_t i = 0; i < n; i++) {
                size_t pos = received + (size_t)i;
                if (rx[i] != tx[pos]) {
                    fprintf(stderr, "偏移%zu，期望%02X，收到%02X\n",
                            pos, tx[pos], rx[i]);
                    errno = EBADMSG;
                    goto fail;
                }
            }

            received += (size_t)n;
            deadline = arrived + TIMEOUT_MS * 1000000LL;
            if (received == len) {
                *ns = arrived - start;
                return 0;
            }
        }

        /* write可能只接受部分数据，按实际返回值推进发送位置。 */
        if (p.revents & POLLOUT) {
            size_t count = WINDOW - (sent - received);
            if (count > len - sent)
                count = len - sent;
            ssize_t n = write(fd, tx + sent, count);
            if (n < 0 && (errno == EAGAIN || errno == EINTR))
                continue;
            if (n < 0)
                goto fail;
            if (!n) {
                errno = EIO;
                goto fail;
            }
            sent += (size_t)n;
        }
    }

fail:
    fprintf(stderr, "失败，已写%zu，已校验%zu，目标%zu字节，%s\n",
            sent, received, len, strerror(errno));
    return -1;
}

static int by_time(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* 每次等到本帧收齐后才发下一帧。预热不计入统计。 */
static int latency(int fd, size_t len, unsigned int baud)
{
    int64_t samples[SAMPLES], t, sum = 0;

    for (size_t i = 0; i < WARMUP + SAMPLES; i++) {
        /* 每帧内容不同，可发现上一帧的残留数据。 */
        const unsigned char *tx = data + (i * len) % (sizeof(data) - len);
        if (transfer(fd, tx, len, &t) < 0) {
            fprintf(stderr, "帧长%zu，含预热的第%zu次传输失败\n", len, i + 1);
            return -1;
        }
        if (i < WARMUP)
            continue;
        samples[i - WARMUP] = t;
        sum += t;
    }

    qsort(samples, SAMPLES, sizeof(samples[0]), by_time);
    /* 采用向上取整的百分位排名，数组下标从0开始。 */
    printf("%5zu %9.3f %9.3f %9.3f %9.3f %9.3f %9.3f %9.3f\n",
           len, len * 10000.0 / baud, samples[0] / 1e6, sum / (SAMPLES * 1e6),
           samples[(SAMPLES * 50 + 99) / 100 - 1] / 1e6,
           samples[(SAMPLES * 95 + 99) / 100 - 1] / 1e6,
           samples[(SAMPLES * 99 + 99) / 100 - 1] / 1e6,
           samples[SAMPLES - 1] / 1e6);
    return 0;
}

static int benchmark(int fd, unsigned int baud)
{
    const size_t sizes[] = {8, 64, 256};
    int64_t elapsed;

    /* 固定种子使各次测试使用相同数据，生成时间不计入测速。 */
    srand(1);
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (unsigned char)rand();

    printf("UART %u 8N1 | %d samples/size | %d warmups/size\n", baud, SAMPLES, WARMUP);
    puts("Loopback latency (ms)");
    puts("Bytes      Wire       Min      Mean       P50       P95       P99       Max");
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        if (latency(fd, sizes[i], baud) < 0)
            return -1;

    printf("Streaming %zu bytes ...\n", sizeof(data));
    if (transfer(fd, data, sizeof(data), &elapsed) < 0 || elapsed <= 0)
        return -1;

    /* TX和RX同时工作，回环字节只计一次。8N1每字节占10个比特时间。 */
    double seconds = elapsed / 1e9;
    double rate = sizeof(data) / seconds;
    printf("Verified     %zu bytes in %.3f s\n", sizeof(data), seconds);
    printf("Throughput   %.1f B/s (%.2f KiB/s)\n", rate, rate / 1024.0);
    printf("Nominal      %u B/s\n", baud / 10);
    printf("Utilization  %.2f%%\n", 1000.0 * rate / baud);
    return 0;
}

int main(int argc, char **argv)
{
    const char *name = argc == 3 ? argv[2] : "115200";
    const size_t count = sizeof(rates) / sizeof(rates[0]);
    size_t i = 0;
    int rc = 1;
    struct termios saved;
    struct sigaction sa = {.sa_handler = stop_test};

    while (i < count && strcmp(name, rates[i].name))
        i++;
    if (argc < 2 || argc > 3 || i == count) {
        fprintf(stderr, "用法 %s /dev/ttyS3 [115200|230400|460800|921600]\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGTERM, &sa, NULL) ||
        sigaction(SIGHUP, &sa, NULL)) {
        perror("sigaction");
        return 1;
    }

    int fd = open(argv[1], O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        perror(argv[1]);
        return 1;
    }
    if (tcgetattr(fd, &saved) < 0 || ioctl(fd, TIOCEXCL) < 0) {
        perror("打开串口");
        close(fd);
        return 1;
    }

    if (configure(fd, rates[i].speed, &saved) < 0)
        perror("配置串口");
    else if (!benchmark(fd, rates[i].baud))
        rc = 0;

    /* 正常、出错和手动中断共用清理流程。 */
    if (rc || stopped)
        tcflush(fd, TCIOFLUSH);
    if (tcsetattr(fd, TCSANOW, &saved) < 0) {
        perror("恢复串口");
        rc = 1;
    }
    ioctl(fd, TIOCNXCL);
    close(fd);
    if (stopped) {
        fprintf(stderr, "测试中断\n");
        return 128 + stopped;
    }
    if (!rc)
        puts("PASS  All received bytes matched");
    return rc;
}
