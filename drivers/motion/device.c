// SPDX-License-Identifier: GPL-2.0
/* RK3588S motion bench. The bridge owns the TTY; it cannot publish status
 * directly. Only a matching, checked STM32 reply updates the observation.
 */
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "motion_protocol.h"
#include "robot_motion.h"

#define RM_WAIT_MS 80
#define RM_RX_IDLE_NS (50 * NSEC_PER_MSEC)
#define RM_FRESH_NS (100 * NSEC_PER_MSEC)

struct rm_reader {
	u32 seen;
};

static DEFINE_MUTEX(lock);
static DEFINE_MUTEX(transaction);
static DECLARE_WAIT_QUEUE_HEAD(changed);
static DECLARE_WAIT_QUEUE_HEAD(bridge_wait);
static DECLARE_WAIT_QUEUE_HEAD(done);

/* lock guards all fields. transaction serializes the entire request/reply
 * including completion collection. Never hold lock while copying user data.
 */
static struct {
	struct rm_status status;
	struct rm_packet tx;
	struct uart_frame request;
	struct uart_rx rx;
	u64 rx_idle_ns;
	int outcome;
	bool controller;
	bool pending;
	bool available;
	bool must_stop;
} dev;

static void publish(void)
{
	WRITE_ONCE(dev.status.generation, dev.status.generation + 1);
	wake_up_interruptible_poll(&changed, EPOLLIN | EPOLLRDNORM);
}

static void invalidate(int error)
{
	dev.status.flags &= ~(RM_VALID | RM_OWNED);
	dev.status.error = error;
	publish();
}

static void expire_status(struct work_struct *work);
static DECLARE_DELAYED_WORK(expiry, expire_status);

static void refresh_age(void)
{
	if ((dev.status.flags & RM_VALID) &&
	    ktime_get_ns() - dev.status.observed_ns >= RM_FRESH_NS)
		invalidate(-ESTALE);
}

static void expire_status(struct work_struct *work)
{
	mutex_lock(&lock);
	refresh_age();
	if (dev.status.flags & RM_VALID) {
		s64 left = dev.status.observed_ns + RM_FRESH_NS - ktime_get_ns();

		mod_delayed_work(system_wq, &expiry,
				 max_t(long, 1, nsecs_to_jiffies(max_t(s64, left, 0))));
	}
	mutex_unlock(&lock);
}

static void finish(int error)
{
	if (error) {
		if (error == -ETIMEDOUT)
			dev.status.timeouts++;
		invalidate(error);
	}
	dev.outcome = error;
	WRITE_ONCE(dev.available, false);
	WRITE_ONCE(dev.pending, false);
	wake_up(&done);
}

static void accept_status(const struct uart_frame *frame, void *unused)
{
	struct motion_status s;
	struct rm_status *last = &dev.status;

	if (!dev.pending || !motion_match(&s, &dev.request, frame))
		return;
	if (ktime_get_ns() >= dev.tx.deadline_ns) {
		finish(-ETIMEDOUT);
		return;
	}

	/* 使能和心跳都不能改变上次确认的目标。即使 CRC 正确也要检查。 */
	if (s.result == MOTION_OK &&
	    (dev.request.type == MOTION_ENABLE || dev.request.type == MOTION_HEARTBEAT) &&
	    (s.left != last->left || s.right != last->right)) {
		finish(-EPROTO);
		return;
	}

	/* Another boot or a changed session can never transfer ownership. */
	if (last->boot != s.boot || last->session != s.session ||
	    s.mode == MOTION_OFF || s.result != MOTION_OK ||
	    (dev.request.type == MOTION_QUERY &&
	     (last->last != s.last || last->mode != s.mode ||
	      last->left != s.left || last->right != s.right)))
		last->flags &= ~RM_OWNED;
	if (dev.request.type == MOTION_PREPARE && s.result == MOTION_OK &&
	    s.boot == last->boot && last->session < s.session)
		last->flags |= RM_OWNED;
	if (s.mode == MOTION_OFF)
		dev.must_stop = false;
	last->flags |= RM_VALID;
	last->observed_ns = ktime_get_ns();
	last->error = 0;
	last->boot = s.boot;
	last->session = s.session;
	last->last = s.last;
	last->left = s.left;
	last->right = s.right;
	last->mode = s.mode;
	last->reason = s.reason;
	last->result = s.result;
	mod_delayed_work(system_wq, &expiry, nsecs_to_jiffies(RM_FRESH_NS) + 1);
	publish();
	finish(0);
}

