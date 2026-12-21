/* 只发 QUERY，不会申请会话、使能、写目标或更新心跳。 */
#include "motion_link.h"

#include <inttypes.h>
#include <stdio.h>
#include <time.h>

int main(int argc, char **argv)
{
    struct uart_port port;
    struct motion_request cmd = {.op = MOTION_QUERY};
    struct motion_status s;
    struct timespec now;
    int rc = 1;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s DEVICE  (921600 8N1, query only)\n", argv[0]);
        return 64;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
        perror("clock_gettime");
        return 1;
    }
    cmd.number = (uint32_t)now.tv_nsec ^ (uint32_t)now.tv_sec;
    if (uart_bench_open(&port, argv[1]) < 0) {
        perror(argv[1]);
        return 1;
    }
    if (motion_exchange(&port, &cmd, &s, 200) < 0) {
        perror("QUERY (requires MOTION_BENCH)");
    } else {
        printf("bench=%u mode=%u reason=%u boot=%" PRIu32 " session=%" PRIu32
               " last=%" PRIu32 " target=(%d,%d) result=%u\n",
               MOTION_BENCH_VERSION, s.mode, s.reason, s.boot, s.session,
               s.last, s.left, s.right, s.result);
        rc = s.result != MOTION_OK || !s.boot;
    }
    if (uart_port_close(&port) < 0) {
        perror("uart_port_close");
        rc = 1;
    }
    return rc;
}
