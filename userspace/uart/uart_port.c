#define _DEFAULT_SOURCE
#include "uart_port.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/major.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define NS_PER_MS 1000000LL
/* 最慢档115200发送72字节约需6.25ms。给分段读取和调度留出余量。 */
#define FRAME_IDLE_MS 50

static int64_t now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return -1;
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int64_t uart_deadline_ms(int timeout_ms)
{
    if (timeout_ms <= 0) {
        errno = EINVAL;
        return -1;
    }
    int64_t now = now_ns();
    return now < 0 ? -1 : now + timeout_ms * NS_PER_MS;
}

static speed_t baud_flag(unsigned baud)
{
    switch (baud) {
    case 115200: return B115200;
    case 230400: return B230400;
    case 460800: return B460800;
    case 921600: return B921600;
    default:     return 0;
    }
}

static int is_pty(const struct stat *st)
{
    unsigned maj = major(st->st_rdev);
    return maj >= UNIX98_PTY_SLAVE_MAJOR &&
           maj < UNIX98_PTY_SLAVE_MAJOR + UNIX98_PTY_MAJOR_COUNT;
}

static int valid_device(const struct stat *st, int bench)
{
    if (!S_ISCHR(st->st_mode)) {
        errno = ENOTTY;
        return -1;
    }
    /* 校验实际设备号，避免控制台的符号链接绕过路径检查。 */
    if (st->st_rdev == makedev(TTY_MAJOR, 64 + 2) ||
        (bench && !is_pty(st) && st->st_rdev != makedev(TTY_MAJOR, 64 + 3))) {
        errno = EPERM;
        return -1;
    }
    return 0;
}

static int open_port(struct uart_port *p, const char *path, unsigned baud, int bench)
{
    speed_t speed = baud_flag(baud);
    struct stat st;
    int exclusive = 0;
    if (!p || !path || !speed) {
        errno = EINVAL;
        return -1;
    }

    *p = (struct uart_port){.fd = -1};
    if (stat(path, &st) < 0 || valid_device(&st, bench) < 0)
        return -1;
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;

    /* 各工具共享非阻塞锁。特权进程可绕过 TIOCEXCL，须先检查已有独占。 */
    if (fstat(fd, &st) < 0 || valid_device(&st, bench) < 0 ||
        flock(fd, LOCK_EX | LOCK_NB) < 0 ||
        /* qemu-user 未翻译 TIOCGEXCL 时，仅 PTY 可退回 flock + TIOCEXCL。 */
        (ioctl(fd, TIOCGEXCL, &exclusive) < 0 &&
         !((errno == ENOSYS || errno == ENOTTY) && is_pty(&st))) ||
        exclusive || tcgetattr(fd, &p->saved) < 0 || ioctl(fd, TIOCEXCL) < 0) {
        if (exclusive || errno == EWOULDBLOCK)
            errno = EBUSY;
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    p->fd = fd;

    struct termios t = p->saved;
    cfmakeraw(&t);
    t.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS);
    t.c_cflag |= CS8 | CLOCAL | CREAD;
    /* 清除XON/XOFF、回车转换和其他输入处理，保留原始字节。 */
    t.c_iflag = 0;
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;

    /* 只在打开时丢弃历史输入。每帧清空会误删已经到达的应答。 */
    if (cfsetspeed(&t, speed) < 0 || tcsetattr(fd, TCSANOW, &t) < 0 ||
        tcflush(fd, TCIFLUSH) < 0 || tcgetattr(fd, &t) < 0)
        goto fail;

    if (cfgetispeed(&t) != speed || cfgetospeed(&t) != speed ||
        (t.c_cflag & (CSIZE | PARENB | CSTOPB | CRTSCTS)) != CS8 ||
        !(t.c_cflag & CREAD) || (t.c_lflag & (ICANON | ECHO | ISIG)) ||
        (t.c_iflag & (IXON | IXOFF | IXANY | ICRNL | INLCR | ISTRIP)) ||
        (t.c_oflag & OPOST)) {
        errno = EINVAL;
        goto fail;
    }
    return 0;

fail:
    {
        int err = errno;
        uart_port_close(p);
        errno = err;
        return -1;
    }
}

