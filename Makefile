# 在项目根目录执行。默认只跑本机测试，不打开开发板的串口。
.DEFAULT_GOAL := check
HOSTCC ?= gcc
CROSS_COMPILE ?= $(HOME)/linux/orangepi-build/toolchains/gcc-arm-11.2-2022.02-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-
ARMCC := $(CROSS_COMPILE)gcc
HOST := build/uart/host
ARM := build/uart/arm64
QEMU ?= qemu-aarch64-static
ARM_SYSROOT ?= $(shell $(ARMCC) -print-sysroot)
IIO_OUT ?= build/iio
MPU_HOST := $(IIO_OUT)/host/mpu6500_buffer_test
MPU_ARM := $(IIO_OUT)/arm64/mpu6500_buffer_test
SPI_OUT ?= build/spi
SPI_HOST := $(SPI_OUT)/host/spi_loop_test
SPI_ARM := $(SPI_OUT)/arm64/spi_loop_test
ARM_TESTS := $(ARM)/motion_control_test $(ARM)/motion_pty_test
CORE := firmware/stm32f407/uart_peer/Core

UART_FLAGS := -std=gnu11 -O2 -Wall -Wextra -Werror -Icommon -Iuserspace/uart
FRAME := common/uart_frame.c common/uart_frame.h
PORT := $(FRAME) userspace/uart/uart_port.c userspace/uart/uart_port.h
PEER := $(FRAME) $(CORE)/Src/uart_peer.c $(CORE)/Inc/uart_peer.h
PERIODIC := $(PORT) userspace/uart/uart_sched.c userspace/uart/uart_sched.h \
            userspace/uart/uart_periodic.c
MOTION := common/motion_protocol.c common/motion_protocol.h
MOTION_LINK := $(PORT) $(MOTION) userspace/uart/motion_link.c userspace/uart/motion_link.h
MOTION_PEER := $(PEER) $(MOTION) $(CORE)/Src/motion_control.c $(CORE)/Inc/motion_control.h
MOTION_ABI := include/uapi/robot_motion.h
BRIDGE := $(PORT) $(MOTION_ABI) userspace/robotd/motion_bridge.c
CTL := $(MOTION_ABI) userspace/robotctl/motionctl.c

# 两种架构使用同一组源文件。主动发故障帧、回环和压力程序只编译，不自动运行。
PROGRAMS := uart_periodic uart_link_test uart_peer_bench uart_bench uart_loopback \
            uart_100hz_test uart_100hz_diag uart_wakeup_test motion_status \
            motion_bridge motionctl
HOST_BINS := $(addprefix $(HOST)/,$(PROGRAMS))
ARM_BINS := $(addprefix $(ARM)/,$(PROGRAMS))
TEST_BINS := $(addprefix $(HOST)/,uart_frame_test uart_pty_test stm32_uart_peer_test uart_session_test)
MOTION_TESTS := $(HOST)/motion_control_test $(HOST)/motion_pty_test
TEST_BINS += $(MOTION_TESTS)

.PHONY: check check-linux uart-native uart uart_periodic check-arm uart-clean check-uart-dts
check-uart-dts:
	bash scripts/check_uart_dts.sh

# Buildroot 使用同一组生产程序，再带上隔离客体里的端到端测试。
.PHONY: bsp-tools bsp bsp-kernel bsp-rootfs check-bsp
bsp-tools: $(ARM)/motionctl $(ARM)/motion_bridge $(ARM)/motion_status $(MPU_ARM) $(SPI_ARM) build/bsp-tools/robot_motion_test

build/bsp-tools/robot_motion_test: $(MOTION_ABI) $(MOTION_PEER) tests/functional/robot_motion_test.c Makefile | check-arm
	mkdir -p $(@D)
	$(ARMCC) $(UART_FLAGS) -Iinclude/uapi -I$(CORE)/Inc -DMOTION_BENCH $(filter %.c,$^) -o $@ -lutil

bsp:
	bash scripts/build_bsp.sh --all
bsp-kernel:
	bash scripts/build_bsp.sh --kernel
bsp-rootfs:
	bash scripts/build_bsp.sh --rootfs
check-bsp:
	bash scripts/test_bsp.sh "$(or $(BSP_OUT),build/bsp)/images"

.PHONY: check-spi-dts check-spi check-spi-arm64 spi spi-module spi-bundle
check-spi-dts:
	CHECK_SPI=1 bash scripts/check_uart_dts.sh

$(SPI_HOST) $(SPI_ARM): tests/functional/spi_loop_test.c common/spi_loop.h Makefile
	mkdir -p $(@D)
	$(if $(filter $(SPI_ARM),$@),$(ARMCC),$(HOSTCC)) -std=gnu11 -O2 -Wall -Wextra -Werror -Icommon $< -o $@
$(SPI_ARM): | check-arm

