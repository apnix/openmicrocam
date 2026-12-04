/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <mhal/core.h>

#include <linux/delay.h>
#include <linux/ioctl.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <microcam_linux.h>

#include "frame.h"

#define VIF_SENSOR_RESET _IOR('V', 0x42, u8[96])

static int debug_open(struct inode *inode, struct file *file)
{
	return 0;
}

static int debug_release(struct inode *inode, struct file *file)
{
	return 0;
}

static ssize_t debug_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	return 0;
}

static long debug_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	u32 request[24];

	if (_IOC_TYPE(cmd) != 'V')
		return -ENOTTY;
	if (cmd != VIF_SENSOR_RESET)
		return 0;
	if (copy_from_user(request, (void __user *)arg, sizeof(request)))
		return -EFAULT;
	DrvVif_SensorReset(request[0], request[1]);
	return 0;
}

ssize_t vif_dbg_ints(char *buf)
{
	u32 ch, count[5];
	size_t n = 0;

	for (ch = 0; ch < VIF_CHNS; ch++) {
		if (!READ_ONCE(vif.channel[ch].active))
			continue;
		DrvVif_IntGet(ch, count);
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "== VIF CH-%u ==\n"
			       "Interval(ns)\t\t\t: %u\n"
			       "VREF_FALLING\t\t\t: %u\n"
			       "LINE_CNT_0\t\t\t: %u\n"
			       "LINE_CNT_1\t\t\t: %u\n"
			       "TOTAL_PIX_CNT\t\t\t: %u\n\n",
			       ch, count[0], count[1], count[3], count[4],
			       vif_irq_total_pixels(ch));
	}
	return n;
}

ssize_t vif_dbg_info(char *buf)
{
	static const char * const sources[] = {
		"MIPI0", "MIPI1", "MIPI2", "PARALLEL", "BT656_ITU",
		"BT656", "BT1120", "YUV422", "RGB",
	};
	static const u8 bits[] = { 8, 10, 12, 16 };
	u32 ch;
	size_t n = 0;

	for (ch = 0; ch < VIF_CHNS; ch++) {
		struct vif_ch_info info = { 0 };
		struct vif_size received;
		u32 bank = 0x1304 + ch / 4;
		bool crop;

		if (!READ_ONCE(vif.channel[ch].active))
			continue;
		HalVif_GetInfo(ch, &info);
		vif_reg_update(bank, 0x58, 0x0f0f, (ch % 4) * 0x0101);
		vif_reg_update(bank, 0x3e, 0xfffe, 0);
		info.pixel_count = readw_relaxed(mhal_riu_direct(bank, 0x50)) & 0x1fff;
		info.line_count = readw_relaxed(mhal_riu_direct(bank, 0x51)) & 0x1fff;
		vif_ch_received(ch, &received);
		crop = readw_relaxed(mhal_riu_direct(bank, 0x4b)) & BIT(ch % 4);
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "== VIF CH-%u ==\n"
			       "INTF_MODE = %u\n"
			       "CH_EN: %u\n"
			       "SRC: %s\n"
			       "INPUT_FMT: %s\n"
			       "PIX_FMT: %u bits\n"
			       "CROP_EN: %u\n"
			       "CROP_START_X: %u - %u\t\n"
			       "CROP_START_Y: %u - %u\t\n"
			       "PIXEL_CNT: %u\n"
			       "LINE_CNT: %u\n"
			       "TOTAL_PIXEL_CNT: %u\n"
			       "TOTAL_LINE_CNT: %u\n\n",
			       ch, READ_ONCE(vif.group[ch & 1].intf), info.enabled,
			       info.source < ARRAY_SIZE(sources) ? sources[info.source] : "?",
			       info.rgb ? "RGB" : "YUV422", bits[info.precision & 3], crop,
			       info.crop_x, info.crop_x + info.crop_width - 1,
			       info.crop_y, info.crop_y + info.crop_height - 1,
			       info.pixel_count, info.line_count, received.width, received.height);
	}
	return n;
}

