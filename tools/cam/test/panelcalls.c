/* /dev/mi_panel ioctl and procfs interface, one call a line, for panelcompare.py.
 * Exercises every ioctl (0x00..0x12), procfs read view and all six text commands across TTL (0),
 * MIPI_DSI (11), MCU (15), BT656 (12), BT1120 (14), missing-record types (1, 16, 17) and unknown
 * type (99). Calls marked UNSAFE crash the stock module (NULL handler slots 0x0f..0x11, missing
 * payload); with STOCK=1 they print «skipped».
 * usage: [STOCK=1] [PANEL_DSI=1] panelcalls   (PANEL_DSI=1 only with a DSI panel attached and the display's output
 *        MIPI-DSI: see the DSI block) */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#define DEV  "/dev/mi_panel"
#define PROC "/proc/mi_modules/mi_panel/mi_panel0"

static int fd, stock;

#define UNSAFE(what) (stock ? (line(what, 0, "skipped"), 0) : 1)

static int call_raw(unsigned long cmd, void *p, unsigned len)
{
	struct { uint32_t len, pad; uint64_t ptr; } w = { len, 0, (uint64_t)(int64_t)(intptr_t)p };
	int r = ioctl(fd, cmd, p ? &w : 0);

	return r == -1 ? -errno : r;
}

static int call_w(unsigned nr, void *p, unsigned len)
{
	return call_raw(_IOC(_IOC_WRITE, 'i', nr, len), p, len);
}

static int call_wr(unsigned nr, void *p, unsigned len)
{
	return call_raw(_IOC(_IOC_READ | _IOC_WRITE, 'i', nr, len), p, len);
}

static void line(const char *what, int rc, const char *more)
{
	printf("%s: rc=%08x%s%s\n", what, (uint32_t)rc, *more ? " " : "", more);
}

static uint16_t u16at(const uint8_t *b, unsigned off)
{
	return (uint16_t)(b[off] | ((uint16_t)b[off + 1] << 8));
}

static uint32_t u32at(const uint8_t *b, unsigned off)
{
	return (uint32_t)u16at(b, off) | ((uint32_t)u16at(b, off + 2) << 16);
}

static void get_param(const char *what, uint32_t intf)
{
	uint8_t buf[0x94];
	char s[200] = "";
	int rc;

	memset(buf, 0, sizeof(buf));
	memcpy(buf, &intf, 4);
	rc = call_wr(0x12, buf, sizeof(buf));
	if (rc == 0) {
		const uint8_t *p = buf + 4;
		snprintf(s, sizeof(s), "name=%d hsw=%u hbp=%u vsw=%u vbp=%u hs=%u vs=%u w=%u h=%u ht=%u vt=%u dclk=%u",
			 u32at(p, 0) != 0, u16at(p, 0x28), u16at(p, 0x2a), u16at(p, 0x2c), u16at(p, 0x2e),
			 u16at(p, 0x30), u16at(p, 0x32), u16at(p, 0x34), u16at(p, 0x36),
			 u16at(p, 0x3a), u16at(p, 0x40), u16at(p, 0x46));
	}
	line(what, rc, s);
}

static void total_num(const char *what)
{
	uint32_t n = 0xdeadbeef;
	int rc = call_wr(0x02, &n, 4);
	char s[32] = "";

	if (rc == 0)
		snprintf(s, sizeof(s), "n=%u", n);
	line(what, rc, s);
}

static void view(const char *what)
{
	FILE *f = fopen(PROC, "r");
	char l[512], out[4096] = "";
	int on = 0;

	if (!f) {
		line(what, -1, "no file");
		return;
	}
	while (fgets(l, sizeof(l), f)) {
		l[strcspn(l, "\r\n")] = 0;
		if (strstr(l, "dump panel config"))
			on = 1;
		if (on && *l && strlen(out) + strlen(l) + 3 < sizeof(out)) {
			strcat(out, l);
			strcat(out, " | ");
		}
	}
	fclose(f);
	line(what, on ? 0 : -1, out);
}

static void command(const char *what, const char *cmd)
{
	int f = open(PROC, O_WRONLY), r;
	char s[32];

	if (f < 0) {
		line(what, -1, "no file");
		return;
	}
	r = (int)write(f, cmd, strlen(cmd));
	close(f);
	snprintf(s, sizeof(s), "wrote=%d", r < 0 ? -errno : r);
	line(what, 0, s);
}