check-spi: $(SPI_HOST)
	$< --selftest
	python3 tests/functional/check_spi_results.py docs/test_reports/driver_logs/spi-opi-20261221.txt \
	    --from-zero docs/test_reports/driver_logs/spi-stats-20261221.txt

check-spi-arm64: $(SPI_ARM)
	QEMU_LD_PREFIX="$(ARM_SYSROOT)" $(QEMU) $< --selftest

spi: $(SPI_ARM)
spi-module:
	bash scripts/build_module.sh drivers/spi

# 板测包只带真实客户端。虚拟控制器仅进入隔离的 QEMU initramfs。
spi-bundle: spi spi-module
	@set -eu; out=$$(mktemp -d build/spi-opi.XXXXXXXX); \
	kernel=$${KDIR:-$$HOME/linux/orangepi-build/kernel/orange-pi-5.10-rk35xx}; \
	cp drivers/spi/rk_spi_loop.ko $(SPI_ARM) scripts/test_spi.sh "$$out/"; \
	sha256sum "$$kernel/.config" | cut -d' ' -f1 > "$$out/config.sha256"; \
	(cd "$$out" && sha256sum ./* > SHA256SUMS && sha256sum -c --quiet SHA256SUMS); \
	echo "SPI bundle: $$out"

.PHONY: motion-module check-motion-vm check-drivers-vm check-drivers-arm64-vm
motion-module:
	bash scripts/build_module.sh drivers/motion

check-motion-vm:
	bash scripts/test_motion_vm.sh

check-drivers-vm:
	bash scripts/test_motion_vm.sh --with-mpu

check-drivers-arm64-vm:
	GUEST_ARCH=arm64 CROSS_COMPILE="$(CROSS_COMPILE)" bash scripts/test_motion_vm.sh --with-mpu

.PHONY: mpu mpu-module check-mpu check-mpu-arm64
mpu-module:
	bash scripts/build_module.sh drivers/iio/mpu6500

mpu: $(MPU_ARM)

# 只在本机生成临时板测目录。两个外部模块顺序构建，避免共享内核准备步骤并发。
.PHONY: opi-bundle
opi-bundle: uart mpu
	bash scripts/build_module.sh drivers/motion
	bash scripts/build_module.sh drivers/iio/mpu6500
	@set -eu; out=$$(mktemp -d build/opi.XXXXXXXX); \
	kernel=$${KDIR:-$$HOME/linux/orangepi-build/kernel/orange-pi-5.10-rk35xx}; \
	cp drivers/motion/robot_motion.ko drivers/iio/mpu6500/rk_mpu6500.ko \
	    $(ARM)/uart_link_test $(ARM)/motion_status $(ARM)/motionctl $(ARM)/motion_bridge \
	    $(MPU_ARM) scripts/test_opi.sh scripts/test_opi_iio.sh "$$out/"; \
	sha256sum "$$kernel/.config" | cut -d' ' -f1 > "$$out/config.sha256"; \
	(cd "$$out" && sha256sum ./* > SHA256SUMS && sha256sum -c --quiet SHA256SUMS); \
	echo "Board bundle: $$out"

$(MPU_HOST): tests/benchmark/mpu6500_buffer_test.c Makefile
	mkdir -p $(@D)
	$(HOSTCC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@ -lm

$(MPU_ARM): tests/benchmark/mpu6500_buffer_test.c Makefile | check-arm
	mkdir -p $(@D)
	$(ARMCC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@ -lm

check-mpu: $(MPU_HOST)
	python3 tests/functional/mpu6500_replay.py $<

check-mpu-arm64: $(MPU_ARM)
	QEMU_LD_PREFIX="$(ARM_SYSROOT)" python3 tests/functional/mpu6500_replay.py $(QEMU) $<

check-linux: $(HOST)/uart_frame_test $(HOST)/uart_pty_test
	$(HOST)/uart_frame_test
	$(HOST)/uart_pty_test

.PHONY: check-motion check-motion-arm64
check-motion: $(MOTION_TESTS) $(HOST)/motion_status
	$(HOST)/motion_control_test
	$(HOST)/motion_pty_test $(HOST)/motion_status

# 仅执行伪终端测试，子进程也显式走 QEMU，不要求安装 binfmt 规则。
check-motion-arm64: $(ARM_TESTS) $(ARM)/motion_status
	@export QEMU_LD_PREFIX="$(ARM_SYSROOT)"; \
	$(QEMU) $(ARM)/motion_control_test && \
	$(QEMU) $(ARM)/motion_pty_test $(ARM)/motion_status $(QEMU)

# 仅在显式指定时替换伪终端测试的等待方式。所有正式收发程序仍使用绝对定时睡眠。
PTY_WAIT ?= sleep
ifeq ($(PTY_WAIT),yield)
PTY_PROGRAM := $(HOST)/uart_periodic_pty
else ifeq ($(PTY_WAIT),sleep)
PTY_PROGRAM := $(HOST)/uart_periodic
else
$(error PTY_WAIT must be sleep or yield)
endif

$(HOST)/uart_periodic_pty: $(PERIODIC) tests/functional/pty_wait.c Makefile | $(HOST)
	$(HOSTCC) $(UART_FLAGS) $(filter %.c,$^) -Wl,--wrap=clock_nanosleep -o $@

.PHONY: check-uart-timing
check-uart-timing: $(HOST)/uart_session_test $(PTY_PROGRAM)
	@echo "PTY wait: $(PTY_WAIT) (functional test only)"
	python3 -B tests/functional/uart_timing_test.py $^

check: check-linux check-motion check-mpu check-spi check-uart-timing $(HOST)/stm32_uart_peer_test $(HOST)/uart_session_test $(PTY_PROGRAM)
	$(HOST)/stm32_uart_peer_test
	$(HOST)/uart_session_test $(PTY_PROGRAM)

uart-native: $(HOST_BINS)
uart: $(ARM_BINS)
uart_periodic: $(ARM)/uart_periodic

.PHONY: uart-timing-bundle
uart-timing-bundle: $(ARM)/uart_periodic $(ARM)/motion_status
	@set -eu; out=$$(mktemp -d build/uart-timing.XXXXXXXX); \
	cp $^ scripts/test_uart_timing.sh "$$out/"; \
	(cd "$$out" && sha256sum ./* > SHA256SUMS && sha256sum --quiet -c SHA256SUMS); \
	echo "UART timing bundle: $$out"

# 交叉编译前检查编译器的目标，避免把虚拟机的可执行文件发到板上。
check-arm:
	@case "$$($(ARMCC) -dumpmachine)" in \
		aarch64*-linux-*) ;; \
		*) echo '请检查CROSS_COMPILE，目标必须是AArch64 Linux' >&2; exit 1 ;; \
	esac

$(HOST) $(ARM):
	mkdir -p $@

$(HOST)/uart_periodic $(ARM)/uart_periodic: $(PERIODIC)
$(HOST)/uart_link_test $(ARM)/uart_link_test: $(PORT) tests/functional/uart_link_test.c
$(HOST)/uart_peer_bench $(ARM)/uart_peer_bench: $(PORT) tests/benchmark/uart_peer_bench.c
$(HOST)/uart_bench $(ARM)/uart_bench: tests/benchmark/uart_bench.c
$(HOST)/uart_loopback $(ARM)/uart_loopback: tests/functional/uart_loopback.c
$(HOST)/uart_100hz_test $(ARM)/uart_100hz_test: $(PORT) tests/stress/uart_100hz_test.c
$(HOST)/uart_100hz_diag $(ARM)/uart_100hz_diag: $(PORT) tests/stress/uart_100hz_diag.c
$(HOST)/uart_wakeup_test $(ARM)/uart_wakeup_test: $(PORT) tests/stress/uart_wakeup_test.c
$(HOST)/motion_status $(ARM)/motion_status: $(MOTION_LINK) userspace/uart/motion_status.c
$(HOST)/motion_bridge $(ARM)/motion_bridge: $(BRIDGE)
$(HOST)/motionctl $(ARM)/motionctl: $(CTL)
$(HOST)/motion_bridge $(ARM)/motion_bridge $(HOST)/motionctl $(ARM)/motionctl: UART_FLAGS += -Iinclude/uapi

$(HOST)/uart_frame_test: $(FRAME) tests/functional/uart_frame_test.c
$(HOST)/uart_pty_test: $(PORT) tests/functional/uart_pty_test.c
$(HOST)/stm32_uart_peer_test: $(PEER) tests/functional/stm32_uart_peer_test.c
$(HOST)/uart_session_test: $(PEER) tests/functional/uart_session_test.c
$(MOTION_TESTS) $(ARM_TESTS): UART_FLAGS += -DMOTION_BENCH
$(HOST)/motion_control_test $(ARM)/motion_control_test: $(MOTION_PEER) tests/functional/motion_control_test.c
$(HOST)/motion_pty_test $(ARM)/motion_pty_test: $(MOTION_PEER) $(MOTION_LINK) tests/functional/motion_pty_test.c

# 头文件参与依赖判断，只把.c文件送给编译器。openpty由libutil提供。
$(HOST_BINS) $(TEST_BINS): Makefile | $(HOST)
	$(HOSTCC) $(UART_FLAGS) -I$(CORE)/Inc $(filter %.c,$^) -o $@ -lutil

$(ARM_BINS): Makefile | check-arm $(ARM)
	$(ARMCC) $(UART_FLAGS) $(filter %.c,$^) -o $@

$(ARM_TESTS): Makefile | check-arm $(ARM)
	$(ARMCC) $(UART_FLAGS) -I$(CORE)/Inc $(filter %.c,$^) -o $@ -lutil

uart-clean:
	$(RM) $(HOST_BINS) $(ARM_BINS) $(TEST_BINS) $(ARM_TESTS) $(HOST)/uart_periodic_pty
