/* Runs exclusively inside scripts/test_motion_vm.sh's disposable Linux guest. */
#define _GNU_SOURCE
#include "robot_motion.h"
#include "uart_peer.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CTRL_PATH "/dev/robot_motion"
#define LINK "/dev/robot_motion_link"
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL line %d: %s (%s)\n", __LINE__, #x, strerror(errno)); \
    exit(1); } } while (0)
#define EXPECT(call, err) CHECK((call) == -1 && errno == (err))

static int master;
static int bad_once = 1;

static uint32_t now_ms(void)
{
    struct timespec t;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint32_t)t.tv_sec * 1000U + (uint32_t)t.tv_nsec / 1000000U;
}

int peer_write(const uint8_t *data, size_t n)
{
    uint8_t damaged[UART_MAX_FRAME];
    CHECK(n >= UART_OVERHEAD && n <= sizeof(damaged));
    if (data[3] == (MOTION_HEARTBEAT | 0x80) &&
        n == UART_OVERHEAD + 12 + 20 && data[n - 6] == 7) {
        /* 最后一轮篡改反馈目标后重新计算 CRC，帧格式和请求回显仍然正确。 */
        memcpy(damaged, data, n);
        damaged[n - 6] ^= 1U;
        uint16_t crc = uart_crc16(damaged + 2, n - 4);
        damaged[n - 2] = (uint8_t)crc;
        damaged[n - 1] = (uint8_t)(crc >> 8);
        data = damaged;
    }
    if (bad_once) {
        /* 错误长度会使紧随其后的分片应答落在这个不完整的 72 字节帧内。 */
        static const uint8_t partial[] = {0xaa, 0x55, 1, 2, 1, 64, 0x33};
        memcpy(damaged, data, n);
        damaged[n-1] ^= 1U;
        CHECK(write(master, damaged, n) == (ssize_t)n);
        CHECK(write(master, partial, sizeof(partial)) == sizeof(partial));
        bad_once = 0;
    }
    /* Always split replies to exercise stream assembly on the kernel side. */
    CHECK(write(master, data, 3) == 3);
    usleep(1000);
    CHECK(write(master, data + 3, n - 3) == (ssize_t)n - 3);
    return 0;
}

static void serve_peer(void)
{
    struct uart_peer peer = {0};
    struct pollfd fd = {.fd = master, .events = POLLIN};
    uint8_t buf[128];

    motion_init(&peer.motion, 13579);
    for (;;) {
        int n = poll(&fd, 1, 5);
        CHECK(n >= 0);
        peer_idle(&peer, now_ms());
        if (fd.revents & POLLHUP)
            break;
        if (n) {
            ssize_t size = read(master, buf, sizeof(buf));
            CHECK(size > 0);
            for (ssize_t j = 0; j < size; ++j)
                peer_feed(&peer, buf[j], now_ms());
        }
    }
    CHECK(peer.motion.state.mode == MOTION_OFF);
    _exit(0);
}

