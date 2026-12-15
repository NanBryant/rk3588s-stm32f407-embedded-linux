
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/input.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/jiffies.h>

#define DRIVER_NAME "rk3588s-gpio-button"
#define BUTTON_DEBOUNCE_MS 20

struct rk_button {
    struct gpio_desc *gpiod;
    struct input_dev *input;
    struct delayed_work debounce_work; //这里使用工作队列处理GPIO读取，因为部分GPIO控制器可能需要睡眠，不能在硬中断上下文直接读取
    int irq;
    int last_state;
};

/* 延迟读取GPIO，过滤机械按键抖动 */
static void rk_button_debounce_work(struct work_struct *work)
{
    struct rk_button *button =container_of(to_delayed_work(work),struct rk_button, debounce_work);

    int state;

    state = gpiod_get_value_cansleep(button->gpiod);
    if (state < 0) {
        dev_err(button->input->dev.parent,"failed to read GPIO: %d\n", state);
        return;
    }

    /* GPIO_ACTIVE_LOW已由GPIO子系统处理 */
    if (state != button->last_state) {
        button->last_state = state;

        input_report_key(button->input, KEY_ENTER, state);
        input_sync(button->input);
    }
}

/* GPIO中断：延后处理，避免在中断上下文读取GPIO */
static irqreturn_t rk_button_irq(int irq, void *data)
{
    struct rk_button *button = data;

    mod_delayed_work(system_wq,&button->debounce_work,msecs_to_jiffies(BUTTON_DEBOUNCE_MS));//中断发生后延迟20ms再读取gpio，消抖

    return IRQ_HANDLED;
}

static int rk_button_probe(struct platform_device *pdev)
{
    struct device *dev = &pdev->dev;
    struct rk_button *button;
    int state;
    int ret;

    button = devm_kzalloc(dev, sizeof(*button), GFP_KERNEL);
    if (!button)
        return -ENOMEM;

    /* 获取设备树中定义的button-gpios */
    button->gpiod = devm_gpiod_get(dev, "button", GPIOD_IN);
    if (IS_ERR(button->gpiod))
        return dev_err_probe(dev, PTR_ERR(button->gpiod),
                             "failed to get button GPIO\n");

    /* 获取GPIO对应的Linux IRQ */
    button->irq = gpiod_to_irq(button->gpiod);
    if (button->irq < 0)
        return dev_err_probe(dev, button->irq,
                             "failed to get GPIO IRQ\n");

    /* 读取初始按键状态 */
    state = gpiod_get_value_cansleep(button->gpiod);
    if (state < 0)
        return state;

    button->last_state = state;

    /* 注册Linux Input设备 */
    button->input = devm_input_allocate_device(dev);
    if (!button->input)
        return -ENOMEM;

    button->input->name = "RK3588S GPIO Button";
    button->input->phys = "rk3588s-gpio-button/input0";
    button->input->dev.parent = dev;

    input_set_capability(button->input, EV_KEY, KEY_ENTER);

    ret = input_register_device(button->input);
    if (ret)
        return dev_err_probe(dev, ret,
                             "failed to register input device\n");

    /* 初始化按键消抖工作 */
    INIT_DELAYED_WORK(&button->debounce_work,rk_button_debounce_work);

    platform_set_drvdata(pdev, button);

    /* 同时检测按下和松开 */
    ret = devm_request_irq(dev, button->irq,
                           rk_button_irq,
                           IRQF_TRIGGER_RISING |
                           IRQF_TRIGGER_FALLING,
                           DRIVER_NAME, button);
    if (ret) {
        cancel_delayed_work_sync(&button->debounce_work);
        return dev_err_probe(dev, ret,
                             "failed to request IRQ\n");
    }

    dev_info(dev, "button registered, irq=%d\n", button->irq);

    return 0;
}

static int rk_button_remove(struct platform_device *pdev)
{
    struct rk_button *button = platform_get_drvdata(pdev);

    /* 先停止中断，再取消未完成的消抖任务 */
    disable_irq(button->irq);
    cancel_delayed_work_sync(&button->debounce_work);

    dev_info(&pdev->dev, "button removed\n");

    return 0;
}

static const struct of_device_id rk_button_of_match[] = {
    { .compatible = "nanbryant,rk3588s-gpio-button" },
    { }
};

MODULE_DEVICE_TABLE(of, rk_button_of_match);

static struct platform_driver rk_button_driver = {
    .probe = rk_button_probe,
    .remove = rk_button_remove,
    .driver = {
        .name = DRIVER_NAME,
        .of_match_table = rk_button_of_match,
    },
};

module_platform_driver(rk_button_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("NanBryant");
MODULE_DESCRIPTION("RK3588S GPIO button driver with IRQ and input subsystem");
MODULE_VERSION("1.0");
