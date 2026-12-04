// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * HDMI transmitter: the exported Utopia-style calls (MApi_HDMITx_*). Each
 * takes the transmitter lock and does its part of the state; the HDCP
 * calls answer as a transmitter without HDCP.
 * Specification: docs/firmware/components/mhal-hdmitx.md §1.1, §3.3, §4–§8.
 */
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "hdmitx.h"

#define VS_SETTLE_MS	20

static bool valid_depth(u32 d)
{
	return d == HX_CD_NONE || (d >= HX_CD_24 && d <= HX_CD_48);
}

/* ---- life cycle ---- */

u8 MApi_HDMITx_Init(void)
{
	bool ok;

	hx_lock();
	ok = hx_init();
	hx_unlock();
	return ok;
}
EXPORT_SYMBOL(MApi_HDMITx_Init);

u8 MApi_HDMITx_Exit(void)
{
	hx_exit();
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_Exit);

void MApi_HDMITx_TurnOnOff(u8 on)
{
	hx_lock();
	hx_turn(on);
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_TurnOnOff);

void MApi_HDMITx_Exhibit(void)
{
	hx_lock();
	hx.shown = true;
	hx_exhibit();
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_Exhibit);

u32 MApi_HDMITx_SetPowerState(u32 state)
{
	u32 rc = 1;

	hx_lock();
	if (!hx.shown) {
		pr_debug("hdmitx: power state before the output was shown\n");
	} else if ((state == 1 || state == 2) && hx_power_state(state == 2)) {
		rc = 0;
	}
	hx_unlock();
	return rc;
}
EXPORT_SYMBOL(MApi_HDMITx_SetPowerState);

/* ---- output mode and colour ---- */

void MApi_HDMITx_SetHDMITxMode(u32 mode)
{
	if (mode != HX_DVI && mode != HX_HDMI)
		return;
	hx_lock();
	hx.mode = hx.force_mode ? hx.forced_mode : mode;
	hx_apply_mode();
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetHDMITxMode);

void MApi_HDMITx_SetHDMITxMode_CD(u32 mode, u32 depth)
{
	if (mode != HX_DVI && mode != HX_HDMI)
		return;
	if (!valid_depth(depth)) {
		pr_err("hdmitx: colour depth %u not supported\n", depth);
		return;
	}
	hx_lock();
	hx.depth = depth;
	hx_unlock();
	MApi_HDMITx_SetHDMITxMode(mode);
}
EXPORT_SYMBOL(MApi_HDMITx_SetHDMITxMode_CD);

u8 MApi_HDMITx_ForceHDMIOutputMode(u8 force, u32 mode)
{
	if (force && mode != HX_DVI && mode != HX_HDMI)
		return 0;
	hx_lock();
	hx.force_mode = force;
	hx.forced_mode = mode;
	hx_unlock();
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_ForceHDMIOutputMode);

u8 MApi_HDMITx_ForceHDMIOutputColorFormat(u8 force, u32 color)
{
	hx_lock();
	hx.force_color = force;
	hx.forced_color = color;
	hx_unlock();
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_ForceHDMIOutputColorFormat);

void MApi_HDMITx_SetColorFormat(u32 in, u32 out)
{
	if (in > HX_YUV420 || out > HX_YUV420)
		return;
	hx_lock();
	hx.in_color = in;
	hx.out_color = out;
	hx_apply_color();
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetColorFormat);

/* No red / blue swap in this transmitter's path. */
void MApi_HDMITx_SetRBChannelSwap(u8 on)
{
}
EXPORT_SYMBOL(MApi_HDMITx_SetRBChannelSwap);

/* ---- picture ---- */

void MApi_HDMITx_SetVideoOnOff(u8 on)
{
	hx_lock();
	hx_set_video(on);
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetVideoOnOff);

void MApi_HDMITx_SetVideoOutputTiming(u32 t)
{
	if (t >= HX_T_COUNT) {
		pr_err("hdmitx: timing %u not supported\n", t);
		return;
	}
	hx_lock();
	hx.timing = t;
	hx_apply_timing();
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetVideoOutputTiming);

