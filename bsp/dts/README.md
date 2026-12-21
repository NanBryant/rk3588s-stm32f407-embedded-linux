# Orange Pi 5 Pro 设备树

板级文件为 `arch/arm64/boot/dts/rockchip/rk3588s-orangepi-5-pro.dts`。以下均为 40 针排针的物理编号。实板启动时使用基础 DTB 和厂商 overlay，独立 BSP 同时导出基础 DTB 与合并后的 DTB。

| 接口 | 引脚与复用 | 板级配置 | 验证入口 |
|---|---|---|---|
| GPIO 按键 | 11 · GPIO4_B2 | 低电平有效，内部上拉 | [Input 驱动](../../drivers/gpio_button/gpio_button.c) |
| MPU6500 | 3 · SDA，5 · SCL，13 · GPIO4_B3 | I²C1_M4，地址 `0x68`，上升沿 DRDY | [IIO 实测](../../docs/test_reports/mpu6500.md) |
| UART3 | 40 · TX，37 · RX | UART3_M2，`/dev/ttyS3`，对应 `feb60000.serial` | [STM32 接线与协议](../../firmware/stm32f407/uart_peer/README.md) |
| SPI0 | 19 · MOSI，21 · MISO，23 · CLK，24 · CS0 | SPI0_M2，`spi0.0` | [外部回环与恢复](../../docs/hardware/spi0_loopback.md) |
| PWM13 | 7 · PWM13_M2 | pinctrl 使用 `active` 状态 | [PWM 接口源码](../../drivers/pwm_control/rk_pwm_ctrl.c) |

## 补丁顺序

1. [0001](../patches/0001-add-oled-and-gpio-button.dts.patch) 配置 I²C1_M4、地址为 `0x3c` 的 SSD1306 节点和 GPIO 按键。
2. [0002](../patches/0002-add-mpu6500-iio-dts.patch) 添加 `nanbryant,rk-mpu6500`，配置中断和设备地址。
3. [0003](../patches/0003-add-pwm13-control.dts.patch) 启用 PWM13_M2。
4. [0004](../patches/0004-enable-uart3-m2.dts.patch) 在板级启用 UART3 并选用 M2 引脚组。
5. SPI0 使用厂商 `spi0-m2-cs0-spidev` overlay，按顺序叠加 `disable-led` 和 SPI0 配置。编号 0005 的补丁用于内核编译元数据，由完整 BSP 构建脚本单独处理。

## 离线校验

先按[构建环境](../../docs/BSP_ENVIRONMENT.md)指定 `KDIR`，准备已构建的厂商内核及其 dtc，主机需提供 gcc、patch、Git、fdtget 和 fdtoverlay。在仓库根目录执行以下命令。

```bash
make check-uart-dts
make check-spi-dts
```

脚本从厂商提交获取板级 DTS，在单独目录重放补丁，通过 phandle 解析 UART3 别名、引脚组和上拉状态，并检查叠加后的 SPI 节点。若内核工作树已应用这四个补丁并编译过 DTB，执行 `COMPARE_DTS=1 make check-uart-dts` 可以逐字节比较两套输出。[设备树与运行时绑定记录](../../docs/test_reports/spi_20261221.md)
