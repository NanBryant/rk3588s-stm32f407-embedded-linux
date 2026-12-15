
#define _DEFAULT_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/wait.h>

#define DEVICE "/dev/rkchar0"
#define FIFO_SIZE 1024

static void fail(const char *msg)
{
    perror(msg);
    exit(EXIT_FAILURE);
}

static void wait_child(pid_t pid)
{
    int status;

    if (waitpid(pid, &status, 0) < 0)
        fail("waitpid");

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "Child test failed\n");
        exit(EXIT_FAILURE);
    }
}

static void test_select(int fd)
{
    fd_set rfds, wfds;
    struct timeval tv;
    char buf[FIFO_SIZE];
    char ch;
    int ret;

    /* 空FIFO不可读 */
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    tv.tv_sec = 0;
    tv.tv_usec = 100000;

    ret = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (ret != 0)
        fail("select empty read");

    /* 写入数据后应该可读 */
    if (write(fd, "S", 1) != 1)
        fail("write");

    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    tv.tv_sec = 0;
    tv.tv_usec = 100000;

    ret = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (ret != 1 || !FD_ISSET(fd, &rfds))
        fail("select readable");

    if (read(fd, &ch, 1) != 1 || ch != 'S')
        fail("read");

    /* 写满FIFO后不可写 */
    memset(buf, 'A', sizeof(buf));
    if (write(fd, buf, sizeof(buf)) != FIFO_SIZE)
        fail("fill FIFO");

    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    tv.tv_sec = 0;
    tv.tv_usec = 100000;

    ret = select(fd + 1, NULL, &wfds, NULL, &tv);
    if (ret != 0)
        fail("select full write");

    /* 读取一个字节后应该可写 */
    if (read(fd, &ch, 1) != 1)
        fail("read one byte");

    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    tv.tv_sec = 0;
    tv.tv_usec = 100000;

    ret = select(fd + 1, NULL, &wfds, NULL, &tv);
    if (ret != 1 || !FD_ISSET(fd, &wfds))
        fail("select writable");

    if (read(fd, buf, FIFO_SIZE - 1) != FIFO_SIZE - 1)
        fail("drain FIFO");

    puts("PASS: select read/write readiness");
}

static void test_poll_read_wakeup(int fd)
{
    int p[2];
    pid_t pid;
    char ready;
    int ret;

    if (pipe(p) < 0)
        fail("pipe");

    pid = fork();
    if (pid < 0)
        fail("fork");

    if (pid == 0) {
        struct pollfd pfd = {
            .fd = fd,
            .events = POLLIN
        };
        char ch;

        close(p[0]);

        if (write(p[1], "R", 1) != 1)
            _exit(1);

        ret = poll(&pfd, 1, 3000);

        if (ret <= 0 || !(pfd.revents & POLLIN))
            _exit(2);

        if (read(fd, &ch, 1) != 1 || ch != 'R')
            _exit(3);

        _exit(0);
    }

    close(p[1]);

    if (read(p[0], &ready, 1) != 1)
        fail("reader handshake");

    usleep(100000);

    if (write(fd, "R", 1) != 1)
        fail("wake reader");

    close(p[0]);
    wait_child(pid);

    puts("PASS: poll read wakeup");
}

static void test_poll_write_wakeup(int fd)
{
    int p[2];
    pid_t pid;
    char buf[FIFO_SIZE];
    char ch;
    char ready;
    int ret;

    memset(buf, 'A', sizeof(buf));

    if (write(fd, buf, sizeof(buf)) != FIFO_SIZE)
        fail("fill FIFO");

    if (pipe(p) < 0)
        fail("pipe");

    pid = fork();
    if (pid < 0)
        fail("fork");

    if (pid == 0) {
        struct pollfd pfd = {
            .fd = fd,
            .events = POLLOUT
        };

        close(p[0]);

        if (write(p[1], "W", 1) != 1)
            _exit(1);

        ret = poll(&pfd, 1, 3000);

        if (ret <= 0 || !(pfd.revents & POLLOUT))
            _exit(2);

        _exit(0);
    }

    close(p[1]);

    if (read(p[0], &ready, 1) != 1)
        fail("writer handshake");

    usleep(100000);

    if (read(fd, &ch, 1) != 1 || ch != 'A')
        fail("release FIFO space");

    close(p[0]);
    wait_child(pid);

    if (read(fd, buf, FIFO_SIZE - 1) != FIFO_SIZE - 1)
        fail("drain FIFO");

    for (int i = 0; i < FIFO_SIZE - 1; i++) {
        if (buf[i] != 'A') {
            fprintf(stderr, "FIFO data mismatch\n");
            exit(EXIT_FAILURE);
        }
    }

    puts("PASS: poll write wakeup");
}

int main(void)
{
    int fd;
    char buf[FIFO_SIZE];
    ssize_t n;

    signal(SIGALRM, SIG_DFL);
    alarm(12);

    fd = open(DEVICE, O_RDWR | O_NONBLOCK);
    if (fd < 0)
        fail("open device");

    /* 清理上一次测试可能残留的数据 */
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        ;

    if (n < 0 && errno != EAGAIN)
        fail("clear FIFO");

    puts("RKCHAR V5.0 TEST");

    test_select(fd);
    test_poll_read_wakeup(fd);
    test_poll_write_wakeup(fd);

    close(fd);
    alarm(0);

    puts("ALL TESTS PASSED");

    return 0;
}
