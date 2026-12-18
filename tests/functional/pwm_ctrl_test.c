#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* PWM驱动提供的占空比控制接口 */
#define DUTY_PATH "/sys/bus/platform/devices/pwm-control/duty_percent"

/* 记录程序收到的退出信号 */
static volatile sig_atomic_t stopped;

/* 信号处理函数只设置标志，关闭PWM交给主程序处理 */
static void on_signal(int sig)
{
    stopped = sig;
}

/*
 * 读取驱动当前记录的占空比，
 * 检查实际返回值是否符合预期。
 */
static int check_duty(int fd, unsigned int expected)
{
    char buf[32], want[16];

    /* 驱动返回的数据格式为数字加换行符 */
    int len = snprintf(want, sizeof(want), "%u\n", expected);

    /* 从文件起始位置读取最新数据 */
    ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);

    if (n < 0) {
        perror("读取占空比");
        return -1;
    }

    buf[n] = '\0';

    /* 检查返回的数据长度和内容 */
    if (n != len || memcmp(buf, want, len) != 0) {
        fprintf(stderr, "期望%u%%，实际读到 [%s]\n",
                expected, buf);
        return -1;
    }

    return 0;
}

/*
 * 执行一次测试。
 *
 * input：写入驱动的数据
 * expected_err：预期的错误码，0表示正常写入
 * expected_duty：操作完成后预期的占空比
 */
static int run_case(int fd, const char *input, int expected_err,
                    unsigned int expected_duty)
{
    size_t len = strlen(input);

    /* 将测试数据写入驱动 */
    ssize_t n = pwrite(fd, input, len, 0);

    /* 保存系统调用返回的错误码 */
    int err = n < 0 ? errno : 0;

    /* 检查错误类型和实际写入长度 */
    if (err != expected_err ||
        (n >= 0 && (size_t)n != len)) {

        fprintf(stderr,
                "写入%s，返回%zd，errno=%d，预期errno=%d\n",
                input, n, err, expected_err);

        return -1;
    }

    /* 即使非法输入被拒绝，也需要检查原来的值是否保留 */
    if (check_duty(fd, expected_duty) < 0)
        return -1;

    printf("[PASS] 输入=%-3s  %s  回读=%u%%\n",
           input, err ? "已拒绝" : "已接受",
           expected_duty);

    return 0;
}

int main(void)
{
    /*
     * 测试用例表。
     * 最后一组正常输入设置为50%，
     * 后续非法输入都应该保持这个值不变。
     */
    static const struct {
        const char *input;
        int error;
        unsigned int duty;
    } cases[] = {
        {"0",    0,        0},
        {"1",    0,        1},
        {"25",   0,       25},
        {"50",   0,       50},
        {"75",   0,       75},
        {"100",  0,      100},
        {"50",   0,       50},

        {"101",  ERANGE,  50},
        {"150",  ERANGE,  50},
        {"-1",   EINVAL,  50},
        {"abc",  EINVAL,  50},
        {"50x",  EINVAL,  50},
    };

    int fd;
    int failed = 0;

    /* 处理Ctrl+C、终止信号和终端断开 */
    if (signal(SIGINT, on_signal) == SIG_ERR ||
        signal(SIGTERM, on_signal) == SIG_ERR ||
        signal(SIGHUP, on_signal) == SIG_ERR) {

        perror("注册信号处理函数");
        return 1;
    }

    /* 以读写方式打开PWM控制接口 */
    fd = open(DUTY_PATH, O_RDWR);

    if (fd < 0) {
        perror(DUTY_PATH);
        return 1;
    }

    /* 初始值不是0时退出，避免接管正在工作的设备 */
    if (check_duty(fd, 0) < 0) {
        close(fd);
        return 1;
    }

    /* 依次执行所有测试用例 */
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {

        if (stopped)
            break;

        if (run_case(fd, cases[i].input,
                     cases[i].error, cases[i].duty)) {

            failed = 1;
            break;
        }

        /* 每个非零有效档保持1秒，方便观察LED亮度 */
        if (!stopped && !cases[i].error && cases[i].duty)
            sleep(1);
    }

    /*
     * 无论正常结束、测试失败还是收到退出信号，
     * 都尝试关闭PWM并检查返回值。
     */
    if (run_case(fd, "0", 0, 0)) {
        fprintf(stderr, "关闭未确认，请检查PWM13！\n");
        failed = 1;
    }

    close(fd);

    if (failed)
        return 1;

    if (stopped) {
        puts("测试中断，已回读0%");
        return 128 + stopped;
    }

    puts("全部通过，已回读0%");

    return 0;
}
