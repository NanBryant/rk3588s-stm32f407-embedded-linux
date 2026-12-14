# BSP Development Environment

## 1. Project Information

Project:
RK3588S Embedded Linux Driver & BSP Platform

Repository:
rk3588s-embedded-linux

Repository Path:
/home/echo/projects/rk3588s-embedded-linux

Default Branch:
main

Record Date:
2026-12-14

## 2. Host Development Environment

| Item | Configuration |
|---|---|
| Host OS | Ubuntu 22.04.5 LTS |
| Architecture | x86_64 |
| Host Kernel | 6.8.0-149-generic |
| CPU Cores | 4 |
| RAM | 3.8 GiB |
| Swap | 2 GiB |
| GCC | 11.4.0 |
| GNU Make | 4.3 |
| Git | 2.34.1 |
| Hypervisor | VMware |

## 3. Target Hardware

| Item | Configuration |
|---|---|
| SBC | Orange Pi 5 Pro |
| SoC | RK3588S |
| Architecture | AArch64 |
| RAM | 8 GB |
| MCU | STM32F407VET6 |
| OS | Orange Pi 1.0.8 Jammy |
| Root Storage | microSD / TF Card (`/dev/mmcblk0p1`) |
| Data Storage | NVMe SSD |
| Data Mount | /data |

## 4. Target Kernel

| Item | Value |
|---|---|
| Kernel Version | 5.10.160 |
| Kernel Release | 5.10.160-rockchip-rk3588 |
| Kernel Source | orange-pi-5.10-rk35xx |
| Kernel Source Path | /home/echo/linux/orangepi-build/kernel/orange-pi-5.10-rk35xx |
| Kernel Architecture | arm64 |
| CONFIG_MODULES | y |
| CONFIG_MODULE_UNLOAD | y |
| CONFIG_MODVERSIONS | y |

## 5. Cross Compilation Toolchain

Toolchain Directory:

/home/echo/linux/orangepi-build/toolchains/gcc-arm-11.2-2022.02-x86_64-aarch64-none-linux-gnu/bin/

Compiler Prefix:

aarch64-none-linux-gnu-

| Item | Version |
|---|---|
| GCC | 11.2.1 |
| GNU LD | 2.37 |
| Target | aarch64-none-linux-gnu |

## 6. Kernel Source Version Control

Kernel Git Commit:

5b622f37c74d893f8a16a9d236fc4152abb6129a

Git Branch:

Detached HEAD

Current tracked modification:

arch/arm64/boot/dts/rockchip/rk3588s-orangepi-5-pro.dts

Untracked files observed:

- Module.symvers.bak.before_restore
- arch/arm64/boot/dts/rockchip/orangepi@192.168.137.167

The second file is a duplicate DTB, verified by SHA256.
The Module.symvers backup is also identical to the current file.

These files have not been deleted.

## 7. Kernel Configuration Verification

The board's running kernel configuration and the
virtual machine's .config have identical SHA256:

ae82f9733e8a92b8fa3337c87a3e4f1f928b63c6fc2f9ff9d3791ebc7bff2031

Verified enabled options:

- CONFIG_MODULES=y
- CONFIG_MODULE_UNLOAD=y
- CONFIG_MODVERSIONS=y
- CONFIG_GCC_PLUGINS=y
- CONFIG_I2C=y
- CONFIG_SPI=y
- CONFIG_GPIOLIB=y
- CONFIG_PWM=y
- CONFIG_INPUT=y
- CONFIG_IIO=y
- CONFIG_IIO_BUFFER=y
- CONFIG_IIO_TRIGGER=y
- CONFIG_DEBUG_FS=y
- CONFIG_FTRACE=y

Not enabled:

- CONFIG_SERIAL_DEV_BUS
- CONFIG_DEBUG_KMEMLEAK

LOCKDEP configuration still requires verification.

## 8. Kernel Release and LOCALVERSION

Observed configuration:

CONFIG_LOCALVERSION=""

CONFIG_LOCALVERSION_AUTO is not set.

Observed generated release:

include/config/kernel.release:
5.10.160+

include/generated/utsrelease.h:
5.10.160-rockchip-rk3588

Kbuild results:

Default:
5.10.160+

Explicit LOCALVERSION:
5.10.160-rockchip-rk3588

Standard target release:

5.10.160-rockchip-rk3588

Standard manual build parameters:

ARCH=arm64

CROSS_COMPILE=/home/echo/linux/orangepi-build/toolchains/gcc-arm-11.2-2022.02-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-

LOCALVERSION=-rockchip-rk3588

Do not manually edit generated kernel release files.

## 9. Module.symvers Verification

Module.symvers:

- Lines: 17163
- Size: approximately 1.1 MB
- SHA256:

073ec806720d33a83f438eddf7d2ef4126754f3b0602efc69836926de953417b

Static ABI sampling:

| Module | Total | Matched | Mismatch |
|---|---:|---:|---:|
| bnep | 76 | 76 | 0 |
| pwm_fan | 33 | 33 | 0 |
| fuse | 278 | 278 | 0 |
| Total | 387 | 387 | 0 |

This is static sampling, not complete ABI verification.

Runtime loading of a newly compiled module is still pending.

## 10. Kernel Image Verification

Virtual machine Image SHA256:

6d87fa4f6bc827fd9151bb0498dde3b4caf99a29e7ff7c95d38ea46f48be4810

Board /boot/Image SHA256:

6fd441088b380da933478983251c3a38fc2805415acff71eac17c7bb13c71f79

The two images are different.

Compatibility has not been established solely from these hashes.

## 11. Kernel Configuration Important Notes

CONFIG_SERIAL_DEV_BUS is not enabled.

Serdev development requires a separate kernel configuration
and deployment task.

Do not enable it before the communication driver stage.

CONFIG_DEBUG_KMEMLEAK is also not enabled.

## 12. Backup Information

A file-level backup of the current boot directory,
kernel modules and configuration has been created.

Backup archive:

/data/backups/doubao-bsp/baseline-20261214-175212

Verified:

- boot.tar SHA256
- kernel modules archive SHA256
- kernel.config SHA256
- kernel-info.txt SHA256
- lsmod.txt SHA256
- Both tar archives can be listed successfully.

This is not a complete disk image or a tested restoration procedure.

## 13. Existing Learning Experiments

The original learning experiments are preserved separately:

/home/echo/study

They are not part of this formal project repository.

Only code that is reviewed, adapted and validated
will be introduced into the formal project.

## 14. Network Environment

VMware NAT:

- Host interface: ens33
- Guest IPv4: 192.168.186.129
- Default Gateway: 192.168.186.2

Verified:

- GitHub HTTPS: HTTP 200
- GitHub API: HTTP 200
- Ubuntu Jammy InRelease: HTTP 200
- Ubuntu Security InRelease: HTTP 200

## 15. Pending Verification

1. Complete kernel release consistency.
2. Compile and load a new external kernel module.
3. Verify runtime module ABI compatibility.
4. Establish a reproducible kernel module build script.
5. Verify system restoration procedure.
6. Complete formal project BSP baseline.