struct debug_buffer {
	struct list_head link;
	void *cpu;
	u32 size, miu;
};

static LIST_HEAD(debug_buffers);
static DEFINE_MUTEX(debug_lock);
static u32 buffer_serial;

static void release_buffer(struct debug_buffer *buffer)
{
	list_del(&buffer->link);
	mhal_dmem_free(buffer->cpu);
	kfree(buffer);
}

void frame_debug_reset(void)
{
	struct debug_buffer *buffer, *next;

	mutex_lock(&debug_lock);
	list_for_each_entry_safe(buffer, next, &debug_buffers, link)
		release_buffer(buffer);
	mutex_unlock(&debug_lock);
}

static struct debug_buffer *allocate_buffer(u32 size)
{
	struct debug_buffer *buffer;
	char name[24];
	u32 pa, miu;

	buffer = kmalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return NULL;
	snprintf(name, sizeof(name), "WDMA%u", buffer_serial++);
	if (mhal_dmem_alloc(name, size, &buffer->cpu, &pa, &miu)) {
		kfree(buffer);
		return NULL;
	}
	buffer->size = size;
	buffer->miu = miu;
	list_add_tail(&buffer->link, &debug_buffers);
	return buffer;
}

static void write_capture_file(const char *path, const void *data, size_t size)
{
	struct file *file;
	loff_t pos = 0;

	file = filp_open(path, O_CREAT | O_RDWR, 0644);
	if (IS_ERR(file))
		return;
	kernel_write(file, data, size, &pos);
	filp_close(file, NULL);
}

static u32 precision(u32 bits)
{
	switch (bits) {
	case 10:
		return 1;
	case 12:
		return 2;
	case 14:
		return 3;
	case 16:
		return 4;
	default:
		return 0;
	}
}

static void test_queue(const char *args, bool custom)
{
	struct vif_ring_elem elem = { 0 };
	struct debug_buffer *buffer = NULL;
	u32 dev, fmt, bits, width, height, phys;
	int fields;
	u64 size;

	fields = sscanf(args, "%u %u %u %u %u %x", &dev, &fmt, &bits,
			&width, &height, &phys);
	if (fields < (custom ? 6 : 5) || dev >= VIF_CHNS ||
	    !width || !height || width > U16_MAX || height > U16_MAX)
		return;
	size = (u64)width * height * 2;
	if (size > U32_MAX)
		return;
	mutex_lock(&debug_lock);
	if (custom) {
		elem.addr[0] = mhal_phys_to_miu(phys);
	} else {
		buffer = allocate_buffer(size);
		if (!buffer)
			goto out;
		elem.addr[0] = buffer->miu;
	}
	elem.width = width;
	elem.height = height;
	elem.stride[0] = width * 2;
	elem.pixel = fmt + 0x2a;
	elem.precision = precision(bits);
	if (MHal_VIF_QueueFrameBuffer(dev, 0, &elem) && buffer)
		release_buffer(buffer);
out:
	mutex_unlock(&debug_lock);
}

static void test_dequeue(const char *args, bool custom)
{
	struct debug_buffer *buffer;
	struct vif_ring_elem elem = { 0 };
	char path[128];
	u32 dev, pending;

	if (sscanf(args, "%u %127s", &dev, path) < (custom ? 1 : 2))
		return;
	mutex_lock(&debug_lock);
	if (MHal_VIF_QueryFrames(dev, 0, &pending) || !pending ||
	    MHal_VIF_DequeueFrameBuffer(dev, 0, &elem) || custom)
		goto out;
	list_for_each_entry(buffer, &debug_buffers, link) {
		if (buffer->miu == elem.addr[0]) {
			write_capture_file(path, buffer->cpu, buffer->size);
			release_buffer(buffer);
			break;
		}
	}
out:
	mutex_unlock(&debug_lock);
}

