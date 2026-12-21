obj-m += rk_mpu6500.o

# 厂商内核可能回移接口变更，按实际头文件选择，避免依赖发行版版本号。
ifneq ($(shell grep -F '(*probe_new)' "$(srctree)/include/linux/i2c.h"),)
CFLAGS_rk_mpu6500.o += -DRK_HAS_PROBE_NEW
endif
ifneq ($(shell grep -w 'iio_device_claim_direct_mode' "$(srctree)/include/linux/iio/iio.h"),)
CFLAGS_rk_mpu6500.o += -DRK_HAS_DIRECT_MODE
endif
