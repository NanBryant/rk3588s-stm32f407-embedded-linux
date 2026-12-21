# 6.11 UART3用户态收发

本次在协议v1和Linux串口之间增加收发层。前一阶段已经验证了内存中的编解码。本次把编码后的字节写入串口，再将实际读到的字节交给同一个解析器。继续使用普通UART，不修改设备树或内核配置。

## 代码位置

| 文件 | 作用 |
|---|---|
| `userspace/uart/uart_port.h` | 定义串口实例和收发接口 |
| `userspace/uart/uart_port.c` | 配置8N1、收发二进制帧、处理超时、退出时恢复设置 |
| `tests/functional/uart_link_test.c` | 在开发板上测试物理回环或对端应答 |
| `tests/functional/uart_pty_test.c` | 在Linux伪终端中验证分段读取、校验失败、恢复和超时 |

沿用上一步的`common/uart_frame.h`和`common/uart_frame.c`，这两个文件无改动。以下编译命令都从项目根目录执行，生成物统一放在已忽略的`build/`中。

## 一帧数据怎样收发

1. `uart_port_open()`保存原串口设置，打开非阻塞模式，配置8N1，关闭终端回显、字符转换和软硬件流控。这样0x00、0x0D、0x11、0x13等字节都可直接传输。只在刚打开时清空旧输入，之后每次请求都保留已到达的数据。
2. `uart_deadline_ms(200)`计算这次请求的截止时间。发送和接收共用这一个时间，收到杂讯时也不会无限延长等待。
3. `uart_send_frame()`调用`uart_encode()`组帧，等待串口可写。如果72字节只写入了前20字节，下一次就从第21字节继续。成功表示整帧已提交给内核。
4. `uart_receive()`等待可读，再把`read()`的实际返回长度交给`uart_rx_feed()`。例如第一次读到3字节，第二次读到5字节，解析器可以将其拼成8字节的PING。同一次读取也可能交付多条有效帧。
5. `check_frame()`负责判断收到的帧能否完成当前请求。回环模式要求类型、序号、长度和内容与请求一致。对端模式要求PING对应PONG、ECHO_REQ对应ECHO_REPLY，同时核对序号和载荷。只允许一个请求等待应答。
6. `uart_port_close()`恢复打开前的设置并释放串口。测试程序捕获Ctrl+C后也走这条退出路径。

半帧在50ms内没有新字节时，程序调用`uart_rx_expire()`，尝试从残留数据中找回后续完整帧。单次请求超过200ms则结束测试。这两个值只用于首轮联调。115200档传输最长72字节约需6.25ms，测试给Linux调度和分段读取留出了余量。

## 开发板回环

保持上一阶段已验证的UART3 TX和RX短接，断开该串口上的其他设备。使用此前已通过测试的串口节点，默认示例为`/dev/ttyS3`。先关闭其他使用该串口的程序。

### 在 Ubuntu 虚拟机中交叉编译

在项目根目录执行 `make -j2 uart`。将生成的 `build/uart/arm64/uart_link_test` 放到开发板的测试目录，核对设备和接线后再运行。回环、双板测试使用不同接线，同一时刻仅运行一个串口程序。

### 在Orange Pi上执行

```bash
cd /data/study/study1
sudo ./uart_link_test /dev/ttyS3 115200 loopback 1000 &&
sudo ./uart_link_test /dev/ttyS3 921600 loopback 1000
```

每档共发送1000个请求，包括500次PING和500次ECHO_REQ。ECHO载荷长度在64到0字节间循环，长帧含0x00、换行、流控字符和帧头序列AA 55。序号从0递增，255之后回到0。两档都应看到以下结果。

```text
TX=1000 matched=1000 timeout=0 unexpected=0
CRC=0 length=0 version=0 expired=0 pending=0
PASS  loopback
```

| 输出 | 含义和排查方向 |
|---|---|
| TX、matched | 已完整提交的请求数与已匹配的返回帧数。二者都应等于指定次数 |
| timeout | 第一次超时即停止。若第一帧就超时，先核对串口节点、短接线和是否有其他程序在读 |
| unexpected | 收到了协议有效但内容、类型或序号不符的帧，或同一请求重复收到响应 |
| CRC、length、version | CRC错误、长度超限、版本不符。先核对通信模式和串口配置 |
| expired、pending | 清理半帧的次数、退出时缓存中尚未解析的字节数 |

接收器在发现损坏帧后尝试重新同步。即使后续应答匹配，出现上述错误也会使整轮测试失败。回环测试通过可以确认这些样本在当前接线和速率下能正确收回。

## 可选的虚拟机自测

没有连接开发板时可用本机GCC测试串口接口。伪终端会核对真实写出的PING，模拟分段PONG、原帧回送、坏CRC、连续响应、错误长度和无应答，最后检查串口配置是否恢复。

```bash
mkdir -p build
gcc -std=c11 -O2 -Wall -Wextra -Werror -Icommon -Iuserspace/uart \
    common/uart_frame.c userspace/uart/uart_port.c \
    tests/functional/uart_pty_test.c -lutil -o build/uart_pty_test &&
./build/uart_pty_test
```

伪终端不模拟物理波特率，只验证Linux收发逻辑。

## 已验证的双板配置

调试固件当前采用 921600、8N1。拆除回环连接并接好双板后，可用 `./uart_link_test /dev/ttyS3 921600 peer 1` 验证单次 PING。详情见 [固件工程](../../firmware/stm32f407/uart_peer/README.md)和[测试记录](../test_reports/uart_peer_bench.md)。
