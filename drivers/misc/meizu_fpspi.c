// SPDX-License-Identifier: GPL-2.0
/*
 * Meizu in-display fingerprint sensor control driver (/dev/fpspi).
 */

#include <linux/cdev.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/eventfd.h>
#include <linux/fdtable.h>
#include <linux/fs.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/meizu-sys.h>
#include <linux/module.h>
#include <linux/msm_drm_notify.h>
#include <linux/mutex.h>
#include <linux/netlink.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/regulator/consumer.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#define FPSPI_NAME		"fpspi"
#define FPSPI_CLASS_NAME	"mz_fingerprint"

/* Synaptics VFS ioctls */
#define VFSSPI_IOCTL_MAGIC	'k'
#define VFSSPI_IOCTL_DEVICE_RESET		_IO(VFSSPI_IOCTL_MAGIC, 2)
#define VFSSPI_IOCTL_SET_CLK			_IOW(VFSSPI_IOCTL_MAGIC, 3, unsigned int)
#define VFSSPI_IOCTL_REGISTER_DRDY_SIGNAL	_IOW(VFSSPI_IOCTL_MAGIC, 5, unsigned int)
#define VFSSPI_IOCTL_REQUEST_IRQ		_IO(VFSSPI_IOCTL_MAGIC, 6)
#define VFSSPI_IOCTL_SET_DRDY_INT		_IOW(VFSSPI_IOCTL_MAGIC, 8, unsigned int)
#define VFSSPI_IOCTL_DEVICE_SUSPEND		_IO(VFSSPI_IOCTL_MAGIC, 9)
#define VFSSPI_IOCTL_POWER_ON			_IO(VFSSPI_IOCTL_MAGIC, 13)
#define VFSSPI_IOCTL_POWER_OFF			_IO(VFSSPI_IOCTL_MAGIC, 14)
#define VFSSPI_IOCTL_DISABLE_SPI_CLOCK		_IO(VFSSPI_IOCTL_MAGIC, 16)
#define VFSSPI_IOCTL_SET_SPI_CONFIGURATION	_IO(VFSSPI_IOCTL_MAGIC, 17)
#define VFSSPI_IOCTL_SELECT_DRDY_NTF_TYPE	_IOWR(VFSSPI_IOCTL_MAGIC, 21, unsigned int)
#define VFSSPI_IOCTL_SET_HBM_READY		_IOW(VFSSPI_IOCTL_MAGIC, 24, unsigned int)
#define VFSSPI_IOCTL_REGISTER_HBM_REQ_SIGNAL	_IOW(VFSSPI_IOCTL_MAGIC, 25, unsigned int)
#define VFSSPI_IOCTL_SET_HBM_REQ_INT		_IOW(VFSSPI_IOCTL_MAGIC, 26, unsigned int)

/* Goodix ioctls, moved onto the VFS magic */
#define GF_IOC_INIT			_IOR(VFSSPI_IOCTL_MAGIC, 27, u8)
#define GF_IOC_EXIT			_IO(VFSSPI_IOCTL_MAGIC, 28)
#define GF_IOC_RESET			_IO(VFSSPI_IOCTL_MAGIC, 29)
#define GF_IOC_ENABLE_IRQ		_IO(VFSSPI_IOCTL_MAGIC, 30)
#define GF_IOC_DISABLE_IRQ		_IO(VFSSPI_IOCTL_MAGIC, 31)
#define GF_IOC_ENABLE_SPI_CLK		_IOW(VFSSPI_IOCTL_MAGIC, 32, u32)
#define GF_IOC_DISABLE_SPI_CLK		_IO(VFSSPI_IOCTL_MAGIC, 33)
#define GF_IOC_ENABLE_POWER		_IO(VFSSPI_IOCTL_MAGIC, 34)
#define GF_IOC_DISABLE_POWER		_IO(VFSSPI_IOCTL_MAGIC, 35)
#define GF_IOC_INPUT_KEY_EVENT		_IOW(VFSSPI_IOCTL_MAGIC, 36, struct gf_key)
#define GF_IOC_ENTER_SLEEP_MODE		_IO(VFSSPI_IOCTL_MAGIC, 37)
#define GF_IOC_GET_FW_INFO		_IOR(VFSSPI_IOCTL_MAGIC, 38, u8)
#define GF_IOC_REMOVE			_IO(VFSSPI_IOCTL_MAGIC, 39)
#define GF_IOC_CHIP_INFO		_IOW(VFSSPI_IOCTL_MAGIC, 40, struct gf_ioc_chip_info)
#define GF_IOC_NAV_EVENT		_IOW(VFSSPI_IOCTL_MAGIC, 41, int)
#define GF_IOC_IRQ_SETUP		_IO(VFSSPI_IOCTL_MAGIC, 42)

