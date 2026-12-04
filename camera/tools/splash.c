/* splash: the boot's picture on HDMI from rcS to microcamd's first picture. rcS starts it in the background once
 * /config is mounted. It takes the layer U-Boot shows its logo in (GOP 7 = DISP0_UI, GWIN 0) as it finds it,
 * draws a progress bar with a running pulse into the logo's own buffer, and when microcamd shows its picture on
 * HDMI, fades the layer out over it, switches it off and gives the logo's reserve back to Linux.
 * The progress is what the boot has done: our modules loaded, microcamd answering, its HDMI picture set up.
 * Built by tools/install/release.py for the release root, on glibc only.
 * Registers: docs/firmware/components/rgn-gop.md §4.3–4.4; the reserve: kernel/camera.dts `fb`. */
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <glob.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define DRAM 0x20000000u		/* the CPU's address of DRAM's first byte; the GOP counts from 0 */
#define RIU_PAGE 0x1F234000u		/* the page holding GOP 7's banks 0x11A4 (the GOP) and 0x11A5 (GWIN 0–3) */
#define GOP_BANK 0x11A4u
#define GWIN_BANK 0x11A5u
#define SOCK "/tmp/microcam.sock"
#define FRAME_NS 33000000L
#define FADE_STEPS 30

static volatile uint16_t *riu;

static volatile uint16_t *reg(unsigned bank, unsigned byte)
{
	/* bank B's 16-bit register at byte offset R is at 0x1F000000 + B·0x200 + R·2 */
	return riu + ((0x1F000000u + bank * 0x200u + byte * 2u - RIU_PAGE) >> 1);
}

static void say(const char *fmt, ...)
{
	char line[256];
	int n = snprintf(line, sizeof line, "splash: ");
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line + n, sizeof line - n, fmt, ap);
	va_end(ap);
	int fd = open("/dev/kmsg", O_WRONLY);
	if (fd >= 0) { write(fd, line, strlen(line)); close(fd); }
}

/* a bank's writes take effect at the next frame after this sequence */
static void latch(unsigned bank)
{
	volatile uint16_t *l = reg(bank, 0xFE);
	*l = *l & ~0x0F00;
	*l = (*l & ~0x0F0F) | 0x0100;
	*l = *l & ~0x0F00;
}

static void sleep_ns(long ns)
{
	struct timespec t = { 0, ns };
	nanosleep(&t, NULL);
}

/* the logo's reserve back to Linux */
static void give_back(void)
{
	int fd = open("/proc/mi_modules/mi_sys/reserve_2_free", O_WRONLY);
	if (fd < 0 || write(fd, "logo2free fb", 12) != 12)
		say("the logo's reserve not given back: %s", strerror(errno));
	if (fd >= 0)
		close(fd);
}

/* ---- what the boot has done ---- */

static int ko_files;
static int count_ko(const char *path, const struct stat *st, int type)
{
	(void)st;
	size_t n = strlen(path);
	if (type == FTW_F && n > 3 && !strcmp(path + n - 3, ".ko"))
		ko_files++;
	return 0;
}

static int modules_loaded(void)
{
	FILE *f = fopen("/proc/modules", "r");
	int n = 0, c;
	if (!f)
		return 0;
	while ((c = getc(f)) != EOF)
		n += c == '\n';
	fclose(f);
	return n;
}

/* the height of microcamd's HDMI mode, from its timing's name («2160p30») */
static unsigned out_h;

/* microcamd's status: -1 no answer, 0 answering, 1 running, 2 running with its HDMI picture set up,
 * 3 running with no monitor */
