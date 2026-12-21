# RK3588S + STM32F407 嵌入式 Linux 驱动与 BSP

在 Orange Pi 5 Pro 上完成 MPU6500 六轴采集、UART3 双板通信和 SPI0 外部回环。项目覆盖设备树适配、内核驱动、用户态工具、STM32 固件及 Buildroot 系统集成，重点解决采样数据的逐层核对和周期通信超时定位。

[快速验证](#快速验证) · [驱动实现](#驱动实现) · [实板测试](#实板测试) · [系统构建](docs/test_reports/bsp_release.md) · [硬件与设备树](bsp/dts/README.md)

## 系统结构

```mermaid
flowchart LR
    IMU["MPU6500"] -->|"I²C1 · DRDY"| IIO["rk_mpu6500 · IIO"]
    IIO -->|"带时间戳的扫描帧"| Capture["采集与离线回放"]
    App["motionctl"] <-->|"ioctl · poll"| Misc["robot_motion"]
    Misc <-->|"read · write"| Bridge["motion_bridge"]
    Bridge <-->|"UART3 · 921600 8N1"| MCU["STM32F407 · USART1"]
    Test["spidev / rk_spi_loop"] <-->|"SPI0_M2"| Loop["MOSI ↔ MISO"]
```

Linux 端通过标准子系统管理外设。STM32 端使用接收中断和环形队列处理报文，在内存中维护会话、目标值与通信期限。两端共用帧编解码和 CRC-16 实现。

| 平台 | 配置 | 验证范围 |
|---|---|---|
| Orange Pi 5 Pro | RK3588S，8 GB，Ubuntu 22.04，Linux `5.10.160-rockchip-rk3588` | 设备树、模块绑定、传感器中断、双板收发和 SPI 回环 |
| STM32F407VET6 | Keil MDK，ARMCC 5.06，USART1 | PING/ECHO、会话状态机、心跳及超时处理 |
| ARM64 QEMU | Linux `5.10.160-rkbench1`，Buildroot 2025.02.21 | 启动镜像、模块装卸、进程异常与服务重启 |

## 实板测试

| 项目 | 测试条件 | 结果与记录 |
|---|---|---|
| MPU6500 连续采集 | 100 Hz，30 分钟 | 180,312 帧，实测 100.17 Hz，间隔标准差 23 μs。中断、线程、推送与文件帧数一致。[采集记录](docs/test_reports/driver_logs/iio-long-20261220.txt) |
| UART3 周期通信 | 921600 bit/s，每帧 72 字节，100 Hz，30 分钟。暂停 hostapd 失败重试，收发进程绑定 CPU6 | 180,000 个周期全部在 10 ms 内完成，计划时刻到完成的 P99.9 为 3.485 ms，最大 8.779 ms。[对照实验](docs/test_reports/timing_20261220.md) |
| SPI0 外部回环 | 模式 0 和 3，请求 0.5、1、4、8 MHz，覆盖 1～4,096 字节的 17 种长度 | 用户态与内核客户端合计 2,227 帧，每个方向 816,130 字节，错误和超时均为 0。[统计与日志](docs/test_reports/spi_20261221.md) |
| 双板会话 | 连续三轮零目标会话，各轮静默 180 ms 后查询 | 三轮均读回 OFF、通信超时原因码和零目标，驱动释放控制权。[实板记录](docs/test_reports/opi_validation.md) |

### 一次 10 ms 超期排查

第一次 30 分钟测试中，发出的 178,868 帧全部收到正确应答，但 180,000 个计划周期中有 1,132 次跳过、75 次迟到。为区分调度和链路耗时，收发工具分别记录计划时刻、实际唤醒、提交完成和收到应答的时间。

七轮短测中有 85 次异常决策，其中 84 次与 hostapd 失败重试日志相距不超过 15 ms。暂停重试后，先保持进程可在全部 CPU 上运行，再只将收发进程绑定到 CPU6。两次 30 分钟对照中，未准时周期从 29 次降到 0 次。两轮均使用普通调度策略，串口中断仍由 CPU0 处理。[逐周期统计与计算方法](docs/test_reports/timing_20261220.md)

## 快速验证

在 Linux 主机安装 GCC、GNU Make 和 Python 3。下面的命令使用本地伪终端、固件状态机和归档的 SPI 实板记录，开发板可以离线。

```bash
git clone https://github.com/NanBryant/rk3588s-embedded-linux.git
cd rk3588s-embedded-linux
make -j2 check uart-native
```

单独复核某一条路径时，在仓库根目录执行对应命令。

| 命令 | 检查内容 |
|---|---|
| `make check-mpu` | IIO 帧布局、时间戳、残帧及采样统计 |
| `make check-motion` | 会话、丢包、超时、复位和迟到应答 |
| `make check-uart-timing` | 逐周期记账、截止时间、异常记录和串口计数器回绕 |
| `make check-spi` | 收发校验、短传输和超时处理，复算实板传输数量及长度分布 |

## 驱动实现

- **MPU6500** 通过 regmap 批量读取 14 字节寄存器，跳过温度字段，将六轴数据和单调时间戳写入 IIO 触发缓冲区。驱动提供中断、线程、读错误和推送计数，采集工具支持原始帧回放。[驱动源码](drivers/iio/mpu6500/rk_mpu6500.c) · [诊断接口](docs/test_reports/mpu6500.md)
- **双板通信** 将控制请求和串口转发拆成两个 misc 设备。内核用互斥锁串行化事务，结合等待队列、80 ms 应答期限和事务标识拒绝迟到回复。转发进程独占 TTY，退出时由驱动回收会话。[驱动源码](drivers/motion/device.c) · [接口与并发设计](docs/driver_design/robot_motion.md) · [串口协议](docs/architecture/uart_protocol_v1.md)
- **SPI0** 用户态和内核客户端使用同一组测试向量，记录首个不匹配字节和实际传输长度，测试后恢复 spidev 绑定。虚拟控制器覆盖短传输、超时、I/O 错误和并发请求。[客户端源码](drivers/spi/rk_spi_loop.c) · [接线与复测](docs/hardware/spi0_loopback.md)
- **GPIO 与字符设备** 按键驱动通过 GPIO 描述符获取中断，使用延迟工作消抖并上报 Input 事件。字符设备通过 kfifo、等待队列与 poll 支持并发读写。[GPIO 按键](drivers/gpio_button/gpio_button.c) · [字符设备](drivers/char_fifo/rkchar.c)

## BSP 构建与启动

使用 Arm GNU 11.2.1，从固定厂商内核提交导出源码，依次应用板级补丁，通过 Kconfig/Kbuild 集成五个模块。构建脚本逐项核对模块版本和导入符号 CRC，Buildroot 外部树负责打包驱动、工具和启动服务。

完成[构建环境配置](docs/BSP_ENVIRONMENT.md)后执行以下命令。ARM64 QEMU 直接加载本次构建的 Image 和 initramfs，测试结束后自动关机。

```bash
JOBS=4 make bsp
make check-bsp
```

独立目录复编的 Image、两份 DTB、两个 overlay、内核配置和五个模块共 11 项摘要一致。交付镜像在 QEMU 10.2.1 连续启动三次，完成驱动装卸、故障注入和服务重启。[构建过程与启动日志](docs/test_reports/bsp_release.md)

## 源码与文档

| 目录 | 入口 |
|---|---|
| [bsp](bsp/) | [设备树和引脚](bsp/dts/README.md)、[内核配置](bsp/configs/)、[Buildroot 外部树](bsp/buildroot-external/) |
| [drivers](drivers/) · [include/uapi](include/uapi/) | Linux 驱动与用户态 ABI |
| [common](common/) · [firmware](firmware/stm32f407/uart_peer/) | 共用协议、[STM32 工程及编译说明](firmware/stm32f407/uart_peer/README.md) |
| [userspace](userspace/) | [TTY 收发](docs/debugging/uart_linux_io.md)、[转发服务](userspace/robotd/)、[控制工具](userspace/robotctl/) |
| [scripts](scripts/) · [tests](tests/) | 构建、板测、[内核故障注入](docs/test_reports/driver_simulation.md)及离线校验 |
| [docs/test_reports](docs/test_reports/) | [UART3 本机回环](docs/test_reports/uart3_loopback.md)、[双板往返](docs/test_reports/uart_peer_bench.md)、[采样与时延长测](docs/test_reports/timing_20261220.md) |

STM32 工程使用的 CMSIS 和 STM32F4 HAL 源码随工程保存，许可文件位于各自的 [Drivers 子目录](firmware/stm32f407/uart_peer/Drivers/)。