static void test_group(const char *args)
{
	struct vif_group_cfg cfg = { 0 };
	u32 group, polarity;

	if (sscanf(args, "%u %u %u %u %u %u", &group, &cfg.intf, &cfg.mux,
		   &cfg.hdr, &cfg.edge, &polarity) != 6)
		return;
	cfg.pin_polarity[0] = !!(polarity & BIT(1));
	cfg.pin_polarity[1] = !!(polarity & BIT(0));
	cfg.pin_polarity[2] = !!(polarity & BIT(2));
	MHal_VIF_GroupSetConfig(group, &cfg, NULL);
}

static void test_device(const char *args)
{
	struct vif_dev_cfg cfg = { 0 };
	u32 dev, fmt, bits, x, y, width, height;

	if (sscanf(args, "%u %u %u %u %u %u %u", &dev, &fmt, &bits,
		   &x, &y, &width, &height) != 7)
		return;
	cfg.x = x;
	cfg.y = y;
	cfg.width = width;
	cfg.height = height;
	cfg.pixel = fmt + 0x2a;
	cfg.precision = precision(bits);
	MHal_VIF_DevSetConfig(dev, &cfg);
}

static void test_pipe(const char *args)
{
	u32 dev, pipe;
	struct vif_pipe_cfg cfg;

	if (sscanf(args, "%u %u %u %u", &dev, &pipe, &cfg.on, &cfg.halve) == 4)
		MHal_VIF_PipeSetConfig(dev, pipe, &cfg);
}

static void test_port(const char *args)
{
	struct vif_port_cfg cfg = { 0 };
	u32 pipe, port, fmt, x, y, width, height, out_width, out_height;

	if (sscanf(args, "%u %u %u %u %u %u %u %u %u %u %u %u", &pipe, &port,
		   &cfg.on, &fmt, &cfg.fbc, &x, &y, &width, &height,
		   &cfg.work, &out_width, &out_height) != 12)
		return;
	cfg.x = x;
	cfg.y = y;
	cfg.width = width;
	cfg.height = height;
	if (port) {
		cfg.out_width = out_width;
		cfg.out_height = out_height;
	}
	if (fmt >= 1 && fmt <= 4)
		cfg.pixel = fmt + 0x29;
	MHal_VIF_PortSetConfig(pipe, port, &cfg);
}

static const char *test_result(bool ok)
{
	return ok ? "PASS" : "FAIL";
}

static void run_autotest(const char *args)
{
	char path[128], report[192];
	u32 ch, rate, before[5], after[5], period, deviation, n;
	struct vif_ch_info info = { 0 };
	struct vif_size received;

	if (sscanf(args, "%u %127s %u", &ch, path, &rate) != 3 ||
	    !rate || ch >= VIF_CHNS)
		return;
	DrvVif_IntGet(ch, before);
	msleep(1000);
	DrvVif_IntGet(ch, after);
	HalVif_GetInfo(ch, &info);
	vif_ch_received(ch, &received);
	period = 1000000000U / rate;
	deviation = abs((s32)(after[0] / 1000 - period));
	n = scnprintf(report, sizeof(report),
		      "Test FrameStart interrupt@FPS%u %s\n"
		      "Check frame accuracy @Fps%u %s\n"
		      "Check input image dimension @FPS%u %s\n",
		      rate / 1000, test_result(after[1] != before[1]),
		      rate / 1000, test_result(deviation <= 300),
		      rate / 1000, test_result(info.crop_width <= received.width &&
					       info.crop_height <= received.height));
	write_capture_file(path, report, n);
}

enum debug_command {
	GROUP_CONFIG, GROUP_ENABLE, DEVICE_CONFIG, DEVICE_ENABLE, INPUT_MASK, EXTERNAL_CLOCK,
	PIPE_CONFIG, PIPE_TRACE, PORT_CONFIG, ALLOCATE_ID, FREE_ID, QUEUE_ID, QUEUE, DEQUEUE,
	QUEUE_PHYSICAL, DEQUEUE_PHYSICAL, AUTOTEST,
};

