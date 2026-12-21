// SPDX-License-Identifier: GPL-2.0
/* 外部 MOSI/MISO 回环。绑定时保持总线静默，只有显式写 run 才传输。 */
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>

#include "spi_loop.h"

struct loop_data {
	struct mutex lock;
	u8 *tx;
	u8 *rx;
	u32 runs;
	u32 passed;
	u32 bytes;
	u32 length;
	u32 actual;
	int mismatch;
	int status;
};

static int loop_transfer(struct spi_device *spi, struct loop_data *data, u32 len)
{
	struct spi_transfer xfer = {
		.tx_buf = data->tx,
		.rx_buf = data->rx,
		.len = len,
		.bits_per_word = 8,
		.speed_hz = 1000000,
	};
	struct spi_message msg;
	unsigned int i;
	int ret;

	rk_loop_fill(data->tx, data->rx, len, data->runs * 32 + data->passed);
	spi_message_init_with_transfers(&msg, &xfer, 1);
	ret = spi_sync(spi, &msg);
	data->length = len;
	data->actual = msg.actual_length;
	if (ret)
		return ret;
	if (msg.actual_length != len)
		return -EMSGSIZE;
	for (i = 0; i < len; i++) {
		if (data->rx[i] != data->tx[i]) {
			data->mismatch = i;
			return -EBADMSG;
		}
	}
	data->bytes += len;
	data->passed++;
	return 0;
}

static ssize_t run_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct loop_data *data = dev_get_drvdata(dev);
	unsigned int i;
	int ret = 0;

	if (!sysfs_streq(buf, "1"))
		return -EINVAL;
	/* 缓冲区在同步传输期间归当前请求独占，重复启动直接返回忙。 */
	if (!mutex_trylock(&data->lock))
		return -EBUSY;
	data->runs++;
	data->passed = 0;
	data->bytes = 0;
	data->mismatch = -1;
	for (i = 0; i < ARRAY_SIZE(rk_loop_lengths); i++) {
		ret = loop_transfer(to_spi_device(dev), data, rk_loop_lengths[i]);
		if (ret)
			break;
	}
	data->status = ret;
	mutex_unlock(&data->lock);
	if (ret)
		return ret;
	return count;
}
static DEVICE_ATTR_WO(run);

static ssize_t result_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct loop_data *data = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&data->lock);
	n = sysfs_emit(buf, "runs=%u status=%d passed=%u bytes=%u len=%u actual=%u mismatch=%d\n",
		       data->runs, data->status, data->passed, data->bytes,
		       data->length, data->actual, data->mismatch);
	mutex_unlock(&data->lock);
	return n;
}
static DEVICE_ATTR_RO(result);

static struct attribute *loop_attrs[] = {
	&dev_attr_run.attr,
	&dev_attr_result.attr,
	NULL,
};
ATTRIBUTE_GROUPS(loop);

static bool loop_target(struct spi_device *spi)
{
	struct device *parent = spi->controller->dev.parent;
	struct device_node *node;
	bool ok;

	/* 测试控制器仅在隔离虚拟机主动注册。物理口限定板型、总线与子节点。 */
	if (parent && !strcmp(dev_name(parent), "rk_spi_sim") &&
	    !strcmp(spi->modalias, "rk_spi_loop") && !spi->dev.of_node)
		return true;
	if (strcmp(dev_name(&spi->dev), "spi0.0") ||
	    !of_machine_is_compatible("rockchip,rk3588s-orangepi-5-pro"))
		return false;
	node = of_find_node_by_path("/spi@feb00000/spidev@0");
	ok = node && node == spi->dev.of_node &&
	     of_device_is_compatible(node, "rockchip,spidev");
	of_node_put(node);
	return ok;
}

static int loop_probe(struct spi_device *spi)
{
	struct loop_data *data;

	if (!loop_target(spi))
		return -ENODEV;
	if (spi->mode || spi->bits_per_word != 8 || spi->max_speed_hz < 1000000)
		return -EINVAL;

	data = devm_kzalloc(&spi->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	/* 控制器可能执行 DMA。收发缓冲分别分配，传输数据不放在内核栈上。 */
	data->tx = devm_kmalloc(&spi->dev, RK_LOOP_MAX, GFP_KERNEL);
	data->rx = devm_kmalloc(&spi->dev, RK_LOOP_MAX, GFP_KERNEL);
	if (!data->tx || !data->rx)
		return -ENOMEM;
	mutex_init(&data->lock);
	data->mismatch = -1;
	data->status = -ENODATA;
	spi_set_drvdata(spi, data);
	return 0;
}

/* 不声明通用 spidev 匹配表。实板上由测试脚本对单个设备临时指定驱动。 */
static struct spi_driver loop_driver = {
	.driver = {
		.name = "rk_spi_loop",
		.dev_groups = loop_groups,
	},
	.probe = loop_probe,
};
module_spi_driver(loop_driver);

MODULE_DESCRIPTION("RK3588S SPI0 external loopback diagnostic");
MODULE_LICENSE("GPL");