/* 坏长度可能把完整应答困在半帧中。调用者持锁，且已检查事务期限。 */
static void expire_partial(u64 now)
{
	u32 old_crc;

	if (!dev.rx.used || now < dev.rx_idle_ns)
		return;
	old_crc = dev.rx.bad_crc;
	uart_rx_expire(&dev.rx, accept_status, NULL);
	dev.status.bad_crc += dev.rx.bad_crc - old_crc;
}

static int submit(const struct rm_xfer *x)
{
	struct rm_status *s = &dev.status;
	struct motion_request cmd = { };
	u64 token = dev.tx.cookie + 1;

	if (!(s->flags & RM_LINK))
		return -ENOLINK;
	if (x->reserved[0] || x->reserved[1] ||
	    (x->op != RM_SET && (x->left || x->right)))
		return -EINVAL;
	if (x->left < -MOTION_LIMIT || x->left > MOTION_LIMIT ||
	    x->right < -MOTION_LIMIT || x->right > MOTION_LIMIT)
		return -ERANGE;

	refresh_age();
	switch (x->op) {
	case RM_PREPARE:
		if (!(s->flags & RM_VALID) || !s->boot)
			return -ESTALE;
		if (s->mode != RM_OFF)
			return -EBUSY;
		cmd.number = (u32)token;
		break;
	case RM_QUERY:
	case RM_STOP:
		cmd.number = (u32)token;
		break;
	case RM_ENABLE:
	case RM_SET:
	case RM_HEARTBEAT:
		if (!(s->flags & RM_OWNED) || s->last == U32_MAX)
			return -ESTALE;
		if (s->mode != (x->op == RM_ENABLE ? RM_READY : RM_ON))
			return -EPROTO;
		cmd.boot = s->boot;
		cmd.session = s->session;
		cmd.number = s->last + 1;
		cmd.left = x->left;
		cmd.right = x->right;
		break;
	default:
		return -EINVAL;
	}

	cmd.op = x->op;
	memset(&dev.tx, 0, sizeof(dev.tx));
	memset(&dev.rx, 0, sizeof(dev.rx));
	if (!motion_pack(&dev.request, &cmd))
		return -EINVAL;
	dev.tx.length = uart_encode(&dev.request, dev.tx.data, sizeof(dev.tx.data));
	if (!dev.tx.length)
		return -EINVAL;
	if (x->op == RM_PREPARE)
		dev.must_stop = true;
	dev.tx.cookie = token;
	dev.tx.deadline_ns = ktime_get_ns() + RM_WAIT_MS * NSEC_PER_MSEC;
	WRITE_ONCE(dev.pending, true);
	WRITE_ONCE(dev.available, true);
	wake_up_interruptible_poll(&bridge_wait, EPOLLIN | EPOLLRDNORM);
	return 0;
}

static int exchange(struct rm_xfer *x, bool closing)
{
	int ret;

	if (!mutex_trylock(&transaction))
		return -EBUSY;
	mutex_lock(&lock);
	/* 检查与提交 STOP 在同一临界区，旧控制者不能向重连后的链路发送。 */
	if (closing && !dev.must_stop) {
		ret = 0;
		goto out;
	}
	ret = submit(x);
	if (ret)
		goto out;

	/* 由当前事务的等待者做空闲检查，避免异步回调跨越 cookie。
	 * 尚未收到首字节时，最早也要在一个空闲周期后才可能恢复。
	 */
	while (dev.pending) {
		u64 now = ktime_get_ns();
		u64 wake;
		ktime_t timeout;
		int waited;

		if (now >= dev.tx.deadline_ns) {
			finish(-ETIMEDOUT);
			break;
		}
		expire_partial(now);
		if (!dev.pending)
			break;
		wake = dev.rx.used ? dev.rx_idle_ns : now + RM_RX_IDLE_NS;
		timeout = ns_to_ktime(min_t(u64, wake, dev.tx.deadline_ns) - now);
		mutex_unlock(&lock);
		if (closing)
			waited = wait_event_hrtimeout(done, !READ_ONCE(dev.pending), timeout);
		else
			waited = wait_event_interruptible_hrtimeout(done, !READ_ONCE(dev.pending),
								    timeout);
		mutex_lock(&lock);
		if (dev.pending && waited < 0 && waited != -ETIME)
			finish(-EINTR);
	}
	ret = dev.outcome;
	refresh_age();
	if (!ret && !(dev.status.flags & RM_VALID))
		ret = dev.status.error;
	x->status = dev.status;
out:
	mutex_unlock(&lock);
	mutex_unlock(&transaction);
	return ret;
}