#define VFSSPI_DRDY_NOTIFY_TYPE_SIGNAL	1
#define VFSSPI_DRDY_NOTIFY_TYPE_EVENTFD	2

#define GF_NETLINK_ROUTE	25
#define GF_NET_EVENT_IRQ	1
#define GF_NET_EVENT_FB_BLACK	2
#define GF_NET_EVENT_FB_UNBLACK	3

#define FPSPI_DEFAULT_SPI_SPEED	12000000

struct gf_key {
	unsigned int key;
	int value;
};

struct gf_ioc_chip_info {
	unsigned char vendor_id;
	unsigned char mode;
	unsigned char operation;
	unsigned char reserved[5];
};

struct vfsspi_ioc_reg_signal {
	int user_pid;
	int signal_id;
};

struct vfsspi_ioc_select_drdy_ntf_type {
	unsigned int supported_types;
	unsigned int selected_type;
};

struct fpspi_data {
	dev_t devt;
	struct cdev cdev;
	struct class *class;
	struct device *device;
	struct platform_device *pdev;
	spinlock_t lock;
	struct mutex buffer_mutex;
	bool opened;

	int drdy_pin;		/* fp,gpio-ready */
	int hbm_req_pin;	/* fp,gp0-ctrl, sensor -> host */
	int hbm_ready_pin;	/* fp,gp1-ctrl, host -> sensor */
	int reset_pin;		/* fp,gpio-rest */
	int ts_in_pin;		/* fp,ts-in */

	int drdy_irq;
	int hbm_req_irq;
	bool drdy_irq_enabled;
	bool hbm_req_irq_enabled;
	bool vfs_irqs_requested;
	int hbm_req_level;

	/* eventfds registered by the HAL: pid + fd in that process */
	int drdy_pid;
	int drdy_fd;
	int hbm_req_pid;
	int hbm_req_fd;

	unsigned int spi_speed;

	struct regulator *vdd_3p4;
	struct regulator *vdd_1p8;

	struct pinctrl *pinctrl;
	struct pinctrl_state *reset_init;
	struct pinctrl_state *hbm_init;

	struct input_dev *input;
	struct notifier_block notifier;

	/* Goodix side */
	bool gf_available;
	bool fb_black;
	bool gf_irq_requested;
	bool gf_irq_enabled;
};

static struct pm_qos_request fp_boost_qos;
static struct sock *gf_nl_sk;
static int gf_nl_pid;

static const unsigned int fpspi_keys[] = {
	KEY_HOME, KEY_POWER, KEY_BACK, KEY_VOLUMEUP, KEY_UP, KEY_DOWN,
	KEY_RIGHT, KEY_LEFT, KEY_CAMERA, KEY_VOLUMEDOWN, KEY_MUTE,
	KEY_SEARCH, KEY_CHAT,
};

/* ---------------------------------------------------------------------- */
/* helpers                                                                 */
/* ---------------------------------------------------------------------- */

static int fp_vreg_enable(struct regulator *reg, bool enable)
{
	int rc;

	if (!reg)
		return -EINVAL;

	if (enable && !regulator_is_enabled(reg)) {
		rc = regulator_enable(reg);
		if (rc < 0)
			pr_err("fpspi:%s enable power fail %d\n", __func__, rc);
	} else if (!enable && regulator_is_enabled(reg)) {
		rc = regulator_disable(reg);
		if (rc < 0)
			pr_err("fpspi:%s disable power fail %d\n", __func__, rc);
	}

	return 0;
}

static void fpspi_hard_reset(struct fpspi_data *fp)
{
	spin_lock(&fp->lock);
	gpio_set_value(fp->reset_pin, 0);
	mdelay(1);
	gpio_set_value(fp->reset_pin, 1);
	spin_unlock(&fp->lock);
	mdelay(5);
}

/* Signal an eventfd that lives in the HAL process (pid, fd) */
static int fpspi_signal_eventfd(int pid, int fd)
{
	struct eventfd_ctx *ctx = NULL;
	struct task_struct *task;
	struct file *file;

	if (!pid)
		return 0;

	rcu_read_lock();
	task = pid_task(find_pid_ns(pid, &init_pid_ns), PIDTYPE_PID);
	if (task && task->files) {
		file = fcheck_files(task->files, fd);
		if (file)
			ctx = eventfd_ctx_fileget(file);
	}
	rcu_read_unlock();

	if (IS_ERR_OR_NULL(ctx)) {
		pr_err("fpspi:eventfd_ctx_fileget is failed\n");
		return -ENODEV;
	}

	eventfd_signal(ctx, 1);
	eventfd_ctx_put(ctx);

	return 0;
}

/* ---------------------------------------------------------------------- */
/* VFS interrupts                                                          */
/* ---------------------------------------------------------------------- */

