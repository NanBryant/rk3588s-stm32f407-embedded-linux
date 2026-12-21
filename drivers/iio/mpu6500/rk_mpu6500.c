// SPDX-License-Identifier: GPL-2.0

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>

#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>

#include <linux/bitops.h>

#include <linux/interrupt.h>
#include <linux/iio/buffer.h>
#include <linux/iio/trigger.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>
#include <linux/string.h>

#define MPU_PWR_MGMT_1    0x6b
#define MPU_WHO_AM_I      0x75
#define MPU6500_ID        0x70
#define MPU_ACCEL_XOUT_H  0x3b

/* MPU6500的寄存器地址和寄存器数据均为8位 */
static const struct regmap_config mpu_regmap = {
	.reg_bits = 8,  //寄存器地址位宽为 8 位
	.val_bits = 8,  //寄存器值位宽为 8 位
	.cache_type = REGCACHE_NONE,  //关闭寄存器缓存,都走总写读硬件
};

/* 传感器初始化参数   {寄存器地址，写入的值}   */
static const struct reg_sequence mpu_setup[] = {
	{ 0x6c, 0x00 }, /* 启用六轴 写入0表示六轴全部使能*/
	{ 0x1b, 0x00 }, /* 陀螺仪量程±250°/s */
	{ 0x1c, 0x00 }, /* 加速度计量程±2g */
	{ 0x1a, 0x03 }, /* 陀螺仪低通滤波 */
	{ 0x1d, 0x03 }, /* 加速度计低通滤波 */
	{ 0x19, 0x09 }, /* 1000 / (1 + 9) = 100Hz */
};

/* 驱动卸载或初始化失败时让芯片进入休眠 */
static void mpu_sleep(void *data)
{
	struct regmap *map = data;
	int ret;

	ret = regmap_update_bits(map, MPU_PWR_MGMT_1,
				 BIT(6), BIT(6));
	if (ret)
		dev_warn(regmap_get_device(map),
			 "sleep failed: %d\n", ret);
}

enum mpu_stat {
	DRDY_IRQS, HANDLERS, READ_ERRORS, PUSH_ERRORS, PUSHED,
	MAX_IRQ_GAP_NS, MAX_THREAD_LAG_NS, MAX_READ_NS, STAT_COUNT,
};

struct mpu_data {
	struct regmap *map;
	atomic64_t stats[STAT_COUNT];
	atomic64_t last_irq_ns;
};

/* 每次开启本设备的 DRDY 时重新计数，关闭后保留结果。 */
static ssize_t mpu_stat_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct mpu_data *data = iio_priv(dev_to_iio_dev(dev));
	unsigned int index = to_iio_dev_attr(attr)->address;

	return sysfs_emit(buf, "%lld\n", atomic64_read(&data->stats[index]));
}

static IIO_DEVICE_ATTR(diag_irqs, 0444, mpu_stat_show, NULL, DRDY_IRQS);
static IIO_DEVICE_ATTR(diag_handlers, 0444, mpu_stat_show, NULL, HANDLERS);
static IIO_DEVICE_ATTR(diag_read_errors, 0444, mpu_stat_show, NULL, READ_ERRORS);
static IIO_DEVICE_ATTR(diag_push_errors, 0444, mpu_stat_show, NULL, PUSH_ERRORS);
static IIO_DEVICE_ATTR(diag_pushed, 0444, mpu_stat_show, NULL, PUSHED);
static IIO_DEVICE_ATTR(diag_max_irq_gap_ns, 0444, mpu_stat_show, NULL, MAX_IRQ_GAP_NS);
static IIO_DEVICE_ATTR(diag_max_thread_lag_ns, 0444, mpu_stat_show, NULL, MAX_THREAD_LAG_NS);
static IIO_DEVICE_ATTR(diag_max_read_ns, 0444, mpu_stat_show, NULL, MAX_READ_NS);

static struct attribute *mpu_attrs[] = {
	&iio_dev_attr_diag_irqs.dev_attr.attr,
	&iio_dev_attr_diag_handlers.dev_attr.attr,
	&iio_dev_attr_diag_read_errors.dev_attr.attr,
	&iio_dev_attr_diag_push_errors.dev_attr.attr,
	&iio_dev_attr_diag_pushed.dev_attr.attr,
	&iio_dev_attr_diag_max_irq_gap_ns.dev_attr.attr,
	&iio_dev_attr_diag_max_thread_lag_ns.dev_attr.attr,
	&iio_dev_attr_diag_max_read_ns.dev_attr.attr,
	NULL,
};

