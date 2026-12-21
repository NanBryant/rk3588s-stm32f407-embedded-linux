# Orange Pi 5 Pro 无动力联调与 ARM64 驱动验证

2026-12-20 在电机动力断开的条件下，Orange Pi 5 Pro 通过 UART3 与 STM32F407VE 通信，并通过 I²C1 采集 MPU6500。两项测试依次运行。三个运动会话都在停止通信后报告 OFF。七轮采样共 8,894 帧，逐帧核对与板端回放均通过。脚本返回 `Final status 0`，退出后 UART3 配置恢复，两个外部模块均已卸载。未改动开发板的启动文件。

[实板日志和离线复算](driver_logs/opi-20261220.txt) · [三轮 ARM64 虚拟机日志摘录](driver_logs/arm64-20261220.txt) · [运动接口](../driver_design/robot_motion.md) · [IIO 诊断](mpu6500.md)

## 硬件与构建对应关系

- 实板运行 `5.10.160-rockchip-rk3588`，`CONFIG_HZ=300`。Ubuntu 22.04 使用 AArch64 GCC 11.2.1 构建。两个模块的导入符号 CRC 分别匹配 35/35 和 34/34。实板加载的模块和三轮 ARM64 测试镜像内对应模块逐字节相同。
- UART3 为 `feb60000.serial` 的 `/dev/ttyS3`，使用 M2 引脚和 921600 8N1。未占用调试串口。I²C1 位于 `fea90000`，总线速率 100 kHz，传感器地址为 `0x68`。
- `COMPARE_DTS=1 make check-uart-dts` 在独立目录重放四个补丁，生成的 DTS 与厂商工作树相同，DTB 与板端启动分区文件相同。另核对了运行树中的设备节点。详见[设备树说明](../../bsp/dts/README.md)。

| 比对对象 | 本轮 SHA-256 |
|---|---|
| 1.0.8 镜像 Image 与板端内核文件 | `6fd441088b380da933478983251c3a38fc2805415acff71eac17c7bb13c71f79` |
| 内核构建配置、镜像配置与解压后的 /proc/config.gz | `ae82f9733e8a92b8fa3337c87a3e4f1f928b63c6fc2f9ff9d3791ebc7bff2031` |
| rk3588s-orangepi-5-pro.dtb | `5eb9d5964d4c0b70d24eab889731001a5d14d2eacee8a422cb2f60c7fffe700d` |
| robot_motion.ko | `73c2ab5cc776367a8a0e9f93c05b687bf75a062806e6d8645172fb2dd79102a5` |
| rk_mpu6500.ko | `a28b5b944d50c08ca4bcecd35e25f1c0d016c15fe51b1c88d340544df390f70e` |
| motion_bench.hex | `f83f366422576749da8598d0ae647c6de332d27675587d127e69c644bc6fd686` |

## 三轮零目标会话

`UART_Peer` 与 `Motion_Bench` 均通过 1,000 帧 PING/ECHO。前者忽略运动 QUERY，后者返回 `bench=1`、非零启动标识和 OFF 状态。换固件或复位后应重新查询。仅凭普通应答通过不能判定台架协议可用。

1. `motionctl` 经 `robot_motion.ko`、`motion_bridge` 和 UART3 查询 OFF，随后发出 PREPARE，三次分别取得会话 1、2、3。
2. 每轮进入 READY，依次发送 ENABLE、SET(0,0) 和 HEARTBEAT。回报的命令号分别为 1、2、3，全程目标均为零。
3. 静默 180 ms 后再查询。同一次启动下的三个会话均得到 `mode=0 reason=3 last=3`，控制权已释放。通信超时是 STM32 的预期状态变化。Linux 请求超时计数及 CRC 错误计数均为 0。

固件使用 100 ms 的通信期限。180 ms 是测试程序静默到再次查询之间的时间。三轮记录均来自内存目标。`Motion_Bench` 下载校验及 512 KiB 整片读回通过，复位后再次完成 1,000 帧收发与 QUERY，得到 OFF、会话 0、左右目标 0。

## MPU6500 中断与原始数据

本次 `WHO_AM_I=0x70`，DRDY 为 IRQ 177。脚本按设备名定位中断，按 I²C 客户端定位 IIO 节点，不依赖固定编号。六轴加单调时间戳每帧 24 字节，缓冲区设为 128 帧。

