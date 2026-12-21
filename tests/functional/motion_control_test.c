/* 使用确定的毫秒时间轴，实际调用 STM32 的字节解析和状态机。 */
#include "uart_peer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL motion line %d: %s\n", __LINE__, #cond); exit(1); \
} } while (0)

static struct uart_peer peer;
static struct uart_frame response;
static unsigned replies;
static int fail_tx;

static void save(const struct uart_frame *f, void *ctx)
{
    (void)ctx;
    response = *f;
    replies++;
}

int peer_write(const uint8_t *data, size_t n)
{
    struct uart_rx rx = {0};
    if (fail_tx)
        return -1;
    uart_rx_feed(&rx, data, n, save, NULL);
    CHECK(!rx.used && !rx.bad_crc);
    return 0;
}

static void feed(const struct uart_frame *f, uint32_t ms, int corrupt)
{
    uint8_t bytes[UART_MAX_FRAME];
    size_t n = uart_encode(f, bytes, sizeof(bytes));
    CHECK(n);
    if (corrupt)
        bytes[n-1] ^= 1;
    for (size_t i = 0; i < n; i++)
        peer_feed(&peer, bytes[i], ms);
}

static struct motion_request request(uint8_t op, uint32_t n)
{
    struct motion_request r = {
        .op = op, .number = n, .boot = peer.motion.state.boot,
        .session = peer.motion.state.session, .left = -500, .right = 1000
    };
    return r;
}

static struct motion_status send_cmd(struct motion_request cmd, uint32_t ms,
                                     uint8_t result)
{
    struct uart_frame f = {0};
    struct motion_status s;
    unsigned before = replies;
    CHECK(motion_pack(&f, &cmd));
    feed(&f, ms, 0);
    CHECK(before + 1 == replies && motion_match(&s, &f, &response));
    CHECK(s.result == result);
    if (s.mode != MOTION_ON)
        CHECK(s.left == 0 && s.right == 0);

    /* 同低八位、不同完整序号的旧回包不能算作成功。 */
    f.data[9] ^= 1;
    CHECK(!motion_match(&s, &f, &response));
    return s;
}

static void reset_peer(uint32_t boot)
{
    memset(&peer, 0, sizeof(peer));
    motion_init(&peer.motion, boot);
}

static void enable(uint32_t ms)
{
    CHECK(send_cmd(request(MOTION_PREPARE, 0), ms, MOTION_OK).mode == MOTION_READY);
    CHECK(send_cmd(request(MOTION_ENABLE, 1), ms, MOTION_OK).mode == MOTION_ON);
}

static void stopped(enum motion_reason reason)
{
    const struct motion_status *s = &peer.motion.state;
    CHECK(s->mode == MOTION_OFF && !s->left && !s->right && s->reason == reason);
}

static void check_order(void)
{
    reset_peer(31);
    stopped(MOTION_BOOT);
    send_cmd(request(MOTION_SET, 1), 0, MOTION_WRONG_STATE);
    enable(2);
    send_cmd(request(MOTION_PREPARE, 0), 3, MOTION_WRONG_STATE);
    send_cmd(request(MOTION_ENABLE, 1), 3, MOTION_WRONG_STATE);
    struct motion_request cmd = request(MOTION_SET, 2);
    struct motion_status s = send_cmd(cmd, 4, MOTION_OK);
    CHECK(s.left == -500 && s.right == 1000 && s.last == 2);
    struct uart_frame frame = {0};
    CHECK(motion_pack(&frame, &cmd));
    response.data[frame.len + 8] ^= 1;
    CHECK(!motion_match(&s, &frame, &response));
    response.data[frame.len + 8] ^= 1;
    response.data[frame.len + 16] ^= 1;
    CHECK(!motion_match(&s, &frame, &response));
    CHECK(s.left == -500 && s.session == 1);
    cmd.left = 20;
    send_cmd(cmd, 12, MOTION_BAD_ORDER);
    send_cmd(request(MOTION_HEARTBEAT, 4), 20, MOTION_BAD_ORDER);
    cmd.number = 3;
    cmd.right = -1001;
    send_cmd(cmd, 30, MOTION_RANGE);
    cmd.right = 1001;
    send_cmd(cmd, 31, MOTION_RANGE);
    s = send_cmd(request(MOTION_QUERY, 125), 103, MOTION_OK);
    CHECK(s.mode == MOTION_ON && s.left == -500 && s.last == 2);
    /* 截止点到达的正确心跳也不能救活旧会话。 */
    send_cmd(request(MOTION_HEARTBEAT, 3), 104, MOTION_WRONG_STATE);
    stopped(MOTION_LINK_LOST);
    send_cmd(request(MOTION_ENABLE, 1), 105, MOTION_WRONG_STATE);

    struct motion_request stale = request(MOTION_SET, 2);
    enable(106);
    send_cmd(stale, 107, MOTION_OLD_SESSION);
    CHECK(!peer.motion.state.left);
    stale.op = MOTION_STOP;
    send_cmd(stale, 108, MOTION_OK);
    send_cmd(stale, 109, MOTION_OK);
    stopped(MOTION_STOPPED);
}

