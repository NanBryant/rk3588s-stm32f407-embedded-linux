#ifndef RK_MOTION_LINK_H
#define RK_MOTION_LINK_H

#include "motion_protocol.h"
#include "uart_port.h"

/* 复用调用者已独占的串口，一问一答。0 仅说明收到匹配回复，仍需检查 result。 */
int motion_exchange(struct uart_port *port, const struct motion_request *cmd,
                    struct motion_status *reply, int timeout_ms);

#endif
