# RK3588S Embedded Linux Driver & BSP Platform

基于 RK3588S 与 STM32F407 的嵌入式 Linux 驱动与 BSP 开发平台。

## 1. Project Overview

本项目以 Orange Pi 5 Pro（RK3588S）为 Linux 主控，
以 STM32F407VET6 为实时控制单元。

项目重点研究：

- Embedded Linux BSP
- Linux Kernel Driver Development
- Device Tree
- Platform Driver
- GPIO / IRQ / Input
- I2C / Regmap / IIO
- SPI / PWM
- UART / Serdev
- Kernel Synchronization
- Buildroot
- Driver Testing and Debugging

## 2. Hardware Platform

| Component | Configuration |
|---|---|
| SBC | Orange Pi 5 Pro |
| SoC | RK3588S |
| RAM | 8GB |
| MCU | STM32F407VET6 |
| Storage | NVMe SSD |
| Operating System | Orange Pi Ubuntu 22.04 |
| Kernel | Linux 5.10.160 |

## 3. Development Environment

| Component | Configuration |
|---|---|
| Host OS | Ubuntu 22.04.5 |
| Host Architecture | x86_64 |
| Cross Compiler | GCC 11.2.1 |
| Target Architecture | aarch64 |
| GNU LD | 2.37 |
| Kernel Source | orange-pi-5.10-rk35xx |

## 4. Architecture

RK3588S Linux Domain:
- BSP and Kernel
- Device Drivers
- User-space Applications
- High-level Robot Control

STM32F407 Real-time Domain:
- Motor PWM
- Encoder Counting
- PID Speed Control
- Communication Safety
- Emergency Stop

Communication:
- UART
- Binary Protocol
- CRC16
- ACK/NACK
- Heartbeat

## 5. Repository Structure

- bsp/: Board Support Package
- drivers/: Linux kernel drivers
- include/: Shared interfaces
- firmware/: STM32 firmware
- userspace/: User-space applications
- tests/: Test programs and test reports
- scripts/: Build and deployment scripts
- docs/: Technical documentation

## 6. Development Principles

1. Keep Linux and STM32 responsibilities clearly separated.
2. Prefer standard Linux subsystems where appropriate.
3. Preserve reproducible build environments.
4. Verify drivers on real hardware.
5. Record test results and debugging evidence.
6. Maintain recoverable system baselines.
7. Do not commit generated build artifacts.

## 7. Current Development Status

Current milestone: BSP Development Baseline.

Completed:
- Board environment inspection.
- Cross-compilation environment inspection.
- Kernel configuration comparison.
- Module.symvers static ABI sampling.
- System boot files and kernel modules backup.

Pending:
- Module ABI runtime verification.
- Formal driver source migration.
- Character device development.
- Standard subsystem driver development.
- Buildroot integration.

## 8. Kernel Baseline

Target kernel release:

5.10.160-rockchip-rk3588

Cross compilation parameters:

ARCH=arm64
LOCALVERSION=-rockchip-rk3588

The kernel source, configuration, toolchain and generated
artifacts must be kept consistent.

