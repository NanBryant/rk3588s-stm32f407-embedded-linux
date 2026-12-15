#ifndef _RKCHAR_IOCTL_H
#define _RKCHAR_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define RKCHAR_IOC_MAGIC       'R'

#define RKCHAR_IOC_GET_CAPACITY \
    _IOR(RKCHAR_IOC_MAGIC, 0x00, __u32)

#define RKCHAR_IOC_GET_LENGTH \
    _IOR(RKCHAR_IOC_MAGIC, 0x01, __u32)

#define RKCHAR_IOC_CLEAR \
    _IO(RKCHAR_IOC_MAGIC, 0x02)

#endif
