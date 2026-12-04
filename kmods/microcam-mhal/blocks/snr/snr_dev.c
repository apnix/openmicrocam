// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * SNR's device: the platform driver "sstar,sensorif", its /dev/sensorif (an ioctl per MHal call, text commands for
 * a person at a shell) and /sys/class/mstar/sensorif0/info.
 * Specification: docs/firmware/components/mhal-csi-snr.md §1.3, §3.15, §3.16; mhal-core.md §4.1.
 */
#include <mhal/core.h>		/* before uaccess.h: its inline copy_from_user clears with memset */
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <microcam_linux.h>

#include "snr.h"

/* ---- sysfs: what each pad's sensor does now ---- */

int DrvSensorShowInfo(char *buf, u32 size)
{
	struct snr_plane_info v;
	u32 pad, i, n, fps;
	u8 planes, group, vif_plane;
	int len = 0;

	for (pad = 0; pad < SNR_PADS; pad++) {
		bool has_fps;

		/* a plane is numbered as VIF numbers the planes of the pad's group: 0xff outside plane mode */
		DrvVif_SNRPad2GroupID(pad, &group, &vif_plane);
		planes = snr_pad[pad].planes;
		has_fps = snr_read_fps(pad, &fps);
		len += scnprintf(buf + len, size - len, "== SENSOR PAD %u ==\n", pad);
		len += scnprintf(buf + len, size - len, "EarlyInit :\t Enable=0\n");
		if (has_fps)
			len += scnprintf(buf + len, size - len, "Fps x1000:\t %d\n", fps);
		n = planes ? 2 : 1;
		for (i = 0; i < n; i++) {
			memset(&v, 0, sizeof(v));
			if (DrvSensorGetPlaneInfo(pad, i, &v))
				continue;
			len += scnprintf(buf + len, size - len, "  == Plane %u ==\n", vif_plane + i);
			len += scnprintf(buf + len, size - len, "  Sensor output:  X=%d, Y=%d, W=%d, H=%d\n",
					 v.crop_x, v.crop_y, v.crop_w, v.crop_h);
			len += scnprintf(buf + len, size - len, "  Shutter :\t %d us\n", v.shutter);
			len += scnprintf(buf + len, size - len, "  Gain    :\t %d\n", v.gain);
			len += scnprintf(buf + len, size - len, "  ShutterDelay:\t %d\n", v.shutter_delay);
			len += scnprintf(buf + len, size - len, "  GainDelay:\t %d\n", v.gain_delay);
			len += scnprintf(buf + len, size - len, "  VChnNum:\t %d\n", v.vc_count);
		}
	}
	return len;
}
EXPORT_SYMBOL(DrvSensorShowInfo);

static ssize_t info_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return DrvSensorShowInfo(buf, PAGE_SIZE);
}

static ssize_t info_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	return count;
}

static DEVICE_ATTR_RW(info);

/* ---- /dev/sensorif ioctl: 'S', every command carrying the same 84-byte record ---- */

#define SNR_IOC_TYPE	'S'
#define SNR_IOC_SIZE	84

enum {
	IOC_GET_INFO = 0x01, IOC_GET_PLANE_INFO = 0x02, IOC_SET_PLANE_MODE = 0x30, IOC_ENABLE = 0x60,
	IOC_SET_GAIN = 0x70, IOC_NOTIFY = 0x71, IOC_SET_FPS = 0x72, IOC_GET_FPS = 0x73, IOC_GET_ID = 0x74,
	IOC_RES_COUNT = 0x75, IOC_SET_RES = 0x76, IOC_GET_RES = 0x77, IOC_GET_CUR_RES = 0x78,
	IOC_SET_ORIENT = 0x79, IOC_LOG_TEST = 0x90, IOC_I2C_WRITE = 0x91, IOC_I2C_READ = 0x92,
};

union snr_ioc {
	u32 w[SNR_IOC_SIZE / 4];
	u8 b[SNR_IOC_SIZE];
	struct {
		u16 bus, slave, reg, val;
		u32 fmt;
	} i2c;
};