static void vfsspi_disable_irq(struct fpspi_data *fp)
{
	if (fp->drdy_irq_enabled) {
		disable_irq_nosync(fp->drdy_irq);
		fp->drdy_irq_enabled = false;
	}
}

static void vfsspi_enable_irq(struct fpspi_data *fp)
{
	if (!fp->drdy_irq_enabled) {
		enable_irq(fp->drdy_irq);
		fp->drdy_irq_enabled = true;
	}
}

static void vfsspi_disable_irq_hbm_req(struct fpspi_data *fp)
{
	if (fp->hbm_req_irq_enabled) {
		disable_irq_nosync(fp->hbm_req_irq);
		fp->hbm_req_irq_enabled = false;
	}
}

static void vfsspi_enable_irq_hbm_req(struct fpspi_data *fp)
{
	unsigned long flags;

	spin_lock_irqsave(&fp->lock, flags);
	if (!fp->hbm_req_irq_enabled) {
		irq_set_irq_type(fp->hbm_req_irq, fp->hbm_req_level == 1 ?
				 IRQ_TYPE_EDGE_RISING : IRQ_TYPE_EDGE_FALLING);
		fp->hbm_req_irq_enabled = true;
		enable_irq(fp->hbm_req_irq);
	}
	spin_unlock_irqrestore(&fp->lock, flags);
}

static irqreturn_t vfsspi_irq(int irq, void *data)
{
	struct fpspi_data *fp = data;

	if (gpio_get_value(fp->drdy_pin) != 1)
		return IRQ_HANDLED;

	vfsspi_disable_irq(fp);
	fpspi_signal_eventfd(fp->drdy_pid, fp->drdy_fd);

	return IRQ_HANDLED;
}

static irqreturn_t vfsspi_irq_hbm_req(int irq, void *data)
{
	struct fpspi_data *fp = data;

	if (gpio_get_value(fp->hbm_req_pin) != fp->hbm_req_level)
		return IRQ_HANDLED;

	vfsspi_disable_irq_hbm_req(fp);
	fpspi_signal_eventfd(fp->hbm_req_pid, fp->hbm_req_fd);

	return IRQ_HANDLED;
}

static int vfsspi_request_irqs(struct fpspi_data *fp)
{
	int rc;

	if (fp->vfs_irqs_requested)
		return 0;

	fp->drdy_irq = gpio_to_irq(fp->drdy_pin);
	fp->hbm_req_irq = gpio_to_irq(fp->hbm_req_pin);
	if (fp->drdy_irq < 0 || fp->hbm_req_irq < 0) {
		pr_err("fpspi:gpio_to_irq failed! %d %d\n", fp->drdy_irq,
		       fp->hbm_req_irq);
		return -EINVAL;
	}

	rc = request_irq(fp->drdy_irq, vfsspi_irq, IRQF_TRIGGER_RISING,
			 "vfsspi_irq", fp);
	if (rc < 0) {
		pr_err("fpspi:request_irq failed! status=%d\n", rc);
		return rc;
	}
	disable_irq_nosync(fp->drdy_irq);
	fp->drdy_irq_enabled = false;

	rc = request_irq(fp->hbm_req_irq, vfsspi_irq_hbm_req,
			 IRQF_TRIGGER_RISING, "vfsspi_irqHbmReq", fp);
	if (rc < 0) {
		pr_err("fpspi:request_irq failed! status=%d\n", rc);
		free_irq(fp->drdy_irq, fp);
		return rc;
	}
	disable_irq_nosync(fp->hbm_req_irq);
	fp->hbm_req_irq_enabled = false;

	fp->vfs_irqs_requested = true;
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Goodix side                                                             */
/* ---------------------------------------------------------------------- */

static int gf_sendnlmsg(char msg)
{
	struct nlmsghdr *nlh;
	struct sk_buff *skb;
	int rc;

	if (!gf_nl_sk || !gf_nl_pid)
		return -ENODEV;

	skb = alloc_skb(NLMSG_SPACE(32), GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	nlh = nlmsg_put(skb, 0, 0, 0, 32, 0);
	if (!nlh) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}

	NETLINK_CB(skb).portid = 0;
	NETLINK_CB(skb).dst_group = 0;
	*(char *)NLMSG_DATA(nlh) = msg;

	rc = netlink_unicast(gf_nl_sk, skb, gf_nl_pid, MSG_DONTWAIT);
	return rc > 0 ? 0 : rc;
}

static void gf_nl_data_ready(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;

	skb = skb_get(skb);
	if (skb->len >= NLMSG_HDRLEN) {
		nlh = nlmsg_hdr(skb);
		gf_nl_pid = nlh->nlmsg_pid;
	}
	kfree_skb(skb);
}

static int gf_netlink_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = gf_nl_data_ready,
	};

	gf_nl_sk = netlink_kernel_create(&init_net, GF_NETLINK_ROUTE, &cfg);
	if (!gf_nl_sk) {
		pr_err("fpspi: netlink create failed\n");
		return -ENOMEM;
	}

	return 0;
}