static void check_time_and_reset(void)
{
    uint32_t t = UINT32_MAX - 20U;
    reset_peer(33);
    enable(t);
    send_cmd(request(MOTION_SET, 2), t+1, MOTION_OK);
    send_cmd(request(MOTION_HEARTBEAT, 3), t+80, MOTION_OK);
    peer_idle(&peer, t+100);
    CHECK(peer.motion.state.mode == MOTION_ON);
    peer_idle(&peer, t+101);
    stopped(MOTION_TARGET_EXPIRED);
    struct motion_request stale = request(MOTION_ENABLE, 1);
    reset_peer(34);
    send_cmd(request(MOTION_PREPARE, 0), 1, MOTION_OK);
    CHECK(peer.motion.state.session == stale.session);
    send_cmd(stale, 2, MOTION_OLD_SESSION);
    peer_idle(&peer, 101);
    stopped(MOTION_LINK_LOST);
    send_cmd(request(MOTION_ENABLE, 1), 102, MOTION_WRONG_STATE);
    enable(103);
    for (uint32_t n = 2; n <= 257; ++n)
        send_cmd(request(MOTION_HEARTBEAT, n), n + 102, MOTION_OK);
    send_cmd(request(MOTION_HEARTBEAT, 2), 360, MOTION_BAD_ORDER);
    peer.motion.state.last = UINT32_MAX;
    send_cmd(request(MOTION_HEARTBEAT, 0), 361, MOTION_UNAVAILABLE);
    stopped(MOTION_EXHAUSTED);
    peer.motion.state.session = UINT32_MAX;
    send_cmd(request(MOTION_PREPARE, 0), 362, MOTION_UNAVAILABLE);
    reset_peer(0);
    send_cmd(request(MOTION_PREPARE, 0), 0, MOTION_UNAVAILABLE);
    stopped(MOTION_EXHAUSTED);
}

static void check_errors(void)
{
    struct uart_frame f = {0};
    struct motion_request cmd;
    static const uint8_t partial[] = {0xaa,0x55,1,2,0,64,0x32};
    reset_peer(35);
    enable(0);
    cmd = request(MOTION_SET, 2);
    CHECK(motion_pack(&f, &cmd));
    CHECK(f.len == 16 && f.data[12] == 0x0c && f.data[13] == 0xfe &&
          f.data[14] == 0xe8 && f.data[15] == 3);
    unsigned before = replies;
    feed(&f, 5, 1);
    CHECK(peer.rx.bad_crc == 1);
    f.seq ^= 1;
    feed(&f, 6, 0);
    f.seq ^= 1;
    f.len--;
    feed(&f, 7, 0);
    f.len++;
    for (size_t i = 0; i < sizeof(partial); i++)
        peer_feed(&peer, partial[i], 8);
    feed(&f, 8, 0);
    peer_idle(&peer, 58);
    CHECK(peer.rx.expired == 1 && replies == before && !peer.motion.state.left);
    peer_idle(&peer, 100);
    stopped(MOTION_LINK_LOST);

    enable(110);
    send_cmd(request(MOTION_SET, 2), 111, MOTION_OK);
    peer_feed_queued(&peer, 0xaa, 112, 132);
    stopped(MOTION_RX_FAULT);
    enable(133);
    cmd = request(MOTION_SET, 2);
    CHECK(motion_pack(&f, &cmd));
    fail_tx = 1;
    feed(&f, 134, 0);
    fail_tx = 0;
    stopped(MOTION_TX_FAULT);
    CHECK(peer.tx_errors == 1);
    f = (struct uart_frame){.type = UART_PING};
    feed(&f, 135, 0);
    CHECK(response.type == UART_PONG && response.len == 0);
}

int main(void)
{
    check_order();
    check_time_and_reset();
    check_errors();
    puts("PASS  STM32 motion: session, sequence, timeouts, reset, CRC, RX/TX faults");
    return 0;
}