static int microcamd(void)
{
	static char buf[65536];
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = SOCK };
	struct timeval tv = { 1, 0 };
	int fd = socket(AF_UNIX, SOCK_STREAM, 0), n = 0, r;
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	if (connect(fd, (struct sockaddr *)&a, sizeof a) || write(fd, "{\"cmd\":\"status\"}\n", 17) != 17) {
		close(fd);
		return -1;
	}
	while (n < (int)sizeof buf - 1 && (r = read(fd, buf + n, sizeof buf - 1 - n)) > 0) {
		n += r;
		if (memchr(buf + n - r, '\n', r))
			break;
	}
	close(fd);
	buf[n] = 0;
	if (!strstr(buf, "\"ok\":true"))
		return -1;
	if (!strstr(buf, "\"state\":\"running\""))
		return 0;
	if (strstr(buf, "\"monitor\":\"absent\""))
		return 3;
	/* `desired` names an HDMI timing too; the set-up one is `current`'s */
	char *cur = strstr(buf, "\"current\":");
	char *h = cur ? strstr(cur, "\"hdmi\":{\"timing\":\"") : NULL;
	if (!h)
		return 1;
	out_h = (unsigned)atoi(h + 18);
	return 2;
}

/* ---- drawing ---- */

static uint32_t mix(uint32_t a, uint32_t b, unsigned k)	/* k of 256 parts b */
{
	uint32_t r = 0xFF000000u;
	for (int s = 0; s < 24; s += 8) {
		unsigned x = (a >> s) & 0xFF, y = (b >> s) & 0xFF;
		r |= ((x * (256 - k) + y * k) >> 8) << s;
	}
	return r;
}

