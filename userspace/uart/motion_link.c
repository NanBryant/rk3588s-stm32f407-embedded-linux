#include "motion_link.h"
#include <errno.h>

struct pending {
    struct uart_frame request;
    struct motion_status *status;
    int done;
};

static void accept_reply(const struct uart_frame *f, void *ctx)
{
    struct pending *p = ctx;
    if (!p->done)
        p->done = motion_match(p->status, &p->request, f);
}

int motion_exchange(struct uart_port *port, const struct motion_request *cmd,
                    struct motion_status *reply, int timeout_ms)
{
    struct pending p = {.status = reply};
    if (!reply || !motion_pack(&p.request, cmd)) {
        errno = EINVAL;
        return -1;
    }

    /* 无关帧不延长期限。超时的控制命令不自动重发。 */
    int64_t end = uart_deadline_ms(timeout_ms);
    if (end < 0 || uart_send_frame(port, &p.request, end) < 0)
        return -1;
    while (!p.done)
        if (uart_receive(port, end, accept_reply, &p) < 0)
            return -1;
    return 0;
}