static const struct attribute_group mpu_attr_group = {
	.attrs = mpu_attrs,
};

static void mpu_record_max(atomic64_t *peak, s64 ns)
{
	s64 old = atomic64_read(peak);

	while (ns > old) {
		s64 prev = atomic64_cmpxchg(peak, old, ns);

		if (prev == old)
			break;
		old = prev;
	}
}

/* BSP 5.10 返回 errno，测试内核使用返回 bool 的新接口。 */
static int mpu_claim_direct(struct iio_dev *indio_dev)
{
#ifdef RK_HAS_DIRECT_MODE
	return iio_device_claim_direct_mode(indio_dev);
#else
	return iio_device_claim_direct(indio_dev) ? 0 : -EBUSY;
#endif
}

static void mpu_release_direct(struct iio_dev *indio_dev)
{
#ifdef RK_HAS_DIRECT_MODE
	iio_device_release_direct_mode(indio_dev);
#else
	iio_device_release_direct(indio_dev);
#endif
}

static const struct iio_chan_spec mpu_channels[] = {
	{
		.type = IIO_ACCEL,
		.modified = 1,
		.channel2 = IIO_MOD_X,
		.address = 0x3b,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_type_available = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.scan_index = 0,
		.scan_type = {
			.sign = 's',
			.realbits = 16,
			.storagebits = 16,
			.endianness = IIO_BE,
		},
	},
	{
		.type = IIO_ACCEL,
		.modified = 1,
		.channel2 = IIO_MOD_Y,
		.address = 0x3d,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_type_available = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.scan_index = 1,
		.scan_type = {
			.sign = 's',
			.realbits = 16,
			.storagebits = 16,
			.endianness = IIO_BE,
		},
	},
	{
		.type = IIO_ACCEL,
		.modified = 1,
		.channel2 = IIO_MOD_Z,
		.address = 0x3f,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_type_available = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.scan_index = 2,
		.scan_type = {
			.sign = 's',
			.realbits = 16,
			.storagebits = 16,
			.endianness = IIO_BE,
		},
	},
	{
		.type = IIO_ANGL_VEL,
		.modified = 1,
		.channel2 = IIO_MOD_X,
		.address = 0x43,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_type_available = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.scan_index = 3,
		.scan_type = {
			.sign = 's',
			.realbits = 16,
			.storagebits = 16,
			.endianness = IIO_BE,
		},
	},
	{
		.type = IIO_ANGL_VEL,
		.modified = 1,
		.channel2 = IIO_MOD_Y,
		.address = 0x45,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_type_available = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.scan_index = 4,
		.scan_type = {
			.sign = 's',
			.realbits = 16,
			.storagebits = 16,
			.endianness = IIO_BE,
		},
	},
	{
		.type = IIO_ANGL_VEL,
		.modified = 1,
		.channel2 = IIO_MOD_Z,
		.address = 0x47,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_type_available = BIT(IIO_CHAN_INFO_SCALE),
		.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),
		.scan_index = 5,
		.scan_type = {
			.sign = 's',
			.realbits = 16,
			.storagebits = 16,
			.endianness = IIO_BE,
		},
	},

	IIO_CHAN_SOFT_TIMESTAMP(6),
};

#define MPU_SMPLRT_DIV     0x19
#define MPU_GYRO_CONFIG    0x1b
#define MPU_ACCEL_CONFIG   0x1c
#define MPU_FS_MASK        GENMASK(4, 3)
#define MPU_BASE_RATE      1000

struct mpu_scale_cfg {
	unsigned int reg;
	int vals[8];
};

/* 每两个整数表示一个转换系数：整数部分和小数部分 */
static const struct mpu_scale_cfg mpu_accel = {
	.reg = MPU_ACCEL_CONFIG,
	.vals = { 0, 598550, 0, 1197101,
		  0, 2394202, 0, 4788403 },
};

static const struct mpu_scale_cfg mpu_gyro = {
	.reg = MPU_GYRO_CONFIG,
	.vals = { 0, 133231, 0, 266462,
		  0, 532113, 0, 1064225 },
};

static const int mpu_rates[] = { 100, 125, 200, 250 };

static const struct mpu_scale_cfg *mpu_scale_cfg(enum iio_chan_type type)
{
	switch (type) {
	case IIO_ACCEL:
		return &mpu_accel;
	case IIO_ANGL_VEL:
		return &mpu_gyro;
	default:
		return NULL;
	}
}

