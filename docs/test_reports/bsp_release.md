# ARM64 内核、Buildroot 与启动验收

Orange Pi 5 Pro 的设备树和驱动使用同一份源码。实板在 Ubuntu 22.04、`5.10.160-rockchip-rk3588` 上测试外设，独立系统在 ARM64 QEMU 上启动 `5.10.160-rkbench1` 与 Buildroot 2025.02.21。两个环境分别保留了测试记录。

## 从源码构建

在 x86_64 Linux 上按[构建环境](../BSP_ENVIRONMENT.md)配置 `KDIR`、`RK_TOOLCHAIN`。下面的命令从仓库根目录运行，每次使用独立的输出目录。主机路径需避开空格。

```bash
mkdir -p build
export BSP_OUT="$(mktemp -d "$PWD/build/bsp-release.XXXXXXXX")"
JOBS=4 make bsp
make check-bsp
```

| 阶段 | 构建过程 | 输出目录 |
|---|---|---|
| `make bsp-kernel` | 导出厂商提交，重放 4 个板级 DTS 补丁和 1 个构建元数据补丁。将项目源码接入 [Kconfig 和 Kbuild](../../bsp/kernel/)，验证 defconfig 往返一致。 | `$BSP_OUT/kernel/` |
| `make bsp-rootfs` | 校验内核清单和 Buildroot 源码包，经 [BR2_EXTERNAL](../../bsp/buildroot-external/) 安装五个模块、诊断程序和启动服务。 | `$BSP_OUT/br/` |
| 镜像打包 | 导出 Image、基础与合并 DTB、两个 overlay、配置、根文件系统及带 U-Boot 头的 uInitrd，生成 SHA-256 清单。 | `$BSP_OUT/images/` |

`make bsp` 顺序执行以上阶段。默认输出目录为 `build/bsp`。重新构建时使用新的 `BSP_OUT`，可复用 `BSP_CACHE` 和 `BR2_DL_DIR` 指定的下载缓存。若只重做根文件系统，在新输出目录复制已通过摘要核验的 `kernel/`，运行 `make bsp-rootfs`。

Buildroot 源码包的 SHA-256 为 `858c945fd98894e68c0ee92ed70fe3f083eff32776da25c42605394993ac0a07`，脚本在解包前核验。根文件系统和 uInitrd 的归档时间参与摘要计算。[Buildroot 源码包](https://buildroot.org/downloads/buildroot-2025.02.21.tar.xz)

## 模块和镜像一致性

构建脚本逐项比较每个模块的导入符号 CRC 与本次内核的 `vmlinux.symvers`，同时确认 `module_layout` 存在。解包 initramfs 后逐字节核对了五个模块。

| 模块 | 功能 | 匹配的符号数 |
|---|---|---:|
| `robot_motion.ko` | 双板事务与会话管理 | 35 / 35 |
| `rk_mpu6500.ko` | IIO 触发采集 | 34 / 34 |
| `gpio_button.ko` | GPIO 按键与 Input 事件 | 21 / 21 |
| `rk_spi_loop.ko` | SPI 外部回环 | 18 / 18 |
| `rk_pwm_ctrl.ko` | PWM13 接口，手动加载 | 16 / 16 |

两份工作区最初生成的 Image 有 24 个字节不同。定位到 Mali 驱动嵌入的编译时间和随之改变的 ELF build ID 后，构建脚本同时固定 Kbuild 元数据及 `SOURCE_DATE_EPOCH`。从厂商提交重新导出到空目录后，Image、两份 DTB、两个 overlay、内核配置和五个模块共 11 项摘要一致。

[完整重编记录](bsp_logs/clean-kernel.txt) · [内核和模块摘要](bsp_logs/kernel.sha256) · [本次镜像摘要](bsp_logs/images.sha256)

## 启动和故障恢复

验收环境使用 QEMU 10.2.1、ARM64 `virt`、两个 Cortex-A72 虚拟 CPU 和 768 MiB 内存。QEMU 提供虚拟设备树，直接加载 Image 和压缩 cpio。测试使用独立内存根文件系统和伪终端。

1. [启动脚本](../../scripts/test_bsp.sh)先核对镜像清单，确认 uInitrd 去掉 64 字节头后的内容与压缩 cpio 一致。
2. BusyBox init 启动 [S60rkbench](../../bsp/buildroot-external/package/rkbench/S60rkbench)，加载事务驱动并检查两个 misc 节点。自测程序验证 GPIO、IIO、SPI 模块装卸，执行 SPI 校验用例并回放两帧构造的 IIO 数据。
3. [端到端测试](../../tests/functional/robot_motion_test.c)通过真实驱动、用户态转发程序和 PTY 执行 STM32 的 C 状态机，覆盖 CRC 错误、半帧恢复、过期应答、并发访问和进程退出。
4. 停止服务，确认设备节点释放，再启动服务并查询状态。宿主端核对两次状态检查、故障用例和关机标记。

连续三轮均输出 `PASS  Buildroot boot, 5.10.160-rkbench1 and service restart`。日志保留了通用虚拟平台上的 ATF、缓存和 DVFS 提示。拒绝启动标识为零的应答时，查询工具按测试预期输出 `Protocol error`。

[启动记录一](bsp_logs/qemu-1.txt) · [启动记录二](bsp_logs/qemu-2.txt) · [启动记录三](bsp_logs/qemu-3.txt)

## 实板用户态复查

从上述 initramfs 提取三个 AArch64 程序，在 Orange Pi 原厂 Ubuntu 系统上复测。`spi_loop_test --probe` 核验 SPI0 设备拓扑，`motion_status` 通过 UART3 查询到 OFF、零目标并恢复串口配置，`mpu6500_buffer_test` 回放实际采集的 180,312 帧，复算频率为 100.17 Hz。板端复查与原始采集使用同一份记录。

[实板复查记录](bsp_logs/board-ubuntu.txt) · [原始采集统计](driver_logs/iio-long-20261220.txt) · [SPI0 实板传输](spi_20261221.md)