static void gf_netlink_exit(void)
{
	if (gf_nl_sk) {
		netlink_kernel_release(gf_nl_sk);
		gf_nl_sk = NULL;
	}
}

static irqreturn_t gf_irq(int irq, void *data)
{
	gf_sendnlmsg(GF_NET_EVENT_IRQ);
	return IRQ_HANDLED;
}

static void gf_enable_irq(struct fpspi_data *fp)
{
	if (fp->gf_irq_requested && !fp->gf_irq_enabled) {
		enable_irq(fp->drdy_irq);
		fp->gf_irq_enabled = true;
	}
}

static void gf_disable_irq(struct fpspi_data *fp)
{
	if (fp->gf_irq_requested && fp->gf_irq_enabled) {
		fp->gf_irq_enabled = false;
		disable_irq(fp->drdy_irq);
	}
}

static int gf_irq_setup(struct fpspi_data *fp)
{
	int rc;

	if (fp->gf_irq_requested)
		return 0;

	fp->drdy_irq = gpio_to_irq(fp->drdy_pin);
	rc = request_threaded_irq(fp->drdy_irq, NULL, gf_irq,
				  IRQF_TRIGGER_RISING | IRQF_ONESHOT, "gf", fp);
	if (rc) {
		pr_err("fpspi: failed to request IRQ:%d\n", fp->drdy_irq);
		return rc;
	}

	enable_irq_wake(fp->drdy_irq);
	fp->gf_irq_requested = true;
	fp->gf_irq_enabled = true;

	return 0;
}

static void gf_irq_cleanup(struct fpspi_data *fp)
{
	if (!fp->gf_irq_requested)
		return;

	gf_disable_irq(fp);
	disable_irq_wake(fp->drdy_irq);
	free_irq(fp->drdy_irq, fp);
	fp->gf_irq_requested = false;
}

static void gf_report_key(struct fpspi_data *fp, unsigned int key, int value)
{
	input_report_key(fp->input, key, value);
	input_sync(fp->input);
}

static void gf_kernel_key_input(struct fpspi_data *fp, struct gf_key *gkey)
{
	unsigned int key = gkey->key;

	if (gkey->key == 1)
		key = KEY_HOME;
	else if (gkey->key == 2)
		key = KEY_POWER;
	else if (gkey->key == 5)
		key = KEY_CAMERA;

	if ((gkey->key == 5 || gkey->key == 2) && gkey->value == 1) {
		gf_report_key(fp, key, 1);
		gf_report_key(fp, key, 0);
	} else if (gkey->key == 1) {
		gf_report_key(fp, key, !!gkey->value);
	}
}

static void nav_event_input(struct fpspi_data *fp, int event)
{
	unsigned int key;

	switch (event) {
	case 3:
		key = KEY_UP;
		break;
	case 4:
		key = KEY_DOWN;
		break;
	case 5:
		key = KEY_LEFT;
		break;
	case 6:
		key = KEY_RIGHT;
		break;
	case 7:
		key = KEY_VOLUMEDOWN;
		break;
	case 8:
		key = KEY_CAMERA;
		break;
	case 9:
		key = KEY_SEARCH;
		break;
	case 10:
		key = KEY_VOLUMEUP;
		break;
	case 1:
	case 2:
		return;
	default:
		pr_err("fpspi:%s unknown nav event: %d\n", __func__, event);
		return;
	}

	gf_report_key(fp, key, 1);
	gf_report_key(fp, key, 0);
}

static int fp_fb_state_chg_callback(struct notifier_block *nb,
				    unsigned long val, void *data)
{
	struct fpspi_data *fp = container_of(nb, struct fpspi_data, notifier);
	struct msm_drm_notifier *evdata = data;
	int blank;

	if (val != MSM_DRM_EARLY_EVENT_BLANK || !evdata || !evdata->data)
		return 0;

	blank = *(int *)evdata->data;
	if (blank == MSM_DRM_BLANK_UNBLANK) {
		if (fp->gf_available) {
			fp->fb_black = false;
			gf_sendnlmsg(GF_NET_EVENT_FB_UNBLACK);
		}
	} else if (blank == MSM_DRM_BLANK_POWERDOWN ||
		   blank == MSM_DRM_BLANK_LP) {
		if (fp->gf_available) {
			fp->fb_black = true;
			gf_sendnlmsg(GF_NET_EVENT_FB_BLACK);
		}
	}

	return NOTIFY_OK;
}

/* ---------------------------------------------------------------------- */
/* char device                                                             */
/* ---------------------------------------------------------------------- */