static int mpu_read_raw(struct iio_dev *indio_dev,
			const struct iio_chan_spec *chan,
			int *val, int *val2, long mask)
{
	struct mpu_data *data = iio_priv(indio_dev);
	const struct mpu_scale_cfg *cfg;
	unsigned int regval, index;
	__be16 raw;
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		ret = mpu_claim_direct(indio_dev);
		if (ret)
			return ret;

		ret = regmap_bulk_read(data->map, chan->address,
				       &raw, sizeof(raw));

		mpu_release_direct(indio_dev);
		if (ret)
			return ret;

		*val = (s16)be16_to_cpu(raw);
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		cfg = mpu_scale_cfg(chan->type);
		if (!cfg)
			return -EINVAL;

		ret = regmap_read(data->map, cfg->reg, &regval);
		if (ret)
			return ret;

		/* 根据寄存器中的量程位查找转换系数 */
		index = ((regval & MPU_FS_MASK) >> 3) * 2;

		*val = cfg->vals[index];
		*val2 = cfg->vals[index + 1];

		return IIO_VAL_INT_PLUS_NANO;

	case IIO_CHAN_INFO_SAMP_FREQ:
		ret = regmap_read(data->map, MPU_SMPLRT_DIV, &regval);
		if (ret)
			return ret;

		*val = MPU_BASE_RATE / (regval + 1);
		return IIO_VAL_INT;

	default:
		return -EINVAL;
	}
}

static int mpu_write_raw(struct iio_dev *indio_dev,
			 const struct iio_chan_spec *chan,
			 int val, int val2, long mask)
{
	struct mpu_data *data = iio_priv(indio_dev);
	const struct mpu_scale_cfg *cfg;
	unsigned int reg, value, i, bits;
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		cfg = mpu_scale_cfg(chan->type);
		if (!cfg || val != 0)
			return -EINVAL;

		/* 检查用户输入是否为支持的转换系数 */
		for (i = 0; i < ARRAY_SIZE(cfg->vals); i += 2) {
			if (cfg->vals[i] == val &&
			    cfg->vals[i + 1] == val2)
				break;
		}

		if (i == ARRAY_SIZE(cfg->vals))
			return -EINVAL;

		reg = cfg->reg;
		bits = MPU_FS_MASK;
		value = (i / 2) << 3;
		break;

	case IIO_CHAN_INFO_SAMP_FREQ:
		if (val2 != 0)
			return -EINVAL;

		for (i = 0; i < ARRAY_SIZE(mpu_rates); i++) {
			if (mpu_rates[i] == val)
				break;
		}

		if (i == ARRAY_SIZE(mpu_rates))
			return -EINVAL;

		reg = MPU_SMPLRT_DIV;
		bits = 0xff;
		value = MPU_BASE_RATE / val - 1;
		break;

	default:
		return -EINVAL;
	}

	/* 防止数据采集期间修改量程和采样频率 */
	ret = mpu_claim_direct(indio_dev);
	if (ret)
		return ret;

	ret = regmap_update_bits(data->map, reg, bits, value);

	if (!ret)
		msleep(20);

	mpu_release_direct(indio_dev);

	return ret;
}

static int mpu_write_raw_get_fmt(struct iio_dev *indio_dev,
				 const struct iio_chan_spec *chan,
				 long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		return IIO_VAL_INT_PLUS_NANO;

	case IIO_CHAN_INFO_SAMP_FREQ:
		return IIO_VAL_INT;

	default:
		return -EINVAL;
	}
}

static int mpu_read_avail(struct iio_dev *indio_dev,
			  const struct iio_chan_spec *chan,
			  const int **vals, int *type, int *length,
			  long mask)
{
	const struct mpu_scale_cfg *cfg;

	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		cfg = mpu_scale_cfg(chan->type);
		if (!cfg)
			return -EINVAL;

		*vals = cfg->vals;
		*type = IIO_VAL_INT_PLUS_NANO;
		*length = ARRAY_SIZE(cfg->vals);

		return IIO_AVAIL_LIST;

	case IIO_CHAN_INFO_SAMP_FREQ:
		*vals = mpu_rates;
		*type = IIO_VAL_INT;
		*length = ARRAY_SIZE(mpu_rates);

		return IIO_AVAIL_LIST;

	default:
		return -EINVAL;
	}
}

static const struct iio_info mpu_info = {
	.attrs = &mpu_attr_group,
	.read_raw = mpu_read_raw,
	.write_raw = mpu_write_raw,
	.write_raw_get_fmt = mpu_write_raw_get_fmt,
	.read_avail = mpu_read_avail,
};


