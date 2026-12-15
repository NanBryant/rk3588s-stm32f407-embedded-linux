
#define _DEFAULT_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>

#include "rkchar_ioctl.h"

#define DEVICE "/dev/rkchar0"
#define WRITERS 4
#define READERS 4
#define BYTES_PER_WRITER 10000
#define END_MARKER 0xff

struct reader_result {
    uint64_t count[WRITERS];
};

static void fail(const char *msg)
{
    perror(msg);
    exit(EXIT_FAILURE);
}

static int write_full(int fd, const void *buf, size_t len)
{
    const char *p = buf;

    while (len) {
        ssize_t n = write(fd, p, len);

        if (n < 0 && errno == EINTR)
            continue;

        if (n <= 0)
            return -1;

        p += n;
        len -= n;
    }

    return 0;
}

static int read_full(int fd, void *buf, size_t len)
{
    char *p = buf;

    while (len) {
        ssize_t n = read(fd, p, len);

        if (n < 0 && errno == EINTR)
            continue;

        if (n <= 0)
            return -1;

        p += n;
        len -= n;
    }

    return 0;
}

/* 多进程写入 */
static void writer_process(int id)
{
    int fd;
    char ch = 'A' + id;
    int i;

    alarm(60);

    fd = open(DEVICE, O_WRONLY);
    if (fd < 0)
        _exit(1);

    for (i = 0; i < BYTES_PER_WRITER; i++) {
        ssize_t n;

        do {
            n = write(fd, &ch, 1);
        } while (n < 0 && errno == EINTR);

        if (n != 1)
            _exit(2);
    }

    close(fd);
    _exit(0);
}

/* 多进程读取 */
static void reader_process(int result_fd,
                           int result_read_fd,
                           int control_fd)
{
    int fd;
    char ch;
    struct reader_result result = {0};

    close(result_read_fd);
    close(control_fd);

    alarm(60);

    fd = open(DEVICE, O_RDONLY);
    if (fd < 0)
        _exit(1);

    for (;;) {
        ssize_t n = read(fd, &ch, 1);

        if (n < 0 && errno == EINTR)
            continue;

        if (n != 1)
            _exit(2);

        if ((unsigned char)ch == END_MARKER)
            break;

        if (ch < 'A' || ch >= 'A' + WRITERS)
            _exit(3);

        result.count[ch - 'A']++;
    }

    close(fd);

    if (write_full(result_fd, &result, sizeof(result)) < 0)
        _exit(4);

    close(result_fd);
    _exit(0);
}

/* 检查子进程退出状态 */
static void wait_child(pid_t pid)
{
    int status;

    if (waitpid(pid, &status, 0) < 0)
        fail("waitpid");

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "Child process failed: %d\n", pid);
        exit(EXIT_FAILURE);
    }
}

int main(void)
{
    int control_fd;
    int result_pipe[2];
    int i, j;

    pid_t reader_pids[READERS];
    pid_t writer_pids[WRITERS];

    struct reader_result result;
    uint64_t total[WRITERS] = {0};

    char marker = (char)END_MARKER;
    __u32 fifo_length;

    alarm(60);

    printf("RKCHAR V7.0 CONCURRENT TEST\n");

    /* 清空FIFO，保证测试从空状态开始 */
    control_fd = open(DEVICE, O_RDWR);
    if (control_fd < 0)
        fail("open control");

    if (ioctl(control_fd, RKCHAR_IOC_CLEAR) < 0)
        fail("ioctl clear");

    if (pipe(result_pipe) < 0)
        fail("pipe");

    /* 启动4个读取进程 */
    for (i = 0; i < READERS; i++) {
        reader_pids[i] = fork();

        if (reader_pids[i] < 0)
            fail("fork reader");

        if (reader_pids[i] == 0) {
            reader_process(result_pipe[1],
                           result_pipe[0],
                           control_fd);
        }
    }

    close(result_pipe[1]);

    /* 启动4个写入进程 */
    for (i = 0; i < WRITERS; i++) {
        writer_pids[i] = fork();

        if (writer_pids[i] < 0)
            fail("fork writer");

        if (writer_pids[i] == 0) {
            close(result_pipe[0]);
            close(control_fd);
            writer_process(i);
        }
    }

    /* 等待所有写入进程完成 */
    for (i = 0; i < WRITERS; i++)
        wait_child(writer_pids[i]);

    puts("PASS: 4 concurrent writers");

    /*
     * 所有正常数据写入完成后发送结束标记。
     * 每个读取进程读取一个标记后退出。
     */
    for (i = 0; i < READERS; i++) {
        if (write_full(control_fd, &marker, 1) < 0)
            fail("write end marker");
    }

    close(control_fd);

    /* 等待读取进程完成 */
    for (i = 0; i < READERS; i++)
        wait_child(reader_pids[i]);

    puts("PASS: 4 concurrent readers");

    /* 汇总4个读取进程的数据统计 */
    for (i = 0; i < READERS; i++) {
        if (read_full(result_pipe[0],
                      &result, sizeof(result)) < 0)
            fail("read result");

        for (j = 0; j < WRITERS; j++)
            total[j] += result.count[j];
    }

    close(result_pipe[0]);

    /* 检查每个写入进程的数据是否完整 */
    for (i = 0; i < WRITERS; i++) {
        printf("Writer %c: %llu bytes\n",
               'A' + i,
               (unsigned long long)total[i]);

        if (total[i] != BYTES_PER_WRITER) {
            fprintf(stderr, "FAIL: data loss or duplication\n");
            return EXIT_FAILURE;
        }
    }

    puts("PASS: data integrity");

    /* 检查测试结束后FIFO是否为空 */
    control_fd = open(DEVICE, O_RDWR);
    if (control_fd < 0)
        fail("reopen control");

    if (ioctl(control_fd, RKCHAR_IOC_GET_LENGTH,
              &fifo_length) < 0)
        fail("get fifo length");

    close(control_fd);

    if (fifo_length != 0) {
        fprintf(stderr, "FAIL: FIFO not empty: %u\n",
                fifo_length);
        return EXIT_FAILURE;
    }

    puts("PASS: FIFO empty after test");
    puts("ALL TESTS PASSED");

    alarm(0);
    return EXIT_SUCCESS;
}