/* The commands ioc_run knows; any other, of type 'S', is answered 0 with the record left unread. */
static bool ioc_known(u32 nr)
{
	return nr == IOC_GET_INFO || nr == IOC_GET_PLANE_INFO || nr == IOC_SET_PLANE_MODE || nr == IOC_ENABLE ||
	       (nr >= IOC_SET_GAIN && nr <= IOC_SET_ORIENT) || (nr >= IOC_LOG_TEST && nr <= IOC_I2C_READ);
}

/* Runs one command on rec; returns what the command returned and whether rec goes back to the caller. */
static int ioc_run(u32 nr, union snr_ioc *rec, bool *back, bool *raw)
{
	u32 pad = rec->w[0];

	*back = false;
	*raw = false;
	switch (nr) {
	case IOC_GET_INFO:
		*back = true;
		return MHal_SNR_GetInfo(pad, (void *)&rec->w[1]);
	case IOC_GET_PLANE_INFO:
		*back = true;
		return MHal_SNR_GetPlaneInfo(pad, rec->w[1], (void *)&rec->w[2]);
	case IOC_SET_PLANE_MODE:
		return MHal_SNR_SetPlaneMode(pad, rec->w[1]);
	case IOC_ENABLE:
		return MHal_SNR_SensorEnable(pad);
	case IOC_SET_GAIN:		/* its answer goes back as it is */
		DrvSensorSetGain(pad, rec->w[1]);
		*raw = true;
		return DrvSensorAeNotify(pad, 1);
	case IOC_NOTIFY:
		return DrvSensorAeNotify(pad, rec->w[1]);
	case IOC_SET_FPS:
		return MHal_SNR_SetFPS(pad, rec->w[1]);
	case IOC_GET_FPS:
		*back = true;
		return MHal_SNR_GetFPS(pad, &rec->w[1]);
	case IOC_GET_ID:
		*back = true;
		return DrvSensorGetID(pad, &rec->w[1]);
	case IOC_RES_COUNT:
		*back = true;
		return MHal_SNR_QueryResCount(pad, &rec->w[1]);
	case IOC_SET_RES:
		return MHal_SNR_SetRes(pad, rec->b[4]);
	case IOC_GET_RES:
		*back = true;
		return MHal_SNR_GetRes(pad, rec->b[4], &rec->w[2]);
	case IOC_GET_CUR_RES:
		*back = true;
		return MHal_SNR_GetCurRes(pad, &rec->b[4], &rec->w[2]);
	case IOC_SET_ORIENT:
		return MHal_SNR_SetOrien(pad, rec->b[4], rec->b[8]);
	case IOC_LOG_TEST:
		snr_self_test();
		return 0;
	case IOC_I2C_WRITE:
		return WriteRegisterPair(rec->i2c.bus, rec->i2c.slave, rec->i2c.reg, rec->i2c.val, rec->i2c.fmt);
	case IOC_I2C_READ:
		*back = true;
		return ReadRegisterPair(rec->i2c.bus, rec->i2c.slave, rec->i2c.reg, &rec->i2c.val, rec->i2c.fmt);
	}
	return 0;
}

/*
 * A command is _IOW('S', nr, the record), matched whole. A refusal (-1) is -EFAULT and the record stays with the
 * caller; a bus that does not answer (-2) is -ENODEV; any other answer goes back as the command gave it.
 */
static long ctl_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	u32 nr = _IOC_NR(cmd);
	union snr_ioc rec;
	bool back, raw;
	int rc;

	if (_IOC_TYPE(cmd) != SNR_IOC_TYPE)
		return -ENOTTY;
	if (cmd != _IOC(_IOC_WRITE, SNR_IOC_TYPE, nr, SNR_IOC_SIZE) || !ioc_known(nr)) {
		snr_err("ioctl %#x unknown\n", cmd);
		return 0;
	}
	if (copy_from_user(&rec, (void __user *)arg, sizeof(rec)))
		return -EFAULT;
	rc = ioc_run(nr, &rec, &back, &raw);
	if (raw)
		return rc;
	if (rc == -1)
		return -EFAULT;
	if (rc == -2 && (nr == IOC_I2C_WRITE || nr == IOC_I2C_READ))
		return -ENODEV;
	if (back && copy_to_user((void __user *)arg, &rec, sizeof(rec)))
		return -EFAULT;
	return rc;
}

