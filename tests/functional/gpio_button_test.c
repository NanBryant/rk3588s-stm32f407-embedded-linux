
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <glob.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#define INPUT_NAME "RK3588S GPIO Button"

int main(void)
{
    glob_t paths;
    char name[256];
    int fd = -1;
    size_t i;

    printf("GPIO BUTTON INPUT TEST\n");
    printf("Searching input device: %s\n", INPUT_NAME);

    /* 自动查找对应的event设备 */
    if (glob("/dev/input/event*", 0, NULL, &paths) != 0) {
        fprintf(stderr, "No input event device found\n");
        return EXIT_FAILURE;
    }

    for (i = 0; i < paths.gl_pathc; i++) {
        int tmp = open(paths.gl_pathv[i], O_RDONLY | O_CLOEXEC);

        if (tmp < 0)
            continue;

        memset(name, 0, sizeof(name));

        if (ioctl(tmp, EVIOCGNAME(sizeof(name)), name) >= 0 &&
            strcmp(name, INPUT_NAME) == 0) {
            fd = tmp;
            printf("Found device: %s\n", paths.gl_pathv[i]);
            break;
        }

        close(tmp);
    }

    globfree(&paths);

    if (fd < 0) {
        fprintf(stderr, "GPIO button input device not found\n");
        return EXIT_FAILURE;
    }

    printf("Waiting for button events...\n");
    printf("Press and release the physical button.\n");

    while (1) {
        struct input_event ev;
        ssize_t n = read(fd, &ev, sizeof(ev));

        if (n < 0) {
            if (errno == EINTR)
                continue;

            perror("read");
            break;
        }

        if (n != sizeof(ev)) {
            fprintf(stderr, "Incomplete input event\n");
            continue;
        }

        if (ev.type == EV_KEY && ev.code == KEY_ENTER) {
            if (ev.value == 1)
                printf("BUTTON PRESSED\n");
            else if (ev.value == 0)
                printf("BUTTON RELEASED\n");
            else
                printf("BUTTON REPEAT\n");
        }
    }

    close(fd);
    return EXIT_SUCCESS;
}