void MApi_HDMITx_SetVideoOutputAsepctRatio(u32 ar)
{
	if (ar > 3)
		return;
	hx_lock();
	hx.aspect = ar;
	hx_send_avi();
	if (ar == 3) {
		hx_pkt_enable(HX_PK_VS, false);
		hx_pkt_ready(HX_PK_VS, false);
	}
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetVideoOutputAsepctRatio);

static void set_afd(u8 on, u32 scan, u32 afd, u8 valid)
{
	if (scan > 3)
		return;
	hx_lock();
	hx.afd_on = on;
	hx.scan = scan;
	hx.afd = afd;
	hx.afd_valid = valid;
	hx_send_avi();
	hx_unlock();
}

void MApi_HDMITx_SetVideoOutputOverscan_AFD(u8 on, u32 scan, u32 afd)
{
	set_afd(on, scan, afd, 0);
}
EXPORT_SYMBOL(MApi_HDMITx_SetVideoOutputOverscan_AFD);

void MApi_HDMITx_SetVideoOutputOverscan_AFD_II(u8 on, u32 scan, u32 afd, u8 valid)
{
	set_afd(on, scan, afd, valid);
}
EXPORT_SYMBOL(MApi_HDMITx_SetVideoOutputOverscan_AFD_II);

u8 MApi_HDMITx_SetAVIInfoExtColorimetry(u32 ext, u32 ycc)
{
	if (ext > 7 || (ycc > 1 && ycc != 0x10))
		return 0;
	hx_lock();
	hx.colorimetry = 3;
	hx.ext_colorimetry = ext;
	hx_unlock();
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_SetAVIInfoExtColorimetry);

/*
 * VS infoframe (HDMI 1.4 extended formats); the sink takes the new 3D or
 * extended format only across a short break of the TMDS clock under AV mute.
 */
void MApi_HDMITx_Set_VS_InfoFrame(u32 fmt, u32 s3d, u32 vic)
{
	hx_lock();
	hx.vs_fmt = fmt;
	hx.vs_3d = s3d;
	hx.vs_vic = vic;
	hx_send_vs();
	hx_avmute_bit(true);
	hx_tmds(false);
	msleep(VS_SETTLE_MS);
	hx_tmds(true);
	hx_avmute_bit(false);
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_Set_VS_InfoFrame);

/* ---- sound ---- */

void MApi_HDMITx_SetAudioOnOff(u8 on)
{
	hx_lock();
	hx_set_audio(on);
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetAudioOnOff);

void MApi_HDMITx_SetAudioFrequency(u32 rate)
{
	if (rate > 7)
		return;
	hx_lock();
	hx.audio_rate = rate;
	hx_apply_audio();
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetAudioFrequency);

void MApi_HDMITx_SetAudioConfiguration(u32 rate, u32 ch, u32 coding)
{
	if (ch != 2 && ch != 8) {
		pr_err("hdmitx: %u audio channels not supported\n", ch);
		return;
	}
	if (rate > 7 || coding > 1)
		return;
	hx_lock();
	hx.audio_rate = rate;
	hx.audio_ch = ch;
	hx.audio_coding = coding;
	hx_apply_audio();
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetAudioConfiguration);

/* The audio source format changes nothing this transmitter sends. */
void MApi_HDMITx_SetAudioSourceFormat(u32 fmt)
{
}
EXPORT_SYMBOL(MApi_HDMITx_SetAudioSourceFormat);

u32 MApi_HDMITx_GetAudioCTS(void)
{
	return 0;
}
EXPORT_SYMBOL(MApi_HDMITx_GetAudioCTS);

void MApi_HDMITx_MuteAudioFIFO(u8 on)
{
}
EXPORT_SYMBOL(MApi_HDMITx_MuteAudioFIFO);

/* ---- link ---- */

void MApi_HDMITx_SetTMDSOnOff(u8 on)
{
	hx_lock();
	hx_set_tmds(on);
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetTMDSOnOff);