static int control_open(struct inode *inode, struct file *file)
{
	struct rm_reader *reader = kzalloc(sizeof(*reader), GFP_KERNEL);

	if (!reader)
		return -ENOMEM;
	mutex_lock(&lock);
	if (file->f_mode & FMODE_WRITE) {
		if (dev.controller) {
			mutex_unlock(&lock);
			kfree(reader);
			return -EBUSY;
		}
		dev.controller = true;
	}
	reader->seen = dev.status.generation - 1;
	file->private_data = reader;
	mutex_unlock(&lock);
	return nonseekable_open(inode, file);
}

static int control_release(struct inode *inode, struct file *file)
{
	struct rm_xfer stop = { .op = RM_STOP };

	if (file->f_mode & FMODE_WRITE) {
		/* Last reference to this open file. Keep the controller slot
		 * reserved during STOP. Loss of the bridge still relies on the MCU.
		 */
		exchange(&stop, true);
		mutex_lock(&lock);
		dev.must_stop = false;
		dev.controller = false;
		dev.status.flags &= ~RM_OWNED;
		publish();
		mutex_unlock(&lock);
	}
	kfree(file->private_data);
	return 0;
}

static long control_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct rm_reader *reader = file->private_data;
	void __user *ptr = (void __user *)arg;
	struct rm_status s;
	struct rm_xfer x;
	int ret;

	switch (cmd) {
	case RM_IOC_STATUS:
		mutex_lock(&lock);
		refresh_age();
		s = dev.status;
		mutex_unlock(&lock);
		if (copy_to_user(ptr, &s, sizeof(s)))
			return -EFAULT;
		WRITE_ONCE(reader->seen, s.generation);
		return 0;
	case RM_IOC_XFER:
		if (!(file->f_mode & FMODE_WRITE))
			return -EPERM;
		if (copy_from_user(&x, ptr, sizeof(x)))
			return -EFAULT;
		ret = exchange(&x, false);
		if (ret)
			return ret;
		return copy_to_user(ptr, &x, sizeof(x)) ? -EFAULT : 0;
	default:
		return -ENOTTY;
	}
}