static long fpspi_ioctl(struct file *filp, unsigned int cmd,
			unsigned long arg)
{
	struct fpspi_data *fp = filp->private_data;
	void __user *uarg = (void __user *)arg;
	long rc = 0;

	if (_IOC_TYPE(cmd) != VFSSPI_IOCTL_MAGIC)
		return -ENOTTY;
	if (!fp)
		return -EFAULT;

	mutex_lock(&fp->buffer_mutex);
	switch (cmd) {
	case VFSSPI_IOCTL_DEVICE_RESET:
	case GF_IOC_RESET:
		fpspi_hard_reset(fp);
		break;
	case VFSSPI_IOCTL_SET_CLK: {
		u16 khz;

		if (copy_from_user(&khz, uarg, sizeof(khz))) {
			rc = -EFAULT;
			break;
		}
		fp->spi_speed = min_t(unsigned int, khz * 1000,
				      FPSPI_DEFAULT_SPI_SPEED);
		break;
	}
	case VFSSPI_IOCTL_REGISTER_DRDY_SIGNAL: {
		struct vfsspi_ioc_reg_signal sig;

		if (copy_from_user(&sig, uarg, sizeof(sig))) {
			rc = -EFAULT;
			break;
		}
		fp->drdy_pid = sig.user_pid;
		fp->drdy_fd = sig.signal_id;
		break;
	}
	case VFSSPI_IOCTL_REGISTER_HBM_REQ_SIGNAL: {
		struct vfsspi_ioc_reg_signal sig;

		if (copy_from_user(&sig, uarg, sizeof(sig))) {
			rc = -EFAULT;
			break;
		}
		fp->hbm_req_pid = sig.user_pid;
		fp->hbm_req_fd = sig.signal_id;
		break;
	}
	case VFSSPI_IOCTL_REQUEST_IRQ:
		rc = vfsspi_request_irqs(fp);
		break;
	case VFSSPI_IOCTL_SET_DRDY_INT: {
		u16 enable;

		if (copy_from_user(&enable, uarg, sizeof(enable))) {
			rc = -EFAULT;
			break;
		}
		if (!fp->vfs_irqs_requested) {
			rc = -EINVAL;
			break;
		}
		if (!enable)
			vfsspi_disable_irq(fp);
		else if (gpio_get_value(fp->drdy_pin) == 1)
			fpspi_signal_eventfd(fp->drdy_pid, fp->drdy_fd);
		else
			vfsspi_enable_irq(fp);
		break;
	}
	case VFSSPI_IOCTL_SET_HBM_REQ_INT: {
		int req[2];

		if (copy_from_user(req, uarg, sizeof(req))) {
			rc = -EFAULT;
			break;
		}
		if (!fp->vfs_irqs_requested) {
			rc = -EINVAL;
			break;
		}
		if (!req[0]) {
			vfsspi_disable_irq_hbm_req(fp);
		} else if (gpio_get_value(fp->hbm_req_pin) == req[1]) {
			fpspi_signal_eventfd(fp->hbm_req_pid, fp->hbm_req_fd);
		} else {
			fp->hbm_req_level = req[1];
			vfsspi_enable_irq_hbm_req(fp);
		}
		break;
	}
	case VFSSPI_IOCTL_SET_HBM_READY: {
		int ready;

		if (copy_from_user(&ready, uarg, sizeof(ready))) {
			rc = -EFAULT;
			break;
		}
		spin_lock(&fp->lock);
		gpio_set_value(fp->hbm_ready_pin, ready);
		spin_unlock(&fp->lock);
		break;
	}
	case VFSSPI_IOCTL_DEVICE_SUSPEND:
		spin_lock(&fp->lock);
		gpio_direction_output(fp->reset_pin, 0);
		spin_unlock(&fp->lock);
		break;
	case VFSSPI_IOCTL_POWER_ON:
	case GF_IOC_ENABLE_POWER:
		fp_vreg_enable(fp->vdd_3p4, true);
		break;
	case VFSSPI_IOCTL_POWER_OFF:
	case GF_IOC_DISABLE_POWER:
		fp_vreg_enable(fp->vdd_3p4, false);
		break;
	case VFSSPI_IOCTL_DISABLE_SPI_CLOCK:
	case VFSSPI_IOCTL_SET_SPI_CONFIGURATION:
		break;
	case VFSSPI_IOCTL_SELECT_DRDY_NTF_TYPE: {
		struct vfsspi_ioc_select_drdy_ntf_type type = {
			.supported_types = VFSSPI_DRDY_NOTIFY_TYPE_EVENTFD,
			.selected_type = VFSSPI_DRDY_NOTIFY_TYPE_EVENTFD,
		};

		if (copy_to_user(uarg, &type, sizeof(type)))
			rc = -EFAULT;
		break;
	}
	case GF_IOC_INIT: {
		u8 route = GF_NETLINK_ROUTE;

		if (copy_to_user(uarg, &route, sizeof(route)))
			rc = -EFAULT;
		break;
	}
	case GF_IOC_EXIT:
	case GF_IOC_ENABLE_SPI_CLK:
	case GF_IOC_DISABLE_SPI_CLK:
	case GF_IOC_ENTER_SLEEP_MODE:
	case GF_IOC_REMOVE:
		break;
	case GF_IOC_GET_FW_INFO: {
		u8 info = 0;

		if (copy_to_user(uarg, &info, sizeof(info)))
			rc = -EFAULT;
		break;
	}
	case GF_IOC_ENABLE_IRQ:
		gf_enable_irq(fp);
		break;
	case GF_IOC_DISABLE_IRQ:
		gf_disable_irq(fp);
		break;
	case GF_IOC_INPUT_KEY_EVENT: {
		struct gf_key gkey;

		if (copy_from_user(&gkey, uarg, sizeof(gkey)))
			break;
		gf_kernel_key_input(fp, &gkey);
		break;
	}
	case GF_IOC_CHIP_INFO: {
		struct gf_ioc_chip_info info;

		if (copy_from_user(&info, uarg, sizeof(info)))
			break;
		pr_info("fpspi: vendor_id 0x%x mode 0x%x operation 0x%x\n",
			info.vendor_id, info.mode, info.operation);
		break;
	}
	case GF_IOC_NAV_EVENT: {
		int event;

		if (copy_from_user(&event, uarg, sizeof(event)))
			break;
		nav_event_input(fp, event);
		break;
	}
	case GF_IOC_IRQ_SETUP:
		rc = gf_irq_setup(fp);
		fpspi_hard_reset(fp);
		fp->gf_available = true;
		break;
	default:
		rc = -EFAULT;
		break;
	}
	mutex_unlock(&fp->buffer_mutex);

	return rc;
}

