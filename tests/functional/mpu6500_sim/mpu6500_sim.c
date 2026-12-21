// SPDX-License-Identifier: GPL-2.0
/* QEMU-only fixture. No physical bus, GPIO or register mapping. */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irq_sim.h>
#include <linux/kthread.h>
#include <linux/module.h>

#define INT_ENABLE 0x38
#define ACCEL_XOUT 0x3b
#define WHO_AM_I   0x75
#define DIVIDER    0x19
#define ADDRESS    0x68

static bool bad_id;
static unsigned int fail_every;
static unsigned int delay_ms;
module_param(bad_id, bool, 0444);
module_param(fail_every, uint, 0600);
module_param(delay_ms, uint, 0600);

static struct i2c_client *client;
static struct irq_domain *domain;
static unsigned int drdy;
static struct task_struct *producer;
static unsigned int reads;

/* Six signed channels with a distinct temperature word in the middle. */
static u8 regs[128] = {
	[WHO_AM_I] = 0x70,
	[ACCEL_XOUT] = 0x40, 0x00, 0xc0, 0x00, 0x00, 0x00,
	0x55, 0xaa, 0xff, 0xff, 0x7f, 0xff, 0x80, 0x00,
};

static int simulate_xfer(struct i2c_adapter *adapter, struct i2c_msg *msg, int n)
{
	unsigned int reg, interval, delay;

	if (n < 1 || msg[0].addr != ADDRESS || !msg[0].len ||
	    (msg[0].flags & I2C_M_RD))
		return -EOPNOTSUPP;
	reg = msg[0].buf[0];
	if (reg >= sizeof(regs))
		return -EINVAL;

	/* The I2C core serializes transfers. The IRQ producer only observes
	 * the divider and interrupt-enable bits.
	 */
	if (n == 1 && msg[0].len == 2) {
		WRITE_ONCE(regs[reg], msg[0].buf[1]);
		return 1;
	}
	if (n != 2 || msg[0].len != 1 || msg[1].addr != ADDRESS ||
	    !(msg[1].flags & I2C_M_RD) || reg + msg[1].len > sizeof(regs))
		return -EOPNOTSUPP;
	if (reg == ACCEL_XOUT && msg[1].len == 14 && (regs[INT_ENABLE] & 1)) {
		interval = READ_ONCE(fail_every);
		delay = min(READ_ONCE(delay_ms), 100U);
		if (delay)
			msleep(delay);
		if (interval && !(++reads % interval))
			return -EIO;
	}
	memcpy(msg[1].buf, regs + reg, msg[1].len);
	return 2;
}

static u32 capabilities(struct i2c_adapter *adapter)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm sim_algorithm = {
	.master_xfer = simulate_xfer,
	.functionality = capabilities,
};

static struct i2c_adapter bus = {
	.owner = THIS_MODULE,
	.algo = &sim_algorithm,
	.nr = 1,
	.name = "mpu6500-sim",
};

static int produce(void *unused)
{
	while (!kthread_should_stop()) {
		unsigned int us = (READ_ONCE(regs[DIVIDER]) + 1) * 1000;

		usleep_range(us, us + 200);
		if (READ_ONCE(regs[INT_ENABLE]) & 1)
			irq_set_irqchip_state(drdy, IRQCHIP_STATE_PENDING, true);
	}
	return 0;
}

static int __init sim_init(void)
{
	struct i2c_board_info info = { I2C_BOARD_INFO("rk-mpu6500", ADDRESS) };
	int ret;

	if (bad_id)
		regs[WHO_AM_I] = 0xff;
	domain = irq_domain_create_sim(NULL, 1);
	if (IS_ERR(domain))
		return PTR_ERR(domain);
	drdy = irq_create_mapping(domain, 0);
	if (!drdy) {
		ret = -ENOMEM;
		goto remove_domain;
	}
	info.irq = drdy;
	ret = i2c_add_numbered_adapter(&bus);
	if (ret)
		goto unmap;
	client = i2c_new_client_device(&bus, &info);
	if (IS_ERR(client)) {
		ret = PTR_ERR(client);
		goto remove_bus;
	}
	producer = kthread_run(produce, NULL, "mpu6500-sim");
	if (!IS_ERR(producer))
		return 0;
	ret = PTR_ERR(producer);
	i2c_unregister_device(client);
remove_bus:
	i2c_del_adapter(&bus);
unmap:
	irq_dispose_mapping(drdy);
remove_domain:
	irq_domain_remove_sim(domain);
	return ret;
}

static void __exit sim_exit(void)
{
	kthread_stop(producer);
	i2c_unregister_device(client);
	i2c_del_adapter(&bus);
	irq_dispose_mapping(drdy);
	irq_domain_remove_sim(domain);
}

module_init(sim_init);
module_exit(sim_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MPU6500 virtual adapter and DRDY injector for isolated guest tests");
