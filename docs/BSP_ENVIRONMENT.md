# 构建环境与内核基线

本项目有两条构建路径。实板测试使用 Orange Pi 5 Pro 的 Ubuntu 系统及配套外部模块。完整 BSP 从固定提交重新编译内核，并通过 Buildroot 生成 ARM64 启动镜像，在 QEMU 上验收。

| 项目 | 实板外部模块 | 独立 BSP |
|---|---|---|
| 内核版本 | `5.10.160-rockchip-rk3588` | `5.10.160-rkbench1` |
| 配置来源 | 实板内核对应的 `.config` 和 `Module.symvers` | [rkbench_defconfig](../bsp/configs/rkbench_defconfig) |
| 构建入口 | [build_module.sh](../scripts/build_module.sh) | [build_bsp.sh](../scripts/build_bsp.sh) |
| 运行环境 | Ubuntu 22.04，RK3588S | QEMU 10.2.1，ARM64 virt，Buildroot 2025.02.21 |

两个内核使用各自构建的模块。实板端通过 `uname -r` 和运行配置识别内核，再核对模块的 vermagic 及导入符号版本。

## 交叉编译环境

在 x86_64 Linux 文件系统中准备 Git、Bash、GNU Make、GCC/G++、Python 3、rsync、curl、wget、tar、cpio、gzip、xz、bzip2、bc、bison、flex、file、unzip、patch、device-tree-compiler、u-boot-tools、kmod、OpenSSL 和 ELF 开发头文件。将已解压的 Arm GNU Toolchain 11.2-2022.02 和厂商内核 Git 仓库路径导出到当前终端。下面使用项目默认布局。

```bash
export KDIR="$HOME/linux/orangepi-build/kernel/orange-pi-5.10-rk35xx"
export RK_TOOLCHAIN="$HOME/linux/orangepi-build/toolchains/gcc-arm-11.2-2022.02-x86_64-aarch64-none-linux-gnu"
export CROSS_COMPILE="$RK_TOOLCHAIN/bin/aarch64-none-linux-gnu-"
git -C "$KDIR" cat-file -e '5b622f37c74d893f8a16a9d236fc4152abb6129a^{commit}'
"${CROSS_COMPILE}gcc" -dumpfullversion
```

编译器输出应为 `11.2.1`。构建脚本从厂商仓库导出指定提交，按顺序应用 [bsp/patches](../bsp/patches/) 内的补丁。[内核源码基线](https://github.com/orangepi-xunlong/linux-orangepi/commit/5b622f37c74d893f8a16a9d236fc4152abb6129a)

## 路径一 · 在现有 Ubuntu 上验证驱动

使用与实板内核配套、已完成编译的内核目录。外部模块脚本需要其中的 `.config` 和非空 `Module.symvers`。默认 `ARCH=arm64`、`LOCALVERSION=-rockchip-rk3588`。

```bash
bash scripts/build_module.sh --check drivers/iio/mpu6500
make mpu-module motion-module spi-module
make -j2 uart mpu spi
```

板级驱动和用户态程序可分别通过 `make opi-bundle`、`make uart-timing-bundle`、`make spi-bundle` 整理到本地 `build/` 下的独立目录。具体硬件状态和运行步骤见[传感器与会话验收](test_reports/opi_validation.md)、[UART 长测](test_reports/timing_20261220.md)和 [SPI 回环](hardware/spi0_loopback.md)。

实板测试使用的内核配置摘要为 `ae82f9733e8a92b8fa3337c87a3e4f1f928b63c6fc2f9ff9d3791ebc7bff2031`。在板端执行 `zcat /proc/config.gz | sha256sum`，在构建主机执行 `sha256sum "$KDIR/.config"`，两处结果一致。原厂内核使用 TTY 用户态转发，串口路径见 [UART3 双板测试](test_reports/uart_peer_bench.md)。

## 路径二 · 编译独立系统

从仓库根目录按[构建与启动验收](test_reports/bsp_release.md)执行。首次构建需要网络或完整下载缓存。QEMU 验收基线为 `qemu-system-aarch64` 10.2.1，可通过环境变量 `QEMU_ARM64` 指定程序路径。