static struct fpspi_data *fpspi_dev;
static DEFINE_MUTEX(fpspi_dev_mutex);

static int fpspi_open(struct inode *inode, struct file *filp)
{
	int rc = 0;

	mutex_lock(&fpspi_dev_mutex);
	if (!fpspi_dev || fpspi_dev->devt != inode->i_rdev) {
		rc = -ENXIO;
	} else if (fpspi_dev->opened) {
		rc = -EBUSY;
	} else {
		fpspi_dev->opened = true;
		fpspi_dev->drdy_pid = 0;
		fpspi_dev->hbm_req_pid = 0;
		filp->private_data = fpspi_dev;
		nonseekable_open(inode, filp);
	}
	mutex_unlock(&fpspi_dev_mutex);

	return rc;
}

static int fpspi_release(struct inode *inode, struct file *filp)
{
	struct fpspi_data *fp;

	mutex_lock(&fpspi_dev_mutex);
	fp = filp->private_data;
	if (fp) {
		filp->private_data = NULL;
		fp->opened = false;
		gf_irq_cleanup(fp);
		fp->gf_available = false;
		fp_vreg_enable(fp->vdd_3p4, false);
	}
	mutex_unlock(&fpspi_dev_mutex);

	return 0;
}

static const struct file_operations fpspi_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = fpspi_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = fpspi_ioctl,
#endif
	.open = fpspi_open,
	.release = fpspi_release,
	.llseek = no_llseek,
};

/* ---------------------------------------------------------------------- */
/* sysfs                                                                   */
/* ---------------------------------------------------------------------- */

static ssize_t qos_set_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	if (buf[0] == '1')
		pm_qos_update_request_timeout(&fp_boost_qos, 32, 1000000);
	else if (buf[0] != '0')
		return -EINVAL;

	return count;
}
static DEVICE_ATTR_WO(qos_set);

static ssize_t hbm_set_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct fpspi_data *fp = dev_get_drvdata(dev);

	if (!fp)
		return count;

	if (buf[0] == '1')
		gpio_direction_output(fp->hbm_ready_pin, 1);
	else if (buf[0] == '0')
		gpio_direction_output(fp->hbm_ready_pin, 0);
	else
		return -EINVAL;
	msleep(10);

	return count;
}
static DEVICE_ATTR_WO(hbm_set);

static struct attribute *fpspi_attributes[] = {
	&dev_attr_hbm_set.attr,
	&dev_attr_qos_set.attr,
	NULL,
};

static const struct attribute_group fpspi_attribute_group = {
	.attrs = fpspi_attributes,
};

/* ---------------------------------------------------------------------- */
/* probe                                                                   */
/* ---------------------------------------------------------------------- */

static int fpspi_request_gpio(struct device *dev, const char *prop,
			      const char *label, int *gpio)
{
	int rc;

	*gpio = of_get_named_gpio(dev->of_node, prop, 0);
	if (!gpio_is_valid(*gpio)) {
		dev_err(dev, "invalid %s\n", prop);
		return -EINVAL;
	}

	rc = devm_gpio_request(dev, *gpio, label);
	if (rc)
		dev_err(dev, "gpio_request(%s) is failed! status=%d\n",
			label, rc);

	return rc;
}

