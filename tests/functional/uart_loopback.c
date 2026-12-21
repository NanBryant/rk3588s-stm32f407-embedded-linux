#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    /*
     * 测试数据包含空字节、换行符和流控字符，
     * 检查串口能否原样传输二进制数据。
     */
    const unsigned char tx[] = {
        0x55, 0xaa, 0x00, 0x0a,
        0x0d, 0x11, 0x13, 0xff
    };

    unsigned char rx[sizeof(tx)];
    struct termios old, cfg;
    size_t used = 0;
    int ret = 1;

    if (argc != 2) {
        fprintf(stderr, "用法 %s /dev/ttyS3\n", argv[0]);
        return 1;
    }

    /* 打开串口，并保存原来的串口配置 */
    int fd = open(argv[1], O_RDWR | O_NOCTTY);

    if (fd < 0 || tcgetattr(fd, &old) < 0) {
        perror(argv[1]);

        if (fd >= 0)
            close(fd);

        return 1;
    }

    /*
     * 原始模式，关闭回显和特殊字符转换。
     * cfmakeraw同时设置8数据位和无校验。
     */
    cfg = old;
    cfmakeraw(&cfg);

    /* 一个停止位，关闭硬件流控 */
    cfg.c_cflag &= ~(CSTOPB | CRTSCTS);

    /* 启用接收，忽略调制解调器控制线 */
    cfg.c_cflag |= CLOCAL | CREAD;

    /* 关闭软件流控 */
    cfg.c_iflag &= ~(IXON | IXOFF | IXANY);

    /*
     * VTIME的单位为0.1秒。
     * 没有收到数据时，单次read最多等待1秒。
     */
    cfg.c_cc[VMIN] = 0;
    cfg.c_cc[VTIME] = 10;

    /* 设置收发波特率，清除之前未读取的数据 */
    if (cfsetspeed(&cfg, B115200) < 0 ||
        tcsetattr(fd, TCSAFLUSH, &cfg) < 0) {
        perror("设置串口");
        goto out;
    }

    /* 发送测试数据 */
    ssize_t n = write(fd, tx, sizeof(tx));

    if (n != (ssize_t)sizeof(tx)) {
        fprintf(stderr, "发送失败，write返回%zd\n", n);
        goto out;
    }

    /*
     * 串口属于字节流设备。
     * 一次read可能只收到部分数据，
     * 因此需要累计接收直到收齐全部字节。
     */
    while (used < sizeof(rx)) {
        n = read(fd, rx + used, sizeof(rx) - used);

        if (n < 0) {
            perror("read");
            goto out;
        }

        if (n == 0) {
            fprintf(stderr, "接收超时，收到%zu/%zu字节\n",
                    used, sizeof(rx));
            goto out;
        }

        used += n;
    }

    /* 逐字节比较发送和接收的数据 */
    ret = memcmp(tx, rx, sizeof(tx)) != 0;

    puts(ret ? "FAIL 回环数据不一致" :
               "PASS 8字节全部一致");

out:
    /* 恢复测试前的串口配置 */
    if (tcsetattr(fd, TCSANOW, &old) < 0) {
        perror("恢复串口");
        ret = 1;
    }

    close(fd);

    return ret;
}