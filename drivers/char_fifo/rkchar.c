
 // SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/kdev_t.h>
#include <linux/err.h>
#include <linux/mutex.h>
#include <linux/kfifo.h>
#include <linux/wait.h>
#include <linux/uaccess.h>
#include <linux/kernel.h>

#include <linux/poll.h>
#include <linux/atomic.h>

#include <rkchar_ioctl.h>

#define DRIVER_NAME  "rkchar"
#define CLASS_NAME   "rkchar"
#define DEVICE_NAME  "rkchar0"
#define FIFO_SIZE    1024

static dev_t rkchar_devt;
static struct cdev rkchar_cdev;
static struct class *rkchar_class;
static struct device *rkchar_device;

static DEFINE_KFIFO(rkchar_fifo, unsigned char, FIFO_SIZE);
static DEFINE_MUTEX(rkchar_lock);

static atomic_t rkchar_fifo_len = ATOMIC_INIT(0);

static DECLARE_WAIT_QUEUE_HEAD(rkchar_read_queue);
static DECLARE_WAIT_QUEUE_HEAD(rkchar_write_queue);


/* 等待条件：FIFO中存在数据 */
static bool rkchar_data_available(void)
{
    bool available;

    mutex_lock(&rkchar_lock);
    available = !kfifo_is_empty(&rkchar_fifo);
    mutex_unlock(&rkchar_lock);

    return available;
}


/* 等待条件：FIFO中存在空闲空间 */
static bool rkchar_space_available(void)
{
    bool available;

    mutex_lock(&rkchar_lock);
    available = !kfifo_is_full(&rkchar_fifo);
    mutex_unlock(&rkchar_lock);

    return available;
}


/* 打开设备 */
static int rkchar_open(struct inode *inode, struct file *file)
{
    pr_info("%s: opened\n", DRIVER_NAME);

    return nonseekable_open(inode, file);
}


/* 从FIFO读取数据 */
static ssize_t rkchar_read(struct file *file,
                           char __user *buf,
                           size_t count,
                           loff_t *ppos)
{
    unsigned int copied = 0;
    unsigned int len;
    int ret;

    if (!count)
        return 0;

    for (;;) {
        ret = mutex_lock_interruptible(&rkchar_lock);
        if (ret)
            return ret;

        if (!kfifo_is_empty(&rkchar_fifo))
            break;

        mutex_unlock(&rkchar_lock);

        if (file->f_flags & O_NONBLOCK)
            return -EAGAIN;

        ret = wait_event_interruptible(
            rkchar_read_queue,
            rkchar_data_available()
        );

        if (ret)
            return ret;
    }

    len = min_t(size_t, count, kfifo_len(&rkchar_fifo));

    ret = kfifo_to_user(&rkchar_fifo, buf, len, &copied);

    atomic_set(&rkchar_fifo_len, kfifo_len(&rkchar_fifo));

    mutex_unlock(&rkchar_lock);

    if (copied)
        wake_up_interruptible(&rkchar_write_queue);

    if (copied)
        return copied;

    return ret;
}


/* 向FIFO写入数据 */
static ssize_t rkchar_write(struct file *file,
                            const char __user *buf,
                            size_t count,
                            loff_t *ppos)
{
    unsigned int copied = 0;
    unsigned int len;
    int ret;

    if (!count)
        return 0;

    for (;;) {
        ret = mutex_lock_interruptible(&rkchar_lock);
        if (ret)
            return ret;

        if (!kfifo_is_full(&rkchar_fifo))
            break;

        mutex_unlock(&rkchar_lock);

        if (file->f_flags & O_NONBLOCK)
            return -EAGAIN;

        ret = wait_event_interruptible(
            rkchar_write_queue,
            rkchar_space_available()
        );

        if (ret)
            return ret;
    }

    len = min_t(size_t, count, kfifo_avail(&rkchar_fifo));

    ret = kfifo_from_user(&rkchar_fifo, buf, len, &copied);

    atomic_set(&rkchar_fifo_len, kfifo_len(&rkchar_fifo));

    mutex_unlock(&rkchar_lock);

    if (copied)
        wake_up_interruptible(&rkchar_read_queue);

    if (copied)
        return copied;

    return ret;
}


