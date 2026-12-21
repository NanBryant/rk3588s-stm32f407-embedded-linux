#include "motion_control.h"
#include <string.h>

void motion_init(struct motion_control *c, uint32_t boot)
{
    memset(c, 0, sizeof(*c));
    c->state.boot = boot;
    c->state.reason = MOTION_BOOT;
}

void motion_disarm(struct motion_control *c, enum motion_reason reason)
{
    /* 当前只管理目标值。接入动力前还需要独立的执行器关断路径。 */
    c->state.left = 0;
    c->state.right = 0;
    c->state.mode = MOTION_OFF;
    c->state.reason = (uint8_t)reason;
}

void motion_tick(struct motion_control *c, uint32_t now)
{
    struct motion_status *s = &c->state;
    if (s->mode == MOTION_OFF)
        return;
    /* 先检查旧期限，再处理新命令。心跳只能续通信，不能续旧目标。 */
    if ((uint32_t)(now - c->last_link_ms) >= MOTION_LINK_MS)
        motion_disarm(c, MOTION_LINK_LOST);
    else if ((s->left || s->right) &&
             (uint32_t)(now - c->last_target_ms) >= MOTION_TARGET_MS)
        motion_disarm(c, MOTION_TARGET_EXPIRED);
}

static enum motion_result apply(struct motion_control *c,
                                const struct motion_request *cmd, uint32_t now)
{
    struct motion_status *s = &c->state;

    if (cmd->op == MOTION_QUERY)
        return MOTION_OK;
    if (cmd->op == MOTION_STOP) {
        /* 有效 STOP 跨会话也能停机，重复收到不会恢复使能。 */
        motion_disarm(c, MOTION_STOPPED);
        return MOTION_OK;
    }
    if (cmd->op == MOTION_PREPARE) {
        if (s->mode != MOTION_OFF)
            return MOTION_WRONG_STATE;
        if (!s->boot || s->session == UINT32_MAX) {
            motion_disarm(c, MOTION_EXHAUSTED);
            return MOTION_UNAVAILABLE;
        }
        /* 台架在 STM32 端分配会话。旧 PREPARE 最多进入零目标的 READY。 */
        ++s->session;
        s->last = 0;
        s->mode = MOTION_READY;
        s->reason = MOTION_NONE;
        c->last_link_ms = now;
        return MOTION_OK;
    }
    if (cmd->boot != s->boot || cmd->session != s->session)
        return MOTION_OLD_SESSION;
    if (s->mode != (cmd->op == MOTION_ENABLE ? MOTION_READY : MOTION_ON))
        return MOTION_WRONG_STATE;
    if (s->last == UINT32_MAX) {
        motion_disarm(c, MOTION_EXHAUSTED);
        return MOTION_UNAVAILABLE;
    }
    if (cmd->number != s->last + 1U)
        return MOTION_BAD_ORDER;

    switch (cmd->op) {
    case MOTION_ENABLE:
        s->mode = MOTION_ON;
        break;
    case MOTION_SET:
        if (cmd->left < -MOTION_LIMIT || cmd->left > MOTION_LIMIT ||
            cmd->right < -MOTION_LIMIT || cmd->right > MOTION_LIMIT)
            return MOTION_RANGE;
        s->left = cmd->left;
        s->right = cmd->right;
        c->last_target_ms = now;
        break;
    case MOTION_HEARTBEAT:
        break;
    default:
        return MOTION_WRONG_STATE;
    }
    s->last = cmd->number;
    c->last_link_ms = now;
    return MOTION_OK;
}

int motion_handle(struct motion_control *c, const struct uart_frame *request,
                  struct uart_frame *response, uint32_t now)
{
    struct motion_request cmd;
    motion_tick(c, now);
    if (!motion_unpack(&cmd, request))
        return 0;
    c->state.result = (uint8_t)apply(c, &cmd, now);
    motion_respond(response, request, &c->state);
    return 1;
}
