################################################################################
#
# rkbench
#
################################################################################

RKBENCH_VERSION = 1
RKBENCH_SITE = $(abspath $(BR2_EXTERNAL_RKBENCH_PATH)/../..)
RKBENCH_SITE_METHOD = local
RKBENCH_DEPENDENCIES = busybox
RKBENCH_LICENSE = GPL-2.0 (kernel modules), NOASSERTION (userspace)
RKBENCH_OVERRIDE_SRCDIR_RSYNC_EXCLUSIONS = \
	--exclude=/build --exclude=/docs --exclude=/drivers --exclude=/bsp \
	--exclude=/scripts --exclude='*.ko' --exclude='*.o'

define RKBENCH_BUILD_CMDS
	$(TARGET_MAKE_ENV) $(MAKE) -C $(@D) CROSS_COMPILE="$(TARGET_CROSS)" \
		ARMCC="$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS)" bsp-tools
endef

define RKBENCH_INSTALL_TARGET_CMDS
	$(INSTALL) -d $(TARGET_DIR)/lib/modules/5.10.160-rkbench1/extra
	for mod in robot_motion rk_mpu6500 gpio_button rk_spi_loop rk_pwm_ctrl; do \
		$(INSTALL) -m 0644 "$(RK_MODULE_DIR)/$$mod.ko" \
			$(TARGET_DIR)/lib/modules/5.10.160-rkbench1/extra/ || exit 1; \
	done
	for tool in motionctl motion_bridge motion_status; do \
		$(INSTALL) -D -m 0755 $(@D)/build/uart/arm64/$$tool \
			$(TARGET_DIR)/bin/$$tool || exit 1; \
	done
	$(INSTALL) -D -m 0755 $(@D)/build/iio/arm64/mpu6500_buffer_test \
		$(TARGET_DIR)/usr/bin/mpu6500_buffer_test
	$(INSTALL) -D -m 0755 $(@D)/build/spi/arm64/spi_loop_test \
		$(TARGET_DIR)/usr/bin/spi_loop_test
	$(INSTALL) -D -m 0755 $(@D)/build/bsp-tools/robot_motion_test \
		$(TARGET_DIR)/usr/libexec/robot_motion_test
	$(INSTALL) -D -m 0755 $(RKBENCH_PKGDIR)/rkbench \
		$(TARGET_DIR)/usr/bin/rkbench
	$(INSTALL) -D -m 0755 $(RKBENCH_PKGDIR)/S60rkbench \
		$(TARGET_DIR)/etc/init.d/S60rkbench
	$(SED) '/^::sysinit:\/usr\/bin\/rkbench /d' $(TARGET_DIR)/etc/inittab
	printf '%s\n' '::sysinit:/usr/bin/rkbench board-once' \
		'::sysinit:/usr/bin/rkbench qemu-test' \
		'::sysinit:/usr/bin/rkbench qemu-finish' >> $(TARGET_DIR)/etc/inittab
endef

$(eval $(generic-package))