static int fpspi_parse_dt(struct fpspi_data *fp)
{
	struct device *dev = &fp->pdev->dev;
	int rc;

	rc = fpspi_request_gpio(dev, "fp,gpio-ready", "fpspi_drdy",
				&fp->drdy_pin);
	rc = rc ?: fpspi_request_gpio(dev, "fp,gpio-rest", "fpspi_reset",
				      &fp->reset_pin);
	rc = rc ?: fpspi_request_gpio(dev, "fp,gp1-ctrl", "fpspi_hbmReadyPin",
				      &fp->hbm_ready_pin);
	rc = rc ?: fpspi_request_gpio(dev, "fp,gp0-ctrl", "fpspi_hbmReqPin",
				      &fp->hbm_req_pin);
	rc = rc ?: fpspi_request_gpio(dev, "fp,ts-in", "fpspi_tsInPin",
				      &fp->ts_in_pin);
	if (rc)
		return rc;

	gpio_direction_output(fp->reset_pin, 0);
	gpio_direction_output(fp->hbm_ready_pin, 0);
	gpio_direction_output(fp->ts_in_pin, 0);
	gpio_direction_input(fp->drdy_pin);
	gpio_direction_input(fp->hbm_req_pin);

	return 0;
}

static void fpspi_pinctrl_init(struct fpspi_data *fp)
{
	struct device *dev = &fp->pdev->dev;

	fp->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR_OR_NULL(fp->pinctrl)) {
		dev_err(dev, "failed to get pinctrl\n");
		fp->pinctrl = NULL;
		return;
	}

	fp->reset_init = pinctrl_lookup_state(fp->pinctrl, "fp_reset_init");
	if (!IS_ERR_OR_NULL(fp->reset_init))
		pinctrl_select_state(fp->pinctrl, fp->reset_init);

	fp->hbm_init = pinctrl_lookup_state(fp->pinctrl, "fp_hbm_init");
	if (!IS_ERR_OR_NULL(fp->hbm_init))
		pinctrl_select_state(fp->pinctrl, fp->hbm_init);
}

static int fpspi_vreg_setup(struct fpspi_data *fp)
{
	struct device *dev = &fp->pdev->dev;

	fp->vdd_3p4 = devm_regulator_get(dev, "vdd_3p4");
	if (IS_ERR(fp->vdd_3p4)) {
		pr_err("fpspi:%s fp regulator vdd_3p4 is not available.\n",
		       __func__);
		return PTR_ERR(fp->vdd_3p4);
	}
	if (regulator_set_voltage(fp->vdd_3p4, 3450000, 3450000) < 0)
		pr_err("fpspi:%s Can't set vdd_3p4 voltage to 3.45V.\n",
		       __func__);

	fp->vdd_1p8 = devm_regulator_get(dev, "vdd_1p8");
	if (IS_ERR(fp->vdd_1p8)) {
		pr_err("fpspi:%s fp regulator vdd_1p8 is not available.\n",
		       __func__);
		return PTR_ERR(fp->vdd_1p8);
	}
	if (regulator_set_voltage(fp->vdd_1p8, 1800000, 1800000) < 0)
		pr_err("fpspi:%s Can't set vdd_1p8 voltage to 1.8V.\n",
		       __func__);

	return 0;
}

