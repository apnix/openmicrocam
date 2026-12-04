/* /dev/mi_ai and /dev/mi_ao, one call a line, for audiocompare.py.
 * Every ioctl of both devices over its checks (device, channel, attribute, ranges, state) with the payload it gives
 * back; the attribute rules of every capture and playback device; each channel's data and reference split in every
 * sound mode; the procfs views right after Enable. Then real capture and playback through the vendor's libmi_ai and
 * libmi_ao on the module loaded: four capture set-ups (ADC mono and stereo, four ADCs with an external echo reference,
 * DMIC queue) read 12 frames each — lengths, reference, sequence and the frame time — and line-out playback of silence
 * with the ring's fill read back.
 * usage: audiocalls     (built and run by ctester.sh with LDLIBS="-lmi_ai -lmi_ao") */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

static int ai, ao;

static int call(int fd, unsigned dir, unsigned nr, void *p, unsigned len)
{
	struct { uint32_t len, pad; uint64_t ptr; } w = { len, 0, (uint64_t)(int64_t)(intptr_t)p };
	int r = ioctl(fd, _IOC(dir, 'i', nr, len), &w);

	return r == -1 ? -errno : r;
}

#define W _IOC_WRITE
#define WR (_IOC_READ | _IOC_WRITE)

static void line(const char *what, int rc, const char *more)
{
	printf("%s: rc=%08x%s%s\n", what, (uint32_t)rc, *more ? " " : "", more);
	fflush(stdout);
}

static void hexs(char *s, const void *p, unsigned n)
{
	const uint8_t *b = p;

	for (unsigned i = 0; i < n; i++)
		sprintf(s + 2 * i, "%02x", b[i]);
}

struct attr {
	uint32_t rate, width, mode, sound, frm_num, pt_num, codec_chn, chn_cnt;
	uint32_t i2s_fmt, mclk;
	uint8_t sync, rsv[3];
	uint32_t tdm_slots, i2s_width;
};

/* the vendor's libraries, for the data paths */
struct frame {
	uint32_t width, sound;
	void *va[16];
	uint64_t pts;
	uint32_t seq;
	uint32_t len[16];
	uint32_t pool[2];
	void *src_va[16];
	uint32_t src_len[16];
};
struct aec { struct frame ref; uint8_t valid, rsv[3]; } __attribute__((packed, aligned(4)));
int MI_AI_GetFrame(int, int, struct frame *, struct aec *, int);
int MI_AI_ReleaseFrame(int, int);
int MI_AI_SetPubAttr(int, struct attr *);
int MI_AI_Enable(int);
int MI_AI_EnableChn(int, int);
int MI_AI_DisableChn(int, int);
int MI_AI_Disable(int);
int MI_AI_SetMute(int, int, uint8_t);
int MI_AI_SetExtAecChn(int, int, int);
int MI_AO_SetPubAttr(int, struct attr *);
int MI_AO_Enable(int);
int MI_AO_EnableChn(int, int);
int MI_AO_DisableChn(int, int);
int MI_AO_Disable(int);
int MI_AO_SendFrame(int, int, struct frame *, int);
struct ao_state { uint32_t total, free, busy; };
int MI_AO_QueryChnStat(int, int, struct ao_state *);
int MI_SYS_Init(unsigned short);

