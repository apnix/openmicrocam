// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "w5": the VPU itself — the bus-quiet reset, the init block and INIT_VPU, sleep and wake, the properties the
 * firmware reports (§2.5, §4.2, §4.5, §4.6).
 */
#include <linux/kernel.h>
#include "w5_priv.h"

#define REMAP_ON		0x80000000
#define REMAP_ONE_REGION	0x00000800	/* [I] the region-size field is in 4 KiB units below it */
#define VINT_ALL		0xffff
#define CONFIG0_BACKBONE	(1u << 16)
#define CONFIG1_SPLIT_VCORES	(1u << 26)
#define BUS_QUIET		0x3f	/* every master idle */

static struct w5_info info;
static bool info_valid;
static bool in_reset;

bool w5_vpu_on(void)
{
	return w5_rd(H_VCPU_PC) != 0;
}

/*
 * The bus masters go quiet before the VPU is reset: the GDI alone on a cold start of a VPU without a backbone, else
 * the backbone — its two VCORE halves when they are split, the VCPU's otherwise.
 */
struct bus_ctl { u32 ctrl, status, quiet; };

static int bus_hold(const struct bus_ctl *b, int n)
{
	int i, r = W5_OK;

	for (i = 0; i < n && r == W5_OK; i++) {
		w5_fio_wr(b[i].ctrl, b[i].quiet);
		r = w5_wait_fio(b[i].status, BUS_QUIET);
	}
	return r;
}

static void bus_release(const struct bus_ctl *b, int n)
{
	int i;

	for (i = 0; i < n; i++)
		w5_fio_wr(b[i].ctrl, 0);
}

static int pulse_reset(void)
{
	int r;

	w5_wr(H_RESET_REQ, 0x0fffffff);
	r = w5_wait_zero(H_RESET_STATUS);
	w5_wr(H_RESET_REQ, 0);
	return r;
}

/*
 * What INIT_VPU and WAKEUP_VPU read from the window. The VCPU stays held until the core-start trigger, so the order of
 * these writes is not seen; they go by topic. A wake sends the code, the memory and the settings again; an init also
 * the task buffers, the block, the VCPU clock and the mode.
 */
static void program(const struct w5_mem *m, bool init)
{
	/* the code, remapped to VCPU address 0 */
	w5_wr(H_REMAP_CTRL, REMAP_ON | REMAP_ONE_REGION | m->code.size >> 12);
	w5_wr(H_REMAP_VADDR, 0);
	w5_wr(H_REMAP_PADDR, m->code.vpu);
	w5_wr(0x110, m->code.vpu);
	w5_wr(0x114, m->code.size);
	w5_wr(0x118, 0);
	/* the memory the firmware works in */
	w5_wr(0x11c, m->temp.vpu);
	w5_wr(0x120, m->temp.size);
	w5_wr(0x124, m->sram_base);
	w5_wr(0x128, m->sram_size);
	w5_wr(0x134, m->vlc_size);
	w5_wr(0x138, m->cinfo_size);
	w5_wr(0x148, m->ramlog.vpu);
	w5_wr(0x14c, m->ramlog.size);
	w5_wr(0x158, 0);
	w5_wr(0x15c, 0);
	/* the settings */
	w5_wr(0x12c, m->uart_div ? m->uart_div << 16 : 0);
	w5_wr(0x13c, m->features);
	w5_wr(H_VINT_ENABLE, W5_IRQ_ENABLED);
	w5_wr(0x130, init ? 0xffff : 0);
	if (!init)
		return;
	w5_wr(0x140, m->task_count);
	w5_wr(0x144, m->task.vpu);
	w5_wr(0x154, m->task_size);
	w5_wr(0x150, m->blk.vpu);
	w5_wr(0x160, m->vcpu_hz / 100000);
	w5_wr(0x164, m->mode);
}

/* INIT_VPU and WAKEUP_VPU start the VCPU at the remapped code: the core-start register is their trigger */
static int boot(u32 cmd)
{
	return w5_start(cmd, ~0u, H_REMAP_CORE_START, NULL);
}

static const struct w5_mem *mem;	/* the memory of the last init or wake: what a reset's wake re-sends */

static int sleep_vpu(void)
{
	int r = w5_wait_zero(H_BUSY);

	return r ? r : w5_start(CMD_SLEEP_VPU, ~0u, H_HOST_INT_REQ, NULL);
}

static int wake_vpu(const struct w5_mem *m)
{
	int r;

	if (m)
		mem = m;
	if (!mem)
		return W5_NOT_INIT;
	w5_wr(H_PO_CONF, 0);
	r = pulse_reset();
	if (r)
		return r;
	program(mem, false);
	w5_fio_wr(FIO_VCPU_REMAP_OFF, 0);
	r = boot(CMD_WAKEUP_VPU);
	if (r)
		return r;
	w5_wr(H_VINT_REASON_CLR, VINT_ALL);
	w5_wr(H_VINT_REASON_USR, 0);
	w5_wr(H_VINT_CLEAR, 1);
	return W5_OK;
}

/* a reset asks the VCPU to sleep, and later to wake, again 10 ms after each failed try, a fixed number of times */
#define SLEEP_TRIES		100
#define WAKE_TRIES		5

