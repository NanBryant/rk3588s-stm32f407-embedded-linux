// SPDX-License-Identifier: GPL-2.0

#include <linux/init.h>
#include <linux/module.h>

#define DRIVER_NAME "rk3588s_hello_world"

/*
 * 模块加载函数
 * 验证内核模块初始化流程是否正常
 */
static int __init hello_world_init(void)
{
    pr_info("%s: module loaded successfully\n", DRIVER_NAME);

    return 0;
}

/*
 * 模块卸载函数
 * 验证内核模块退出流程是否正常
 */
static void __exit hello_world_exit(void)
{
    pr_info("%s: module unloaded successfully\n", DRIVER_NAME);
}

module_init(hello_world_init);
module_exit(hello_world_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("RK3588S Embedded Linux Driver & BSP Platform");
MODULE_DESCRIPTION("Basic Linux kernel module for RK3588S");
MODULE_VERSION("1.0");