/* ---- /dev/sensorif write: a text command ---- */

static void cmd_i2c(const char *args, bool write)
{
	struct snr_i2c_req req = { .speed = 200000 };
	u32 pad = 0;

	/* what is not given stays 0 */
	if (write) {
		sscanf(args, "%u %x %u %u %x %x", &pad, &req.slave, &req.reg_bytes, &req.val_bytes, &req.reg, &req.val);
		DrvSensorI2cWrite(pad, &req);
		return;
	}
	sscanf(args, "%u %x %u %u %x", &pad, &req.slave, &req.reg_bytes, &req.val_bytes, &req.reg);
	DrvSensorI2cRead(pad, &req);
	pr_info("Data=0x%X", req.val);	/* the line is left open */
}

/* The words a person may write; a word picks its case below. */
enum { W_ENABLE, W_DISABLE, W_PLANES, W_RES, W_FPS, W_MIRROR, W_SHUTTER, W_GAIN, W_NOTIFY, W_EARLY,
       W_I2C_RD, W_I2C_WR, W_LENS_POS, W_LENS_GET, W_LENS_RANGE, W_COUNT };

static const char *const cmd_words[W_COUNT] = {
	[W_ENABLE] = "enable", [W_DISABLE] = "disable", [W_PLANES] = "planemode", [W_RES] = "set_res",
	[W_FPS] = "fps", [W_MIRROR] = "mf", [W_SHUTTER] = "shutter", [W_GAIN] = "gain", [W_NOTIFY] = "notify",
	[W_EARLY] = "early_info", [W_I2C_RD] = "i2c_read", [W_I2C_WR] = "i2c_write", [W_LENS_POS] = "setpos",
	[W_LENS_GET] = "getcurpos", [W_LENS_RANGE] = "getposrange",
};

static void run_text(char *text)
{
	u32 v[3] = { 0, 0, 0 }, early[11] = { 0 };
	const char *args;
	char word[16];
	int n, w;

	if (sscanf(text, "%15s%n", word, &n) != 1)
		return;
	for (w = 0; w < W_COUNT && strcmp(word, cmd_words[w]); w++)
		;
	args = text + n;
	sscanf(args, "%u %u %u", &v[0], &v[1], &v[2]);
	switch (w) {
	/* the lens motor */
	case W_LENS_POS:
		DrvVcmSetPos(v[0], v[1]);
		break;
	case W_LENS_GET:
		DrvVcmGetCurPos(v[0], &v[1]);
		pr_info("nCh=%u, CurPos=%u\n", v[0], v[1]);
		break;
	case W_LENS_RANGE:
		DrvVcmGetMinMaxPos(v[0], &v[1], &v[2]);
		pr_info("nCh=%u, min Pos=%u, max Pos=%u\n", v[0], v[1], v[2]);
		break;
	/* the sensor's registers */
	case W_I2C_RD:
	case W_I2C_WR:
		cmd_i2c(args, w == W_I2C_WR);
		break;
	/* exposure */
	case W_SHUTTER:
		DrvSensorSetUs(v[0], v[1]);
		break;
	case W_GAIN:
		DrvSensorSetGain(v[0], v[1]);
		break;
	case W_NOTIFY:
		DrvSensorAeNotify(v[0], v[1]);
		break;
	/* the pad */
	case W_ENABLE:
		MHal_SNR_SensorEnable(v[0]);
		break;
	case W_DISABLE:
		MHal_SNR_SensorDisable(v[0]);
		break;
	case W_EARLY:
		MHal_SNR_GetEarlyInitSnrInfo(v[0], early);
		pr_info("ImgW=%u, ImgH=%u, Fps=%u, Shutter=%u, Gain=%u \n", early[2], early[3], early[4], early[5],
			early[6]);
		pr_info("\n");
		break;
	/* the mode */
	case W_RES:
		MHal_SNR_SetRes(v[0], v[1]);
		break;
	case W_FPS:
		MHal_SNR_SetFPS(v[0], v[1]);
		break;
	case W_MIRROR:
		MHal_SNR_SetOrien(v[0], v[1], v[2]);
		break;
	case W_PLANES:
		MHal_SNR_SetPlaneMode(v[0], v[1]);
		break;
	}
}