static int fpspi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fpspi_data *fp;
	unsigned int i;
	int rc;

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;

	fp->pdev = pdev;
	fp->spi_speed = FPSPI_DEFAULT_SPI_SPEED;
	spin_lock_init(&fp->lock);
	mutex_init(&fp->buffer_mutex);
	platform_set_drvdata(pdev, fp);

	rc = fpspi_parse_dt(fp);
	if (rc)
		return rc;

	fpspi_pinctrl_init(fp);

	rc = fpspi_vreg_setup(fp);
	if (rc)
		return rc;

	fp_vreg_enable(fp->vdd_3p4, true);
	fp_vreg_enable(fp->vdd_1p8, true);
	msleep(1);
	fpspi_hard_reset(fp);

	rc = alloc_chrdev_region(&fp->devt, 0, 1, FPSPI_CLASS_NAME);
	if (rc < 0) {
		pr_err("fpspi:alloc_chrdev_region failed\n");
		return rc;
	}

	cdev_init(&fp->cdev, &fpspi_fops);
	fp->cdev.owner = THIS_MODULE;
	rc = cdev_add(&fp->cdev, fp->devt, 1);
	if (rc < 0) {
		pr_err("fpspi:cdev_add failed\n");
		goto err_chrdev;
	}

	fp->class = class_create(THIS_MODULE, FPSPI_CLASS_NAME);
	if (IS_ERR(fp->class)) {
		pr_err("fpspi:class_create failed\n");
		rc = PTR_ERR(fp->class);
		goto err_cdev;
	}

	fp->device = device_create(fp->class, dev, fp->devt, fp, FPSPI_NAME);
	if (IS_ERR(fp->device)) {
		pr_err("fpspi:device_create failed\n");
		rc = PTR_ERR(fp->device);
		goto err_class;
	}

	rc = sysfs_create_group(&dev->kobj, &fpspi_attribute_group);
	if (rc) {
		pr_err("fpspi:%s:could not create sysfs\n", __func__);
		goto err_device;
	}

	if (meizu_sysfslink_register_name(dev, "fp") < 0)
		pr_err("fpspi: %s: could not link to meizu class\n", __func__);

	fp->input = devm_input_allocate_device(dev);
	if (!fp->input) {
		rc = -ENOMEM;
		goto err_sysfs;
	}
	fp->input->name = "qwerty";
	for (i = 0; i < ARRAY_SIZE(fpspi_keys); i++)
		input_set_capability(fp->input, EV_KEY, fpspi_keys[i]);
	rc = input_register_device(fp->input);
	if (rc) {
		pr_err("fpspi: failed to register input device\n");
		goto err_sysfs;
	}

	fp->notifier.notifier_call = fp_fb_state_chg_callback;
	rc = msm_drm_register_client(&fp->notifier);
	if (rc < 0)
		pr_err("fpspi:%s register drm notifier failed %d\n", __func__,
		       rc);

	mutex_lock(&fpspi_dev_mutex);
	fpspi_dev = fp;
	mutex_unlock(&fpspi_dev_mutex);

	pr_info("fpspi:%s: init is successful\n", __func__);
	return 0;

err_sysfs:
	sysfs_remove_group(&dev->kobj, &fpspi_attribute_group);
err_device:
	device_destroy(fp->class, fp->devt);
err_class:
	class_destroy(fp->class);
err_cdev:
	cdev_del(&fp->cdev);
err_chrdev:
	unregister_chrdev_region(fp->devt, 1);
	return rc;
}

static int fpspi_remove(struct platform_device *pdev)
{
	struct fpspi_data *fp = platform_get_drvdata(pdev);

	mutex_lock(&fpspi_dev_mutex);
	fpspi_dev = NULL;
	mutex_unlock(&fpspi_dev_mutex);

	msm_drm_unregister_client(&fp->notifier);
	gf_irq_cleanup(fp);
	if (fp->vfs_irqs_requested) {
		free_irq(fp->drdy_irq, fp);
		free_irq(fp->hbm_req_irq, fp);
	}
	meizu_sysfslink_unregister_name("fp");
	sysfs_remove_group(&pdev->dev.kobj, &fpspi_attribute_group);
	device_destroy(fp->class, fp->devt);
	class_destroy(fp->class);
	cdev_del(&fp->cdev);
	unregister_chrdev_region(fp->devt, 1);

	return 0;
}

static void fpspi_shutdown(struct platform_device *pdev)
{
	struct fpspi_data *fp = platform_get_drvdata(pdev);

	if (!fp)
		return;

	gpio_set_value(fp->reset_pin, 0);
	mdelay(1);
	fp_vreg_enable(fp->vdd_3p4, false);
}

static const struct of_device_id mz_fingerprint_table[] = {
	{ .compatible = "meizu,fingerprint" },
	{ }
};
MODULE_DEVICE_TABLE(of, mz_fingerprint_table);

static struct platform_driver fpspi_driver = {
	.driver = {
		.name = FPSPI_CLASS_NAME,
		.of_match_table = mz_fingerprint_table,
	},
	.probe = fpspi_probe,
	.remove = fpspi_remove,
	.shutdown = fpspi_shutdown,
};

static int __init fpspi_init(void)
{
	int rc;

	pm_qos_add_request(&fp_boost_qos, PM_QOS_CPU_DMA_LATENCY,
			   PM_QOS_DEFAULT_VALUE);

	rc = platform_driver_register(&fpspi_driver);
	if (rc < 0) {
		pr_err("fpspi:%s: platform_driver_register failed %d\n",
		       __func__, rc);
		pm_qos_remove_request(&fp_boost_qos);
		return rc;
	}

	gf_netlink_init();
	return 0;
}
module_init(fpspi_init);

static void __exit fpspi_exit(void)
{
	platform_driver_unregister(&fpspi_driver);
	gf_netlink_exit();
	pm_qos_remove_request(&fp_boost_qos);
}
module_exit(fpspi_exit);

MODULE_DESCRIPTION("Meizu 16th in-display fingerprint control driver");
MODULE_LICENSE("GPL v2");
