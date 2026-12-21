# Orange Pi 5 Pro 的 SPI0 外部回环

只适用于本项目 Orange Pi 5 Pro、厂商 5.10.160 内核和 SPI0_M2 CS0。用一根跳线将输出送回输入，适合检查 Linux 的全双工数据路径。板载电源管理芯片使用的 SPI2 不参与实验。

## 接线与启动

先确认没有其他外设占用下列脚位。保存工作并正常关机，切断板端电源和可能的反向供电，电机动力保持断开。根据排针的 1 脚标记核对方向，只连接同一列相邻的物理 19 和 21。不要横跨到 20，也不要接电源或地。换外设前同样先关机断电，拆掉回环线。

| 40 针物理编号 | 功能 | RK3588S 复用 | 本实验 |
|---|---|---|---|
| 19 | MOSI | GPIO1_B2 | 接 21 |
| 21 | MISO | GPIO1_B1 | 接 19 |
| 23 | CLK | GPIO1_B3 | 不接 |
| 24 | CS0 | GPIO1_B4 | 不接 |

引脚来自 [Orange Pi 5 Pro 用户手册 3.18.3 节](https://www.rcscomponents.kiev.ua/datasheets/OrangePi_5_Pro_RK3588S_User%20Manual.pdf#page=285)，与板级原理图 GP40PIN1 及厂商 `rk3588s-pinctrl.dtsi` 的 M2 组交叉核对。

本台架的 U-Boot 从 `/boot/orangepiEnv.txt` 读入 `overlay_prefix=rk3588`。原配置为 `overlays=disable-led`，本次改为 `overlays=disable-led spi0-m2-cs0-spidev`。原板级 DTB 保持不变。其他系统先确认启动脚本、原 DTB、overlay 和可用备份，保留原有条目，避免启用其他 CS 或重复定义同一设备。仓库中的构建和测试命令都不修改启动配置。

### 回退

本台架已留存同目录的 `orangepiEnv.txt.pre-spi0-20261221`。如需回退，先核对备份和当前文件只差一个 SPI 条目。若中途还有其他修改，保留其他修改，只移除 `spi0-m2-cs0-spidev` 这个词。正常关机，断电拆跳线，启动后确认 SPI0 关闭、UART3 正常。无法启动时可关机断电，在另一台 Linux 主机挂载 TF 卡，对卡上的同一文件进行恢复。不要替换整个启动分区。

## 编译与模拟

在项目根目录执行。构建环境沿用 [UART 设备树说明](../../bsp/dts/README.md) 与 [驱动测试环境](../test_reports/driver_simulation.md)。

```bash
make check-spi
make check-spi-arm64
COMPARE_DTS=1 make check-spi-dts
WITH_SPI=1 make check-drivers-vm
WITH_SPI=1 make check-drivers-arm64-vm
make spi-bundle
```

- `check-spi` 和 `check-spi-arm64` 测试 C 程序中的数据校验，不访问设备。主机目标还回放仓库中的实测日志，ARM64 目标使用 QEMU 用户态。
- `check-spi-dts` 在临时目录重放 4 个补丁，从厂商基线提取两个 overlay 源文件并编译。按启动顺序应用后检查 SPI0 的别名、CS0、M2 引脚、从节点和 UART3。需要 `fdtoverlay`。设置 `COMPARE_DTS=1` 时额外逐字节比较内核工作树中的源文件和生成物。
- 两个内核测试命令各自需要对应架构的内核构建环境。在原有运动与 MPU6500 用例上增加 SPI，用到 `CONFIG_SPI=y` 和主控制器支持。模拟控制器只进测试 initramfs，不能拿到实板代替物理测试。
- `spi-bundle` 在 `build/spi-opi.*` 下生成临时板测目录，包含用户程序、真实客户端模块、配置摘要、执行脚本及校验清单。用可信通道传输整个目录，在板上比对清单与构建端摘要。

## 实板测试

确认接线、内核版本、设备空闲且没有其他程序会访问这个接口。在板测目录执行以下命令。第二行开始实际收发和驱动切换。

```bash
bash test_spi.sh --probe
sudo bash test_spi.sh --opi5pro-19-21
```

预检核对型号、内核配置、模块版本和清单。C 程序用设备号、设备树节点、`pinctrl-0` 和驱动链接识别 `/dev/spidev0.0`。脚本还检查 `driver_override` 为空、设备空闲并加锁。不要在测试中途接线或启动其他 SPI 程序。

1. [用户态程序](../../tests/functional/spi_loop_test.c)经 `SPI_IOC_MESSAGE(1)` 同时发收。每组运行 16 轮，每轮 17 种长度，从 1 到 4096 字节，覆盖 32 和 64 字节边界。按帧改变数据，检查返回长度并逐字节比较。频率和位宽随传输设置，模式读回校验，退出时恢复原模式。全程不设置 `SPI_LOOP`。
2. [板测脚本](../../scripts/test_spi.sh)先核对 `spi0.0/statistics` 的增量，再用 `driver_override` 仅切换 `spi0.0`。客户端没有通用 spidev 匹配表，绑定时不发送数据。写 `1` 到 `run` 才启动一轮，`result` 给出最近一轮状态、通过帧数和字节数、末帧长度与首个错误下标。状态为负的 Linux 错误码，初始值为 `-ENODATA`。
3. [内核客户端](../../drivers/spi/rk_spi_loop.c)使用互斥锁和独立的堆缓冲区，依次检查 `spi_sync()` 返回值、`actual_length` 和内容。并发运行返回 `-EBUSY`。sysfs 属性随驱动解绑移除，缓冲区由设备资源管理。
4. 三轮后再次核对统计，退出处理负责解除测试绑定、清除本次 override、恢复 spidev 并卸载模块。成功要同时看到恢复确认和 `Final status 0`。结果保存在本次目录下的 `results.*/board.log`。若遭遇断电或强制终止，先复查绑定、override、模块和设备节点，再决定是否复测。

`requested_hz` 是传入的时钟请求，`elapsed_us` 是整组耗时，`max_ioctl_us` 包含调度、拷贝与驱动处理。要核对线上时钟、片选或边沿需用逻辑分析仪。通用回环不能覆盖具体外设的命令格式、时序和电气负载。
