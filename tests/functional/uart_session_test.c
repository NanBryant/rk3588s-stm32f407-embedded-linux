/*
 * 子进程运行原版uart_periodic。父进程用伪终端代替串口，把收到的
 * 字节交给STM32的应答代码。这里只验证收发和统计，不评价硬件时延。
 */
#define _DEFAULT_SOURCE
#include "uart_peer.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int master;
static unsigned replies, drop_at;

static int64_t now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 模拟线路丢包。固件已发出第二帧，Linux收不到这一帧。 */
int peer_write(const uint8_t *data, size_t size)
{
    if (size != 72)
        return -1;
    if (++replies == drop_at)
        return 0;

    while (size) {
        ssize_t n = write(master, data, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        data += n;
        size -= (size_t)n;
    }
    return 0;
}

static int serve(pid_t child, struct uart_peer *peer)
{
    struct pollfd fd = {.fd = master, .events = POLLIN};
    int64_t start = now_ms();
    uint8_t buf[256];
    int status;

    /* 子进程按计划跑1秒。额外留出时间给慢速虚拟机，防止回归时挂死。 */
    while (start >= 0) {
        pid_t rc = waitpid(child, &status, WNOHANG);
        if (rc == child)
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        int64_t now = now_ms();
        if (now < 0 || now - start > 5000)
            break;
        int ready = poll(&fd, 1, 20);
        if (ready < 0 && errno == EINTR)
            continue;
        if (!ready)
            continue;
        if (ready < 0 || !(fd.revents & POLLIN))
            break;
        ssize_t n = read(master, buf, sizeof(buf));
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0)
            break;
        uint32_t tick = (uint32_t)now_ms();
        for (ssize_t i = 0; i < n; i++)
            peer_feed(peer, buf[i], tick);
    }
    kill(child, SIGKILL);
    while (waitpid(child, &status, 0) < 0 && errno == EINTR)
        continue;
    return -1;
}

/* 丢一帧后必须继续收到有效应答，同时如实报告失败，不能吞掉这次超时。 */
static int verify(FILE *log, const struct uart_peer *peer, int rc)
{
    char line[256];
    unsigned sent, matched, timeout, other, total, on_time, late, skip, slot_to;
    unsigned lost = drop_at ? 1 : 0;
    int tx_ok = 0, slots_ok = 0, link_ok = 0;

    rewind(log);
    while (fgets(line, sizeof(line), log)) {
        if (sscanf(line, "TX=%u matched=%u timeout=%u unexpected=%u",
                   &sent, &matched, &timeout, &other) == 4)
            tx_ok = sent == replies && matched + lost == sent &&
                    timeout == lost && !other;
        if (sscanf(line, "Slots: planned=%u on_time=%u late=%u skipped=%u timeout=%u",
                   &total, &on_time, &late, &skip, &slot_to) == 5)
            slots_ok = total == 100 && on_time + late + lost == replies &&
                       replies + skip == total && slot_to == lost;
        if (!strncmp(line, "Link=", 5)) {
            if (lost)
                link_ok = rc == 1 && !strcmp(line, "Link=FAIL 10ms=MISS\n");
            else
                link_ok = (rc == 0 && !strcmp(line, "Link=PASS 10ms=PASS\n")) ||
                          (rc == 2 && !strcmp(line, "Link=PASS 10ms=MISS\n"));
        }
    }
    return tx_ok && slots_ok && link_ok && replies > drop_at &&
           peer->echo == replies && !peer->tx_errors && !peer->ignored;
}

static int run(const char *program, unsigned drop, int record)
{
    struct uart_peer peer = {0};
    char path[128], line[256];
    const char *csv = drop ? "loss.csv" : "normal.csv";
    FILE *log = record ? fopen(drop ? "loss.txt" : "normal.txt", "wx+") : tmpfile();
    int slave, ok = 0;

    if (!log || openpty(&master, &slave, path, NULL, NULL) < 0) {
        perror("tmpfile/openpty");
        if (log)
            fclose(log);
        return 1;
    }
    replies = 0;
    drop_at = drop;
    if (fcntl(master, F_SETFL, O_NONBLOCK) < 0) {
        perror("fcntl");
        goto done;
    }
    pid_t child = fork();
    if (!child) {
        close(master);
        close(slave);
        if (dup2(fileno(log), STDOUT_FILENO) < 0)
            _exit(126);
        fclose(log);
        if (record)
            execl(program, program, path, "921600", "72", "1", "--samples", csv, (char *)NULL);
        else
            execl(program, program, path, "921600", "72", "1", (char *)NULL);
        perror("exec uart_periodic");
        _exit(127);
    }
    if (child < 0) {
        perror("fork");
        goto done;
    }
    /* 保留从端，避免子进程尚未打开设备时主端先收到挂断事件。 */
    int rc = serve(child, &peer);
    ok = verify(log, &peer, rc);
    if (!ok) {
        fprintf(stderr, "FAIL  periodic PTY: rc=%d replies=%u drop=%u\n",
                rc, replies, drop);
        rewind(log);
        while (fgets(line, sizeof(line), log))
            fputs(line, stderr);
    } else {
        printf("PASS  periodic PTY: %u requests, %s\n", replies,
               drop ? "one timeout, subsequent replies verified" : "all matched");
    }
done:
    close(master);
    close(slave);
    fclose(log);
    return !ok;
}

int main(int argc, char **argv)
{
    int record = argc == 3 && !strcmp(argv[2], "--record");
    if (argc != 2 && !record) {
        fprintf(stderr, "Usage: %s PATH_TO_UART_PERIODIC [--record]\n", argv[0]);
        return 2;
    }
    return run(argv[1], 0, record) || run(argv[1], 2, record);
}