static void probe_all_ops(const char *pfx, uint32_t intf)
{
	char tag[64];
	uint8_t b[0x94];

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4); b[4] = 1;
	snprintf(tag, sizeof(tag), "%s SetPowerOn", pfx);
	line(tag, call_w(0x03, b, 8), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4);
	snprintf(tag, sizeof(tag), "%s GetPowerOn", pfx);
	line(tag, call_wr(0x04, b, 8), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4); b[4] = 1;
	snprintf(tag, sizeof(tag), "%s SetBackLight", pfx);
	line(tag, call_w(0x05, b, 12), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4);
	snprintf(tag, sizeof(tag), "%s GetBackLight", pfx);
	line(tag, call_wr(0x06, b, 12), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4); b[6] = 50; b[8] = 100;
	snprintf(tag, sizeof(tag), "%s SetBackLightLevel", pfx);
	line(tag, call_w(0x07, b, 12), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4);
	snprintf(tag, sizeof(tag), "%s GetBackLightLevel", pfx);
	line(tag, call_wr(0x08, b, 12), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4); b[4] = 1; b[6] = 10; b[8] = 20;
	snprintf(tag, sizeof(tag), "%s SetSscConfig", pfx);
	line(tag, call_w(0x09, b, 12), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4); b[4] = 5;
	snprintf(tag, sizeof(tag), "%s SetDrvCurrentConfig", pfx);
	line(tag, call_w(0x0c, b, 8), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4); b[4] = 1; b[6] = 0x10; b[8] = 0x20; b[10] = 0x30;
	snprintf(tag, sizeof(tag), "%s SetOutputPattern on", pfx);
	line(tag, call_w(0x0d, b, 12), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4);
	snprintf(tag, sizeof(tag), "%s SetOutputPattern off", pfx);
	line(tag, call_w(0x0d, b, 12), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4);
	/* TimingConfig: HSW=48 HBP=40 HFP=40 VSW=3 VBP=29 VFP=13 HS=88 VS=32 H=480 W=800 HT=928 VT=525 DCLK=30 */
	uint16_t t[13] = { 48, 40, 40, 3, 29, 13, 88, 32, 480, 800, 928, 525, 30 };
	memcpy(b + 4, t, sizeof(t));
	snprintf(tag, sizeof(tag), "%s SetTimingConfig", pfx);
	line(tag, call_w(0x0b, b, 0x20), "");

	memset(b, 0, sizeof(b));
	memcpy(b, &intf, 4);
	uint32_t link = intf;
	memcpy(b + 4 + 8, &link, 4);
	snprintf(tag, sizeof(tag), "%s SetPanelParam", pfx);
	line(tag, call_w(0x0e, b, 0x94), "");
}