void MApi_HDMITx_DisableTMDSCtrl(u8 off)
{
	hx.tmds_ctrl_off = off;
}
EXPORT_SYMBOL(MApi_HDMITx_DisableTMDSCtrl);

void MApi_HDMITx_SetAVMUTE(u8 on)
{
	hx_lock();
	hx_set_avmute(on);
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_SetAVMUTE);

void MApi_HDMITx_DisableAvMuteCtrl(u8 off)
{
	hx.avmute_ctrl_off = off;
}
EXPORT_SYMBOL(MApi_HDMITx_DisableAvMuteCtrl);

u8 MApi_HDMITx_GetAVMUTEStatus(void)
{
	return hx.avmute;
}
EXPORT_SYMBOL(MApi_HDMITx_GetAVMUTEStatus);

void MApi_HDMITx_EnablePacketGen(u8 on)
{
	hx_lock();
	hx_island(on);
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_EnablePacketGen);

u8 MApi_HDMITx_GetRxStatus(void)
{
	return hx_rx_ok();
}
EXPORT_SYMBOL(MApi_HDMITx_GetRxStatus);

u32 MApi_HDMITx_GetFsmStatus(void)
{
	return hx_fsm_public();
}
EXPORT_SYMBOL(MApi_HDMITx_GetFsmStatus);

void MApi_HDMITx_SetHPDGpioPin(u8 pin)
{
	hx_hpd_pin(pin);
}
EXPORT_SYMBOL(MApi_HDMITx_SetHPDGpioPin);

u8 MApi_HDMITx_RxBypass_Mode(u32 freq, u8 on)
{
	hx_lock();
	hx_bypass();
	hx_unlock();
	return 0;
}
EXPORT_SYMBOL(MApi_HDMITx_RxBypass_Mode);

u8 MApi_HDMITx_Disable_RxBypass(void)
{
	hx_lock();
	hx.rx_bypass = false;
	hx_exhibit();
	hx_unlock();
	return 0;
}
EXPORT_SYMBOL(MApi_HDMITx_Disable_RxBypass);

u8 MApi_HDMITx_SSC_Enable(u8 on)
{
	return on ? 1 : 0;
}
EXPORT_SYMBOL(MApi_HDMITx_SSC_Enable);

u8 MApi_HDMITx_EdidChecking(void)
{
	bool ok = false;

	hx_lock();
	if (hx_rx_ok())
		ok = hx_edid_check();
	if (ok && hx.color_pending)
		hx_apply_color();
	hx_unlock();
	return ok;
}
EXPORT_SYMBOL(MApi_HDMITx_EdidChecking);

/* ---- packets the caller defines ---- */

void MApi_HDMITx_PKT_User_Define_Clear(void)
{
	hx_lock();
	hx_forget_user_pkts();
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_PKT_User_Define_Clear);

void MApi_HDMITx_PKT_User_Define(u32 type, u8 own, u32 process, u8 frames)
{
	hx_lock();
	hx_own_pkt(type & 0xFF, own);
	if (type == 3) {		/* general control: AV mute */
		hx_avmute_bit(hx.avmute);
	} else if (own || process == 0x80) {
		hx_user_pkt(type, process == 0x80);
	} else {
		switch (type) {
		case HX_PKT_AVI:
			hx_send_avi();
			break;
		case HX_PKT_SPD:
			hx_send_spd();
			break;
		case HX_PKT_AUD:
			hx_send_aud();
			hx_pkt_enable(HX_PK_ASAMPLE | HX_PK_AUDIF, true);
			hx_channel_status();
			break;
		case HX_PKT_VS:
			hx_send_vs();
			break;
		}
	}
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITx_PKT_User_Define);

u8 MApi_HDMITx_PKT_Content_Define(u32 type, const u8 *data, u8 len)
{
	bool ok;

	hx_lock();
	ok = hx_pkt_store(type, data, len);
	hx_unlock();
	return ok;
}
EXPORT_SYMBOL(MApi_HDMITx_PKT_Content_Define);

/* ---- the sink's EDID ---- */

static bool edid_out(void *buf, u32 size)
{
	if (hx.edid_ready)
		return true;
	memset(buf, 0, size);
	return false;
}

