#include "motion_protocol.h"
#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

#define COMMAND_LEN 12U
#define TARGET_LEN 16U
#define STATUS_LEN 20U

static void put32(uint8_t *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(n >> (8U * i));
}

static uint32_t get32(const uint8_t *p)
{
    uint32_t n = 0;
    for (unsigned i = 0; i < 4; ++i)
        n |= (uint32_t)p[i] << (8U * i);
    return n;
}

static void put16(uint8_t *p, int16_t n)
{
    p[0] = (uint8_t)n;
    p[1] = (uint8_t)((uint16_t)n >> 8);
}

static int16_t get16(const uint8_t *p)
{
    int32_t n = p[0] | ((uint32_t)p[1] << 8);
    return (int16_t)(n >= 32768 ? n - 65536 : n);
}

static uint8_t length(uint8_t op)
{
    if (op < MOTION_QUERY || op > MOTION_STOP)
        return 0;
    return op == MOTION_SET ? TARGET_LEN : COMMAND_LEN;
}

int motion_pack(struct uart_frame *out, const struct motion_request *req)
{
    if (!out || !req || !length(req->op))
        return 0;
    out->type = req->op;
    out->len = length(req->op);
    out->seq = (uint8_t)req->number;
    put32(out->data, req->boot);
    put32(out->data + 4, req->session);
    put32(out->data + 8, req->number);
    if (req->op == MOTION_SET) {
        put16(out->data + 12, req->left);
        put16(out->data + 14, req->right);
    }
    return 1;
}

int motion_unpack(struct motion_request *req, const struct uart_frame *in)
{
    if (!req || !in || !in->len || in->len != length(in->type) ||
        in->seq != in->data[8])
        return 0;
    req->op = in->type;
    req->boot = get32(in->data);
    req->session = get32(in->data + 4);
    req->number = get32(in->data + 8);
    req->left = in->type == MOTION_SET ? get16(in->data + 12) : 0;
    req->right = in->type == MOTION_SET ? get16(in->data + 14) : 0;
    return 1;
}

void motion_respond(struct uart_frame *out, const struct uart_frame *in,
                    const struct motion_status *s)
{
    /* 只对已由 motion_unpack 验证过的请求调用。回显完整命令避免低 8 位回绕误配。 */
    uint8_t *p;
    if (!in->len || in->len != length(in->type))
        return;
    *out = *in;
    out->type |= 0x80U;
    out->len += STATUS_LEN;
    p = out->data + in->len;
    p[0] = MOTION_BENCH_VERSION;
    p[1] = s->result;
    p[2] = s->mode;
    p[3] = s->reason;
    put32(p + 4, s->boot);
    put32(p + 8, s->session);
    put32(p + 12, s->last);
    put16(p + 16, s->left);
    put16(p + 18, s->right);
}

int motion_match(struct motion_status *s, const struct uart_frame *req,
                 const struct uart_frame *resp)
{
    struct motion_request cmd;
    struct motion_status decoded;
    const uint8_t *p;
    if (!s || !resp || !motion_unpack(&cmd, req) ||
        resp->type != (req->type | 0x80U) || resp->seq != req->seq ||
        resp->len != req->len + STATUS_LEN ||
        memcmp(req->data, resp->data, req->len))
        return 0;
    p = resp->data + req->len;
    if (p[0] != MOTION_BENCH_VERSION || p[1] > MOTION_UNAVAILABLE ||
        p[2] > MOTION_ON || p[3] > MOTION_EXHAUSTED)
        return 0;
    decoded.result = p[1];
    decoded.mode = p[2];
    decoded.reason = p[3];
    decoded.boot = get32(p + 4);
    decoded.session = get32(p + 8);
    decoded.last = get32(p + 12);
    decoded.left = get16(p + 16);
    decoded.right = get16(p + 18);

    /* 即使 CRC 和回显都正确，也不接受与执行状态矛盾的成功应答。 */
    if ((decoded.mode != MOTION_ON && (decoded.left || decoded.right)) ||
        (decoded.mode != MOTION_OFF && (!decoded.boot || !decoded.session)) ||
        decoded.left < -MOTION_LIMIT || decoded.left > MOTION_LIMIT ||
        decoded.right < -MOTION_LIMIT || decoded.right > MOTION_LIMIT)
        return 0;
    if (decoded.result == MOTION_OK) {
        if (cmd.op == MOTION_PREPARE &&
            (decoded.mode != MOTION_READY || decoded.last != 0))
            return 0;
        if (cmd.op == MOTION_STOP && decoded.mode != MOTION_OFF)
            return 0;
        if ((cmd.op == MOTION_ENABLE || cmd.op == MOTION_SET ||
             cmd.op == MOTION_HEARTBEAT) &&
            (decoded.mode != MOTION_ON || decoded.boot != cmd.boot ||
             decoded.session != cmd.session || decoded.last != cmd.number))
            return 0;
        if (cmd.op == MOTION_SET &&
            (decoded.left != cmd.left || decoded.right != cmd.right))
            return 0;
    }
    *s = decoded;
    return 1;
}
