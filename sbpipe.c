// SPDX-License-Identifier: GPL-2.0
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>

#define DEVICE_COUNT 2
#define ATOMIC_WRITE_SIZE 64U

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring capacity in bytes per device (minimum 64)");

struct sbpipe_device {
	struct cdev cdev;
	dev_t devt;
	struct mutex lock;
	wait_queue_head_t readers;
	wait_queue_head_t writers;
	char *buffer;
	char *write_stage;
	size_t head;
	size_t tail;
	size_t count;
	unsigned int writer_count;
};

static struct sbpipe_device devices[DEVICE_COUNT];
static struct class *sbclass;
static dev_t first_dev;
static bool ready;

static size_t advance(size_t offset, size_t len)
{
	size_t until_wrap = capacity - offset;

	return len < until_wrap ? offset + len : len - until_wrap;
}

/* Check each committed transition while the snapshot is still protected. */
static void check_ring(struct sbpipe_device *dev)
{
	lockdep_assert_held(&dev->lock);
	WARN_ON_ONCE(dev->head >= capacity || dev->tail >= capacity ||
		     dev->count > capacity ||
		     advance(dev->head, dev->count) != dev->tail);
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_device *dev;
	int ret;

	/* A node can appear before module init has finished publishing both. */
	if (!smp_load_acquire(&ready))
		return -ENODEV;
	dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);
	ret = stream_open(inode, file);
	if (ret)
		return ret;
	file->private_data = dev;
	if (file->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		WRITE_ONCE(dev->writer_count, dev->writer_count + 1);
		mutex_unlock(&dev->lock);
	}
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_device *dev = file->private_data;
	bool last_writer;

	if (!(file->f_mode & FMODE_WRITE))
		return 0;
	mutex_lock(&dev->lock);
	WRITE_ONCE(dev->writer_count, dev->writer_count - 1);
	last_writer = !dev->writer_count;
	mutex_unlock(&dev->lock);
	if (last_writer)
		wake_up_interruptible(&dev->readers);
	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *buf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = file->private_data;
	size_t first;
	int ret;

	if (!len)
		return 0;
	for (;;) {
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
		if (dev->count)
			break;
		if (!dev->writer_count) {
			mutex_unlock(&dev->lock);
			return 0;
		}
#ifdef SBPIPE_TEST_BOUNDED_WAIT
		/* Test variant only: bound a wait which holds the writer's lock. */
		if (!(file->f_flags & O_NONBLOCK)) {
			ret = wait_event_interruptible_timeout(dev->readers,
				READ_ONCE(dev->count), msecs_to_jiffies(1250));
			mutex_unlock(&dev->lock);
			return ret < 0 ? ret : -ETIMEDOUT;
		}
#endif
		mutex_unlock(&dev->lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		lockdep_assert_not_held(&dev->lock);
		ret = wait_event_interruptible(dev->readers,
			READ_ONCE(dev->count) || !READ_ONCE(dev->writer_count));
		if (ret)
			return ret;
	}

	len = min(len, dev->count);
	first = min(len, capacity - dev->head);
	if (copy_to_user(buf, dev->buffer + dev->head, first) ||
	    (len > first && copy_to_user(buf + first, dev->buffer, len - first))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	dev->head = advance(dev->head, len);
	WRITE_ONCE(dev->count, dev->count - len);
	check_ring(dev);
	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->writers);
	return len;
}

static ssize_t sbpipe_write(struct file *file, const char __user *buf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = file->private_data;
	size_t required, first;
	int ret;

	if (!len)
		return 0;
	required = len <= ATOMIC_WRITE_SIZE ? len : 1;
	for (;;) {
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
		if (capacity - dev->count >= required)
			break;
		mutex_unlock(&dev->lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		lockdep_assert_not_held(&dev->lock);
		ret = wait_event_interruptible(dev->writers,
			capacity - READ_ONCE(dev->count) >= required);
		if (ret)
			return ret;
	}

	len = min(len, capacity - dev->count);
	/* A failed copy must leave both ring bytes and indices untouched. */
	if (copy_from_user(dev->write_stage, buf, len)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	first = min(len, capacity - dev->tail);
	memcpy(dev->buffer + dev->tail, dev->write_stage, first);
	if (len > first)
		memcpy(dev->buffer, dev->write_stage + first, len - first);
	dev->tail = advance(dev->tail, len);
	WRITE_ONCE(dev->count, dev->count + len);
	check_ring(dev);
	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->readers);
	return len;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_device *dev = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &dev->readers, wait);
	poll_wait(file, &dev->writers, wait);
	mutex_lock(&dev->lock);
	if (dev->count)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->count < capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&dev->lock);
	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner = THIS_MODULE,
	.open = sbpipe_open,
	.release = sbpipe_release,
	.read = sbpipe_read,
	.write = sbpipe_write,
	.poll = sbpipe_poll,
};

static void sbpipe_remove(int index)
{
	struct sbpipe_device *dev = &devices[index];

	device_destroy(sbclass, dev->devt);
	cdev_del(&dev->cdev);
}

static void sbpipe_free_buffers(void)
{
	int i;

	for (i = 0; i < DEVICE_COUNT; i++) {
		kvfree(devices[i].write_stage);
		kvfree(devices[i].buffer);
	}
}

static int __init sbpipe_init(void)
{
	struct sbpipe_device *dev;
	struct device *node;
	int i, ret;

	if (capacity < ATOMIC_WRITE_SIZE || capacity > MAX_RW_COUNT)
		return -EINVAL;
	for (i = 0; i < DEVICE_COUNT; i++) {
		dev = &devices[i];
		dev->buffer = kvmalloc(capacity, GFP_KERNEL);
		dev->write_stage = kvmalloc(capacity, GFP_KERNEL);
		if (!dev->buffer || !dev->write_stage) {
			ret = -ENOMEM;
			goto err_buffers;
		}
		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->readers);
		init_waitqueue_head(&dev->writers);
	}
	ret = alloc_chrdev_region(&first_dev, 0, DEVICE_COUNT, "sbpipe");
	if (ret)
		goto err_buffers;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
	sbclass = class_create(THIS_MODULE, "sbpipe");
#else
	sbclass = class_create("sbpipe");
#endif
	if (IS_ERR(sbclass)) {
		ret = PTR_ERR(sbclass);
		goto err_region;
	}
	for (i = 0; i < DEVICE_COUNT; i++) {
		dev = &devices[i];
		dev->devt = MKDEV(MAJOR(first_dev), MINOR(first_dev) + i);
		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;
		ret = cdev_add(&dev->cdev, dev->devt, 1);
		if (ret)
			goto err_devices;
		node = device_create(sbclass, NULL, dev->devt, NULL, "sbpipe%d", i);
		if (IS_ERR(node)) {
			ret = PTR_ERR(node);
			cdev_del(&dev->cdev);
			goto err_devices;
		}
	}
	smp_store_release(&ready, true);
	pr_info("sbpipe: loaded major=%u capacity=%u devices=%u\n",
		MAJOR(first_dev), capacity, DEVICE_COUNT);
	return 0;

err_devices:
	while (i-- > 0)
		sbpipe_remove(i);
	class_destroy(sbclass);
err_region:
	unregister_chrdev_region(first_dev, DEVICE_COUNT);
err_buffers:
	sbpipe_free_buffers();
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = DEVICE_COUNT - 1; i >= 0; i--)
		sbpipe_remove(i);
	class_destroy(sbclass);
	unregister_chrdev_region(first_dev, DEVICE_COUNT);
	sbpipe_free_buffers();
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Two independent bounded byte-stream devices");