u8 MApi_HDMITx_GetRxDCInfoFromEDID(u32 *depth)
{
	if (!hx.edid_ready) {
		*depth = 0;
		return 0;
	}
	*depth = hx.sink.depth;
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetRxDCInfoFromEDID);

u8 MApi_HDMITx_GetRxVideoFormatFromEDID(u8 *buf, u8 size)
{
	if (!edid_out(buf, size))
		return 0;
	memcpy(buf, hx.sink.video_db, min_t(u8, size, HX_DB_LEN));
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetRxVideoFormatFromEDID);

u8 MApi_HDMITx_GetVICListFromEDID(u8 *buf, u8 size)
{
	if (!edid_out(buf, size))
		return 0;
	memcpy(buf, hx.sink.hdmi_vic, min_t(u8, size, sizeof(hx.sink.hdmi_vic)));
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetVICListFromEDID);

u8 MApi_HDMITx_GetDataBlockLengthFromEDID(u8 *len, u8 tag)
{
	*len = (hx.edid_ready && tag < 8) ? hx.sink.db_len[tag] : 0;
	return hx.edid_ready;
}
EXPORT_SYMBOL(MApi_HDMITx_GetDataBlockLengthFromEDID);

u8 MApi_HDMITx_GetRxAudioFormatFromEDID(u8 *buf, u8 size)
{
	if (!edid_out(buf, size))
		return 0;
	memcpy(buf, hx.sink.audio_db, min_t(u8, size, HX_DB_LEN));
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetRxAudioFormatFromEDID);

u8 MApi_HDMITx_EDID_HDMISupport(u8 *hdmi)
{
	if (!hx.edid_ready)
		return 0;
	*hdmi = hx.sink.hdmi;
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_EDID_HDMISupport);

u8 MApi_HDMITx_GetRxIDManufacturerName(u8 *name)
{
	if (!edid_out(name, 3))
		return 0;
	memcpy(name, hx.sink.vendor, 3);
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetRxIDManufacturerName);

u8 MApi_HDMITx_GetEDIDData(u8 *buf, u8 block)
{
	if (!edid_out(buf, 128))
		return 0;
	memcpy(buf, hx.sink.blk[block ? 1 : 0], 128);
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetEDIDData);

void MApi_HDMITx_GetEDIDPhyAdr(u8 *pa)
{
	pa[0] = hx.sink.phys[0];
	pa[1] = hx.sink.phys[1];
}
EXPORT_SYMBOL(MApi_HDMITx_GetEDIDPhyAdr);

/*
 * The 3D formats HDMI 1.4 makes a 3D sink take: frame packing and
 * top-and-bottom at 1080p24 and 720p, side-by-side (half) at 1080i.
 */
static u32 mandatory_3d(u8 vic)
{
	switch (vic) {
	case 32:
	case 4:
		return hx.sink.sup3d_60 ? BIT(0) | BIT(6) : 0;
	case 19:
		return hx.sink.sup3d_50 ? BIT(0) | BIT(6) : 0;
	case 5:
		return hx.sink.sup3d_60 ? 0x100 : 0;
	case 20:
		return hx.sink.sup3d_50 ? 0x100 : 0;
	default:
		return 0;
	}
}

/* Index of a VIC among the sink's SVDs, or -1. */
static int svd_of(u8 vic)
{
	int i;

	for (i = 0; i < hx.sink.nsvd && i < HX_SVD_MAX; i++)
		if (hx.sink.svd[i].vic == vic)
			return i;
	return -1;
}

u8 MApi_HDMITx_GetRx3DStructureFromEDID(u32 t, u32 *s3d)
{
	u32 v = 0;
	int i;

	if (!hx.edid_ready || t >= HX_T_COUNT) {
		*s3d = 0;
		return hx.edid_ready;
	}
	i = svd_of(hx_modes[t].vic);
	if (i >= 0)
		v = hx.sink.svd[i].s3d;
	*s3d = v | mandatory_3d(hx_modes[t].vic);
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetRx3DStructureFromEDID);

