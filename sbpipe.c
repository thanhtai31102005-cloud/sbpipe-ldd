#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/mm.h>

#define DEVICE_NAME       "sbpipe"
#define DEVICE_COUNT      2
#define DEFAULT_CAPACITY  4096
#define MAX_CAPACITY      (16 * 1024 * 1024)
#define ATOMIC_WRITE_MAX  64

static unsigned int capacity = DEFAULT_CAPACITY;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Bo nho ring buffer");

// Bo khoa khi bien dich voi -DSBPIPE_BUGGY_NO_LOCK de kiem chung bo test
#ifdef SBPIPE_BUGGY_NO_LOCK
#define PIPE_LOCK_INTR(d)   (0)
#define PIPE_UNLOCK(d)      do { } while (0)
#else
#define PIPE_LOCK_INTR(d)   mutex_lock_interruptible(&(d)->lock)
#define PIPE_UNLOCK(d)      mutex_unlock(&(d)->lock)
#endif

struct sbpipe_device {
	struct cdev cdev;
	dev_t dev_num;

	char *buf;
	size_t cap;
	size_t head;             // vi tri ghi tiep theo: [0, cap)
	size_t tail;             // vi tri doc tiep theo: [0, cap)
	size_t count;            // so byte hien co trong buffer: [0, cap]
	unsigned int readers;    // so fd mo che do doc
	unsigned int writers;    // so fd mo che do ghi

	struct mutex lock;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
};

static struct sbpipe_device sbdevs[DEVICE_COUNT];
static dev_t first_dev;
static struct class *sbclass;
static struct device *sbdevices[DEVICE_COUNT];

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_device *dev;
	int ret;

	dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);
	filp->private_data = dev;

	// Thiet bi luong tuan tu: lseek() tra ve -ESPIPE
	stream_open(inode, filp);

	ret = PIPE_LOCK_INTR(dev);
	if (ret)
		return -ERESTARTSYS;

	if (filp->f_mode & FMODE_READ)
		dev->readers++;
	if (filp->f_mode & FMODE_WRITE)
		WRITE_ONCE(dev->writers, dev->writers + 1);

	PIPE_UNLOCK(dev);
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_device *dev = filp->private_data;
	bool wake_readers = false;

	mutex_lock(&dev->lock);
	if (filp->f_mode & FMODE_READ) {
		if (dev->readers > 0)
			dev->readers--;
	}
	if (filp->f_mode & FMODE_WRITE) {
		if (dev->writers > 0)
			WRITE_ONCE(dev->writers, dev->writers - 1);
		if (dev->writers == 0)
			wake_readers = true;
	}
	mutex_unlock(&dev->lock);

	// Danh thuc cac reader dang ngu de nhan EOF
	if (wake_readers)
		wake_up_interruptible_all(&dev->read_wq);

	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	size_t to_read, first, second;
	int ret;

	if (count == 0)
		return 0;

	ret = PIPE_LOCK_INTR(dev);
	if (ret)
		return -ERESTARTSYS;

	while (READ_ONCE(dev->count) == 0) {
		if (READ_ONCE(dev->writers) == 0) {
			ret = 0; // EOF
			goto out_unlock;
		}
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out_unlock;
		}

		PIPE_UNLOCK(dev);
		ret = wait_event_interruptible(dev->read_wq,
					       READ_ONCE(dev->count) > 0 ||
					       READ_ONCE(dev->writers) == 0);
		if (ret)
			return -ERESTARTSYS;

		ret = PIPE_LOCK_INTR(dev);
		if (ret)
			return -ERESTARTSYS;
	}

	to_read = min(count, dev->count);
	first = min(to_read, dev->cap - dev->tail);
	second = to_read - first;

	// Copy ra user truoc khi cap nhat tail/count de -EFAULT khong doi buffer
	if (copy_to_user(buf, dev->buf + dev->tail, first)) {
		ret = -EFAULT;
		goto out_unlock;
	}
	if (second > 0 && copy_to_user(buf + first, dev->buf, second)) {
		ret = -EFAULT;
		goto out_unlock;
	}

	dev->tail = (dev->tail + to_read) % dev->cap;
	WRITE_ONCE(dev->count, dev->count - to_read);
	PIPE_UNLOCK(dev);

	wake_up_interruptible(&dev->write_wq);
	return (ssize_t)to_read;

out_unlock:
	PIPE_UNLOCK(dev);
	return ret;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	char stack_buf[ATOMIC_WRITE_MAX];
	char *kbuf = NULL;
	bool used_heap = false;
	size_t need, free_space, to_write, first, second;
	int ret;

	if (count == 0)
		return 0;

	// Goi <= 64B phai cho du cho de ghi nguyen tu, khong xen ke
	need = (count <= ATOMIC_WRITE_MAX && count <= dev->cap) ? count : 1;

	// Copy du lieu user vao bo dem trung gian truoc khi ghi vao ring buffer
	if (count <= ATOMIC_WRITE_MAX) {
		if (copy_from_user(stack_buf, buf, count))
			return -EFAULT;
		kbuf = stack_buf;
	}

	ret = PIPE_LOCK_INTR(dev);
	if (ret)
		return -ERESTARTSYS;

	while ((dev->cap - READ_ONCE(dev->count)) < need) {
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out_unlock;
		}

		PIPE_UNLOCK(dev);
		ret = wait_event_interruptible(dev->write_wq,
					       (dev->cap - READ_ONCE(dev->count)) >= need);
		if (ret)
			return -ERESTARTSYS;

		ret = PIPE_LOCK_INTR(dev);
		if (ret)
			return -ERESTARTSYS;
	}

	free_space = dev->cap - dev->count;
	to_write = min(count, free_space);

	if (count > ATOMIC_WRITE_MAX) {
		kbuf = kvmalloc(to_write, GFP_KERNEL);
		if (!kbuf) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		used_heap = true;

		if (copy_from_user(kbuf, buf, to_write)) {
			ret = -EFAULT;
			goto out_unlock;
		}
	}

	first = min(to_write, dev->cap - dev->head);
	second = to_write - first;

	memcpy(dev->buf + dev->head, kbuf, first);
	if (second > 0)
		memcpy(dev->buf, kbuf + first, second);

	dev->head = (dev->head + to_write) % dev->cap;
	WRITE_ONCE(dev->count, dev->count + to_write);
	PIPE_UNLOCK(dev);

	if (used_heap)
		kvfree(kbuf);

	wake_up_interruptible(&dev->read_wq);
	return (ssize_t)to_write;

