# STM32F407VET6串口应答固件

默认目标 `UART_Peer` 只负责和香橙派交换 PING/ECHO 测试报文。上电后等待请求，没有开机提示字符串。程序只初始化系统时钟、SysTick、GPIOA和USART1，未接入电机驱动、PWM或USART2。

## 1. 在Windows上编译

1. 将整个仓库放到短路径，例如`D:\\rk_uart`。根目录下的`common`和`firmware`要并列。Keil直接引用`../../../common/uart_frame.c`，单独拷走工程目录会找不到共用协议。
2. 用KeilµVision打开`firmware/stm32f407/uart_peer/uart_peer.uvprojx`。目标芯片是STM32F407VE，使用C99和Arm Compiler 5.06。工程沿用了旧工程的编译器设置，已包含所需的启动文件、CMSIS和STM32F4 HAL源码。无需重新生成CubeMX代码。
3. 按F7编译。若提示找不到编译器，先查看Options for Target中的ARM Compiler版本。已安装Compiler 6的电脑可选用该版本，并为启动文件选择兼容旧语法的Arm汇编器。本次使用 Keil ARMCC 5.06 update 5 (build 528) 全量重建，零错误、零警告。
4. 确认编译结果为0 Errors。若提示找不到uart_frame.h，检查解压后的目录层级。若找不到器件或烧录算法，核对STM32F4xx_DFP和目标型号。

### 无动力运动测试目标

`Motion_Bench` 单独定义 `MOTION_BENCH`，输出 `Objects/Motion_Bench/motion_bench.hex`。它保留原有应答功能，增加启动标识、会话、目标值、心跳和超时归零。它会使用芯片 RNG，初始化失败时拒绝使能。没有接入电机或 PWM。默认目标的输出仍为 `Objects/uart_peer.hex`。两份固件不能混用。见[协议和故障测试](../../../docs/architecture/motion_bench.md)。

**要保留无动力台架功能，请在本仓库的工程中选中 `Motion_Bench`。** F7 仅编译，F8 会将当前目标下载到芯片。默认 `UART_Peer` 下载后仍能通过 PING/ECHO，但会忽略运动 QUERY。已通过测试的板子无需再次下载。复测用 `motion_status /dev/ttyS3`，核对 `bench=1`、非零启动标识和空闲时的 `mode=0`。参见[板测报告](../../../docs/test_reports/opi_validation.md)。

## 2. 下载与复位

烧录将替换芯片里正在运行的程序。若仍需旧固件，请先保留可重新烧录的原始固件或备份Flash。测试期间断开电机动力和驱动板，避免复位时外设误动作。

使用ST-Link时，在Options for Target的Debug页选择ST-Link Debugger，进入Settings选择SW。确认能识别芯片，并核对Flash Download中选中了适配F407VE的512KiB片内Flash算法，起始地址为0x08000000。按F8下载，完成后复位并使程序持续运行。调试时若停在main入口，先点Run。

## 3. 断电接线

使用Orange Pi 5 Pro上已完成回环测试的UART3_M2。以下数字指40针排针的物理脚号。先关闭香橙派并断开两块板的供电，包括可能通过调试器引入的供电。拔掉Pin37与Pin40之间的短接线。先确认PA9和PA10没有被板载USB、USB转串口或其他外设占用，再按表接线。

| Orange Pi 5 Pro | STM32F407VET6 | 作用 |
|---|---|---|
| Pin40，UART3_TX | PA10，USART1_RX | 香橙派发送请求 |
| Pin37，UART3_RX | PA9，USART1_TX | STM32返回应答 |
| Pin39，GND | GND | 建立共同的电平参考 |

两板各自正常供电，只接上表三根线。使用3.3V逻辑电平，勿连接两板之间的3.3V或5V电源脚，不接RS-232电平。若STM32板使用USB供电，特别注意PA9也可以用作USB的VBUS检测脚，应先核对具体板卡电路。不要把两个发送端直接并在一起。

## 4. 在香橙派上验证

当前源码 `Core/Src/main.c` 的 `LINK_BAUD` 为 **921600**，8N1，无流控。早期 115200 联调使用的是当时相同波特率的固件。先确认板上版本与接线，再使用 `make uart` 构建的程序。先发一个PING，匹配到同序号PONG才继续。

