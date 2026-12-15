#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>

#define DEVICE "/dev/rkchar0"
#define FIFO_SIZE 1024

static void fail(const char *msg)
{
    perror(msg);
    exit(EXIT_FAILURE);
}

static void check_child(pid_t pid)
{
    int status;

    if (waitpid(pid, &status, 0) < 0)
        fail("waitpid");

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "Child process failed\n");
        exit(EXIT_FAILURE);
    }
}

/* 测试非阻塞读写 */
static void test_nonblock(void)
{
    int fd;
    char input[FIFO_SIZE];
    char output[FIFO_SIZE];
    char ch;
    ssize_t n;

    fd = open(DEVICE, O_RDWR | O_NONBLOCK);
    if (fd < 0)
        fail("open");

    errno = 0;
    n = read(fd, &ch, 1);

    if (n != -1 || errno != EAGAIN) {
        fprintf(stderr, "FAIL: empty FIFO read\n");
        exit(EXIT_FAILURE);
    }

    memset(input, 'A', sizeof(input));

    if (write(fd, input, sizeof(input)) != FIFO_SIZE) {
        fprintf(stderr, "FAIL: FIFO fill\n");
        exit(EXIT_FAILURE);
    }

    errno = 0;
    n = write(fd, "X", 1);

    if (n != -1 || errno != EAGAIN) {
        fprintf(stderr, "FAIL: full FIFO write\n");
        exit(EXIT_FAILURE);
    }

    if (read(fd, &ch, 1) != 1 || ch != 'A')
        fail("read one byte");

    if (write(fd, "B", 1) != 1)
        fail("write after read");

    if (read(fd, output, sizeof(output)) != FIFO_SIZE)
        fail("read FIFO");

    if (memcmp(output, input, FIFO_SIZE - 1) != 0 ||
        output[FIFO_SIZE - 1] != 'B') {
        fprintf(stderr, "FAIL: FIFO data integrity\n");
        exit(EXIT_FAILURE);
    }

    close(fd);
    puts("PASS: nonblocking read/write and FIFO integrity");
}

/* 测试空FIFO上的阻塞读取 */
static void test_blocking_read(void)
{
    int p[2];
    int fd;
    pid_t pid;
    char ready;
    char ch;

    if (pipe(p) < 0)
        fail("pipe");

    pid = fork();

    if (pid < 0)
        fail("fork");

    if (pid == 0) {
        close(p[0]);
        alarm(5);

        fd = open(DEVICE, O_RDONLY);
        if (fd < 0)
            _exit(1);

        write(p[1], "R", 1);

        if (read(fd, &ch, 1) != 1 || ch != 'R')
            _exit(2);

        close(fd);
        _exit(0);
    }

    close(p[1]);

    if (read(p[0], &ready, 1) != 1)
        fail("reader handshake");

    usleep(200000);

    fd = open(DEVICE, O_WRONLY);
    if (fd < 0)
        fail("open writer");

    if (write(fd, "R", 1) != 1)
        fail("wake reader");

    close(fd);
    close(p[0]);

    check_child(pid);

    puts("PASS: blocking read and wakeup");
}

/* 测试满FIFO上的阻塞写入 */
static void test_blocking_write(void)
{
    int p[2];
    int fd;
    pid_t pid;
    char ready;
    char input[FIFO_SIZE];
    char output[FIFO_SIZE];
    char ch;
    ssize_t n;
    int i;

    memset(input, 'A', sizeof(input));

    fd = open(DEVICE, O_WRONLY);
    if (fd < 0)
        fail("open");

    if (write(fd, input, sizeof(input)) != FIFO_SIZE)
        fail("fill FIFO");

    close(fd);

    if (pipe(p) < 0)
        fail("pipe");

    pid = fork();

    if (pid < 0)
        fail("fork");

    if (pid == 0) {
        close(p[0]);
        alarm(5);

        fd = open(DEVICE, O_WRONLY);
        if (fd < 0)
            _exit(1);

        write(p[1], "W", 1);

        n = write(fd, "W", 1);

        close(fd);
        _exit(n == 1 ? 0 : 2);
    }

    close(p[1]);

    if (read(p[0], &ready, 1) != 1)
        fail("writer handshake");

    usleep(200000);

    fd = open(DEVICE, O_RDONLY);
    if (fd < 0)
        fail("open reader");

    if (read(fd, &ch, 1) != 1 || ch != 'A')
        fail("release FIFO space");

    check_child(pid);

    if (read(fd, output, sizeof(output)) != FIFO_SIZE)
        fail("read remaining FIFO");

    for (i = 0; i < FIFO_SIZE - 1; i++) {
        if (output[i] != 'A') {
            fprintf(stderr, "FAIL: FIFO order\n");
            exit(EXIT_FAILURE);
        }
    }

    if (output[FIFO_SIZE - 1] != 'W') {
        fprintf(stderr, "FAIL: blocking writer data\n");
        exit(EXIT_FAILURE);
    }

    close(fd);
    close(p[0]);

    puts("PASS: blocking write and wakeup");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    alarm(15);

    printf("RKCHAR V4.0 TEST\n");

    test_nonblock();
    test_blocking_read();
    test_blocking_write();

    puts("ALL TESTS PASSED");

    return 0;
}