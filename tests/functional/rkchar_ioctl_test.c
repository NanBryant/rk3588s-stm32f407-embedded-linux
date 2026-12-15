
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>

#include "rkchar_ioctl.h"

#define DEVICE "/dev/rkchar0"
#define FIFO_SIZE 1024

static void fail(const char *msg)
{
    perror(msg);
    exit(EXIT_FAILURE);
}

int main(void)
{
    int fd;
    __u32 capacity;
    __u32 length;
    char data[FIFO_SIZE];
    char output[8];

    fd = open(DEVICE, O_RDWR | O_NONBLOCK);
    if (fd < 0)
        fail("open");

    printf("RKCHAR V6.0 IOCTL TEST\n");

    /* 清空设备，保证初始状态 */
    if (ioctl(fd, RKCHAR_IOC_CLEAR) < 0)
        fail("CLEAR");

    /* 查询FIFO容量 */
    if (ioctl(fd, RKCHAR_IOC_GET_CAPACITY, &capacity) < 0)
        fail("GET_CAPACITY");

    printf("FIFO capacity: %u\n", capacity);

    if (capacity != FIFO_SIZE) {
        fprintf(stderr, "FAIL: capacity mismatch\n");
        return EXIT_FAILURE;
    }

    /* 查询初始数据长度 */
    if (ioctl(fd, RKCHAR_IOC_GET_LENGTH, &length) < 0)
        fail("GET_LENGTH");

    if (length != 0) {
        fprintf(stderr, "FAIL: initial length\n");
        return EXIT_FAILURE;
    }

    /* 写入测试数据 */
    if (write(fd, "hello", 5) != 5)
        fail("write");

    if (ioctl(fd, RKCHAR_IOC_GET_LENGTH, &length) < 0)
        fail("GET_LENGTH");

    if (length != 5) {
        fprintf(stderr, "FAIL: length after write\n");
        return EXIT_FAILURE;
    }

    printf("FIFO length after write: %u\n", length);

    /* 读取两个字节 */
    if (read(fd, output, 2) != 2)
        fail("read");

    if (memcmp(output, "he", 2) != 0) {
        fprintf(stderr, "FAIL: read data\n");
        return EXIT_FAILURE;
    }

    /* 再次查询剩余长度 */
    if (ioctl(fd, RKCHAR_IOC_GET_LENGTH, &length) < 0)
        fail("GET_LENGTH");

    if (length != 3) {
        fprintf(stderr, "FAIL: length after read\n");
        return EXIT_FAILURE;
    }

    printf("FIFO length after read: %u\n", length);

    /* 填满FIFO */
    memset(data, 'A', sizeof(data));

    if (write(fd, data, sizeof(data)) != FIFO_SIZE - 3) {
        fprintf(stderr, "FAIL: FIFO fill\n");
        return EXIT_FAILURE;
    }

    if (ioctl(fd, RKCHAR_IOC_GET_LENGTH, &length) < 0)
        fail("GET_LENGTH");

    if (length != FIFO_SIZE) {
        fprintf(stderr, "FAIL: full FIFO length\n");
        return EXIT_FAILURE;
    }

    /* 清空FIFO */
    if (ioctl(fd, RKCHAR_IOC_CLEAR) < 0)
        fail("CLEAR");

    if (ioctl(fd, RKCHAR_IOC_GET_LENGTH, &length) < 0)
        fail("GET_LENGTH");

    if (length != 0) {
        fprintf(stderr, "FAIL: clear failed\n");
        return EXIT_FAILURE;
    }

    puts("PASS: ioctl capacity query");
    puts("PASS: ioctl length query");
    puts("PASS: ioctl clear");
    puts("PASS: FIFO state consistency");

    /* 测试未知命令 */
    errno = 0;

    if (ioctl(fd, _IO(RKCHAR_IOC_MAGIC, 0x7f)) != -1 ||
        errno != ENOTTY) {
        fprintf(stderr, "FAIL: unsupported ioctl\n");
        return EXIT_FAILURE;
    }

    puts("PASS: unsupported ioctl handling");

    close(fd);

    puts("ALL TESTS PASSED");

    return EXIT_SUCCESS;
}
