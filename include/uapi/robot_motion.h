/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef ROBOT_MOTION_UAPI_H
#define ROBOT_MOTION_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define RM_QUERY      0x10
#define RM_PREPARE    0x11
#define RM_ENABLE     0x12
#define RM_SET        0x13
#define RM_HEARTBEAT  0x14
#define RM_STOP       0x15

#define RM_OFF   0
#define RM_READY 1
#define RM_ON    2
#define RM_REASON_LINK_LOST 3

#define RM_LINK  (1U << 0) /* A bridge process holds the transport endpoint. */
#define RM_VALID (1U << 1) /* The last observation is recent. */
#define RM_OWNED (1U << 2) /* The current controller opened this session. */

struct rm_status {
	__aligned_u64 observed_ns;
	__u32 generation;
	__u32 flags;
	__u32 boot;
	__u32 session;
	__u32 last;
	__s32 error;
	__s16 left;
	__s16 right;
	__u8 mode;
	__u8 reason;
	__u8 result;
	__u8 reserved;
	__u32 timeouts;
	__u32 bad_crc;
};

struct rm_xfer {
	__u32 op;
	__s16 left;
	__s16 right;
	__u32 reserved[2];
	struct rm_status status;
};

#define RM_IOC_STATUS _IOR('R', 0x30, struct rm_status)
#define RM_IOC_XFER   _IOWR('R', 0x31, struct rm_xfer)

/* One read per request, one or more writes per reply. CLOCK_MONOTONIC. */
struct rm_packet {
	__aligned_u64 cookie;
	__aligned_u64 deadline_ns;
	__u32 length;
	__u32 reserved;
	__u8 data[72];
};

#endif
