/* Read-only monitor by default. 'bench' exercises zero targets only. */
#define _POSIX_C_SOURCE 200809L
#include "robot_motion.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static void show(const struct rm_status *s)
{
    printf("gen=%u link=%u valid=%u owned=%u error=%d timeouts=%u crc=%u",
           s->generation, !!(s->flags & RM_LINK), !!(s->flags & RM_VALID),
           !!(s->flags & RM_OWNED), s->error, s->timeouts, s->bad_crc);
    if (s->flags & RM_VALID)
        printf(" boot=%u session=%u last=%u mode=%u reason=%u result=%u target=(%d,%d)",
               s->boot, s->session, s->last, s->mode, s->reason, s->result, s->left, s->right);
    puts("");
    fflush(stdout);
}

static int monitor(int fd, int watch)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    struct rm_status s;
    do {
        if (poll(&p, 1, -1) < 0 || ioctl(fd, RM_IOC_STATUS, &s) < 0)
            return -1;
        show(&s);
    } while (watch);
    return 0;
}

static int command(int fd, unsigned op, struct rm_status *s)
{
    struct rm_xfer x = {.op = op};

    if (ioctl(fd, RM_IOC_XFER, &x) < 0)
        return -1;
    *s = x.status;
    show(s);
    if (!(s->flags & RM_VALID) || s->result || (op == RM_QUERY && !s->boot)) {
        errno = EPROTO;
        return -1;
    }
    return 0;
}

static int bench(int fd)
{
    struct rm_status s;
    struct timespec pause = {.tv_nsec = 180000000};

    if (command(fd, RM_QUERY, &s))
        return -1;
    if (s.mode != RM_OFF) {
        errno = EBUSY;
        return -1;
    }
    if (command(fd, RM_PREPARE, &s) || command(fd, RM_ENABLE, &s) ||
        command(fd, RM_SET, &s) || command(fd, RM_HEARTBEAT, &s))
        return -1;
    const unsigned boot = s.boot, session = s.session;
    if (nanosleep(&pause, NULL) || command(fd, RM_QUERY, &s))
        return -1;
    if (s.boot != boot || s.session != session || s.mode != RM_OFF ||
        s.reason != RM_REASON_LINK_LOST || s.left || s.right || s.last != 3) {
        errno = EPROTO;
        return -1;
    }
    puts("PASS  zero-target bench: peer reported communication timeout");
    return 0;
}

int main(int argc, char **argv)
{
    const char *op = argc == 2 ? argv[1] : "status";
    int watch = !strcmp(op, "watch");
    int active = !strcmp(op, "query") || !strcmp(op, "bench");
    struct rm_status s;
    if (argc > 2 || (!active && !watch && strcmp(op, "status"))) {
        fprintf(stderr, "Usage: %s [status|watch|query|bench]\n", argv[0]);
        return 64;
    }
    int fd = open("/dev/robot_motion", (active ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0) {
        perror("/dev/robot_motion");
        return 1;
    }
    int ret = active ? (!strcmp(op, "query") ? command(fd, RM_QUERY, &s) : bench(fd))
                     : monitor(fd, watch);
    if (ret)
        perror(op);
    close(fd);
    return ret != 0;
}
