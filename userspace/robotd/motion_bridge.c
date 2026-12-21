/* Transport only. The kernel owns framing, session checks and deadlines. */
#define _GNU_SOURCE
#include "robot_motion.h"
#include "uart_port.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;

static void stop(int sig)
{
    stopping = sig;
}

static int64_t remaining(const struct rm_packet *pkt)
{
    struct timespec t;

    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0)
        return -1;
    return (int64_t)pkt->deadline_ns - ((int64_t)t.tv_sec * 1000000000 + t.tv_nsec);
}

/* TTY writes may be partial. Never start another write past the absolute deadline. */
static int transmit(int fd, const struct rm_packet *pkt)
{
    size_t off = 0;

    if (!pkt->length || pkt->length > sizeof(pkt->data)) {
        errno = EPROTO;
        return -1;
    }
    while (off < pkt->length && !stopping) {
        struct pollfd p = {.fd = fd, .events = POLLOUT};
        int64_t ns = remaining(pkt);
        if (ns <= 0)
            break;
        int rc = poll(&p, 1, (int)((ns + 999999) / 1000000));
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc < 0)
            return -1;
        if (!rc || remaining(pkt) <= 0)
            break;
        if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            errno = EIO;
            return -1;
        }
        ssize_t n = write(fd, pkt->data + off, pkt->length - off);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0) {
            if (!n)
                errno = EIO;
            return -1;
        }
        off += (size_t)n;
    }
    if (off != pkt->length) {
        errno = stopping ? EINTR : ETIMEDOUT;
        return -1;
    }
    return 0;
}

static int forward(int link, int tty)
{
    struct pollfd p[2] = {{.fd = link, .events = POLLIN},
                          {.fd = tty, .events = POLLIN}};
    struct rm_packet pkt = {0};

    while (!stopping) {
        int ready = poll(p, 2, 100);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            return -1;
        if ((p[0].revents | p[1].revents) & (POLLHUP | POLLERR | POLLNVAL)) {
            errno = EIO;
            return -1;
        }

        /* Drain already queued bytes under their previous transaction cookie. */
        if (p[1].revents & POLLIN) {
            ssize_t n = read(tty, pkt.data, sizeof(pkt.data));
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (n <= 0) {
                if (!n)
                    errno = EIO;
                return -1;
            }
            if (pkt.cookie && remaining(&pkt) > 0) {
                pkt.length = (unsigned)n;
                ssize_t written = write(link, &pkt, sizeof(pkt));
                if (written < 0 && errno == ESTALE)
                    pkt.cookie = 0;
                else if (written != sizeof(pkt))
                    return -1;
            }
        }
        if (p[0].revents & POLLIN) {
            ssize_t n = read(link, &pkt, sizeof(pkt));
            if (n < 0 && (errno == EINTR || errno == ESTALE || errno == EAGAIN))
                continue;
            if (n != sizeof(pkt) || transmit(tty, &pkt) < 0)
                return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct uart_port port;
    struct sigaction sa = {.sa_handler = stop};
    int rc = 1;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s BENCH_TTY (921600 8N1)\n", argv[0]);
        return 64;
    }
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) || sigaction(SIGINT, &sa, NULL)) {
        perror("sigaction");
        return 1;
    }
    /* 先申请唯一转发端，避免第二个特权进程设置、清空正在使用的 TTY。 */
    int link = open("/dev/robot_motion_link", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (link < 0) {
        perror("robot_motion_link");
        return 1;
    }
    if (uart_bench_open(&port, argv[1]) < 0) {
        perror(argv[1]);
        close(link);
        return 1;
    }
    if (forward(link, port.fd) < 0 && !stopping)
        perror("motion_bridge");
    else
        rc = 0;
    if (uart_port_close(&port) < 0) {
        perror("restore tty");
        rc = 1;
    }
    close(link);
    return rc;
}