static __poll_t control_poll(struct file *file, poll_table *wait)
{
	struct rm_reader *reader = file->private_data;

	poll_wait(file, &changed, wait);
	if (READ_ONCE(reader->seen) != READ_ONCE(dev.status.generation))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static int bridge_open(struct inode *inode, struct file *file)
{
	if ((file->f_mode & (FMODE_READ | FMODE_WRITE)) !=
	    (FMODE_READ | FMODE_WRITE))
		return -EINVAL;
	mutex_lock(&lock);
	if (dev.status.flags & RM_LINK) {
		mutex_unlock(&lock);
		return -EBUSY;
	}
	dev.status.flags = RM_LINK;
	invalidate(-ENODATA);
	mutex_unlock(&lock);
	return nonseekable_open(inode, file);
}

static int bridge_release(struct inode *inode, struct file *file)
{
	mutex_lock(&lock);
	dev.status.flags = 0;
	dev.must_stop = false;
	if (dev.pending)
		finish(-ENOLINK);
	else
		invalidate(-ENOLINK);
	mutex_unlock(&lock);
	return 0;
}

static __poll_t bridge_poll(struct file *file, poll_table *wait)
{
	poll_wait(file, &bridge_wait, wait);
	return READ_ONCE(dev.available) ? EPOLLIN | EPOLLRDNORM : 0;
}

static ssize_t bridge_read(struct file *file, char __user *buf, size_t n,
			   loff_t *pos)
{
	struct rm_packet packet;
	int ret;

	if (n < sizeof(packet))
		return -EMSGSIZE;
	for (;;) {
		mutex_lock(&lock);
		if (dev.available)
			break;
		mutex_unlock(&lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(bridge_wait, READ_ONCE(dev.available));
		if (ret)
			return ret;
	}
	if (ktime_get_ns() >= dev.tx.deadline_ns) {
		finish(-ETIMEDOUT);
		mutex_unlock(&lock);
		return -ESTALE;
	}
	packet = dev.tx;
	WRITE_ONCE(dev.available, false);
	mutex_unlock(&lock);

	if (!copy_to_user(buf, &packet, sizeof(packet)))
		return sizeof(packet);
	mutex_lock(&lock);
	if (dev.pending && dev.tx.cookie == packet.cookie)
		finish(-EFAULT);
	mutex_unlock(&lock);
	return -EFAULT;
}

static ssize_t bridge_write(struct file *file, const char __user *buf, size_t n,
			    loff_t *pos)
{
	struct rm_packet packet;
	u64 now;
	u32 old_crc;
	ssize_t ret = sizeof(packet);

	if (n != sizeof(packet))
		return -EMSGSIZE;
	if (copy_from_user(&packet, buf, n))
		return -EFAULT;
	if (!packet.length || packet.length > sizeof(packet.data) || packet.reserved)
		return -EINVAL;
	mutex_lock(&lock);
	now = ktime_get_ns();
	if (!dev.pending || dev.available || packet.cookie != dev.tx.cookie) {
		ret = -ESTALE;
	} else if (now >= dev.tx.deadline_ns) {
		finish(-ETIMEDOUT);
		ret = -ESTALE;
	} else {
		/* 写线程可能比等待者先取得锁，不得拼接超过空闲期限的片段。 */
		expire_partial(now);
		if (dev.pending) {
			dev.rx_idle_ns = now + RM_RX_IDLE_NS;
			old_crc = dev.rx.bad_crc;
			uart_rx_feed(&dev.rx, packet.data, packet.length, accept_status, NULL);
			dev.status.bad_crc += dev.rx.bad_crc - old_crc;
		}
	}
	mutex_unlock(&lock);
	return ret;
}

static const struct file_operations control_ops = {
	.owner = THIS_MODULE,
	.open = control_open,
	.release = control_release,
	.unlocked_ioctl = control_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = compat_ptr_ioctl,
#endif
	.poll = control_poll,
};

static const struct file_operations bridge_ops = {
	.owner = THIS_MODULE,
	.open = bridge_open,
	.release = bridge_release,
	.read = bridge_read,
	.write = bridge_write,
	.poll = bridge_poll,
};

static ssize_t link_online_show(struct device *device,
				struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", !!(READ_ONCE(dev.status.flags) & RM_LINK));
}
static DEVICE_ATTR_RO(link_online);

static ssize_t timeouts_show(struct device *device,
			     struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(dev.status.timeouts));
}
static DEVICE_ATTR_RO(timeouts);

static ssize_t bad_crc_show(struct device *device,
			    struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(dev.status.bad_crc));
}
static DEVICE_ATTR_RO(bad_crc);

static struct attribute *motion_attrs[] = {
	&dev_attr_link_online.attr,
	&dev_attr_timeouts.attr,
	&dev_attr_bad_crc.attr,
	NULL,
};
ATTRIBUTE_GROUPS(motion);

static struct miscdevice control = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "robot_motion",
	.fops = &control_ops,
	.groups = motion_groups,
	.mode = 0600,
};

static struct miscdevice bridge = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "robot_motion_link",
	.fops = &bridge_ops,
	.mode = 0600,
};

static int __init robot_motion_init(void)
{
	int ret;

	BUILD_BUG_ON(sizeof(struct rm_packet) != 96);
	BUILD_BUG_ON(sizeof(struct rm_status) != 48);
	BUILD_BUG_ON(sizeof(struct rm_xfer) != 64);
	BUILD_BUG_ON(sizeof(dev.tx.data) != UART_MAX_FRAME);
	ret = misc_register(&control);
	if (ret)
		return ret;
	ret = misc_register(&bridge);
	if (ret)
		misc_deregister(&control);
	return ret;
}

static void __exit robot_motion_exit(void)
{
	misc_deregister(&bridge);
	misc_deregister(&control);
	cancel_delayed_work_sync(&expiry);
}

module_init(robot_motion_init);
module_exit(robot_motion_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("RK3588S non-actuating STM32 motion bench");
