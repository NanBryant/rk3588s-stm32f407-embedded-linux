/* 在Linux虚拟机里用一对伪终端测试串口层，不占用开发板。 */
#define _DEFAULT_SOURCE
#include "uart_port.h"

#include <errno.h>
#include <poll.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void check(int ok, const char *expr, int line)
{
    if (!ok) {
        fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        exit(EXIT_FAILURE);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

static const uint8_t ping[] = {0xaa, 0x55, 1, 0x01, 0x2a, 0, 0x69, 0x2c};
static const uint8_t pong[] = {0xaa, 0x55, 1, 0x81, 0x2a, 0, 0x33, 0x17};

struct result {
    struct uart_frame req;
    unsigned valid;
    unsigned other;
};

static void on_frame(const struct uart_frame *f, void *ctx)
{
    struct result *r = ctx;
    if (uart_reply_matches(&r->req, f))
        r->valid++;
    else
        r->other++;
}

/* 读出串口层真正写入的字节，逐个核对协议文档中的PING样例。 */
static void check_tx(int master)
{
    struct pollfd item = {.fd = master, .events = POLLIN};
    uint8_t data[sizeof(ping)];
    size_t used = 0;

    while (used < sizeof(data)) {
        CHECK(poll(&item, 1, 500) == 1);
        ssize_t n = read(master, data + used, sizeof(data) - used);
        CHECK(n > 0);
        used += (size_t)n;
    }
    CHECK(!memcmp(data, ping, sizeof(data)));
}

static void receive_to(struct uart_port *p, struct result *r, unsigned target)
{
    int64_t end = uart_deadline_ms(500);
    while (r->valid < target)
        CHECK(uart_receive(p, end, on_frame, r) == 0);
}

int main(void)
{
    struct uart_port port, contender;
    struct result r = {.req = {.type = UART_PING, .seq = 0x2a}};
    struct termios before, after;
    char path[128];
    int master, slave;

    /* 从端交给待测代码，主端模拟STM32。保留slave用于核对退出后的设置。 */
    CHECK(openpty(&master, &slave, path, NULL, NULL) == 0);
    CHECK(tcgetattr(slave, &before) == 0);
    CHECK(uart_bench_open(&contender, "/dev/null") == -1 && errno == EPERM);
    char alias[64];
    snprintf(alias, sizeof(alias), "/proc/self/fd/%d", slave);
    CHECK(flock(slave, LOCK_EX | LOCK_NB) == 0);
    CHECK(uart_bench_open(&contender, alias) == -1 && errno == EBUSY);
    CHECK(flock(slave, LOCK_UN) == 0);
    CHECK(uart_bench_open(&port, path) == 0);
    CHECK(uart_port_open(&contender, alias, 115200) == -1 && errno == EBUSY);
    int exclusive = 0;
    CHECK(ioctl(slave, TIOCGEXCL, &exclusive) == 0 && exclusive);
    CHECK(tcgetattr(slave, &after) == 0 && cfgetispeed(&after) == B921600);
    puts("PASS  UART PTY: bench device filter, alias contention and exclusive owner");
    CHECK(uart_send_frame(&port, &r.req, uart_deadline_ms(500)) == 0);
    check_tx(master);

    /* 故意只送三个字节，验证接收器不会提前交付。 */
    CHECK(write(master, pong, 3) == 3);
    CHECK(uart_receive(&port, uart_deadline_ms(500), on_frame, &r) == 0);
    CHECK(r.valid == 0 && r.other == 0 && port.rx.used > 0);
    CHECK(write(master, pong + 3, sizeof(pong) - 3) == (ssize_t)sizeof(pong) - 3);
    receive_to(&port, &r, 1);

    /* 一次送入原始请求、坏CRC、两条正确响应。原请求不能当作PONG。 */
    uint8_t group[sizeof(ping) + 3 * sizeof(pong)];
    memcpy(group, ping, sizeof(ping));
    for (unsigned i = 0; i < 3; i++)
        memcpy(group + sizeof(ping) + i * sizeof(pong), pong, sizeof(pong));
    group[sizeof(ping) + sizeof(pong) - 1] ^= 1;
    CHECK(write(master, group, sizeof(group)) == (ssize_t)sizeof(group));
    receive_to(&port, &r, 3);
    CHECK(r.valid == 3 && r.other == 1 && port.rx.bad_crc == 1);

    /* 错误的长度64会让后面的PONG暂时困在半帧里，空闲后应能找回。 */
    uint8_t partial[] = {0xaa, 0x55, 1, 2, 1, 64, 0x33};
    CHECK(write(master, partial, sizeof(partial)) == (ssize_t)sizeof(partial));
    CHECK(write(master, pong, sizeof(pong)) == (ssize_t)sizeof(pong));
    receive_to(&port, &r, 4);
    CHECK(port.rx.expired == 1 && port.rx.used == 0);

    /* 无数据时应按时结束，随后仍能继续使用同一个串口。 */
    CHECK(uart_receive(&port, uart_deadline_ms(30), on_frame, &r) < 0);
    CHECK(errno == ETIMEDOUT);
    CHECK(write(master, pong, sizeof(pong)) == (ssize_t)sizeof(pong));
    receive_to(&port, &r, 5);

    CHECK(uart_port_close(&port) == 0);
    CHECK(tcgetattr(slave, &after) == 0);
    CHECK(before.c_iflag == after.c_iflag && before.c_oflag == after.c_oflag);
    CHECK(before.c_lflag == after.c_lflag && before.c_cflag == after.c_cflag);
    CHECK(!memcmp(before.c_cc, after.c_cc, sizeof(before.c_cc)));
    close(slave);
    close(master);
    puts("PASS  UART PTY: TX, split RX, stream, CRC, recovery, timeout, restore");
    return 0;
}
