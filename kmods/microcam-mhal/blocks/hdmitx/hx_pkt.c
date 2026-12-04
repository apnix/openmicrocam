// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * HDMI transmitter infoframes: AVI, audio, source product (SPD) and the
 * HDMI 1.4 VS frame, built from the transmitter state and placed into the
 * DTOP packet registers.
 * Specification: docs/firmware/components/mhal-hdmitx.md §8.
 */
#include <linux/kernel.h>
#include <linux/string.h>

#include "hdmitx.h"

/*
 * Each infoframe: where its payload bytes sit, where its checksum goes, the
 * sum of its fixed header, its enable bit, and whether it also has a ready
 * bit. The checksum is taken over the payload as the registers hold it, so
 * it covers what a caller placed there too.
 */
struct pkt_desc {
	u8 id;
	const u8 *map;
	u8 len;
	u8 sum_at;
	u8 hdr_sum;
	u8 en;
	bool ready;
};

static const struct pkt_desc pkts[] = {
	{ HX_PKT_AVI, hx_avi_bytes, HX_AVI_LEN, 0x68, 0x82 + 0x02 + 0x0D, HX_PK_AVI, false },
	{ HX_PKT_AUD, hx_aud_bytes, HX_AUD_LEN, 0x78, 0x84 + 0x01 + 0x0A, HX_PK_ASAMPLE | HX_PK_AUDIF, false },
	{ HX_PKT_SPD, hx_spd_bytes, HX_SPD_LEN, 0x84, 0x83 + 0x01 + 0x19, HX_PK_SPD, true },
	/* VS: the checksum lands on the sixth payload byte, the one the hardware sends as PB6 */
	{ HX_PKT_VS, hx_vs_bytes, HX_VS_LEN, (0x57 << 1), 0x81 + 0x01 + 0x1B, HX_PK_VS, true },
};

#define SPD_SOURCE_DIGITAL_STB	0x01

static const struct pkt_desc *desc_of(u8 id)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pkts); i++)
		if (pkts[i].id == id)
			return &pkts[i];
	return NULL;
}

static bool user_owned(u8 id)
{
	return hx.user_pkt[id >> 3] & BIT(id & 7);
}

static void place(const u8 *map, const u8 *p, int n)
{
	int i;

	for (i = 0; i < n; i++)
		hx_wr8(HX_DTOP, map[i], p[i]);
}

static u8 rd8(u8 idx)
{
	return (hx_rd(HX_DTOP, idx >> 1) >> ((idx & 1) * 8)) & 0xFF;
}

/* The checksum over the header and the payload as the registers hold it, plus a value not yet placed. */
static void checksum_with(const struct pkt_desc *d, u8 extra)
{
	u8 s = d->hdr_sum + extra;
	int i;

	for (i = 0; i < d->len; i++)
		s += rd8(d->map[i]);
	hx_wr8(HX_DTOP, d->sum_at, (u8)-s);
}

static void checksum(const struct pkt_desc *d)
{
	checksum_with(d, 0);
}

/* CEA-861 VIC of the 64:27 picture with the timing of a 16:9 VIC. */
static const u8 wide_vic[][2] = {
	{ 4, 69 }, { 16, 76 }, { 19, 68 }, { 31, 75 }, { 32, 72 }, { 33, 73 }, { 34, 74 },
	{ 60, 65 }, { 61, 66 }, { 62, 67 }, { 93, 103 }, { 94, 104 }, { 95, 105 }, { 96, 106 }, { 97, 107 },
};

/* The 64:27 VIC of a picture whose 16:9 VIC and driver timing are given. */
u8 hx_wide_vic(u8 vic, u8 timing)
{
	unsigned int i;

	/* 2160p24/25/30 and 29.97 carry no VIC in the AVI (an HDMI VIC); their 64:27 forms have one */
	switch (timing) {
	case HX_T_2160P24:
		return 103;
	case HX_T_2160P25:
		return 104;
	case HX_T_2160P30:
	case HX_T_2160P2997:
		return 105;
	}
	for (i = 0; i < ARRAY_SIZE(wide_vic); i++)
		if (wide_vic[i][0] == vic)
			return wide_vic[i][1];
	pr_debug("hdmitx: no 64:27 VIC for timing %u\n", timing);
	return vic;
}

static u8 avi_vic(void)
{
	u8 vic = hx_modes[hx.timing].vic;

	if (hx.aspect == 2)
		return (hx.timing >= HX_T_720x480I60 && hx.timing <= HX_T_720x576P50) ? vic + 1 : vic;
	return hx.aspect == 3 ? hx_wide_vic(vic, hx.timing) : vic;
}

void hx_own_pkt(u8 id, bool own)
{
	if (own)
		hx.user_pkt[id >> 3] |= BIT(id & 7);
	else
		hx.user_pkt[id >> 3] &= ~BIT(id & 7);
}

