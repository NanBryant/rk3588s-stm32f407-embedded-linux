#ifndef F407_MOTION_CONTROL_H
#define F407_MOTION_CONTROL_H

#include "motion_protocol.h"

/* 台架试验初值，实际驱动器的停车时间必须另行测量。 */
#define MOTION_LINK_MS 100U
#define MOTION_TARGET_MS 100U
#define MOTION_QUEUE_MS 20U

struct motion_control {
    struct motion_status state;
    uint32_t last_link_ms;
    uint32_t last_target_ms;
};

/* 仅在主循环调用。boot 必须在每次复位后更新，0 禁止使能。 */
void motion_init(struct motion_control *c, uint32_t boot);
void motion_tick(struct motion_control *c, uint32_t now);
void motion_disarm(struct motion_control *c, enum motion_reason reason);
int motion_handle(struct motion_control *c, const struct uart_frame *request,
                  struct uart_frame *response, uint32_t now);

#endif