```bash
sudo ./uart_link_test /dev/ttyS3 921600 peer 1 &&
sudo ./uart_link_test /dev/ttyS3 921600 peer 1000
```

第一条命令发送的序号从0开始。可以用逻辑分析仪对照下表，表中是十六进制字节，不是ASCII字符串。

| 方向 | 帧内容 |
|---|---|
| 香橙派发PING | `AA 55 01 01 00 00 44 C5` |
| STM32回PONG | `AA 55 01 81 00 00 1E FE` |

第二条命令交替发送500个PING和500个ECHO_REQ，覆盖0至64字节的载荷和序号回绕。正常结果如下。

```text
TX=1000 matched=1000 timeout=0 unexpected=0
CRC=0 length=0 version=0 expired=0 pending=0
PASS  peer
```

第一帧超时就会停止。没有回包时先查线序、供电和复位状态，不用重复修改设备树。收到自己的请求时，先检查回环短接线是否还在。不要只改Linux端的速率，固件中的LINK_BAUD也必须同步修改并重新下载。

## 5. 看懂代码与排错

- `Core/Src/main.c`配置内部HSI和PLL，系统时钟84MHz，APB2为84MHz，APB1为42MHz。USART1使用PA9、PA10的AF7功能。接收中断只读取状态、数据与时间戳，并把数据放入环形队列。队列有256个位置，实际可用255个。
- `Core/Src/uart_peer.c`在主循环中逐字节调用共用解析器。收到合法PING时回复PONG，收到ECHO_REQ时保留原始载荷并切换为ECHO_REPLY。每次都沿用原序号，重新计算CRC。响应帧、未知类型和非空PING不触发回复。
- USART1中断直接读取SR和DR，不要再并用HAL_UART_Receive_IT或HAL_UART_IRQHandler读取同一个USART。硬件报错或队列溢出后丢弃不连续的数据，等待下一次请求重新同步。
- 半帧空闲50ms后尝试恢复。应答在主循环里调用HAL_UART_Transmit，最长等待30ms，期间仍可接收中断。Linux每次只发一个请求并等待应答，整笔请求期限为200ms。

排错时在Keil的Watch中查看以下变量。避免在逐字节中断里设断点，暂停处理器可能导致串口溢出和Linux超时。

| 观察项 | 说明 |
|---|---|
| link_stats.ready | 初始化完成后为1 |
| link_stats.init_error | 0正常，1表示HAL初始化失败，2表示振荡器或PLL失败，3表示总线时钟失败，4表示串口初始化失败 |
| link_stats.rx_bytes | 合法采入的字节数。第一次PING正常接收后应增加8 |
| link_stats.overrun、line_errors、overflow | 分别记录硬件溢出、线路错误和软件队列满 |
| peer.ping、peer.echo、peer.sent | 收到的有效请求及成功发出的应答数，复位后累计 |
| peer.ignored、peer.rx.bad_crc、peer.tx_errors | 无需回复的报文、CRC错误和发送失败次数 |

## 6. 可选的主机单元测试

在 Ubuntu 项目根目录执行 `make check`，覆盖帧解析、Linux 伪终端收发、固件应答和周期程序的故障恢复。所有通信停留在主机上。

## 源码与资料

工程使用 STM32F407VE 对应的 Keil 目标配置和厂商依赖。启动文件的栈调整为4KiB。CMSIS、STM32F4器件文件和HAL保留各自的版权声明与许可文件。编译时共用仓库中的协议源文件。

- [STM32F407VE数据手册DS8626](https://www.st.com/resource/en/datasheet/stm32f407ve.pdf)，核对PA9、PA10的复用功能。
- [STM32F4参考手册RM0090](https://www.st.com/resource/en/reference_manual/dm00031020-stm32f405-415-stm32f407-417-stm32f427-437-and-stm32f429-439-advanced-arm-based-32-bit-mcus-stmicroelectronics.pdf)，参见USART状态寄存器与错误清除流程。
- [Orange Pi 5 Pro用户手册](https://www.rcscomponents.kiev.ua/datasheets/OrangePi_5_Pro_RK3588S_User%20Manual.pdf)，参见40pin UART测试表中的UART3_M2。
