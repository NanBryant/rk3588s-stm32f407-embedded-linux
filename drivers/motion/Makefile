# SPDX-License-Identifier: GPL-2.0
obj-m += robot_motion.o
robot_motion-y := device.o wire.o
ccflags-y += -I$(src)/../../include/uapi -I$(src)/../../common
# Linux 5.10 defaults to gnu89. Only the shared C99 codec needs a newer dialect.
CFLAGS_wire.o += -std=gnu11 -Wno-declaration-after-statement