#define MPU_INT_PIN_CFG   0x37
#define MPU_INT_ENABLE    0x38
#define MPU_DATA_RDY_EN  BIT(0)

/* 硬件一次采集完整的六轴数据 */
static const unsigned long mpu_scan_masks[] = {
	GENMASK(5, 0),
	0,
};

struct mpu_scan {
	__be16 channels[6];
	s64 timestamp __aligned(8);
};

/* 硬件中断处理函数 */
static irqreturn_t mpu_irq_handler(int irq, void *dev_id)
{
	struct iio_trigger *trig = dev_id;
	struct mpu_data *data = iio_trigger_get_drvdata(trig);
	s64 now = ktime_get_ns();
	s64 last = atomic64_xchg(&data->last_irq_ns, now);

	atomic64_inc(&data->stats[DRDY_IRQS]);
	if (last)
		mpu_record_max(&data->stats[MAX_IRQ_GAP_NS], now - last);
	iio_trigger_poll(trig);

	return IRQ_HANDLED;
}

/* Buffer启用或关闭时控制传感器中断 */
static int mpu_trigger_set_state(struct iio_trigger *trig, bool state)
{
	struct mpu_data *data = iio_trigger_get_drvdata(trig);
	int i;

	if (state) {
		atomic64_set(&data->last_irq_ns, 0);
		for (i = 0; i < STAT_COUNT; i++)
			atomic64_set(&data->stats[i], 0);
	}

	return regmap_update_bits(data->map,
				  MPU_INT_ENABLE,
				  MPU_DATA_RDY_EN,
				  state ? MPU_DATA_RDY_EN : 0);
}

static const struct iio_trigger_ops mpu_trigger_ops = {
	.set_trigger_state = mpu_trigger_set_state,
	.validate_device = iio_trigger_validate_own_device,
};

/* 在线程上下文中读取传感器数据 */
static irqreturn_t mpu_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct mpu_data *data = iio_priv(indio_dev);
	struct mpu_scan scan;
	__be16 raw[7];
	s64 start;
	int ret;

	atomic64_inc(&data->stats[HANDLERS]);
	/* 取本次触发时保存的 IIO 时间戳，避免误用下一次到达的 IRQ。 */
	mpu_record_max(&data->stats[MAX_THREAD_LAG_NS],
		       iio_get_time_ns(indio_dev) - pf->timestamp);

	/* 清除结构体及对齐填充字节 */
	memset(&scan, 0, sizeof(scan));

	start = ktime_get_ns();
	ret = regmap_bulk_read(data->map,
			       MPU_ACCEL_XOUT_H,
			       raw, sizeof(raw));
	mpu_record_max(&data->stats[MAX_READ_NS], ktime_get_ns() - start);
	if (ret) {
		atomic64_inc(&data->stats[READ_ERRORS]);
		dev_err_ratelimited(&indio_dev->dev,
				    "sample read failed: %d\n", ret);
		goto done;
	}

	/* 加速度数据 */
	memcpy(scan.channels, raw, 3 * sizeof(__be16));

	/* 跳过温度寄存器，复制陀螺仪数据 */
	memcpy(scan.channels + 3, raw + 4, 3 * sizeof(__be16));

	ret = iio_push_to_buffers_with_timestamp(indio_dev,
						 &scan, pf->timestamp);
	if (ret) {
		atomic64_inc(&data->stats[PUSH_ERRORS]);
		dev_warn_ratelimited(&indio_dev->dev,
				     "buffer push failed: %d\n", ret);
	} else {
		atomic64_inc(&data->stats[PUSHED]);
	}

done:
	iio_trigger_notify_done(indio_dev->trig);

	return IRQ_HANDLED;
}

static int mpu_setup_trigger(struct i2c_client *client,
			     struct iio_dev *indio_dev)
{
	struct device *dev = &client->dev;
	struct mpu_data *data = iio_priv(indio_dev);
	struct iio_trigger *trig;
	int ret;

	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL,
				     "missing data ready IRQ\n");

	/* 初始化期间关闭传感器中断 */
	ret = regmap_write(data->map, MPU_INT_ENABLE, 0);
	if (ret)
		return ret;

	/* 高电平脉冲、推挽输出，读取寄存器时清除中断状态 */
	ret = regmap_write(data->map, MPU_INT_PIN_CFG, 0x10);
	if (ret)
		return ret;

	trig = devm_iio_trigger_alloc(dev, "rk_mpu6500-%s",
				      dev_name(dev));
	if (!trig)
		return -ENOMEM;

	trig->ops = &mpu_trigger_ops;
	trig->dev.parent = dev;

	iio_trigger_set_drvdata(trig, data);

	ret = devm_iio_trigger_register(dev, trig);
	if (ret)
		return dev_err_probe(dev, ret,
				     "trigger register failed\n");

	ret = devm_request_irq(dev, client->irq,
			       mpu_irq_handler,
			       IRQF_TRIGGER_RISING,
			       "rk_mpu6500-drdy", trig);
	if (ret)
		return dev_err_probe(dev, ret,
				     "request IRQ failed\n");

	dev_info(dev, "data ready IRQ: %d\n", client->irq);

	return 0;
}

