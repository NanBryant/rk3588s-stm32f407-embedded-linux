# 运动与 IIO 驱动本地验证

2026-12-19 在隔离环境中验证了两个驱动。三个测试层使用不同的内核或运行库，结论按实际运行位置区分。

下表保留当天版本的记录。2026-12-20 增加了 ARM64 原厂内核的三轮启动和实板测试，每轮虚拟机运行通过 14 组检查。新版运动模块与 IIO 模块分别校验 35 和 34 个导入符号，详见[ARM64 与实板报告](opi_validation.md)。

| 测试层 | 运行环境 | 结果 |
|---|---|---|
| 协议与工具 | Linux x86_64、QEMU AArch64 用户态 | 主机协议和伪终端测试、AArch64 运动会话与故障恢复、两种架构的 IIO 二进制回放通过。主机测试另用 ASan 和 UBSan 通过 |
| 驱动行为 | QEMU TCG、x86_64 Linux 7.0.0-14-generic、2 个虚拟 CPU | 三次独立启动，每轮 11 组检查通过。执行真实的模块加载、设备访问、异常退出、卸载与重载 |
| Orange Pi 构建 | 原厂 1.0.8 Jammy 镜像的内核头文件、配置及 Module.symvers，交叉 GCC 15.2.0 | 两个 ARM64 模块架构及版本通过，导入符号 CRC 分别匹配 32/32 和 34/34。未上板加载 |

[第一轮串口记录](driver_logs/kernel-run-1.txt) · [第二轮](driver_logs/kernel-run-2.txt) · [第三轮](driver_logs/kernel-run-3.txt)

## 驱动观察结果

[运动用例](../../tests/functional/robot_motion_test.c)在独立 Linux 内核中打开两个 misc 设备。用户态桥接真实 PTY，从另一端调用固件的同一套 C 状态机。验证要点如下。

- 单控制者、单转发端、只读观察者、poll 首次可读和状态失效、sysfs 统计、持有描述符时拒绝卸载。
- 先发送 CRC 错帧再分段发送正确应答，检查恢复与错误计数。另改动心跳反馈目标并重算 CRC，内核返回 `EPROTO`，后续控制返回 `ESTALE`。
- 正常关闭和 SIGKILL 都观察到对端报告 STOP、OFF 与目标归零。零目标台架静默 180 ms 后观察到固件报告通信超时。等待中断和桥接进程断开能唤醒控制端，旧 cookie 被拒绝。
- 故障用例验证软件状态机、驱动接口及数据流。实板 UART3 的中断与收发时序见[逐周期对照](timing_20261220.md)。

[MPU6500 模拟器](../../tests/functional/mpu6500_sim/mpu6500_sim.c)注册虚拟 I²C 适配器、地址 0x68 的客户端和模拟 IRQ。它只实现驱动使用的寄存器读写与 DRDY 行为，运行真实 regmap、IIO 触发线程、缓冲区和采集程序。下表摘自第一轮。

| 条件 | IRQ | 线程 | 读取失败 | 推送失败 | 推送成功 |
|---|---:|---:|---:|---:|---:|
| 缓冲长度 2，暂停消费 | 33 | 33 | 0 | 31 | 2 |
| 每次读延迟 32 ms，每第三次注入 EIO | 100 | 25 | 8 | 0 | 17 |
| 清除故障后重新采集 | 96 | 96 | 0 | 0 | 96 |

延迟场景最大读取耗时约 33.38 ms，而最大中断间隔约 10.71 ms。额外的 DRDY 到达时，上一轮采样仍在执行。重新采集后错误数清零。虚拟中断由睡眠定时唤醒产生，实际测试频率受虚拟机调度影响，不能用作开发板的频率或抖动指标。

还验证了错误 WHO_AM_I 拒绝绑定、六轴有符号端序、四档频率、非法参数、采集中互斥、24 字节帧保存与回放、已有文件保护。即使 buffer 关闭，已选择的触发器仍持有模块引用。在该测试内核中清空 `trigger/current_trigger` 后可以卸载并重载。详见 [MPU6500 报告](mpu6500.md)。

## 复现

普通主机测试依赖 GNU Make、GCC、Python 3 和 Linux PTY。AArch64 测试还需要匹配的交叉工具链与 QEMU 用户态模拟器。默认使用项目的 GCC 11.2 交叉工具链，可设置 `CROSS_COMPILE`、`ARMCC`、`QEMU` 和用于模拟加载器的 `ARM_SYSROOT`。

```bash
make -j2 check uart-native
make -j2 uart mpu
make check-motion-arm64 check-mpu-arm64
```

本轮本地交叉工具链使用 GCC 15.2.0。其默认运行库会令串口程序引用 `cfsetspeed@GLIBC_2.42` 等新符号。改用原厂镜像中 glibc 2.35 的头文件、启动对象和库重新链接后，14 个 AArch64 程序含测试工具的最高需求均为 GLIBC_2.34。使用同一镜像的动态加载器逐个检查了链接依赖，并复跑了上述 AArch64 测试。更换工具链时需要同时指定编译和链接所用的目标库，单改 QEMU 的运行库路径无法降低已有二进制的版本需求。

### 独立测试内核

准备同一发行版、同一版本的 x86_64 内核镜像、已配置的头文件和模块。要求模块可加载、允许测试模块、支持 I²C、regmap、IRQ_SIM、devtmpfs 和 PTY。完整用例按模块加载 industrialio、kfifo_buf 和 industrialio-triggered-buffer。还需静态 BusyBox、静态 C 库、cpio、gzip、QEMU 系统模拟器，以及对应的模块解压工具。

```bash
release=7.0.0-14-generic
export KDIR=/usr/src/linux-headers-$release
export KIMAGE=/boot/vmlinuz-$release
export BUSYBOX=/usr/bin/busybox
export IIO_MODULES=/lib/modules/$release/kernel/drivers/iio
make check-drivers-vm
```

[启动脚本](../../scripts/test_motion_vm.sh)按需创建独立 initramfs，不挂载宿主磁盘，不启用网络，不直通物理串口。测试结果默认在 `build/motion-vm/run.*/serial.log`，可通过 `VM_OUT` 改到 Linux 原生文件系统。只验证运动链路可执行 `make check-motion-vm`。测试夹具只在一次性客体内核中加载。此内核没有启用 KASAN、KCSAN 或 PROVE_LOCKING，主机用户态的内存检测不覆盖内核。

### Orange Pi 模块

切回指定的 ARM64 BSP 内核目录和工具链，再运行以下命令。已设置的客体 `KDIR` 不能沿用。

```bash
unset KDIR
make motion-module mpu-module
```

两个模块的 vermagic 均为 `5.10.160-rockchip-rk3588 SMP mod_unload modversions aarch64`。[构建脚本](../../scripts/build_module.sh)在提供 modprobe 时读取模块版本段，逐项核对 Module.symvers。用一条故意改错的 module_layout CRC 进行反向测试时，脚本正确拒绝。缺少 modprobe 时会提示跳过该项。比较的基准是当前构建目录中的版本表，上板前还需核对实际运行内核及配置。