/* The five AVI bytes the transmitter fills. */
static void avi_build(u8 *pb)
{
	const struct hx_mode *m = &hx_modes[hx.timing];
	u8 cmr = m->avi_cmr;

	pb[0] = (hx.out_color << 5) | ((hx.afd_valid & 1) << 4) | (hx.scan & 3);
	if (hx.timing >= HX_T_720x480I60 && hx.timing <= HX_T_720x576P50)
		cmr = (cmr & ~0x30) | ((hx.aspect & 3) << 4);
	if (hx.afd_on)
		cmr = (cmr & ~0x0F) | (hx.afd & 0x0F);
	pb[2] = 0;
	if (!hx.started_once)
		cmr &= ~0xC0;
	if (hx.colorimetry == 3) {
		cmr |= 0xC0;
		pb[2] = min_t(u8, hx.ext_colorimetry, 6) << 4;
	}
	pb[1] = cmr;
	pb[3] = avi_vic();
	pb[4] = (!(m->flags & HX_PROG) && hx.timing < HX_T_720x480P60) ? 1 : 0;
}

static void finish(const struct pkt_desc *d)
{
	checksum(d);
	hx_pkt_enable(d->en, true);
	if (d->ready)
		hx_pkt_ready(d->en, true);
}

void hx_send_avi(void)
{
	u8 pb[5];

	if (!user_owned(HX_PKT_AVI)) {
		avi_build(pb);
		place(hx_avi_bytes, pb, 2);
		/* PB3: only the extended colorimetry field is the transmitter's */
		hx_wr8(HX_DTOP, hx_avi_bytes[2], (rd8(hx_avi_bytes[2]) & ~0x70) | pb[2]);
		place(hx_avi_bytes + 3, pb + 3, 2);
	}
	checksum(desc_of(HX_PKT_AVI));
	hx_pkt_enable(HX_PK_AVI, true);
}

/* Audio infoframe payload and checksum; the caller turns the packet on. */
void hx_send_aud(void)
{
	u8 pb[5] = { 0 };

	if (!user_owned(HX_PKT_AUD)) {
		if (hx.audio_ch == 8) {
			pb[0] = 7;
			pb[3] = 0x1F;
		} else {
			pb[0] = 1;
		}
		place(hx_aud_bytes, pb, 5);
	}
	checksum(desc_of(HX_PKT_AUD));
}

void hx_send_spd(void)
{
	u8 pb[HX_SPD_LEN];

	if (!user_owned(HX_PKT_SPD)) {
		memcpy(pb, hx_spd_text, HX_SPD_LEN);
		pb[HX_SPD_LEN - 1] = SPD_SOURCE_DIGITAL_STB;
		hx_wr8(HX_DTOP, 0x80, 0x83);
		hx_wr8(HX_DTOP, 0x81, 0x01);
		hx_wr8(HX_DTOP, 0x82, 0x19);
		place(hx_spd_bytes, pb, HX_SPD_LEN);
	}
	finish(desc_of(HX_PKT_SPD));
}

/* VS infoframe: the HDMI OUI, then the extended-resolution VIC or the 3D structure. */
void hx_send_vs(void)
{
	const struct pkt_desc *d = desc_of(HX_PKT_VS);
	u8 pb[4] = { 0x03, 0x0c, 0x00, 0x00 };
	u8 pb5 = 0;

	if (!user_owned(HX_PKT_VS)) {
		if (hx.vs_fmt == 1)
			pb5 = hx.vs_vic;
		else if (hx.vs_fmt == 2)
			pb5 = hx.vs_3d << 4;
		hx_wr8(HX_DTOP, 0xa4, 0x81);
		hx_wr8(HX_DTOP, 0xa5, 0x01);
		hx_wr8(HX_DTOP, 0xa6, 0x1b);
		place(hx_vs_bytes, pb, 4);
		/* PB5 counts in the sum, but the sum takes its byte */
		checksum_with(d, pb5 - rd8(d->sum_at));
		hx_pkt_enable(d->en, true);
		hx_pkt_ready(d->en, true);
		return;
	}
	finish(d);
}

/* The caller's payload goes straight to the packet registers; audio's land on the channel status bytes. */
bool hx_pkt_store(u8 id, const u8 *data, u8 len)
{
	const struct pkt_desc *d = desc_of(id);
	u8 i;

	if (!d)
		return false;
	if (id == HX_PKT_AUD) {
		for (i = 0; i < min_t(u8, len, 6); i++)
			hx_wr8(HX_DTOP, 0x42 + i, data[i]);
		return true;
	}
	place(d->map, data, min(len, d->len));
	return true;
}

/* Every packet back to the transmitter's own content. */
void hx_forget_user_pkts(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(hx.user_pkt); i++)
		hx.user_pkt[i] = 0;
}

/* A caller's packet: send what the registers hold, or stop it. */
void hx_user_pkt(u8 id, bool stop)
{
	const struct pkt_desc *d = desc_of(id);

	if (!d)
		return;
	if (stop) {
		hx_pkt_enable(d->en, false);
		return;
	}
	finish(d);
}

