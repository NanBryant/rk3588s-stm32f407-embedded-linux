// SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/pwm.h>
#include <linux/mutex.h>
#include <linux/slab.h>

/* 每个PWM控制设备拥有独立的私有数据 */
struct rk_pwm {
	struct pwm_device *pwm;  /* PWM设备 */
	struct mutex lock;       /* 保护并发读写 */
	unsigned int percent;    /* 最近一次设置成功的占空比 */
};

/*
 * 设置PWM占空比。
 * 0表示关闭输出，1~100表示对应的占空比。
 */
static int rk_pwm_apply(struct rk_pwm *ctx, unsigned int percent)
{
	struct pwm_state state;
	int ret;

	/* 限制占空比范围 */
	if (percent > 100)
		return -ERANGE;

	/* 从设备树配置中获取周期和极性 */
	pwm_init_state(ctx->pwm, &state);

	if (!state.period)
		return -EINVAL;

	/* 将百分比转换为实际有效电平时间 */
	ret = pwm_set_relative_duty_cycle(&state, percent, 100);
	if (ret)
		return ret;

	/* 占空比为0时关闭PWM */
	state.enabled = percent != 0;

	/* 将周期、占空比、极性和使能状态提交给PWM子系统 */
	ret = pwm_apply_state(ctx->pwm, &state);

	/* 仅在配置成功后更新记录 */
	if (!ret)
		ctx->percent = percent;

	return ret;
}

/*
 * 用户读取duty_percent文件时执行。
 * 返回最近一次成功设置的占空比。
 */
static ssize_t duty_percent_show(struct device *dev,
				struct device_attribute *attr,
				char *buf)
{
	struct rk_pwm *ctx = dev_get_drvdata(dev);
	unsigned int percent;

	mutex_lock(&ctx->lock);
	percent = ctx->percent;
	mutex_unlock(&ctx->lock);

	return sysfs_emit(buf, "%u\n", percent);
}

/*
 * 用户向duty_percent文件写入数据时执行。
 * 将用户输入的字符串转换为整数，再配置PWM。
 */
static ssize_t duty_percent_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct rk_pwm *ctx = dev_get_drvdata(dev);
	unsigned int percent;
	int ret;

	/* 以十进制解析用户输入 */
	ret = kstrtouint(buf, 10, &percent);
	if (ret)
		return ret;

	/* 防止多个进程同时修改PWM配置 */
	mutex_lock(&ctx->lock);
	ret = rk_pwm_apply(ctx, percent);
	mutex_unlock(&ctx->lock);

	if (ret)
		return ret;

	return count;
}

/* 定义可读写的sysfs设备属性 */
static DEVICE_ATTR_RW(duty_percent);

/*
 * 设备树匹配成功后执行probe。
 * 完成私有数据分配、PWM资源申请和设备初始化。
 */
static int rk_pwm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rk_pwm *ctx;
	int ret;

	/* 分配设备私有数据，驱动解绑后自动释放 */
	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mutex_init(&ctx->lock);

	/* 根据设备树中的pwm-names申请PWM设备 */
	ctx->pwm = devm_pwm_get(dev, "out");
	if (IS_ERR(ctx->pwm))
		return dev_err_probe(dev, PTR_ERR(ctx->pwm),
				     "cannot get PWM\n");

	/* 初始化时关闭PWM，避免加载驱动后意外输出 */
	ret = rk_pwm_apply(ctx, 0);
	if (ret)
		return dev_err_probe(dev, ret,
				     "cannot initialize PWM\n");

	/* 保存私有数据，供后续读写操作使用 */
	platform_set_drvdata(pdev, ctx);

	/* 向用户空间提供占空比控制接口 */
	return device_create_file(dev, &dev_attr_duty_percent);
}

/*
 * 驱动卸载或系统关闭时停止PWM。
 * 先移除用户访问接口，再关闭输出。
 */
static void rk_pwm_stop(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int ret;

	device_remove_file(dev, &dev_attr_duty_percent);

	ret = rk_pwm_apply(dev_get_drvdata(dev), 0);
	if (ret)
		dev_err(dev, "cannot stop PWM: %d\n", ret);
}

/* 驱动解绑时执行 */
static int rk_pwm_remove(struct platform_device *pdev)
{
	rk_pwm_stop(pdev);

	return 0;
}

/* 与设备树中的compatible属性匹配 */
static const struct of_device_id rk_pwm_match[] = {
	{ .compatible = "nanbryant,rk3588s-pwm-control" },
	{ }
};

MODULE_DEVICE_TABLE(of, rk_pwm_match);

/* 注册Platform驱动 */
static struct platform_driver rk_pwm_driver = {
	.probe = rk_pwm_probe,
	.remove = rk_pwm_remove,
	.shutdown = rk_pwm_stop,

	.driver = {
		.name = "rk_pwm_ctrl",
		.of_match_table = rk_pwm_match,
	},
};

module_platform_driver(rk_pwm_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("NanBryant");
MODULE_DESCRIPTION("RK3588S PWM control driver");
MODULE_VERSION("1.0");