static void reap(pid_t pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static struct rm_status status_of(int fd)
{
    struct rm_status s;
    CHECK(ioctl(fd, RM_IOC_STATUS, &s) == 0);
    return s;
}

static struct rm_status run(int fd, unsigned op, int left, int right)
{
    struct rm_xfer x = {.op = op, .left = left, .right = right};
    CHECK(ioctl(fd, RM_IOC_XFER, &x) == 0);
    CHECK((x.status.flags & RM_VALID) && x.status.result == MOTION_OK);
    return x.status;
}

static int read_counter(const char *name)
{
    char path[128];
    int value;
    snprintf(path, sizeof(path), "/sys/class/misc/robot_motion/%s", name);
    FILE *f = fopen(path, "r");
    CHECK(f && fscanf(f, "%d", &value) == 1);
    CHECK(!fclose(f));
    return value;
}

static void test_killed_owner(int monitor)
{
    int ready[2], status;
    char byte;
    CHECK(!pipe(ready));
    pid_t owner = fork();
    CHECK(owner >= 0);
    if (!owner) {
        close(ready[0]);
        int ctrl = open(CTRL_PATH, O_RDWR);
        struct rm_xfer x = {.op = RM_HEARTBEAT};
        CHECK(ctrl >= 0);
        run(ctrl, RM_QUERY, 0, 0);
        run(ctrl, RM_PREPARE, 0, 0);
        run(ctrl, RM_ENABLE, 0, 0);
        run(ctrl, RM_SET, 7, -8);
        EXPECT(ioctl(ctrl, RM_IOC_XFER, &x), EPROTO);
        EXPECT(ioctl(ctrl, RM_IOC_XFER, &x), ESTALE);
        CHECK(write(ready[1], "x", 1) == 1);
        pause();
        _exit(1);
    }
    close(ready[1]);
    CHECK(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    struct rm_status s = status_of(monitor);
    CHECK(s.error == -EPROTO && s.flags == RM_LINK && s.bad_crc == 1);
    CHECK(!kill(owner, SIGKILL));
    CHECK(waitpid(owner, &status, 0) == owner && WIFSIGNALED(status));
    for (unsigned i = 0; i < 100; i++) {
        s = status_of(monitor);
        if ((s.flags & RM_VALID) && s.reason == MOTION_STOPPED)
            break;
        usleep(2000);
    }
    CHECK((s.flags & RM_VALID) && s.mode == RM_OFF && s.reason == MOTION_STOPPED);
    CHECK(!s.left && !s.right && !(s.flags & RM_OWNED));
    puts("PASS  misc: contradictory heartbeat, revoked ownership, SIGKILL and STOP");
}

static void test_bridge_and_peer(void)
{
    char path[128];
    int slave, monitor, controller;
    struct rm_xfer x = {.op = RM_QUERY};
    struct rm_status s;

    CHECK(!openpty(&master, &slave, path, NULL, NULL));
    pid_t peer = fork();
    CHECK(peer >= 0);
    if (!peer) {
        close(slave);
        serve_peer();
    }
    close(master);
    monitor = open(CTRL_PATH, O_RDONLY | O_CLOEXEC);
    CHECK(monitor >= 0);
    struct pollfd watch = {.fd = monitor, .events = POLLIN};
    CHECK(poll(&watch, 1, 0) == 1 && status_of(monitor).flags == 0);
    CHECK(!poll(&watch, 1, 0));
    EXPECT(ioctl(monitor, RM_IOC_XFER, &x), EPERM);
    EXPECT(ioctl(monitor, _IO('R', 0x7e)), ENOTTY);
    EXPECT(ioctl(monitor, RM_IOC_STATUS, NULL), EFAULT);
    controller = open(CTRL_PATH, O_RDWR | O_CLOEXEC);
    CHECK(controller >= 0);
    EXPECT(open(CTRL_PATH, O_RDWR), EBUSY);
    EXPECT(ioctl(controller, RM_IOC_XFER, &x), ENOLINK);
    EXPECT(syscall(SYS_delete_module, "robot_motion", O_NONBLOCK), EWOULDBLOCK);
    pid_t bridge = fork();
    CHECK(bridge >= 0);
    if (!bridge) {
        close(slave);
        execl("/bin/motion_bridge", "motion_bridge", path, (char *)NULL);
        _exit(127);
    }
    CHECK(poll(&watch, 1, 3000) == 1);
    CHECK(status_of(monitor).flags == RM_LINK);
    EXPECT(open(LINK, O_RDWR), EBUSY);
    x.op = RM_ENABLE;
    EXPECT(ioctl(controller, RM_IOC_XFER, &x), ESTALE);
    x.op = RM_SET;
    x.left = 1001;
    EXPECT(ioctl(controller, RM_IOC_XFER, &x), ERANGE);
    uint32_t start = now_ms();
    s = run(controller, RM_QUERY, 0, 0);
    CHECK(now_ms() - start >= 50);
    CHECK(s.boot == 13579 && s.mode == RM_OFF && s.bad_crc == 1);
    CHECK(!s.timeouts);
    CHECK(read_counter("link_online") == 1 && read_counter("bad_crc") == 1);
    CHECK(poll(&watch, 1, 50) == 1);
    CHECK(status_of(monitor).generation == s.generation);
    CHECK(run(controller, RM_PREPARE, 0, 0).flags & RM_OWNED);
    CHECK(run(controller, RM_ENABLE, 0, 0).mode == RM_ON);
    s = run(controller, RM_SET, -350, 420);
    CHECK(s.last == 2 && s.left == -350 && s.right == 420);
    CHECK(run(controller, RM_HEARTBEAT, 0, 0).last == 3);
    CHECK(!close(controller));
    /* release may run after close returns. Wait for the peer's STOP reply. */
    for (unsigned i = 0; i < 100; ++i) {
        s = status_of(monitor);
        if (s.reason == MOTION_STOPPED && (s.flags & RM_VALID))
            break;
        usleep(2000);
    }
    CHECK(s.mode == RM_OFF && s.reason == MOTION_STOPPED && !s.left && !s.right);
    CHECK(!(s.flags & RM_OWNED));
    /* Release also publishes the ownership change before the expiry event. */
    do {
        CHECK(poll(&watch, 1, 500) == 1);
        s = status_of(monitor);
    } while (s.flags & RM_VALID);
    CHECK(s.error == -ESTALE);
    pid_t cli = fork();
    CHECK(cli >= 0);
    if (!cli) {
        close(slave);
        execl("/bin/motionctl", "motionctl", "bench", (char *)NULL);
        _exit(127);
    }
    reap(cli);
    test_killed_owner(monitor);
    /* 丢失已准备好的旧链路，控制者晚于替代转发端退出。 */
    controller = open(CTRL_PATH, O_RDWR | O_CLOEXEC);
    CHECK(controller >= 0);
    run(controller, RM_QUERY, 0, 0);
    CHECK(run(controller, RM_PREPARE, 0, 0).flags & RM_OWNED);
    CHECK(!kill(bridge, SIGTERM));
    reap(bridge);
    CHECK(!status_of(monitor).flags);
    CHECK(!read_counter("link_online"));
    int replacement = open(LINK, O_RDWR | O_NONBLOCK);
    struct pollfd pending = {.fd = replacement, .events = POLLIN};
    CHECK(replacement >= 0);
    EXPECT(ioctl(controller, RM_IOC_XFER, &(struct rm_xfer){.op = RM_ENABLE}), ESTALE);
    CHECK(!close(controller));
    CHECK(poll(&pending, 1, 150) == 0 && !read_counter("timeouts"));
    CHECK(status_of(monitor).flags == RM_LINK);
    close(replacement);
    close(slave);
    reap(peer);
    close(monitor);
    puts("PASS  misc: exclusivity, poll, PTY, CRC, idle recovery of split reply, STOP on close, module pin");
    puts("PASS  misc: no stale ENABLE or STOP sent to replacement bridge");
}

static void encode_zero_boot(const struct uart_frame *req, void *ctx)
{
    struct rm_packet *reply = ctx;
    struct motion_status state = {.mode = MOTION_OFF, .reason = MOTION_BOOT};
    struct uart_frame frame;
    CHECK(req->type == MOTION_QUERY);
    motion_respond(&frame, req, &state);
    reply->length = uart_encode(&frame, reply->data, sizeof(reply->data));
}

static struct rm_packet zero_boot_reply(const struct rm_packet *request)
{
    struct uart_rx rx = {0};
    struct rm_packet reply = {.cookie = request->cookie};
    uart_rx_feed(&rx, request->data, request->length, encode_zero_boot, &reply);
    CHECK(reply.length > 3);
    return reply;
}

/* 固件无法生成启动标识仍可答复，query 必须以失败退出。 */
static void test_zero_boot(void)
{
    int link = open(LINK, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    int watch = open(CTRL_PATH, O_RDONLY | O_CLOEXEC);
    struct pollfd ready = {.fd = link, .events = POLLIN};
    struct rm_packet request, reply;
    int status;

    CHECK(link >= 0 && watch >= 0);
    pid_t cli = fork();
    CHECK(cli >= 0);
    if (!cli) {
        execl("/bin/motionctl", "motionctl", "query", (char *)NULL);
        _exit(127);
    }
    CHECK(poll(&ready, 1, 1000) == 1);
    CHECK(read(link, &request, sizeof(request)) == sizeof(request));
    reply = zero_boot_reply(&request);
    CHECK(write(link, &reply, sizeof(reply)) == sizeof(reply));
    CHECK(waitpid(cli, &status, 0) == cli && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    struct rm_status s = status_of(watch);
    CHECK((s.flags & RM_VALID) && !s.boot && !s.result && !s.error);
    close(watch);
    close(link);
    puts("PASS  motionctl: valid reply with zero boot ID rejected");
}

static void interrupt_wait(int sig)
{
    (void)sig;
}

/* Drive the two device nodes directly to control the ordering of failure paths. */
static void test_faults(void)
{
    int link = open(LINK, O_RDWR | O_NONBLOCK);
    int ctrl = open(CTRL_PATH, O_RDWR);
    struct rm_xfer x = {.op = RM_QUERY};
    struct rm_packet late, current;
    struct pollfd ready = {.fd = link, .events = POLLIN};

    CHECK(ctrl >= 0 && link >= 0);
    EXPECT(read(link, &late, sizeof(late)), EAGAIN);
    EXPECT(read(link, &late, 1), EMSGSIZE);
    EXPECT(write(link, &late, 1), EMSGSIZE);
    x.reserved[0] = 1;
    EXPECT(ioctl(ctrl, RM_IOC_XFER, &x), EINVAL);
    x.reserved[0] = 0;

    pid_t client = fork();
    CHECK(client >= 0);
    if (!client) {
        close(link);
        EXPECT(ioctl(ctrl, RM_IOC_XFER, &x), ETIMEDOUT);
        _exit(0);
    }
    CHECK(poll(&ready, 1, 1000) == 1);
    CHECK(read(link, &late, sizeof(late)) == sizeof(late));
    EXPECT(ioctl(ctrl, RM_IOC_XFER, &x), EBUSY);
    /* 两段间隔超过 50 ms，不能拼成有效应答，事务仍按原期限超时。 */
    struct rm_packet split = zero_boot_reply(&late);
    unsigned length = split.length;
    split.length = 3;
    CHECK(write(link, &split, sizeof(split)) == sizeof(split));
    usleep(55000);
    split.length = length - 3;
    memmove(split.data, split.data + 3, split.length);
    CHECK(write(link, &split, sizeof(split)) == sizeof(split));
    reap(client);
    CHECK(status_of(ctrl).timeouts == 1);
    CHECK(read_counter("timeouts") == 1);
    EXPECT(write(link, &late, sizeof(late)), ESTALE);

    client = fork();
    CHECK(client >= 0);
    if (!client) {
        struct sigaction sa = {.sa_handler = interrupt_wait};
        close(link);
        sigemptyset(&sa.sa_mask);
        CHECK(!sigaction(SIGUSR1, &sa, NULL));
        EXPECT(ioctl(ctrl, RM_IOC_XFER, &x), EINTR);
        _exit(0);
    }
    CHECK(poll(&ready, 1, 1000) == 1);
    CHECK(read(link, &current, sizeof(current)) == sizeof(current));
    CHECK(!kill(client, SIGUSR1));
    reap(client);
    CHECK(status_of(ctrl).error == -EINTR && read_counter("timeouts") == 1);
    EXPECT(write(link, &current, sizeof(current)), ESTALE);

    client = fork();
    CHECK(client >= 0);
    if (!client) {
        close(link);
        EXPECT(ioctl(ctrl, RM_IOC_XFER, &x), ENOLINK);
        _exit(0);
    }
    CHECK(poll(&ready, 1, 1000) == 1);
    CHECK(read(link, &current, sizeof(current)) == sizeof(current));
    CHECK(current.cookie != late.cookie);
    EXPECT(write(link, &late, sizeof(late)), ESTALE);
    current.length = 73;
    EXPECT(write(link, &current, sizeof(current)), EINVAL);
    close(link);
    reap(client);
    CHECK(status_of(ctrl).error == -ENOLINK);
    close(ctrl);
    puts("PASS  misc: expired fragment, timeout, concurrent ioctl, signal, stale cookie, bridge disconnect, sysfs");
}

int main(void)
{
    _Static_assert(sizeof(struct rm_status) == 48, "status ABI");
    _Static_assert(sizeof(struct rm_xfer) == 64, "ioctl ABI");
    _Static_assert(sizeof(struct rm_packet) == 96, "packet ABI");
    CHECK(getppid() == 1);
    alarm(15);
    test_bridge_and_peer();
    test_zero_boot();
    test_faults();
    return 0;
}