static int retry(int (*step)(const struct w5_mem *), const struct w5_mem *m, int tries, const char *what)
{
	int n, r;

	for (n = 1; (r = step(m)) != W5_OK; n++) {
		if (n == tries) {
			printk("w5: the VCPU failed to %s %d times\n", what, tries);
			break;
		}
		w5_delay_ms(10);
	}
	return r;
}

static int sleep_step(const struct w5_mem *m)
{
	return sleep_vpu();
}

/*
 * The VPU is reset with its bus masters quiet; a reset that does not end leaves the state dump. sleep: the running
 * VCPU is put to sleep first (a software reset; an init of a running VPU resets it awake). gdi: the GDI alone goes
 * quiet, on a first init of a VPU without a backbone.
 */
static int reset_core(bool gdi, bool sleep)
{
	static const struct bus_ctl gdi_only[] = { { FIO_GDI_CTRL, FIO_GDI_STATUS, 0x100 } };
	static const struct bus_ctl vcpu[] = { { FIO_VCPU_CTRL, FIO_VCPU_STATUS, 7 } };
	static const struct bus_ctl vcores[] = { { FIO_VCORE0_CTRL, FIO_VCORE0_STATUS, 7 },
						 { FIO_VCORE1_CTRL, FIO_VCORE1_STATUS, 7 } };
	const struct bus_ctl *bus;
	int n = 1, r;

	w5_wr(H_BUSY, 0);
	if (sleep) {
		r = retry(sleep_step, NULL, SLEEP_TRIES, "sleep");
		if (r)
			return r;
	}
	if (gdi)
		bus = gdi_only;
	else if (w5_rd(H_CONFIG1) & CONFIG1_SPLIT_VCORES)
		bus = vcores, n = 2;
	else
		bus = vcpu;
	r = bus_hold(bus, n);
	if (r == W5_OK) {
		r = pulse_reset();
		if (r)
			w5_dump();
	}
	bus_release(bus, n);
	return r;
}

static int read_info(void)
{
	int r = w5_start(CMD_QUERY, QUERY_GET_VPU_INFO, H_HOST_INT_REQ, NULL);
	u32 name;
	int i;

	if (r)
		return r == W5_FAIL ? W5_QUERY_FAIL : r;
	info.product_code = 0x5210;
	info.product_id = 6;		/* the id is not read from the chip (§4.6) */
	info.fw_version = w5_rd(0x118);
	name = w5_rd(0x11c);
	for (i = 0; i < 4; i++)		/* the first letter in the top byte */
		info.name[i] = name >> (24 - 8 * i);
	info.product_version = w5_rd(0x120);
	info.std_def0 = w5_rd(0x124);
	info.std_def1 = w5_rd(0x128);
	info.conf_feature = w5_rd(0x12c);
	info.conf_date = w5_rd(0x130);
	info.conf_revision = w5_rd(0x134);
	info.conf_type = w5_rd(0x138);
	info.customer_id = w5_rd(0x140);
	info_valid = true;
	return W5_OK;
}

static int init_vpu(const struct w5_mem *m)
{
	bool backbone = w5_rd(H_CONFIG0) & CONFIG0_BACKBONE;
	u32 off;
	int r;

	mem = m;
	in_reset = false;
	r = reset_core(!w5_vpu_on() && !backbone, false);
	if (r)
		return r;
	w5_wr(H_PO_CONF, 0);
	for (off = H_CMD_FIRST; off < H_CMD_END; off += 4)
		w5_wr(off, 0);
	program(m, true);
	if (backbone)
		w5_fio_wr(FIO_VCPU_REMAP_OFF, 0);
	r = boot(CMD_INIT_VPU);
	return r ? r : read_info();
}

int w5_vpu_init(const struct w5_mem *m)
{
	unsigned long flags;
	int r;

	w5_lock(&flags);
	r = init_vpu(m);
	w5_unlock(flags);
	return r;
}

void w5_vpu_deinit(void)
{
	info_valid = false;
}

void w5_reset_begin(void)
{
	in_reset = true;
}

bool w5_in_reset(void)
{
	return in_reset;
}

int w5_sleep_wake(bool wake, const struct w5_mem *m)
{
	unsigned long flags;
	int r;

	w5_lock(&flags);
	r = wake ? wake_vpu(m) : sleep_vpu();
	w5_unlock(flags);
	return r;
}

int w5_sw_reset(void)
{
	unsigned long flags;
	int r;

	w5_lock(&flags);
	r = reset_core(false, true);
	if (r == W5_OK)
		r = retry(wake_vpu, NULL, WAKE_TRIES, "wake");
	w5_unlock(flags);
	return r;
}

u32 w5_fw_version(void)
{
	unsigned long flags;
	u32 v = 0;

	w5_lock(&flags);
	if (w5_start(CMD_QUERY, QUERY_GET_VPU_INFO, H_HOST_INT_REQ, NULL) == W5_OK)
		v = w5_rd(0x118);
	w5_unlock(flags);
	return v;
}

const struct w5_info *w5_info(void)
{
	return info_valid ? &info : NULL;
}

void w5_fw_query(u32 opt)
{
	u32 reason;

	w5_cmd(0, CMD_QUERY, opt, &reason);
}
