# Orange Pi 5 Pro Device Tree

目标板卡：Orange Pi 5 Pro（RK3588S）

使用设备树文件：

`rk3588s-orangepi-5-pro.dts`

## 当前设备树修改

### 1. SSD1306 OLED

- 控制器：I2C1
- 引脚复用：I2C1_M4
- 从设备地址：0x3c
- Compatible：my,ssd1306-test

### 2. GPIO Button

- GPIO：GPIO4_B2
- 物理引脚：Pin 11
- GND：Pin 39
- 有效电平：低电平
- 内部配置：上拉
- Compatible：nanbryant,rk3588s-gpio-button

## 设备树补丁

相关修改保存在：

`bsp/patches/0001-add-oled-and-gpio-button.dts.patch`

应用补丁后，编译Orange Pi 5 Pro对应的DTB。

不要直接覆盖其他开发板的设备树文件。

## MPU6500 IIO Driver

设备树补丁：
0002-add-mpu6500-iio-dts.patch

硬件配置：

- I2C1_M4
- I2C Address: 0x68
- SDA: Pin3
- SCL: Pin5
- INT: Pin13（GPIO4_B3）
- Interrupt: Rising Edge

设备树compatible：
nanbryant,rk-mpu6500

该补丁在0001补丁基础上应用，保留原有OLED及GPIO按键配置。