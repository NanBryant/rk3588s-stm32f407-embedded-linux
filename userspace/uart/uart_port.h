#ifndef RK_UART_PORT_H
#define RK_UART_PORT_H

#include <stdint.h>
#include <termios.h>

#include "uart_frame.h"

/* 每个串口保留一个实例。同一实例由一个线程负责收发。 */
struct uart_port {
    int fd;
    struct termios saved;
    struct uart_rx rx;        /* 未收完的帧和解析错误计数 */
    int64_t idle_ns;          /* 半帧的空闲截止时间 */
};

/* 下面的操作成功返回0，失败返回-1并设置errno。 */
int uart_port_open(struct uart_port *port, const char *path, unsigned baud);
/* 仅接受本平台的 ttyS3 或测试用的 Unix98 PTY 从端。 */
int uart_bench_open(struct uart_port *port, const char *path);
int uart_port_close(struct uart_port *port);

/* 根据单调时钟生成绝对截止时间，失败返回-1。一次请求只计算一次。 */
int64_t uart_deadline_ms(int timeout_ms);

/* 发完指整帧已提交给内核。串口线上是否传完需要结合接收结果判断。 */
int uart_send_frame(struct uart_port *port, const struct uart_frame *frame,
                    int64_t deadline_ns);

/*
 * 处理一次读取或一次半帧清理。只对完整且CRC正确的帧调用回调。
 * 每次可能回调零次或多次。等待特定响应时，沿用原截止时间继续接收。
 */
int uart_receive(struct uart_port *port, int64_t deadline_ns,
                 uart_frame_fn on_frame, void *ctx);

#endif
