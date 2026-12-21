// SPDX-License-Identifier: GPL-2.0
/* 仅用于无外设的 QEMU。独立注册软件控制器，消息仍经过内核 SPI core。 */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/spi/spi.h>

static struct device *root;
static struct spi_controller *ctlr;
static unsigned int fault;
static unsigned int delaying;
module_param(fault, uint, 0600);
module_param(delaying, uint, 0400);
MODULE_PARM_DESC(fault, "33-byte frame: 1 corrupt, 2 short, 3 timeout, 4 I/O error, 5 delay");

static int sim_message(struct spi_controller *controller, struct spi_message *msg)
{
	struct spi_transfer *xfer;
	u8 *rx;

	msg->status = -EINVAL;
	msg->actual_length = 0;
	if (!list_is_singular(&msg->transfers))
		goto done;
	xfer = list_first_entry(&msg->transfers, struct spi_transfer, transfer_list);
	rx = xfer->rx_buf;
	if (!rx || !xfer->tx_buf || !xfer->len || xfer->bits_per_word != 8 ||
	    xfer->speed_hz != 1000000)
		goto done;

	msg->status = 0;
	msg->actual_length = xfer->len;
	memcpy(rx, xfer->tx_buf, xfer->len);
	/* 前八帧正常，验证失败时保留已完成计数，下一次运行可恢复。 */
	if (xfer->len == 33) {
		switch (READ_ONCE(fault)) {
		case 1:
			rx[32] ^= 1;
			break;
		case 2:
			msg->actual_length--;
			break;
		case 3:
			msg->status = -ETIMEDOUT;
			msg->actual_length = 0;
			break;
		case 4:
			msg->status = -EIO;
			msg->actual_length = 0;
			break;
		case 5:
			WRITE_ONCE(delaying, 1);
			msleep(300);
			WRITE_ONCE(delaying, 0);
			break;
		}
	}
done:
	spi_finalize_current_message(controller);
	return 0;
}

static int __init sim_init(void)
{
	struct spi_board_info board = {
		.modalias = "rk_spi_loop",
		.max_speed_hz = 1000000,
	};
	int ret;

	root = root_device_register("rk_spi_sim");
	if (IS_ERR(root))
		return PTR_ERR(root);
	/* 两个测试内核的 spi_alloc_master/host 都调用这个导出接口，false 为主机。 */
	ctlr = __spi_alloc_controller(root, 0, false);
	if (!ctlr) {
		ret = -ENOMEM;
		goto drop_root;
	}
	ctlr->bus_num = -1;
	ctlr->num_chipselect = 1;
	ctlr->bits_per_word_mask = SPI_BPW_MASK(8);
	ctlr->transfer_one_message = sim_message;
	ret = spi_register_controller(ctlr);
	if (ret) {
		spi_controller_put(ctlr);
		goto drop_root;
	}
	if (spi_new_device(ctlr, &board))
		return 0;
	spi_unregister_controller(ctlr);
	ret = -ENODEV;
drop_root:
	root_device_unregister(root);
	return ret;
}

static void __exit sim_exit(void)
{
	spi_unregister_controller(ctlr);
	root_device_unregister(root);
}

module_init(sim_init);
module_exit(sim_exit);
MODULE_DESCRIPTION("Isolated SPI loopback fault injection for QEMU");
MODULE_LICENSE("GPL");