int main(void)
{
	int mem = open("/dev/mem", O_RDWR | O_SYNC);
	if (mem < 0) { say("/dev/mem: %s", strerror(errno)); return 1; }
	riu = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, mem, RIU_PAGE);
	if (riu == MAP_FAILED) { say("the GOP registers: %s", strerror(errno)); return 1; }

	/* the layer as U-Boot left it */
	uint16_t ctrl = *reg(GWIN_BANK, 0x00);
	uint32_t addr = ((uint32_t)(*reg(GWIN_BANK, 0x04) & 0x0FFF) << 20) | ((uint32_t)*reg(GWIN_BANK, 0x02) << 4);
	unsigned pitch = (*reg(GWIN_BANK, 0x12) & 0x7FF) * 16;
	unsigned w = (unsigned)(*reg(GWIN_BANK, 0x0A) - *reg(GWIN_BANK, 0x08)) * 16 / 4;
	unsigned h = (unsigned)(*reg(GWIN_BANK, 0x10) - *reg(GWIN_BANK, 0x0C));
	uint32_t at = addr < DRAM ? addr + DRAM : addr;
	say("GOP 7 GWIN 0: control %04x, buffer %08x, pitch %u, %ux%u", ctrl, addr, pitch, w, h);

	/* the reserve the logo lies in, from the device tree */
	uint32_t rs = 0, rl = 0;
	glob_t g;
	if (!glob("/proc/device-tree/reserved-memory/fb@*/reg", 0, NULL, &g)) {
		uint8_t b[8];
		int fd = open(g.gl_pathv[0], O_RDONLY);
		if (fd >= 0 && read(fd, b, 8) == 8) {
			rs = (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
			rl = (uint32_t)b[4] << 24 | b[5] << 16 | b[6] << 8 | b[7];
		}
		if (fd >= 0)
			close(fd);
		globfree(&g);
	}
	/* drawn only into a shown ARGB8888 window that lies inside the reserve: this program alone gives the reserve
	 * back, and it switches the window off first */
	if (!(ctrl & 1)) {
		say("the layer is off: no logo to take");
		give_back();
		return 1;
	}
	uint8_t *fb = NULL;
	if (((ctrl >> 4) & 0xF) != 5 || !w || !h || pitch < w * 4 || at < rs ||
	    (uint64_t)at + (uint64_t)pitch * h > (uint64_t)rs + rl)
		say("the logo is not ARGB8888 inside the reserve %08x + %x: nothing drawn", rs, rl);
	else if ((fb = mmap(NULL, pitch * h, PROT_READ | PROT_WRITE, MAP_SHARED, mem, at)) == MAP_FAILED) {
		say("the logo's buffer: %s", strerror(errno));
		fb = NULL;
	}

	struct utsname u;
	char dir[128];
	uname(&u);
	snprintf(dir, sizeof dir, "/config/modules/%s", u.release);
	ftw(dir, count_ko, 8);

	/* the bar: across the middle three quarters of the picture, below its text */
	unsigned x0 = w / 8, bw = w - 2 * x0, y0 = h * 7 / 8, bh = h / 75 ? h / 75 : 1;
	uint32_t *row = malloc(bw * 4);
	const uint32_t track = 0xFF4A5262u, fill = 0xFFF8B711u, pulse = 0xFFFFFFFFu;
	double shown = 0;
	int stage = -1, frame = 0, stretched = 0;
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);

	for (;; frame++) {
		double target;
		if (frame % 10 == 0) {
			int s = microcamd();
			if (s != stage) {
				struct timespec t;
				clock_gettime(CLOCK_MONOTONIC, &t);
				say("stage %d at %.1f s", s, (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9);
				stage = s;
			}
		}
		if (stage >= 2)
			break;
		if (stage < 0) {
			int n = modules_loaded();
			target = 0.05 + 0.65 * (ko_files ? (double)(n < ko_files ? n : ko_files) / ko_files : 0);
		} else
			target = stage == 0 ? 0.8 : 0.9;
		shown += (target - shown) * 0.12;
		/* the logo over the whole picture in microcamd's mode, as U-Boot's ZOOM had it over 1080p: the ratio is the
		 * source's size in 1/4096 of the output's; 480p and 576p are 720 wide, the others 16:9 */
		if (stage == 2 && !stretched && out_h) {
			unsigned ow = out_h == 480 || out_h == 576 ? 720 : out_h * 16 / 9;
			*reg(GOP_BANK, 0x6A) = (uint16_t)(w * 4096 / ow);
			*reg(GOP_BANK, 0x6C) = (uint16_t)(h * 4096 / out_h);
			latch(GOP_BANK);
			say("the logo stretched to %ux%u", ow, out_h);
			stretched = 1;
		}

		unsigned fx = (unsigned)(shown * bw);
		int p = (int)((frame * 12) % (bw + 160)) - 80;	/* the pulse's centre, 80 px past each end */
		for (unsigned x = 0; x < bw; x++) {
			uint32_t c = x < fx ? fill : track;
			int d = abs((int)x - p);
			row[x] = d < 80 ? mix(c, pulse, (unsigned)(80 - d) * 180 / 80) : c;
		}
		/* word by word: the uncached map takes no wider or unaligned stores */
		for (unsigned y = 0; fb && y < bh; y++) {
			volatile uint32_t *o = (volatile uint32_t *)(fb + (size_t)(y0 + y) * pitch + x0 * 4);
			for (unsigned x = 0; x < bw; x++)
				o[x] = row[x];
		}
		sleep_ns(FRAME_NS);
	}

	/* the picture is up: the layer fades out over it (constant alpha in place of the pixels'), then goes */
	volatile uint16_t *c = reg(GWIN_BANK, 0x00), *alpha = reg(GWIN_BANK, 0x14);
	if (stage == 2) {
		*alpha = (*alpha & ~0xFF) | 0xFF;
		*c = *c & ~0x4000;
		latch(GWIN_BANK);
		for (int i = FADE_STEPS - 1; i >= 0; i--) {
			sleep_ns(FRAME_NS);
			*alpha = (*alpha & ~0xFF) | (uint16_t)(0xFF * i / FADE_STEPS);
			latch(GWIN_BANK);
		}
		sleep_ns(FRAME_NS);
	}
	*c = *c & ~1;
	latch(GWIN_BANK);
	sleep_ns(3 * FRAME_NS);	/* the GOP stops reading the buffer at the next frame */
	if (fb)
		munmap(fb, pitch * h);
	give_back();
	say("done, the layer off");
	return 0;
}