/* A command of any length; one that cannot be read is dropped. Either way the whole write is taken. */
static ssize_t ctl_write(struct file *f, const char __user *ubuf, size_t count, loff_t *pos)
{
	char *text = vmalloc(count + 1);

	if (!text)
		return -ENOMEM;
	if (!copy_from_user(text, ubuf, count)) {
		text[count] = 0;
		run_text(text);
	}
	vfree(text);
	return count;
}

static int ctl_open(struct inode *inode, struct file *f)
{
	return 0;
}

static ssize_t ctl_read(struct file *f, char __user *buf, size_t count, loff_t *pos)
{
	return 0;
}

static int ctl_close(struct inode *inode, struct file *f)
{
	return 0;
}

static const struct file_operations ctl_fops = {
	.owner = THIS_MODULE,
	.open = ctl_open,
	.read = ctl_read,
	.write = ctl_write,
	.unlocked_ioctl = ctl_ioctl,
	.release = ctl_close,
};

/* ---- the platform driver ---- */

static struct miscdevice ctl_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "sensorif",
	.fops = &ctl_fops,
};

static dev_t info_devt;
static struct device *info_node;

static void read_buses(struct device_node *np)
{
	char prop[24];
	u32 pad, bus;

	for (pad = 0; pad < SNR_PADS; pad++) {
		snprintf(prop, sizeof(prop), "sensorif_grp%u_i2c", pad);
		if (!of_property_read_u32(np, prop, &bus))
			snr_bus_of_pad[pad] = bus;
	}
}

static int snr_probe(struct platform_device *pdev)
{
	int rc;

	snr_pads_reset();
	ctl_misc.parent = &pdev->dev;
	rc = misc_register(&ctl_misc);
	if (rc)
		return rc;
	if (!alloc_chrdev_region(&info_devt, 0, 1, "sensorif0")) {
		info_node = device_create(msys_get_sysfs_class(), NULL, info_devt, NULL, "sensorif0");
		if (IS_ERR(info_node))
			info_node = NULL;
		else
			device_create_file(info_node, &dev_attr_info);
	}
	read_buses(pdev->dev.of_node);
	snr_wq_start();
	snr_skip_init();
	return 0;
}

static platform_remove_t snr_remove(struct platform_device *pdev)
{
	misc_deregister(&ctl_misc);	/* no more callers first */
	snr_wq_stop();
	if (info_node) {
		device_remove_file(info_node, &dev_attr_info);
		device_destroy(msys_get_sysfs_class(), info_devt);
		info_node = NULL;
	}
	if (info_devt)
		unregister_chrdev_region(info_devt, 1);
	return PLATFORM_REMOVED;
}

static const struct of_device_id snr_of_match[] = {
	{ .compatible = "sstar,sensorif" },
	{ }
};

static struct platform_driver snr_pdrv = {
	.probe = snr_probe,
	.remove = snr_remove,
	.driver = {
		.name = "sstar,sensorif",
		.of_match_table = snr_of_match,
	},
};

int mstar_sensorif_init_driver(void)
{
	return platform_driver_register(&snr_pdrv);
}

void mstar_sensorif_exit_driver(void)
{
	platform_driver_unregister(&snr_pdrv);
}