| 请求频率 | 请求时长 | 原始帧数 | 实测 Hz | 最大相邻间隔 ms | 估算漏采 |
|---|---:|---:|---:|---:|---:|
| 100 Hz 第 1 轮 | 10 s | 1,003 | 100.18 | 10.089 | 0 |
| 100 Hz 第 2 轮 | 10 s | 1,002 | 100.18 | 10.092 | 0 |
| 100 Hz 第 3 轮 | 10 s | 1,002 | 100.18 | 10.102 | 0 |
| 100 Hz | 30 s | 3,006 | 100.18 | 10.129 | 0 |
| 125 Hz | 5 s | 627 | 125.22 | 8.135 | 0 |
| 200 Hz | 5 s | 1,002 | 200.36 | 5.103 | 0 |
| 250 Hz | 5 s | 1,252 | 250.44 | 4.102 | 0 |

逐轮比较各 CPU 中断计数增量之和、`diag_irqs`、`diag_handlers`、`diag_pushed` 和文件帧数，五项均相等。读错误与推送错误均为 0。30 s 那轮的最长线程等待为 0.346 ms，最长寄存器读取为 1.998 ms，两项峰值分别统计。

针对历史短测中出现的 159.753 ms 长间隔，驱动增加了中断、线程、读取和缓冲推送四个观测点。七轮测试与[30 分钟长测](timing_20261220.md)均在同一次采集中核对驱动计数和文件帧数。

## 如何复现

### 原厂 ARM64 内核与虚拟外设

准备匹配的厂商内核构建目录、Image、静态 ARM64 BusyBox、交叉工具链、cpio、QEMU 与 device-tree-compiler。以下路径需要按本机设置。

```bash
export KDIR="$HOME/linux/orangepi-build/kernel/orange-pi-5.10-rk35xx"
export KIMAGE=/path/to/Image
export BUSYBOX=/path/to/static-arm64-busybox
make -j2 check uart-native check-motion-arm64 check-mpu-arm64
make check-drivers-arm64-vm
```

也可在构建机执行 `PACK_ONLY=1 make check-drivers-arm64-vm`，将输出的 `initrd.gz` 复制到运行机的独立可写目录，在仓库根目录执行 `KIMAGE=/path/to/Image bash scripts/run_arm64_guest.sh /path/to/initrd.gz`。脚本会在镜像所在目录生成 `virt.dtb` 和 `serial.log`，重复运行前保存前一轮日志。

QEMU 10.2.1 使用两个 Cortex-A76 虚拟 CPU，768 MiB RAM，`virt,virtualization=on,gic-version=3`，PSCI 使用 SMC。厂商内核未启用 PL011，脚本仅在虚拟机设备树中预留 2 MiB ramoops，关机后读取该次启动的控制台记录并释放临时 RAM 文件。未接入宿主磁盘、网卡或物理 UART。

三次独立启动各通过 14 组检查，覆盖桥接进程断开与重连、半帧恢复、过期与中断、零启动标识拒绝、I²C 读失败与延迟、满缓冲、异常退出、卸载及重载。虚拟机使用 PTY 和模拟传感器，时延统计只用于观察软件行为。

### 实板与离线复查

1. 构建机运行 `make opi-bundle`，将输出目录完整复制到板端独立临时目录，保留执行权限。核对来源和清单后，在该目录运行 `bash ./test_opi.sh --probe`。此步骤检查文件、板型、架构、内核版本、配置和模块版本，不加载模块。
2. 完整复测前确认电机动力断开、UART3 未占用、固件为 `Motion_Bench`、两个测试模块未加载、I²C 客户端未绑定。运行 `sudo bash ./test_opi.sh --all`。也可以单独选择 `--iio` 或 `--zero-bench`。脚本不会下载固件。
3. 等待结束并保存 `results.*` 目录。确认 `Final status 0`，查看 `iio/cleanup.log`、UART 恢复记录和模块状态。使用完整测试结果运行下列命令。文件摘要校验适用于附带清单的归档。

```bash
results=/path/to/results.directory
(cd "$results" && sha256sum -c SHA256SUMS)
python3 tests/functional/check_opi_results.py "$results"
make check-mpu
build/iio/host/mpu6500_buffer_test --replay 100 < "$results/iio/100hz-30s.bin"
```

[离线核对脚本](../../tests/functional/check_opi_results.py)逐帧重算时间戳间隔与估算漏采，核对七轮采样、三轮会话和退出状态。板端也已回放全部七份原始文件，八项统计量与各自的采集日志逐项一致。