u8 MApi_HDMITx_GetColorFormatFromEDID(u32 t, u32 *fmt)
{
	if (!hx.edid_ready) {
		*fmt = 1;
		return 0;
	}
	if (t < HX_T_COUNT && hx_sink_y420(hx_modes[t].vic)) {
		*fmt = 8;
		return 1;
	}
	*fmt |= 1;
	if (hx.sink.ycc_caps & 0x10)
		*fmt |= 2;
	if (hx.sink.ycc_caps & 0x20)
		*fmt |= 4;
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetColorFormatFromEDID);

u8 MApi_HDMITx_GetEdidDataBlocks(u32 tag, u32 ext, u8 *buf, u32 len, u32 *real)
{
	const u8 *src;
	u32 n;

	if (!hx.edid_ready)
		return 0;
	switch (tag) {
	case 1:
		src = hx.sink.audio_db, n = HX_DB_LEN;
		break;
	case 2:
		src = hx.sink.video_db, n = HX_DB_LEN;
		break;
	case 3:
		src = hx.sink.vsdb, n = hx.sink.vsdb_len;
		break;
	case 8:		/* the HDMI Forum VSDB */
		src = hx.sink.hfvsdb, n = hx.sink.hfvsdb_len;
		break;
	case 7:
		switch (ext) {
		case 1:
			src = hx.sink.vs_vdb, n = HX_DB_LEN;
			break;
		case 5:
			src = &hx.sink.colorimetry, n = 1;
			break;
		case 6:
			src = hx.sink.hdr_db, n = HX_DB_LEN;
			break;
		case 14:
			src = hx.sink.y420_vdb, n = HX_DB_LEN;
			break;
		case 15:
			src = hx.sink.y420_cmdb, n = HX_DB_LEN;
			break;
		default:
			return 0;
		}
		break;
	case 0:
	case 4:
	case 5:
	case 6:
		return 0;
	default:
		return 0;
	}
	if (!buf)
		return 1;
	n = min(n, len);
	memcpy(buf, src, n);
	*real = n;
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetEdidDataBlocks);

/* ---- status and control ---- */

u8 MApi_HDMITx_GetInfo(u8 *info)
{
	info[0] = 0;
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetInfo);

u8 MApi_HDMITx_GetStatus(u8 *st)
{
	st[0] = hx.inited;
	st[1] = hx.inited;
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetStatus);

u8 MApi_HDMITx_GetChipCaps(u32 cap, u32 *val, u32 size)
{
	if (cap != 0)
		return 0;
	*val = 1;
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_GetChipCaps);

u8 MApi_HDMITx_SetDbgLevel(u16 level)
{
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_SetDbgLevel);

u8 MApi_HDMITx_DisableRegWrite(u8 off)
{
	hx_reg_frozen = off;
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_DisableRegWrite);

void MApi_HDMITx_SetCECOnOff(u8 on)
{
	hx.cec_on = on;
}
EXPORT_SYMBOL(MApi_HDMITx_SetCECOnOff);

u8 MApi_HDMITx_GetCECStatus(void)
{
	return hx.cec_on;
}
EXPORT_SYMBOL(MApi_HDMITx_GetCECStatus);

u8 MApi_HDMITx_GeneralCtrl(u32 cmd, u8 *buf, u32 size)
{
	switch (cmd) {
	case 2:
		return 0;
	case 3:
		buf[5] = buf[4];
		return buf[4];
	default:
		pr_debug("hdmitx: control command %u unknown\n", cmd);
		return 0;
	}
}
EXPORT_SYMBOL(MApi_HDMITx_GeneralCtrl);

void MApi_HDMITx_AnalogTuning(void *tuning)
{
}
EXPORT_SYMBOL(MApi_HDMITx_AnalogTuning);

void MApi_HDMITX_SetAnalogDrvCur(const u8 *cur)
{
	hx_lock();
	hx_drive_apply(cur);
	hx_unlock();
}
EXPORT_SYMBOL(MApi_HDMITX_SetAnalogDrvCur);

/* ---- HDCP: this transmitter has none ---- */