static __poll_t rkchar_poll(struct file *file, poll_table *wait)
{
    __poll_t mask = 0;
    int len;

    /* 注册读取和写入等待队列 */
    poll_wait(file, &rkchar_read_queue, wait);
    poll_wait(file, &rkchar_write_queue, wait);

    len = atomic_read(&rkchar_fifo_len);

    /* FIFO有数据，可以读取 */
    if (len > 0)
        mask |= POLLIN | POLLRDNORM;   //POLLIN	有数据可读 //POLLRDNORM	普通数据可读

    /* FIFO有空间，可以写入 */
    if (len < FIFO_SIZE)
        mask |= POLLOUT | POLLWRNORM;  //POLLOUT 有空间可写 //POLLWRNORM 普通数据可写

    return mask;
}

/* ioctl设备控制接口 */
static long rkchar_ioctl(struct file *file,
                         unsigned int cmd,
                         unsigned long arg)
{
    __u32 value;
    void __user *argp = (void __user *)arg;
    int ret;

    switch (cmd) {

    case RKCHAR_IOC_GET_CAPACITY:
        value = FIFO_SIZE;

        if (copy_to_user(argp, &value, sizeof(value)))
            return -EFAULT;

        break;

    case RKCHAR_IOC_GET_LENGTH:
        ret = mutex_lock_interruptible(&rkchar_lock);
        if (ret)
            return ret;

        value = kfifo_len(&rkchar_fifo);

        mutex_unlock(&rkchar_lock);

        if (copy_to_user(argp, &value, sizeof(value)))
            return -EFAULT;

        break;

    case RKCHAR_IOC_CLEAR:
        ret = mutex_lock_interruptible(&rkchar_lock);
        if (ret)
            return ret;

        kfifo_reset(&rkchar_fifo);
        atomic_set(&rkchar_fifo_len, 0);

        mutex_unlock(&rkchar_lock);

        /* 清空FIFO后，唤醒等待写入的进程 */
        wake_up_interruptible(&rkchar_write_queue);

        break;

    default:
        return -ENOTTY;
    }

    return 0;
}

/* 关闭设备 */
static int rkchar_release(struct inode *inode, struct file *file)
{
    pr_info("%s: released\n", DRIVER_NAME);

    return 0;
}


static const struct file_operations rkchar_fops = {
    .owner   = THIS_MODULE,
    .open    = rkchar_open,
    .read    = rkchar_read,
    .write   = rkchar_write,
    .release = rkchar_release,
    .llseek  = no_llseek,
    .poll = rkchar_poll,
    .unlocked_ioctl = rkchar_ioctl,
};


/* 注册字符设备 */
static int __init rkchar_init(void)
{
    int ret;

    ret = alloc_chrdev_region(&rkchar_devt, 0, 1, DRIVER_NAME);
    if (ret < 0)
        return ret;

    cdev_init(&rkchar_cdev, &rkchar_fops);
    rkchar_cdev.owner = THIS_MODULE;

    ret = cdev_add(&rkchar_cdev, rkchar_devt, 1);
    if (ret < 0)
        goto err_unregister_region;

    rkchar_class = class_create(THIS_MODULE, CLASS_NAME);
    if (IS_ERR(rkchar_class)) {
        ret = PTR_ERR(rkchar_class);
        rkchar_class = NULL;
        goto err_cdev_del;
    }

    rkchar_device = device_create(
        rkchar_class, NULL, rkchar_devt, NULL, DEVICE_NAME
    );

    if (IS_ERR(rkchar_device)) {
        ret = PTR_ERR(rkchar_device);
        rkchar_device = NULL;
        goto err_class_destroy;
    }

    pr_info("%s: registered, major=%u, minor=%u\n",
            DRIVER_NAME, MAJOR(rkchar_devt), MINOR(rkchar_devt));

    return 0;

err_class_destroy:
    class_destroy(rkchar_class);
    rkchar_class = NULL;

err_cdev_del:
    cdev_del(&rkchar_cdev);

err_unregister_region:
    unregister_chrdev_region(rkchar_devt, 1);

    return ret;
}


/* 注销字符设备 */
static void __exit rkchar_exit(void)
{
    device_destroy(rkchar_class, rkchar_devt);
    class_destroy(rkchar_class);
    cdev_del(&rkchar_cdev);
    unregister_chrdev_region(rkchar_devt, 1);

    pr_info("%s: removed\n", DRIVER_NAME);
}


module_init(rkchar_init);
module_exit(rkchar_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("NanBryant");

MODULE_DESCRIPTION("Character device with ioctl control");
MODULE_VERSION("6.0");
