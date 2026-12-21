#ifndef RK_MOTION_PROTOCOL_H
#define RK_MOTION_PROTOCOL_H

#include "uart_frame.h"

/* 沿用 v1 帧头和 CRC。只用于没有 PWM 输出的台架固件。 */
enum motion_op {
    MOTION_QUERY = 0x10,
    MOTION_PREPARE,
    MOTION_ENABLE,
    MOTION_SET,
    MOTION_HEARTBEAT,
    MOTION_STOP
};

enum motion_mode { MOTION_OFF, MOTION_READY, MOTION_ON };
enum motion_reason {
    MOTION_BOOT, MOTION_NONE, MOTION_STOPPED, MOTION_LINK_LOST,
    MOTION_TARGET_EXPIRED, MOTION_RX_FAULT, MOTION_TX_FAULT, MOTION_EXHAUSTED
};
enum motion_result {
    MOTION_OK, MOTION_WRONG_STATE, MOTION_OLD_SESSION,
    MOTION_BAD_ORDER, MOTION_RANGE, MOTION_UNAVAILABLE
};

#define MOTION_LIMIT 1000
#define MOTION_BENCH_VERSION 1U

/* 仅为内存表示，线上不发送 C 结构体。速度目标用千分比，非编码器实测。 */
struct motion_request {
    uint32_t boot, session, number;
    int16_t left, right;
    uint8_t op;
};

struct motion_status {
    uint32_t boot, session, last;
    int16_t left, right;
    uint8_t mode, reason, result;
};

int motion_pack(struct uart_frame *out, const struct motion_request *req);
int motion_unpack(struct motion_request *req, const struct uart_frame *in);
void motion_respond(struct uart_frame *out, const struct uart_frame *in,
                    const struct motion_status *status);
int motion_match(struct motion_status *status, const struct uart_frame *request,
                 const struct uart_frame *reply);

#endif