static const char * const command_name[] = {
	[GROUP_CONFIG] = "groupcfg",
	[GROUP_ENABLE] = "groupen",
	[DEVICE_CONFIG] = "devcfg",
	[DEVICE_ENABLE] = "deven",
	[INPUT_MASK] = "mask",
	[EXTERNAL_CLOCK] = "mclk_ext",
	[PIPE_CONFIG] = "pipecfg",
	[PIPE_TRACE] = "pdbg",
	[PORT_CONFIG] = "portcfg",
	[ALLOCATE_ID] = "alloc_buf",
	[FREE_ID] = "free_buf",
	[QUEUE_ID] = "qframe_buf",
	[QUEUE] = "qframe",
	[DEQUEUE] = "dqframe",
	[QUEUE_PHYSICAL] = "qframe_cus_buf",
	[DEQUEUE_PHYSICAL] = "dqframe_cus_buf",
	[AUTOTEST] = "autotest",
};

static void run_switch(enum debug_command command, const char *args)
{
	u32 id, on;

	if (sscanf(args, "%u %u", &id, &on) != 2)
		return;
	switch (command) {
	case GROUP_ENABLE:
		if (on)
			MHal_VIF_GroupEnable(id);
		else
			MHal_VIF_GroupDisable(id);
		break;
	case DEVICE_ENABLE:
		if (on)
			MHal_VIF_DevEnable(id);
		else
			MHal_VIF_DevDisable(id);
		break;
	case INPUT_MASK:
		MHal_VIF_InputMask(id, on);
		break;
	case PIPE_TRACE:
		VIFPipeDbgSetEn(id, on);
		break;
	default:
		break;
	}
}

static void run_command(char *line)
{
	char *end, *args;
	u32 id;
	enum debug_command command;

	line = skip_spaces(line);
	end = line;
	while (*end && !strchr(" \t\n\r\v\f", *end))
		end++;
	args = end;
	if (*end) {
		*end = '\0';
		args = skip_spaces(end + 1);
	}
	for (command = 0; command < ARRAY_SIZE(command_name); command++)
		if (!strcmp(line, command_name[command]))
			break;
	if (command == ARRAY_SIZE(command_name))
		return;

	switch (command) {
	case GROUP_CONFIG:
		test_group(args);
		break;
	case DEVICE_CONFIG:
		test_device(args);
		break;
	case PIPE_CONFIG:
		test_pipe(args);
		break;
	case PORT_CONFIG:
		test_port(args);
		break;
	case QUEUE:
	case QUEUE_PHYSICAL:
		test_queue(args, command == QUEUE_PHYSICAL);
		break;
	case DEQUEUE:
	case DEQUEUE_PHYSICAL:
		test_dequeue(args, command == DEQUEUE_PHYSICAL);
		break;
	case AUTOTEST:
		run_autotest(args);
		break;
	case EXTERNAL_CLOCK:
		if (sscanf(args, "%u", &id) == 1)
			MHal_VIF_SetMclk(id, 2);
		break;
	case ALLOCATE_ID:
	case FREE_ID:
	case QUEUE_ID:
		/* The text ABI acknowledges these commands without using a buffer. */
		break;
	default:
		run_switch(command, args);
		break;
	}
}

static ssize_t debug_write(struct file *file, const char __user *buf, size_t count,
			   loff_t *pos)
{
	char line[256];

	if (count >= sizeof(line))
		return count;
	if (copy_from_user(line, buf, count))
		return count;
	line[count] = '\0';
	run_command(line);
	return count;
}

const struct file_operations vif_dbg_fops = {
	.owner = THIS_MODULE,
	.open = debug_open,
	.read = debug_read,
	.write = debug_write,
	.unlocked_ioctl = debug_ioctl,
	.release = debug_release,
};