void MApi_HDMITx_SetHDCPOnOff(u8 on)
{
}
EXPORT_SYMBOL(MApi_HDMITx_SetHDCPOnOff);

void MApi_HDMITx_GetHdcpKey(u8 internal, u8 *key)
{
}
EXPORT_SYMBOL(MApi_HDMITx_GetHdcpKey);

static u8 no_ksv(u8 *ksv)
{
	memset(ksv, 0, 5);
	return 0;
}

u8 MApi_HDMITx_GetBksv(u8 *ksv)
{
	return no_ksv(ksv);
}
EXPORT_SYMBOL(MApi_HDMITx_GetBksv);

u8 MApi_HDMITx_GetAksv(u8 *ksv)
{
	return no_ksv(ksv);
}
EXPORT_SYMBOL(MApi_HDMITx_GetAksv);

u32 MApi_HDMITx_GetHDCPStatus(void)
{
	return 0;
}
EXPORT_SYMBOL(MApi_HDMITx_GetHDCPStatus);

void MApi_HDMITx_HDCP_StartAuth(u8 on)
{
}
EXPORT_SYMBOL(MApi_HDMITx_HDCP_StartAuth);

u32 MApi_HDMITx_GetINTHDCPStatus(void)
{
	return 0;
}
EXPORT_SYMBOL(MApi_HDMITx_GetINTHDCPStatus);

u32 MApi_HDMITx_GetHDCP_PreStatus(void)
{
	return 3;
}
EXPORT_SYMBOL(MApi_HDMITx_GetHDCP_PreStatus);

void MApi_HDMITx_UnHDCPRxControl(u32 ctl)
{
	hx.unhdcp_ctl = ctl;
}
EXPORT_SYMBOL(MApi_HDMITx_UnHDCPRxControl);

void MApi_HDMITx_HDCPRxFailControl(u32 ctl)
{
}
EXPORT_SYMBOL(MApi_HDMITx_HDCPRxFailControl);

u8 MApi_HDMITx_IsHDCPRxValid(void)
{
	return hx.rx_valid;
}
EXPORT_SYMBOL(MApi_HDMITx_IsHDCPRxValid);

u8 MApi_HDMITx_SetAksv2R0Interval(u32 ms)
{
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_SetAksv2R0Interval);

u32 MApi_HDMITx_GetKSVList(u8 *bstatus, u8 *list, u16 len, u16 *got)
{
	return 0;
}
EXPORT_SYMBOL(MApi_HDMITx_GetKSVList);

u8 MApi_HDMITx_HDCP_RevocationKey_List(u8 *list, u16 size)
{
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_HDCP_RevocationKey_List);

u32 MApi_HDMITx_HDCP_RevocationKey_Check(void)
{
	return 0;
}
EXPORT_SYMBOL(MApi_HDMITx_HDCP_RevocationKey_Check);

u8 MApi_HDMITx_HDCP_IsSRMSignatureValid(u8 *srm, u32 size)
{
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_HDCP_IsSRMSignatureValid);

u8 MApi_HDMITx_HDCP2AccessX74(u8 port, u8 offset, u8 op, u8 *rd, u16 rdlen, u8 *wr, u16 wrlen)
{
	if (op != 0) {
		pr_debug("hdmitx: DDC 0x74 operation %u unknown\n", op);
		return 0;
	}
	return 1;
}
EXPORT_SYMBOL(MApi_HDMITx_HDCP2AccessX74);

void MApi_HDMITx_HDCP2TxInit(u8 port, u8 on)
{
}
EXPORT_SYMBOL(MApi_HDMITx_HDCP2TxInit);

void MApi_HDMITx_HDCP2TxEnableEncrypt(u8 port, u8 on)
{
}
EXPORT_SYMBOL(MApi_HDMITx_HDCP2TxEnableEncrypt);

void MApi_HDMITx_HDCP2TxFillCipherKey(u8 port, u8 *riv, u8 *ks)
{
}
EXPORT_SYMBOL(MApi_HDMITx_HDCP2TxFillCipherKey);