/* ---- the procfs view of a device, as text with its line breaks shown ---- */
static void proc(const char *what, const char *path)
{
	char buf[8192], *s, *e;
	int fd = open(path, O_RDONLY), n = 0, k;

	if (fd < 0) {
		line(what, -errno, "");
		return;
	}
	while ((k = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0)
		n += k;
	close(fd);
	buf[n] = 0;
	for (s = buf, k = 0; *s; s = e, k++) {
		char name[200];

		e = strchr(s, '\n');
		if (!e)
			e = s + strlen(s);
		snprintf(name, sizeof(name), "%s line %d", what, k);
		printf("%s: rc=00000000 [%.*s]\n", name, (int)(e - s), s);
		if (*e)
			e++;
	}
	fflush(stdout);
}

static void command(const char *what, const char *path, const char *cmd)
{
	int fd = open(path, O_WRONLY), r;

	if (fd < 0) {
		line(what, -errno, "");
		return;
	}
	r = write(fd, cmd, strlen(cmd));
	close(fd);
	line(what, r < 0 ? -errno : 0, "");
}

/* ---- /dev/mi_ai ---- */

static int ai_attr(int dev, struct attr *a)
{
	struct { int32_t dev; struct attr a; } p = { dev, *a };

	return call(ai, W, 0x00, &p, sizeof(p));
}

static void ai_attr_case(const char *what, int dev, struct attr a)
{
	struct { int32_t dev; struct attr a; } g = { dev };
	char s[200], h[0x80];
	int rc = ai_attr(dev, &a);

	call(ai, WR, 0x01, &g, sizeof(g));
	hexs(h, &g.a, sizeof(g.a));
	snprintf(s, sizeof(s), "attr=%s", h);
	line(what, rc, s);
}

static void ai_info(const char *what, int dev, int chn)
{
	struct { int32_t dev, chn; uint32_t data, ref; } p = { dev, chn, 0x77, 0x77 };
	char s[64];
	int rc = call(ai, WR, 0x11, &p, sizeof(p));

	snprintf(s, sizeof(s), "data=%u ref=%u", p.data, p.ref);
	line(what, rc, s);
}

static void ai_rules(void)
{
	static const struct { uint32_t sound, cnt; } modes[] = {
		{ 0, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 }, { 0, 4 }, { 0, 8 }, { 1, 1 }, { 1, 2 }, { 1, 4 }, { 2, 1 }, { 2, 2 },
		{ 2, 4 }, { 2, 8 }, { 3, 1 },
	};
	char what[120];
	struct attr a;
	int dev, m, i;

	for (dev = 0; dev <= 9; dev++)
		for (m = 0; m < (int)(sizeof(modes) / sizeof(modes[0])); m++) {
			a = (struct attr){ 16000, 0, 0, modes[m].sound, 0, 160, 0, modes[m].cnt };
			snprintf(what, sizeof(what), "ai SetPubAttr dev %d sound %u chn %u", dev, modes[m].sound,
				 modes[m].cnt);
			ai_attr_case(what, dev, a);
			if (dev < 9)
				for (i = 0; i < (int)modes[m].cnt + 1 && i < 9; i++) {
					snprintf(what, sizeof(what), "ai GetChnDataInfo dev %d sound %u chn %u: %d", dev,
						 modes[m].sound, modes[m].cnt, i);
					ai_info(what, dev, i);
				}
		}
	/* TDM on the I2S devices: modes 2, 3 take 4 or 8 slots, and 2, 4, 8 channels */
	for (dev = 2; dev <= 7; dev += 5)
		for (m = 0; m < 4; m++)
			for (i = 0; i < 4; i++) {
				static const uint32_t cnt[] = { 2, 4, 8, 6 };
				a = (struct attr){ 48000, 0, m, 0, 0, 480, 0, cnt[i], 0, 0, 0, { 0 }, i & 1 ? 8 : 4, i & 2 ? 2 : 0 };
				snprintf(what, sizeof(what), "ai SetPubAttr i2s dev %d mode %d chn %u", dev, m, cnt[i]);
				ai_attr_case(what, dev, a);
				snprintf(what, sizeof(what), "ai GetChnDataInfo i2s dev %d mode %d chn %u", dev, m, cnt[i]);
				ai_info(what, dev, 0);
			}
	a = (struct attr){ 48000, 0, 0, 0, 0, 480, 0, 2, 0, 0, 0, { 0 }, 5, 0 };
	ai_attr_case("ai SetPubAttr i2s tdm slots 5", 2, (a.mode = 2, a));
	a.i2s_width = 1;
	ai_attr_case("ai SetPubAttr i2s width 24", 2, (a.mode = 0, a));
	a = (struct attr){ 44100, 0, 0, 0, 0, 160, 0, 1 };
	ai_attr_case("ai SetPubAttr 44.1 kHz", 0, a);
	a = (struct attr){ 16000, 1, 0, 0, 0, 160, 0, 1 };
	ai_attr_case("ai SetPubAttr 24-bit", 0, a);
	a = (struct attr){ 16000, 0, 0, 0, 0, 0, 0, 1 };
	ai_attr_case("ai SetPubAttr no points", 0, a);
	for (dev = 0; dev <= 9; dev++) {
		snprintf(what, sizeof(what), "ai ClrPubAttr dev %d", dev);
		line(what, call(ai, W, 0x08, &dev, 4), "");
	}
}

/* the calls of a device not enabled, and their checks */
static void ai_idle(void)
{
	struct { int32_t dev, chn; uint8_t p[12]; } prm = { 0, 0, { 1, 0, 5, 0, 0xfb, 0xff } };
	struct { int32_t dev, chn, v; } v3 = { 0, 0, 3 };
	struct { int32_t dev, chn; uint8_t m, r[3]; } mute = { 0, 0, 1 };
	struct attr a = { 16000, 0, 0, 0, 0, 160, 0, 2 };
	int32_t dev = 0, two[2] = { 0, 0 };
	uint8_t n = 0x77;
	char s[64];

	line("ai GetChipDevNum", call(ai, WR, 0x0e, &n, 1), (snprintf(s, sizeof(s), "n=%u", n), s));
	line("ai Init", call(ai, 0, 0x0b, NULL, 0), "");
	line("ai Enable without attr", call(ai, W, 0x02, &dev, 4), "");
	line("ai Disable not enabled", call(ai, W, 0x03, &dev, 4), "");
	dev = 9;
	line("ai Enable dev 9", call(ai, W, 0x02, &dev, 4), "");
	line("ai Disable dev 9", call(ai, W, 0x03, &dev, 4), "");
	line("ai EnableChn no attr", call(ai, W, 0x04, two, 8), "");
	ai_attr(0, &a);
	line("ai EnableChn not enabled", call(ai, W, 0x04, two, 8), "");
	line("ai DisableChn not enabled", call(ai, W, 0x05, two, 8), "");
	two[1] = 2;
	line("ai EnableChn chn 2 of 2", call(ai, W, 0x04, two, 8), "");
	line("ai SetChnParam not enabled", call(ai, W, 0x06, &prm, sizeof(prm)), "");
	line("ai GetChnParam not enabled", call(ai, WR, 0x07, &prm, sizeof(prm)), "");
	line("ai SetVqeVolume not enabled", call(ai, W, 0x09, &v3, sizeof(v3)), "");
	line("ai GetVqeVolume not enabled", call(ai, WR, 0x0a, &v3, sizeof(v3)), "");
	line("ai SetExtAecChn not enabled", call(ai, W, 0x0d, &v3, sizeof(v3)), "");
	v3.v = 5;
	line("ai SetExtAecChn ref 5 of 2", call(ai, W, 0x0d, &v3, sizeof(v3)), "");
	line("ai MuteChn not enabled", call(ai, W, 0x0f, &mute, sizeof(mute)), "");
	mute.m = 0x77;
	call(ai, WR, 0x10, &mute, sizeof(mute));
	line("ai GetChnMuteStatus not enabled", 0, (snprintf(s, sizeof(s), "mute=%u", mute.m), s));
	mute.chn = 3;
	line("ai MuteChn chn 3 of 2", call(ai, W, 0x0f, &mute, sizeof(mute)), "");
	a.sound = 1, a.chn_cnt = 1;
	ai_attr(0, &a);
	v3.chn = 0, v3.v = 0;
	line("ai SetExtAecChn stereo", call(ai, W, 0x0d, &v3, sizeof(v3)), "");
	dev = 0;
	line("ai ClrPubAttr", call(ai, W, 0x08, &dev, 4), "");
	line("ai SetPubAttr short payload", call(ai, W, 0x00, &a, 8), "");
}

static uint32_t frame_ms(const struct attr *a)
{
	return a->pt_num * 1000 / a->rate;
}

static void ai_stereo_gains(void)
{
	struct attr a = { 48000, 0, 0, 1, 0, 480, 0, 2 };
	struct { int32_t dev, chn; uint8_t p[12]; } prm = { 5, 1, { 1, 0, 3, 0, 0xf6, 0xff } };
	int32_t volume[3] = { 5, 1, 6 };
	char out[25];
	int rc;

	line("ai stereo gains SetPubAttr", MI_AI_SetPubAttr(5, &a), "");
	rc = MI_AI_Enable(5);
	line("ai stereo gains Enable", rc, "");
	if (rc)
		return;
	line("ai stereo gains SetChnParam", call(ai, W, 0x06, &prm, sizeof(prm)), "");
	rc = call(ai, WR, 0x0a, volume, sizeof(volume));
	snprintf(out, sizeof(out), "v=%d", volume[2]);
	line("ai stereo gains GetVqeVolume", rc, out);
	volume[2] = 6;
	line("ai stereo gains SetVqeVolume", call(ai, W, 0x09, volume, sizeof(volume)), "");
	memset(prm.p, 0, sizeof(prm.p));
	rc = call(ai, WR, 0x07, &prm, sizeof(prm));
	hexs(out, prm.p, sizeof(prm.p));
	line("ai stereo gains GetChnParam", rc, out);
	line("ai stereo gains Disable", MI_AI_Disable(5), "");
}

/* a capture set-up enabled, its ioctls on an enabled device, then 12 frames read through libmi_ai */
static void ai_capture(const char *tag, int dev, struct attr a, int chns, int ext_ref)
{
	struct { int32_t dev, chn; uint8_t p[12]; } prm = { dev, 0 };
	struct { int32_t dev, chn, v; } v3 = { dev, 0, 0 };
	char what[120], s[400], path[80];
	struct frame f;
	struct aec r;
	uint64_t last = 0;
	uint32_t seq0 = 0, gaps = 0, ms, zero;
	int i, rc, c;

	snprintf(what, sizeof(what), "%s SetPubAttr", tag);
	line(what, MI_AI_SetPubAttr(dev, &a), "");
	snprintf(what, sizeof(what), "%s Enable", tag);
	line(what, MI_AI_Enable(dev), "");
	snprintf(what, sizeof(what), "%s Enable again", tag);
	line(what, call(ai, W, 0x02, &dev, 4), "");
	snprintf(what, sizeof(what), "%s SetPubAttr enabled", tag);
	line(what, ai_attr(dev, &a), "");
	snprintf(what, sizeof(what), "%s ClrPubAttr enabled", tag);
	line(what, call(ai, W, 0x08, &dev, 4), "");
	snprintf(path, sizeof(path), "/proc/mi_modules/mi_ai/mi_ai%d", dev);
	snprintf(what, sizeof(what), "%s proc", tag);
	proc(what, path);
	/* gains: Amic 0–21 / rear −60…30, LineIn 0–7, DMIC 0–4, I2S none */
	{
		static const int16_t tries[][2] = { { 22, 0 }, { 8, 0 }, { 5, 0 }, { 4, -61 }, { 4, 31 }, { 3, -10 }, { -1, 0 } };
		for (i = 0; i < 7; i++) {
			prm.p[0] = 1;
			memcpy(prm.p + 2, &tries[i][0], 2);
			memcpy(prm.p + 4, &tries[i][1], 2);
			snprintf(what, sizeof(what), "%s SetChnParam front %d rear %d", tag, tries[i][0], tries[i][1]);
			line(what, call(ai, W, 0x06, &prm, sizeof(prm)), "");
		}
		prm.p[0] = 0;
		snprintf(what, sizeof(what), "%s SetChnParam not enabled gain", tag);
		line(what, call(ai, W, 0x06, &prm, sizeof(prm)), "");
		memset(prm.p, 0x77, sizeof(prm.p));
		rc = call(ai, WR, 0x07, &prm, sizeof(prm));
		hexs(s, prm.p, 12);
		snprintf(what, sizeof(what), "%s GetChnParam", tag);
		line(what, rc, s);
		for (i = 0; i < 4; i++) {
			static const int vols[] = { 22, 7, 4, 2 };
			v3.v = vols[i];
			snprintf(what, sizeof(what), "%s SetVqeVolume %d", tag, vols[i]);
			line(what, call(ai, W, 0x09, &v3, sizeof(v3)), "");
		}
		v3.v = 0x77;
		rc = call(ai, WR, 0x0a, &v3, sizeof(v3));
		snprintf(what, sizeof(what), "%s GetVqeVolume", tag);
		line(what, rc, (snprintf(s, sizeof(s), "v=%d", v3.v), s));
		memset(prm.p, 0x77, sizeof(prm.p));
		rc = call(ai, WR, 0x07, &prm, sizeof(prm));
		hexs(s, prm.p, 12);
		snprintf(what, sizeof(what), "%s GetChnParam after volume", tag);
		line(what, rc, s);
	}
	if (ext_ref) {
		snprintf(what, sizeof(what), "%s SetExtAecChn 0 <- 1", tag);
		line(what, MI_AI_SetExtAecChn(dev, 0, 1), "");
	}
	for (c = 0; c < chns; c++) {
		snprintf(what, sizeof(what), "%s EnableChn %d", tag, c);
		line(what, MI_AI_EnableChn(dev, c), "");
		snprintf(what, sizeof(what), "%s GetChnDataInfo %d", tag, c);
		ai_info(what, dev, c);
	}
	snprintf(what, sizeof(what), "%s Disable with channels", tag);
	line(what, call(ai, W, 0x03, &dev, 4), "");
	for (c = 0; c < chns; c++) {
		if (c == 1 && ext_ref)
			continue;		/* the reference channel gets no buffers of its own */
		MI_AI_SetMute(dev, c, 0);
		ms = frame_ms(&a);
		for (i = 0, gaps = 0, zero = 0; i < 12; i++) {
			memset(&r, 0x5a, sizeof(r));
			rc = MI_AI_GetFrame(dev, c, &f, &r, 1000 > 4 * ms ? 4 * ms + 20 : 500);
			if (rc) {
				snprintf(what, sizeof(what), "%s GetFrame chn %d #%d", tag, c, i);
				line(what, rc, "");
				break;
			}
			if (i == 0) {
				seq0 = f.seq;
				snprintf(what, sizeof(what), "%s GetFrame chn %d", tag, c);
				snprintf(s, sizeof(s), "w%u s%u len=%x/%x/%x/%x src=%x valid=%u ref=%x/%x/%x", f.width, f.sound,
					 f.len[0], f.len[1], f.len[2], f.len[3], f.src_len[0], r.valid, r.ref.len[0],
					 r.ref.len[1], r.ref.len[2]);
				line(what, 0, s);
			} else if (f.pts - last > (uint64_t)ms * 1000 * 3) {
				gaps++;
			}
			for (uint32_t k = 0; k < f.len[0] / 2; k++)
				zero |= ((int16_t *)f.va[0])[k] != 0;
			last = f.pts;
			MI_AI_ReleaseFrame(dev, c);
			if (i == 11) {
				snprintf(what, sizeof(what), "%s 12 frames chn %d", tag, c);
				snprintf(s, sizeof(s), "seq+%u gaps=%u", f.seq - seq0, gaps);
				line(what, 0, s);
			}
		}
		MI_AI_SetMute(dev, c, 1);
		rc = MI_AI_GetFrame(dev, c, &f, NULL, 4 * ms + 20);
		for (i = 0, zero = 0; !rc && i < (int)f.len[0] / 2; i++)
			zero |= ((int16_t *)f.va[0])[i] != 0;
		if (!rc)
			MI_AI_ReleaseFrame(dev, c);
		snprintf(what, sizeof(what), "%s GetFrame muted chn %d", tag, c);
		line(what, rc, zero ? "data" : "zeros");
		MI_AI_SetMute(dev, c, 0);
	}
	snprintf(path, sizeof(path), "/proc/mi_modules/mi_ai/mi_ai%d", dev);
	snprintf(what, sizeof(what), "%s set_ai_volume", tag);
	command(what, path, "set_ai_volume 0 4 2");
	for (c = 0; c < chns; c++) {
		snprintf(what, sizeof(what), "%s DisableChn %d", tag, c);
		line(what, MI_AI_DisableChn(dev, c), "");
	}
	snprintf(what, sizeof(what), "%s Disable", tag);
	line(what, MI_AI_Disable(dev), "");
	snprintf(what, sizeof(what), "%s Disable again", tag);
	line(what, call(ai, W, 0x03, &dev, 4), "");
	line("ai ClrPubAttr after", call(ai, W, 0x08, &dev, 4), "");
}

/* ---- /dev/mi_ao ---- */

static void ao_attr_case(const char *what, int dev, struct attr a)
{
	struct { int32_t dev; struct attr a; } p = { dev, a }, g = { dev };
	char s[200], h[0x80];
	int rc = call(ao, W, 0x00, &p, sizeof(p));

	call(ao, WR, 0x01, &g, sizeof(g));
	hexs(h, &g.a, sizeof(g.a));
	snprintf(s, sizeof(s), "attr=%s", h);
	line(what, rc, s);
}

static void ao_rules(void)
{
	static const uint32_t rates[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 96000 };
	static const struct { uint32_t sound, cnt; } modes[] = { { 0, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 }, { 1, 1 },
								 { 1, 2 }, { 2, 1 } };
	char what[120];
	struct attr a;
	int dev, m, i;

	for (dev = 0; dev <= 6; dev++) {
		for (m = 0; m < (int)(sizeof(modes) / sizeof(modes[0])); m++) {
			a = (struct attr){ 48000, 0, 0, modes[m].sound, 0, 480, 0, modes[m].cnt };
			snprintf(what, sizeof(what), "ao SetPubAttr dev %d sound %u chn %u", dev, modes[m].sound,
				 modes[m].cnt);
			ao_attr_case(what, dev, a);
		}
		for (i = 0; i < (int)(sizeof(rates) / sizeof(rates[0])); i++) {
			a = (struct attr){ rates[i], 0, 0, 0, 0, 80, 0, 1 };
			snprintf(what, sizeof(what), "ao SetPubAttr dev %d rate %u", dev, rates[i]);
			ao_attr_case(what, dev, a);
		}
	}
	a = (struct attr){ 8000, 0, 0, 0, 0, 8001, 0, 1 };
	ao_attr_case("ao SetPubAttr points above rate", 0, a);
	a = (struct attr){ 8000, 0, 0, 0, 0, 0, 0, 1 };
	ao_attr_case("ao SetPubAttr no points", 0, a);
	a = (struct attr){ 8000, 2, 0, 0, 0, 80, 0, 1 };
	ao_attr_case("ao SetPubAttr 32-bit", 0, a);
	for (m = 0; m < 5; m++)
		for (i = 0; i < 3; i++) {
			a = (struct attr){ 48000, 0, m, 0, 0, 480, 0, 2, 0, 0, 0, { 0 }, i == 1 ? 8 : 4, i == 2 ? 1 : 0 };
			snprintf(what, sizeof(what), "ao SetPubAttr i2s mode %d case %d", m, i);
			ao_attr_case(what, 1, a);
		}
	for (dev = 0; dev <= 6; dev++) {
		snprintf(what, sizeof(what), "ao ClrPubAttr dev %d", dev);
		line(what, call(ao, W, 0x11, &dev, 4), "");
	}
}

static void ao_idle(void)
{
	struct { int32_t dev, chn, db; uint32_t fade; } vol = { 0, 0, -10, 2 };
	struct { int32_t dev, chn, l, r; uint32_t fade; } lr = { 0, 0, -10, 5, 1 };
	struct { int32_t dev, chn; uint8_t p[12]; } prm = { 0, 0, { 1, 0, 0xf6, 0xff, 2 } };
	struct { int32_t dev, chn; uint8_t m, r[3]; } mute = { 0, 0, 1 };
	struct { int32_t dev, chn; uint32_t s[3]; } st = { 0, 0 };
	struct { int32_t dev, chn; uint32_t s[6]; } q = { 0, 1, { 0xc800, 0x100, 0x1000, 0, 5, 0 } };
	struct { int32_t dev, db; } src = { 0, -3 };
	struct { int32_t dev; uint32_t flag; uint64_t addr; } mma = { 0, 0, 0x12345000 };
	int32_t dev = 0, two[2] = { 0, 0 };
	uint8_t n = 0x77;
	char s[64];

	line("ao GetChipDevNum", call(ao, WR, 0x1b, &n, 1), (snprintf(s, sizeof(s), "n=%u", n), s));
	line("ao Init", call(ao, 0, 0x16, NULL, 0), "");
	line("ao Enable without attr", call(ao, W, 0x02, &dev, 4), "");
	line("ao Disable not enabled", call(ao, W, 0x03, &dev, 4), "");
	line("ao EnableChn not enabled", call(ao, W, 0x04, two, 8), "");
	line("ao DisableChn not enabled", call(ao, W, 0x05, two, 8), "");
	two[1] = 2;
	line("ao EnableChn chn 2", call(ao, W, 0x04, two, 8), "");
	line("ao PauseDev not enabled", call(ao, W, 0x07, &dev, 4), "");
	line("ao ResumeDev not enabled", call(ao, W, 0x08, &dev, 4), "");
	line("ao ClearChnBuf not enabled", call(ao, W, 0x09, two, 8), "");
	line("ao QueryChnStat not enabled", call(ao, WR, 0x0a, &st, sizeof(st)), "");
	line("ao SetVolume not enabled", call(ao, W, 0x0b, &vol, sizeof(vol)), "");
	vol.db = 31;
	line("ao SetVolume 31 dB", call(ao, W, 0x0b, &vol, sizeof(vol)), "");
	vol.db = 0, vol.fade = 8;
	line("ao SetVolume fading 8", call(ao, W, 0x0b, &vol, sizeof(vol)), "");
	vol.chn = 2;
	line("ao SetVolume chn 2", call(ao, W, 0x0b, &vol, sizeof(vol)), "");
	line("ao GetVolume not enabled", call(ao, WR, 0x0c, &vol, 12), "");
	line("ao SetLRVolume not enabled", call(ao, W, 0x0d, &lr, sizeof(lr)), "");
	lr.r = -61;
	line("ao SetLRVolume -61 dB", call(ao, W, 0x0d, &lr, sizeof(lr)), "");
	line("ao GetLRVolume not enabled", call(ao, WR, 0x0e, &lr, 16), "");
	line("ao SetMute not enabled", call(ao, W, 0x0f, &mute, sizeof(mute)), "");
	line("ao GetMute not enabled", call(ao, WR, 0x10, &mute, sizeof(mute)), "");
	line("ao SetChnParam not enabled", call(ao, W, 0x18, &prm, sizeof(prm)), "");
	line("ao GetChnParam not enabled", call(ao, WR, 0x19, &prm, sizeof(prm)), "");
	line("ao SetSrcGain not enabled", call(ao, W, 0x1a, &src, sizeof(src)), "");
	src.db = 40;
	line("ao SetSrcGain 40 dB", call(ao, W, 0x1a, &src, sizeof(src)), "");
	line("ao UpdateQueueStatus", call(ao, W, 0x12, &q, sizeof(q)), "");
	q.chn = 2;
	line("ao UpdateQueueStatus chn 2", call(ao, W, 0x12, &q, sizeof(q)), "");
	line("ao GetAoStartPts", call(ao, WR, 0x13, two, 8), "");
	line("ao ReadAoData", call(ao, W, 0x14, two, 8), "");
	line("ao LseekAoData", call(ao, W, 0x15, &mma, sizeof(mma)), "");
	mma.dev = 6;
	line("ao LseekAoData dev 6", call(ao, W, 0x15, &mma, sizeof(mma)), "");
	line("ao SetDevMmaBufAddr dev 6", call(ao, W, 0x1c, &mma, sizeof(mma)), "");
	mma.dev = 0;
	line("ao SetDevMmaBufAddr no flag", call(ao, W, 0x1c, &mma, sizeof(mma)), "");
}

static void ao_play(void)
{
	static int16_t silence[0x4000];
	struct attr a = { 48000, 0, 0, 0, 0, 480, 0, 1 };
	struct { int32_t dev, chn, db; uint32_t fade; } vol = { 0, 0, -10, 2 };
	struct { int32_t dev, chn, l, r; uint32_t fade; } lr = { 0, 0, -12, -6, 1 };
	struct { int32_t dev, chn; uint8_t p[12]; } prm = { 0, 0, { 0 } };
	struct { int32_t dev, chn; uint8_t m, r[3]; } mute = { 0, 0, 1 };
	struct { int32_t dev, chn; uint32_t s[3]; } st = { 0, 0 };
	struct { int32_t dev, db; } src = { 0, -3 };
	struct { int32_t dev, chn; struct frame f; int32_t ms; } send = { 0, 0 };
	struct { int32_t dev, chn; uint32_t size, used; uint64_t run, sent; } queue = {
		0, 0, 51200, 128, 0x100000001ull, 0x200000002ull,
	};
	struct ao_state as;
	struct frame f;
	int32_t dev = 0, two[2] = { 0, 1 };
	char s[200];
	int rc, i, sent = 0;

	line("ao SetPubAttr play", MI_AO_SetPubAttr(0, &a), "");
	line("ao Enable", MI_AO_Enable(0), "");
	line("ao Enable again", call(ao, W, 0x02, &dev, 4), "");
	line("ao queue status for proc", call(ao, W, 0x12, &queue, sizeof(queue)), "");
	proc("ao proc", "/proc/mi_modules/mi_ao/mi_ao0");
	line("ao EnableChn 1", call(ao, W, 0x04, two, 8), "");
	line("ao EnableChn 0", MI_AO_EnableChn(0, 0), "");
	line("ao Disable with channels", call(ao, W, 0x03, &dev, 4), "");
	line("ao ClrPubAttr enabled", call(ao, W, 0x11, &dev, 4), "");
	rc = call(ao, WR, 0x0a, &st, sizeof(st));
	snprintf(s, sizeof(s), "total=%x free+busy=%x", st.s[0], st.s[1] + st.s[2]);
	line("ao QueryChnStat", rc, s);
	/* the raw send: a frame of silence (a frame larger than the staging buffer overruns it in the vendor's module) */
	send.f.va[0] = silence;
	send.f.len[0] = 960;
	line("ao SendFrame raw", call(ao, W, 0x06, &send, sizeof(send)), "");
	send.chn = 1;
	send.f.len[0] = 960;
	line("ao SendFrame chn 1", call(ao, W, 0x06, &send, sizeof(send)), "");
	memset(&f, 0, sizeof(f));
	f.va[0] = silence;
	f.len[0] = 1920;
	for (i = 0; i < 25; i++)
		sent += MI_AO_SendFrame(0, 0, &f, -1) == 0;
	rc = MI_AO_QueryChnStat(0, 0, &as);
	snprintf(s, sizeof(s), "sent=%d total=%x filled=%d", sent, as.total, as.busy > 0);
	line("ao 25 frames", rc, s);
	for (i = 0; i < 4; i++) {
		static const int dbs[] = { -61, 31, -60, 30 };
		vol.db = dbs[i];
		snprintf(s, sizeof(s), "ao SetVolume %d", dbs[i]);
		line(s, call(ao, W, 0x0b, &vol, sizeof(vol)), "");
	}
	vol.db = 0x77;
	rc = call(ao, WR, 0x0c, &vol, 12);
	line("ao GetVolume", rc, (snprintf(s, sizeof(s), "db=%d", vol.db), s));
	line("ao SetLRVolume", call(ao, W, 0x0d, &lr, sizeof(lr)), "");
	lr.l = lr.r = 0x77;
	rc = call(ao, WR, 0x0e, &lr, 16);
	line("ao GetLRVolume", rc, (snprintf(s, sizeof(s), "l=%d r=%d", lr.l, lr.r), s));
	vol.chn = 1, vol.db = 0x77;
	rc = call(ao, WR, 0x0c, &vol, 12);
	line("ao GetVolume chn 1", rc, (snprintf(s, sizeof(s), "db=%d", vol.db), s));
	line("ao SetChnParam gain off", call(ao, W, 0x18, &prm, sizeof(prm)), "");
	prm.p[0] = 1, prm.p[2] = 0xc3, prm.p[3] = 0xff;
	line("ao SetChnParam -61 dB", call(ao, W, 0x18, &prm, sizeof(prm)), "");
	prm.p[2] = 0xf0, prm.p[4] = 9;
	line("ao SetChnParam fading 9", call(ao, W, 0x18, &prm, sizeof(prm)), "");
	prm.p[4] = 3;
	line("ao SetChnParam", call(ao, W, 0x18, &prm, sizeof(prm)), "");
	memset(prm.p, 0x77, 12);
	rc = call(ao, WR, 0x19, &prm, sizeof(prm));
	hexs(s, prm.p, 12);
	line("ao GetChnParam", rc, s);
	line("ao SetSrcGain", call(ao, W, 0x1a, &src, sizeof(src)), "");
	line("ao SetMute", call(ao, W, 0x0f, &mute, sizeof(mute)), "");
	mute.m = 0x77;
	rc = call(ao, WR, 0x10, &mute, sizeof(mute));
	line("ao GetMute", rc, (snprintf(s, sizeof(s), "m=%u", mute.m), s));
	send.chn = 0;
	send.f.len[0] = 960;
	line("ao SendFrame muted", call(ao, W, 0x06, &send, sizeof(send)), "");
	mute.m = 0;
	line("ao SetMute off", call(ao, W, 0x0f, &mute, sizeof(mute)), "");
	line("ao PauseDev", call(ao, W, 0x07, &dev, 4), "");
	line("ao PauseDev again", call(ao, W, 0x07, &dev, 4), "");
	line("ao ResumeDev", call(ao, W, 0x08, &dev, 4), "");
	line("ao ResumeDev again", call(ao, W, 0x08, &dev, 4), "");
	two[1] = 0;
	line("ao ClearChnBuf", call(ao, W, 0x09, two, 8), "");
	rc = call(ao, WR, 0x0a, &st, sizeof(st));
	snprintf(s, sizeof(s), "total=%x free+busy=%x", st.s[0], st.s[1] + st.s[2]);
	line("ao QueryChnStat after clear", rc, s);
	command("ao set_ao_volume", "/proc/mi_modules/mi_ao/mi_ao0", "set_ao_volume 0 -5");
	command("ao set_ao_mute", "/proc/mi_modules/mi_ao/mi_ao0", "set_ao_mute 0 off");
	two[1] = 1;
	line("ao DisableChn 1", call(ao, W, 0x05, two, 8), "");
	line("ao DisableChn 0", MI_AO_DisableChn(0, 0), "");
	line("ao DisableChn 0 again", call(ao, W, 0x05, two, 8), "");
	line("ao Disable", MI_AO_Disable(0), "");
	line("ao Disable again", call(ao, W, 0x03, &dev, 4), "");
	line("ao ClrPubAttr", call(ao, W, 0x11, &dev, 4), "");
}

int main(void)
{
	struct attr a;

	ai = open("/dev/mi_ai", O_RDWR);
	ao = open("/dev/mi_ao", O_RDWR);
	if (ai < 0 || ao < 0) {
		printf("audiocalls: cannot open the devices\n");
		return 1;
	}
	MI_SYS_Init(0);
	ai_idle();
	ai_rules();
	a = (struct attr){ 16000, 0, 0, 0, 0, 160, 0, 1 };
	ai_capture("ai adc mono", 0, a, 1, 0);
	a = (struct attr){ 48000, 0, 0, 1, 0, 480, 0, 1 };
	ai_capture("ai adc stereo", 0, a, 1, 0);
	ai_stereo_gains();
	a = (struct attr){ 16000, 0, 0, 0, 0, 256, 0, 4 };
	ai_capture("ai adc4 mono ext ref", 5, a, 2, 1);
	a = (struct attr){ 32000, 0, 0, 2, 0, 320, 0, 4 };
	ai_capture("ai dmic queue", 1, a, 1, 0);
	line("ai DeInit", call(ai, 0, 0x0c, NULL, 0), "");
	line("ai DeInit again", call(ai, 0, 0x0c, NULL, 0), "");
	ao_idle();
	ao_rules();
	ao_play();
	line("ao DeInit", call(ao, 0, 0x17, NULL, 0), "");
	line("ao DeInit again", call(ao, 0, 0x17, NULL, 0), "");
	return 0;
}