out_unlock:
	PIPE_UNLOCK(dev);
	if (used_heap)
		kvfree(kbuf);
	return ret;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_device *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->read_wq, wait);
	poll_wait(filp, &dev->write_wq, wait);

	if (mutex_lock_interruptible(&dev->lock))
		return mask;

	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->count < dev->cap)
		mask |= EPOLLOUT | EPOLLWRNORM;
	if (dev->writers == 0 && dev->count == 0)
		mask |= EPOLLHUP;

	mutex_unlock(&dev->lock);
	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
	.llseek  = no_llseek,
#endif
};

static int __init sbpipe_init(void)
{
	int ret, i;

	if (capacity == 0 || capacity > MAX_CAPACITY) {
		pr_err("sbpipe: invalid capacity=%u (must be 1..%u)\n",
		       capacity, MAX_CAPACITY);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&first_dev, 0, DEVICE_COUNT, DEVICE_NAME);
	if (ret < 0)
		return ret;

	for (i = 0; i < DEVICE_COUNT; i++) {
		sbdevs[i].dev_num = MKDEV(MAJOR(first_dev), i);
		sbdevs[i].cap = capacity;
		sbdevs[i].head = 0;
		sbdevs[i].tail = 0;
		sbdevs[i].count = 0;
		sbdevs[i].readers = 0;
		sbdevs[i].writers = 0;

		sbdevs[i].buf = kvmalloc(capacity, GFP_KERNEL);
		if (!sbdevs[i].buf) {
			ret = -ENOMEM;
			goto err_bufs;
		}

		mutex_init(&sbdevs[i].lock);
		init_waitqueue_head(&sbdevs[i].read_wq);
		init_waitqueue_head(&sbdevs[i].write_wq);

		cdev_init(&sbdevs[i].cdev, &sbpipe_fops);
		sbdevs[i].cdev.owner = THIS_MODULE;

		ret = cdev_add(&sbdevs[i].cdev, sbdevs[i].dev_num, 1);
		if (ret < 0) {
			kvfree(sbdevs[i].buf);
			sbdevs[i].buf = NULL;
			mutex_destroy(&sbdevs[i].lock);
			goto err_bufs;
		}
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sbclass = class_create(DEVICE_NAME);
#else
	sbclass = class_create(THIS_MODULE, DEVICE_NAME);
#endif
	if (IS_ERR(sbclass)) {
		ret = PTR_ERR(sbclass);
		goto err_cdevs;
	}

	for (i = 0; i < DEVICE_COUNT; i++) {
		sbdevices[i] = device_create(sbclass, NULL, sbdevs[i].dev_num,
					     NULL, "sbpipe%d", i);
		if (IS_ERR(sbdevices[i])) {
			ret = PTR_ERR(sbdevices[i]);
			while (--i >= 0)
				device_destroy(sbclass, sbdevs[i].dev_num);
			goto err_class;
		}
	}

#ifdef SBPIPE_BUGGY_NO_LOCK
	pr_warn("sbpipe: LOADED IN BUGGY NO-LOCK MODE (for fault-detection testing ONLY)\n");
#endif
	pr_info("sbpipe: registered %d devices (major=%u, minor=0..%d, capacity=%u)\n",
		DEVICE_COUNT, MAJOR(first_dev), DEVICE_COUNT - 1, capacity);
	return 0;

err_class:
	class_destroy(sbclass);
err_cdevs:
	i = DEVICE_COUNT;
err_bufs:
	while (--i >= 0) {
		cdev_del(&sbdevs[i].cdev);
		kvfree(sbdevs[i].buf);
		sbdevs[i].buf = NULL;
		mutex_destroy(&sbdevs[i].lock);
	}
	unregister_chrdev_region(first_dev, DEVICE_COUNT);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = DEVICE_COUNT - 1; i >= 0; i--)
		device_destroy(sbclass, sbdevs[i].dev_num);

	class_destroy(sbclass);

	for (i = DEVICE_COUNT - 1; i >= 0; i--) {
		cdev_del(&sbdevs[i].cdev);
		kvfree(sbdevs[i].buf);
		sbdevs[i].buf = NULL;
		mutex_destroy(&sbdevs[i].lock);
	}

	unregister_chrdev_region(first_dev, DEVICE_COUNT);
	pr_info("sbpipe: unregistered all devices\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Thanh Tai");
MODULE_DESCRIPTION("Pipe-like character device driver evolved from simplebuf");
