/* 主进程使用生产用 termios 接口，子进程运行固件逻辑。仅打开 openpty 返回的设备。 */
#define _DEFAULT_SOURCE
#include "motion_link.h"
#include "uart_peer.h"

#include <errno.h>
#include <poll.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL motion PTY line %d: %s (errno=%d)\n", \
            __LINE__, #cond, errno); exit(1); \
} } while (0)

static int master;
static uint8_t delayed[UART_MAX_FRAME];
static size_t delayed_len;
static int dropped;

static int write_all(const uint8_t *p, size_t len)
{
    while (len) {
        ssize_t n = write(master, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* 延迟第一条 SET 的应答，直到下一次请求时才补发，模拟超时后的旧应答。 */
int peer_write(const uint8_t *data, size_t n)
{
    if (!dropped && n >= UART_OVERHEAD && data[3] == (MOTION_SET | 0x80)) {
        CHECK(n <= sizeof(delayed));
        memcpy(delayed, data, n);
        delayed_len = n;
        dropped = 1;
        return 0;
    }
    if (delayed_len) {
        if (write_all(delayed, delayed_len))
            return -1;
        delayed_len = 0;
    }
    return write_all(data, n);
}

static uint32_t tick(void)
{
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint32_t)t.tv_sec * 1000U + (uint32_t)(t.tv_nsec / 1000000);
}

static void serve(void)
{
    struct uart_peer p = {0};
    struct pollfd fd = {.fd = master, .events = POLLIN};
    uint8_t bytes[UART_MAX_FRAME];
    int idle_stop = 0;

    motion_init(&p.motion, 12345);
    for (;;) {
        int n = poll(&fd, 1, 5);
        if (n < 0 && errno == EINTR)
            continue;
        CHECK(n >= 0);
        peer_idle(&p, tick());
        if (!n) {
            if (p.motion.state.reason == MOTION_LINK_LOST &&
                !p.motion.state.left && !p.motion.state.right)
                idle_stop = 1;
            continue;
        }
        if (fd.revents & POLLHUP)
            break;
        CHECK(fd.revents & POLLIN);
        ssize_t count = read(master, bytes, sizeof(bytes));
        CHECK(count > 0);
        for (ssize_t i = 0; i < count; ++i)
            peer_feed(&p, bytes[i], tick());
        if (delayed_len)
            CHECK(p.motion.state.left == -200 && p.motion.state.right == 300);
    }
    CHECK(idle_stop && dropped && !delayed_len && !p.tx_errors);
    CHECK(p.motion.state.mode == MOTION_OFF && p.motion.state.reason == MOTION_STOPPED);
    close(master);
    _exit(0);
}

static void wait_ok(pid_t pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static struct motion_status exchange(struct uart_port *port, struct motion_request r,
                                      uint8_t result)
{
    struct motion_status s;
    CHECK(!motion_exchange(port, &r, &s, 300));
    CHECK(s.result == result && s.boot == 12345);
    return s;
}

int main(int argc, char **argv)
{
    struct uart_port port;
    struct motion_request r = {.op = MOTION_PREPARE};
    struct motion_status s;
    int slave;
    char path[128];

    CHECK((argc == 2 || argc == 3) && openpty(&master, &slave, path, NULL, NULL) == 0);
    alarm(10);
    pid_t server = fork();
    CHECK(server >= 0);
    if (!server) {
        close(slave);
        alarm(10);
        serve();
    }
    close(master);

    /* 先用查询工具打开及释放串口，随后才换另一个所有者。 */
    pid_t probe = fork();
    CHECK(probe >= 0);
    if (!probe) {
        close(slave);
        if (argc == 3)
            execlp(argv[2], argv[2], argv[1], path, (char *)NULL);
        else
            execl(argv[1], argv[1], path, (char *)NULL);
        _exit(127);
    }
    wait_ok(probe);
    CHECK(!uart_port_open(&port, path, 921600));
    s = exchange(&port, r, MOTION_OK);
    CHECK(s.mode == MOTION_READY && s.session == 1);
    r = (struct motion_request){.op = MOTION_ENABLE, .boot = s.boot,
                                .session = s.session, .number = 1};
    CHECK(exchange(&port, r, MOTION_OK).mode == MOTION_ON);
    r.op = MOTION_SET;
    r.number = 2;
    r.left = -200;
    r.right = 300;
    CHECK(motion_exchange(&port, &r, &s, 40) == -1 && errno == ETIMEDOUT);

    /* Linux 不再发送任何帧。子进程必须在收到下一次 QUERY 前已独立归零。 */
    CHECK(usleep(160000) == 0);
    struct motion_request query = {.op = MOTION_QUERY, .number = 258};
    s = exchange(&port, query, MOTION_OK);
    CHECK(s.mode == MOTION_OFF && s.reason == MOTION_LINK_LOST &&
          s.last == 2 && !s.left && !s.right);
    r.number = 3;
    exchange(&port, r, MOTION_WRONG_STATE);
    query.op = MOTION_PREPARE;
    s = exchange(&port, query, MOTION_OK);
    CHECK(s.session == 2 && s.mode == MOTION_READY);
    exchange(&port, r, MOTION_OLD_SESSION);
    r.session = s.session;
    r.op = MOTION_ENABLE;
    r.number = 1;
    CHECK(exchange(&port, r, MOTION_OK).mode == MOTION_ON);
    r.op = MOTION_SET;
    r.number = 2;
    s = exchange(&port, r, MOTION_OK);
    CHECK(s.left == -200 && s.right == 300);
    r.op = MOTION_HEARTBEAT;
    r.number = 3;
    CHECK(exchange(&port, r, MOTION_OK).last == 3);
    r.op = MOTION_STOP;
    CHECK(exchange(&port, r, MOTION_OK).mode == MOTION_OFF);
    CHECK(!uart_port_close(&port));
    close(slave);
    wait_ok(server);
    puts("PASS  motion PTY: query, delayed ACK, idle stop, stale command, re-arm, stop");
    return 0;
}