int main(void)
{
	uint32_t v;

	stock = getenv("STOCK") && atoi(getenv("STOCK"));
	{
		int ro = open(DEV, O_RDONLY);
		line("open read-only", ro < 0 ? -errno : 0, "");
		if (ro >= 0)
			close(ro);
	}
	fd = open(DEV, O_RDWR);
	if (fd < 0) {
		perror(DEV);
		return 1;
	}

	/* Before any Init */
	total_num("GetTotalNum");
	get_param("GetPanelParam none", 0);
	probe_all_ops("noinst", 0);
	line("DeInit empty", call_raw(_IO('i', 1), NULL, 0), "");

	/* BT656 / BT1120 return 0 without creating an instance */
	v = 12; line("Init BT656", call_w(0x00, &v, 4), "");
	get_param("GetPanelParam BT656", 12);
	v = 14; line("Init BT1120", call_w(0x00, &v, 4), "");
	get_param("GetPanelParam BT1120", 14);

	/* Types without a config.ini record */
	v = 1;  line("Init LVDS missing", call_w(0x00, &v, 4), "");
	v = 16; line("Init SRGB missing", call_w(0x00, &v, 4), "");
	v = 17; line("Init TTL_SPI missing", call_w(0x00, &v, 4), "");

	/* libmi_panel SetBackLight bug: _IO('i', 1) with wrapper -> -EINVAL */
	{
		uint8_t dummy[12] = { 0 };
		struct { uint32_t len, pad; uint64_t ptr; } w = { 0, 0, (uint64_t)(uintptr_t)dummy };
		int r = ioctl(fd, _IO('i', 1), &w);
		line("SetBackLight cmd 0x6901 wrap", r == -1 ? -errno : r, "");
	}

	/* Invalid ioctl numbers and missing payload */
	line("ioctl nr 0x13", call_w(0x13, &v, 4), "");
	if (UNSAFE("ioctl nr 0x0f"))
		line("ioctl nr 0x0f", call_w(0x0f, &v, 4), "");
	if (UNSAFE("Init without payload"))
		line("Init without payload", call_raw(_IOW('i', 0, uint32_t), NULL, 0), "");

	/* TTL (0): Init, double Init, GetPanelParam, all ops, SetMipiDsiConfig refused, procfs */
	v = 0; line("Init TTL", call_w(0x00, &v, 4), "");
	v = 0; line("Init TTL again", call_w(0x00, &v, 4), "");
	total_num("GetTotalNum TTL");
	get_param("GetPanelParam TTL", 0);
	probe_all_ops("TTL", 0);
	get_param("GetPanelParam TTL after", 0);
	{
		uint8_t dsi[0x50] = { 0 };
		uint32_t intf = 0, lanes = 4;
		memcpy(dsi, &intf, 4);
		memcpy(dsi + 4 + 0x24, &lanes, 4);
		line("TTL SetMipiDsiConfig", call_w(0x0a, dsi, sizeof(dsi)), "");
	}
	view("view TTL");
	command("pattern TTL ok", "pattern 0 100 150 200");
	command("pattern bad argc", "pattern 0 100");
	command("setssc TTL enable", "setssc 0 enable 10 20");
	command("setssc bad word", "setssc 0 bogus 10 20");
	command("setssc bad argc", "setssc 0 enable");
	command("settiming TTL ok", "settiming 0 width 800 height 480");
	command("settiming bad key", "settiming 0 nope 1");
	command("settiming bad argc", "settiming 0 width");
	command("help", "help");
	line("DeInit TTL", call_raw(_IO('i', 1), NULL, 0), "");
	get_param("GetPanelParam TTL after DeInit", 0);

	/* MIPI_DSI (11): Init, GetPanelParam, SetMipiDsiConfig (lanes=0 fail, lanes=4 ok), procfs — only with PANEL_DSI=1
	 * (a DSI panel attached, the display's output MIPI-DSI). On this camera the DSI controller's clock is gated
	 * (clkgen 1038.5E bit 8, the output HDMI): the stock module's Init of the RM68200 record reset the camera, twice
	 * (2026-11-22); ours refuses it. */
	if (!(getenv("PANEL_DSI") && atoi(getenv("PANEL_DSI")))) {
		/* no DSI panel, the DSI controller's clock off (HDMI output): ours refuses the Init */
		if (UNSAFE("Init DSI, its clock off")) {
			v = 11;
			line("Init DSI, its clock off", call_w(0x00, &v, 4), "");
		}
	} else {
	v = 11; line("Init DSI", call_w(0x00, &v, 4), "");
	get_param("GetPanelParam DSI", 11);
	{
		uint8_t dsi[0x50] = { 0 };
		uint8_t cmdbuf[2] = { 0xff, 0xff };
		uint32_t intf = 11, lanes = 0, fmt = 3, ctrl = 1, cptr = (uint32_t)(uintptr_t)cmdbuf, csz = 2;
		memcpy(dsi, &intf, 4);
		memcpy(dsi + 4 + 0x24, &lanes, 4);
		memcpy(dsi + 4 + 0x28, &fmt, 4);
		memcpy(dsi + 4 + 0x2c, &ctrl, 4);
		memcpy(dsi + 4 + 0x30, &cptr, 4);
		memcpy(dsi + 4 + 0x34, &csz, 4);
		line("DSI SetMipiDsiConfig lanes0", call_w(0x0a, dsi, sizeof(dsi)), "");

		lanes = 4;
		uint16_t hact = 720, hpw = 10, hbp = 20, hfp = 20, vact = 1280, vpw = 4, vbp = 12, vfp = 12, bllp = 0, fps = 60;
		memcpy(dsi + 4 + 0x0e, &hact, 2); memcpy(dsi + 4 + 0x10, &hpw, 2);
		memcpy(dsi + 4 + 0x12, &hbp, 2);  memcpy(dsi + 4 + 0x14, &hfp, 2);
		memcpy(dsi + 4 + 0x16, &vact, 2); memcpy(dsi + 4 + 0x18, &vpw, 2);
		memcpy(dsi + 4 + 0x1a, &vbp, 2);  memcpy(dsi + 4 + 0x1c, &vfp, 2);
		memcpy(dsi + 4 + 0x1e, &bllp, 2); memcpy(dsi + 4 + 0x20, &fps, 2);
		memcpy(dsi + 4 + 0x24, &lanes, 4);
		line("DSI SetMipiDsiConfig lanes4", call_w(0x0a, dsi, sizeof(dsi)), "");
	}
	view("view DSI");
	command("setmipidsi ok", "setmipidsi 1 width 720");
	command("setmipidsi bad key", "setmipidsi 1 bogus 1");
	command("setmipidsi bad argc", "setmipidsi 1 width");
	command("dumpmipicmd", "dumpmipicmd");
	line("DeInit DSI", call_raw(_IO('i', 1), NULL, 0), "");
	}

	/* MCU (15): Init, GetPanelParam, procfs view & dumpmcucmd */
	v = 15; line("Init MCU", call_w(0x00, &v, 4), "");
	get_param("GetPanelParam MCU", 15);
	view("view MCU");
	command("dumpmcucmd", "dumpmcucmd");
	line("DeInit MCU", call_raw(_IO('i', 1), NULL, 0), "");

	/* Unknown interface (99) maps to TTL record, keyed by 99 */
	v = 99; line("Init intf99", call_w(0x00, &v, 4), "");
	get_param("GetPanelParam intf99", 99);
	get_param("GetPanelParam 0 while 99", 0);
	line("DeInit intf99", call_raw(_IO('i', 1), NULL, 0), "");

	close(fd);
	return 0;
}