static int mpu_register_iio(struct i2c_client *client,
			    struct regmap *map)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct mpu_data *data;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->map = map;

	indio_dev->name = "rk_mpu6500";
	indio_dev->info = &mpu_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = mpu_channels;
	indio_dev->num_channels = ARRAY_SIZE(mpu_channels);
	indio_dev->available_scan_masks = mpu_scan_masks;

	ret = mpu_setup_trigger(client, indio_dev);
	if (ret)
		return ret;

	ret = devm_iio_triggered_buffer_setup(
		dev, indio_dev,
		iio_pollfunc_store_time,
		mpu_trigger_handler,
		NULL);
	if (ret)
		return dev_err_probe(dev, ret,
				     "buffer setup failed\n");

	ret = devm_iio_device_register(dev, indio_dev);
	if (ret)
		return dev_err_probe(dev, ret,
				     "IIO register failed\n");

	dev_info(dev, "IIO trigger and buffer registered\n");

	return 0;
}

static int mpu_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct regmap *map;
	unsigned int id;
	__be16 raw[7];
	int ret;

	/* 建立I2C寄存器映射 */
	map = devm_regmap_init_i2c(client, &mpu_regmap);
	if (IS_ERR(map))
		return dev_err_probe(dev, PTR_ERR(map),
				     "regmap init failed\n");

	/* 检查芯片型号 */
	ret = regmap_read(map, MPU_WHO_AM_I, &id);
	if (ret)
		return dev_err_probe(dev, ret,
				     "WHO_AM_I read failed\n");

	if (id != MPU6500_ID)
		return dev_err_probe(dev, -ENODEV,
				     "unexpected ID 0x%02x\n", id);

	/* 唤醒芯片，自动选择时钟源 */
	ret = regmap_write(map, MPU_PWR_MGMT_1, 0x01);
	if (ret)
		return dev_err_probe(dev, ret,
				     "wake failed\n");

	/* 注册资源释放时的休眠操作 */
	ret = devm_add_action_or_reset(dev, mpu_sleep, map);
	if (ret)
		return ret;

	msleep(20);

	/* 配置量程、滤波器和采样频率 */
	ret = regmap_multi_reg_write(map, mpu_setup,
				     ARRAY_SIZE(mpu_setup));
	if (ret)
		return dev_err_probe(dev, ret,
				     "setup failed\n");

	/* 等待陀螺仪稳定 */
	msleep(100);

	/* 连续读取加速度、温度和角速度 */
	ret = regmap_bulk_read(map, MPU_ACCEL_XOUT_H,
			       raw, sizeof(raw));
	if (ret)
		return dev_err_probe(dev, ret,
				     "sample read failed\n");

	dev_info(dev,
		 "WHO_AM_I=0x%02x accel=(%d,%d,%d) gyro=(%d,%d,%d)\n",
		 id,
		 (s16)be16_to_cpu(raw[0]),
		 (s16)be16_to_cpu(raw[1]),
		 (s16)be16_to_cpu(raw[2]),
		 (s16)be16_to_cpu(raw[4]),
		 (s16)be16_to_cpu(raw[5]),
		 (s16)be16_to_cpu(raw[6]));

	return mpu_register_iio(client, map);
}

static const struct of_device_id mpu_of_match[] = {
	{ .compatible = "nanbryant,rk-mpu6500" },
	{ }
};
MODULE_DEVICE_TABLE(of, mpu_of_match);

static const struct i2c_device_id mpu_i2c_ids[] = {
	{ "rk-mpu6500", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mpu_i2c_ids);

static struct i2c_driver mpu_driver = {
	.driver = {
		.name = "rk_mpu6500",
		.of_match_table = mpu_of_match,
	},
	.id_table = mpu_i2c_ids,
#ifdef RK_HAS_PROBE_NEW
	.probe_new = mpu_probe,
#else
	.probe = mpu_probe,
#endif
};

module_i2c_driver(mpu_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MPU6500 I2C driver for Orange Pi 5 Pro");