int uart_port_open(struct uart_port *p, const char *path, unsigned baud)
{
    return open_port(p, path, baud, 0);
}

int uart_bench_open(struct uart_port *p, const char *path)
{
    return open_port(p, path, 921600, 1);
}

int uart_port_close(struct uart_port *p)
{
    if (!p || p->fd < 0) {
        errno = EBADF;
        return -1;
    }

    /* 即使恢复设置失败，也要继续解除独占并释放文件描述符。 */
    int err = 0;
    if (tcsetattr(p->fd, TCSANOW, &p->saved) < 0)
        err = errno;
    if (ioctl(p->fd, TIOCNXCL) < 0 && !err)
        err = errno;
    if (close(p->fd) < 0 && !err)
        err = errno;
    p->fd = -1;
    if (err) {
        errno = err;
        return -1;
    }
    return 0;
}

/* 1表示就绪，0表示到期，-1表示系统错误。信号打断后只等剩余时间。 */
static int wait_ready(int fd, short events, int64_t end)
{
    struct pollfd item = {.fd = fd, .events = events};

    for (;;) {
        int64_t now = now_ns();
        if (now < 0)
            return -1;
        if (now >= end)
            return 0;

        int64_t ms = (end - now - 1) / NS_PER_MS + 1;
        int n = poll(&item, 1, ms > INT_MAX ? INT_MAX : (int)ms);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -1;
        if (!n)
            continue;
        if (item.revents & (POLLNVAL | POLLERR | POLLHUP)) {
            errno = (item.revents & POLLNVAL) ? EBADF : EIO;
            return -1;
        }
        if (item.revents & events) {
            /* poll按整毫秒等待。就绪后重查时间，防止在到期后再写入。 */
            now = now_ns();
            return now < 0 ? -1 : now < end;
        }
    }
}

static int timeout(void)
{
    errno = ETIMEDOUT;
    return -1;
}

int uart_send_frame(struct uart_port *p, const struct uart_frame *frame,
                    int64_t end)
{
    uint8_t buf[UART_MAX_FRAME];
    size_t len = uart_encode(frame, buf, sizeof(buf));
    if (!p || p->fd < 0 || !len || end < 0) {
        errno = EINVAL;
        return -1;
    }

    size_t sent = 0;
    while (sent < len) {
        int ready = wait_ready(p->fd, POLLOUT, end);
        if (ready <= 0)
            return ready < 0 ? -1 : timeout();

        /* write可以只写入一部分，从上次写到的位置继续。 */
        ssize_t n = write(p->fd, buf + sent, len - sent);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (n <= 0) {
            if (!n)
                errno = EIO;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

int uart_receive(struct uart_port *p, int64_t end, uart_frame_fn on_frame,
                 void *ctx)
{
    if (!p || p->fd < 0 || !on_frame || end < 0) {
        errno = EINVAL;
        return -1;
    }

    uint8_t buf[256];
    for (;;) {
        /* 有半帧时还要等一个较短的空闲期限，避免坏长度挡住后续好帧。 */
        int64_t wake = end;
        if (p->rx.used && p->idle_ns < end)
            wake = p->idle_ns;

        int ready = wait_ready(p->fd, POLLIN, wake);
        if (ready < 0)
            return -1;
        if (!ready) {
            int64_t now = now_ns();
            if (now < 0)
                return -1;
            if (now >= end)
                return timeout();
            uart_rx_expire(&p->rx, on_frame, ctx);
            return 0;
        }

        ssize_t n = read(p->fd, buf, sizeof(buf));
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (n <= 0) {
            if (!n)
                errno = EIO;
            return -1;
        }

        int64_t arrived = now_ns();
        if (arrived < 0)
            return -1;
        if (arrived >= end)
            return timeout();

        /* 每次只交给解析器实际读到的字节，半帧会保存在p->rx中。 */
        uart_rx_feed(&p->rx, buf, (size_t)n, on_frame, ctx);
        p->idle_ns = arrived + FRAME_IDLE_MS * NS_PER_MS;
        return 0;
    }
}
