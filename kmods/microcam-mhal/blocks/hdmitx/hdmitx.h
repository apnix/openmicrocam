/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * HDMI transmitter block of mhal.ko for the YIZHAN 4K microscope camera
 * (SigmaStar SSC8836 / Mercury6): private definitions shared by its files.
 *
 * The block drives the SoC's HDMI-TX: the digital part (bank 1459: mode,
 * mutes, colour conversion, packets, its timing generator, audio), the
 * analog PHY (bank 145A: TMDS enable, Rx sense, drive current, power) and
 * its 432 MHz clock. Hot-plug is polled by a 100 ms timer; a kernel thread
 * runs the output state machine, which reads the EDID over a software DDC
 * bus on two GPIOs before it starts the picture.
 *
 * Specification: docs/firmware/components/mhal-hdmitx.md.
 */
#ifndef MHAL_HDMITX_H
#define MHAL_HDMITX_H

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <mhal/pads.h>
#include <linux/wait.h>
#include <linux/timer.h>

#include <mhal/core.h>

/* ---- banks and registers ---- */
#define HX_DTOP		0x1459U	/* digital part */
#define HX_ATOP		0x145AU	/* analog PHY */
#define HX_CLKGEN	0x1038U

#define HX_R_PWR	0x00	/* DTOP: bit 0 block on */
#define HX_R_MODE	0x01	/* DTOP: HDMI, audio layout / sub-packets, mutes */
#define HX_R_CHMUTE	0x05	/* DTOP: bits 3..5 TMDS channel mutes */
#define HX_R_CSC	0x06	/* DTOP: colour conversion select */
#define HX_R_ISLAND	0x08	/* DTOP: data island period */
#define HX_R_SYNCPOL	0x0F	/* DTOP: bit 2 vsync, bit 3 hsync inverted */
#define HX_R_PKTEN	0x1B	/* DTOP: per-packet cyclic enable */
#define HX_R_PKTRDY	0x1D	/* DTOP: per-packet ready (single send) */
#define HX_R_INIT	0x1F	/* DTOP: two start-up bits */
#define HX_R_ASF	0x20	/* DTOP: audio sample frequency field */
#define HX_R_ACR_CTS	0x31
#define HX_R_ACR_N	0x32
#define HX_R_ACR_HI	0x33

#define HX_R_TMDS	0x16	/* ATOP: low byte = data lane enables */
#define HX_R_RXSENSE	0x18	/* ATOP */
#define HX_R_DRV_T1A	0x22	/* ATOP: drive current, 4 registers */
#define HX_R_PD_DRV	0x32	/* ATOP: per-channel power-down fields */
#define HX_R_PD0	0x33
#define HX_R_PD1	0x34
#define HX_R_PD2	0x35

#define HX_R_CLK	0x48	/* CLKGEN: bit 8 gate, bits 10..11 mux */

/* Packet enable / ready bits in HX_R_PKTEN and HX_R_PKTRDY. */
#define HX_PK_SPD	BIT(0)
#define HX_PK_VS	BIT(1)
#define HX_PK_ASAMPLE	BIT(2)
#define HX_PK_ACR	BIT(3)
#define HX_PK_AUDIF	BIT(4)
#define HX_PK_AVI	BIT(5)
#define HX_PK_GC	BIT(6)
#define HX_PK_NULL	BIT(7)

/* ---- the driver's enumerations (as the exported Utopia-style calls use them) ---- */
enum { HX_DVI = 0, HX_DVI_HDCP = 1, HX_HDMI = 2, HX_HDMI_HDCP = 3 };
enum { HX_RGB = 0, HX_YUV422 = 1, HX_YUV444 = 2, HX_YUV420 = 3 };
enum { HX_CD_NONE = 0, HX_CD_24 = 4, HX_CD_30 = 5, HX_CD_36 = 6, HX_CD_48 = 7 };

/* Timing ids of the driver (index into hx_modes[]). */
enum {
	HX_T_640x480P60, HX_T_720x480I60, HX_T_720x576I50, HX_T_720x480P60, HX_T_720x576P50,
	HX_T_1280x720P50, HX_T_1280x720P60, HX_T_1080I50, HX_T_1080I60, HX_T_1080P24,
	HX_T_1080P25, HX_T_1080P30, HX_T_1080P50, HX_T_1080P60, HX_T_1920x2205P24,
	HX_T_1280x1470P50, HX_T_1280x1470P60, HX_T_2160P24, HX_T_2160P25, HX_T_2160P30,
	HX_T_2160P50, HX_T_2160P60, HX_T_4096P24, HX_T_4096P25, HX_T_4096P30,
	HX_T_4096P50, HX_T_4096P60, HX_T_1600x1200P60, HX_T_1440x900P60, HX_T_1280x1024P60,
	HX_T_1024x768P60, HX_T_720P24, HX_T_720P25, HX_T_720P30, HX_T_1366x768P60,
	HX_T_1280x800P60, HX_T_1680x1050P60, HX_T_1440P30, HX_T_1920x1200P60, HX_T_1080P5994,
	HX_T_1080P2997, HX_T_720P5994, HX_T_720P2997, HX_T_1440P50, HX_T_1440P60,
	HX_T_2160P2997,
	HX_T_COUNT
};
#define HX_MT_COUNT	30	/* mhal timing ids 0..0x1d */

/* Packet ids of the exported packet calls. */
#define HX_PKT_VS	0x81
#define HX_PKT_AVI	0x82
#define HX_PKT_SPD	0x83
#define HX_PKT_AUD	0x84

/* State machine of the output. */
enum { HX_FSM_PENDING, HX_FSM_EDID, HX_FSM_TX, HX_FSM_DONE };

/* Events of the output thread: a step of the state machine, a poll tick, a hot-plug edge. */
#define HX_EV_RUN	BIT(0)
#define HX_EV_POLL	BIT(1)
#define HX_EV_HPD	BIT(2)

/* ---- tables (hx_tables.c) ---- */
#define HX_PROG		BIT(0)	/* progressive scan */
#define HX_SYNC_NEG	BIT(1)	/* both syncs active low */
struct hx_mode {
	u8 vic;
	u8 avi_cmr;
	u8 flags;
};

struct hx_acr {
	u32 n;
	u32 cts;
	u8 cs_rate;
};

struct hx_tgen {
	u16 h_total, v_total;
	u8 hsync_end, vsync_end;
	u16 h_act_start, h_act_end;
	u8 v_act_start;
	u16 v_act_end;
};

struct hx_avi_id {
	u8 vic;
	u8 avi_cmr;
};

#define HX_AVI_LEN	13
#define HX_AUD_LEN	6
#define HX_SPD_LEN	25
#define HX_VS_LEN	27

extern const struct hx_mode hx_modes[HX_T_COUNT];
extern const struct hx_acr hx_acr_tab[8];
extern const u8 hx_mhal_timing[HX_MT_COUNT];
extern const struct hx_tgen hx_tgen[HX_T_COUNT];
extern const u8 hx_avi_bytes[HX_AVI_LEN];
extern const u8 hx_aud_bytes[HX_AUD_LEN];
extern const u8 hx_spd_bytes[HX_SPD_LEN];
extern const u8 hx_vs_bytes[HX_VS_LEN];
extern const u8 hx_spd_text[HX_SPD_LEN];
extern const struct hx_avi_id hx_mhal_avi[HX_MT_COUNT];
extern const u8 hx_edid_magic[8];
extern const u8 hx_oui_hdmi[3];
extern const u8 hx_oui_hf[3];

/* ---- the sink as its EDID describes it (hx_edid.c) ---- */
#define HX_DB_LEN	32
#define HX_SVD_MAX	32
struct hx_svd {
	u8 vic;
	u16 s3d;	/* bit n: 3D structure n; 0x100: side-by-side half */
};

struct hx_sink {
	u8 blk[2][128];
	u8 vendor[3];
	u8 db_len[8];		/* per CEA data block tag */
	u8 phys[2];
	bool hdmi;
	u8 hf_ver;
	u8 max_tmds;
	bool indep_view, dual_view, osd_disparity, lte_scramble, scdc, rr;
	u8 y420_dc;
	bool ai;
	bool s3d_present;
	u8 s3d_multi;
	u8 s3d_len;
	bool sup_50, sup_60, sup3d_50, sup3d_60;
	u8 depth;		/* HX_CD_* */
	u8 audio_db[HX_DB_LEN];
	u8 video_db[HX_DB_LEN];
	u8 hdmi_vic[7];
	u8 hdmi_vic_len;
	struct hx_svd svd[HX_SVD_MAX];
	u8 vsdb[HX_DB_LEN];
	u8 vsdb_len;
	u8 hfvsdb[HX_DB_LEN];
	u8 hfvsdb_len;
	u8 y420_vdb[HX_DB_LEN];
	u8 y420_cmdb[HX_DB_LEN];
	u8 colorimetry;
	bool hdr;
	u8 hdr_db[HX_DB_LEN];
	u8 vcdb;
	u8 vs_vdb[HX_DB_LEN];
	u8 nsvd;		/* SVDs collected over every extension block */
	u8 ycc_caps;		/* CEA header byte 3 of the last extension block read */
};

/* ---- the transmitter ---- */
struct hx_dev {
	/* what the caller asked for */
	u8 mode;
	u8 in_color;
	u8 out_color;
	u8 depth;
	u8 timing;
	u8 aspect;
	u8 scan;
	u8 afd;
	bool afd_on;
	u8 afd_valid;
	u8 colorimetry;
	u8 ext_colorimetry;
	u8 vs_fmt;
	u8 vs_3d;
	u8 vs_vic;
	u8 audio_rate;
	u8 audio_ch;
	u8 audio_coding;
	u8 sink_mode;		/* bit 1: the sink takes HDMI (from its EDID or forced) */
	bool force_mode;
	u8 forced_mode;
	bool force_color;
	u8 forced_color;
	bool color_pending;
	u8 pending_color;

	/* what the output does now */
	bool video_on;
	bool avmute;
	bool hdcp;
	bool tmds_ctrl_off;
	bool avmute_ctrl_off;
	bool cec_on;
	bool rx_bypass;
	bool rx_valid;
	bool suspended;
	u8 unhdcp_ctl;
	u8 fsm;
	u8 rx_status;
	u8 rx_polled;
	bool edid_ready;
	bool edid_pending;
	bool hpd_detect;
	u8 drv_cur[11];
	struct mhal_line hpd;
	u32 hpd_irq;

	struct hx_sink sink;
	u8 user_pkt[0x100 / 8];	/* packets taken over by the caller */

	/* life cycle */
	bool inited;
	bool shown;		/* the output was programmed once (Exhibit) */
	bool started_once;
	bool poll_armed;
	bool poll_running;
	bool irq_armed;
	struct task_struct *thread;
	struct timer_list poll;
	wait_queue_head_t wq;
	spinlock_t ev_lock;
	u32 events;
	struct mutex lock;
};

extern struct hx_dev hx;
extern bool hx_reg_frozen;

/* ---- register layer (hx_hw.c) ---- */
u16 hx_rd(u16 bank, u8 reg);
void hx_wr(u16 bank, u8 reg, u16 val);
void hx_rmw(u16 bank, u8 reg, u16 mask, u16 val);
void hx_wr8(u16 bank, u8 idx, u8 val);
void hx_power(bool on);
void hx_start_bits(void);
void hx_tmds(bool on);
bool hx_tmds_enabled(void);
void hx_video_mute(bool mute);
void hx_audio_mute(bool mute);
void hx_avmute_bit(bool on);
void hx_csc(u8 sel);
void hx_hdmi_bit(bool hdmi);
void hx_island(bool on);
void hx_sync_polarity(u8 timing);
bool hx_tgen_load(u8 timing);
void hx_tgen_clear(void);
void hx_audio_regs(u8 rate, u8 ch);
void hx_pkt_enable(u8 bits, bool on);
void hx_pkt_ready(u8 bits, bool on);
void hx_drive_current(const u8 cur[11]);
void hx_drive_current_read(u8 cur[11]);
void hx_clk_reg(bool on, u8 mux);
void hx_clk_reg_read(bool *on, u8 *mux);
u8 hx_rx_status(void);
void hx_hpd_pin(u8 pin);
void hx_hpd_take(void);

/* ---- packets (hx_pkt.c) ---- */
void hx_send_avi(void);
void hx_send_spd(void);
void hx_send_aud(void);
void hx_send_vs(void);
bool hx_pkt_store(u8 id, const u8 *data, u8 len);
u8 hx_wide_vic(u8 vic, u8 timing);
void hx_own_pkt(u8 id, bool own);
void hx_user_pkt(u8 id, bool stop);
void hx_forget_user_pkts(void);
void hx_drive_forget(void);

/* ---- DDC and EDID (hx_ddc.c, hx_edid.c) ---- */
extern u32 hx_ddc_delay;
/* Where the DDC bus is: none, two GPIOs driven by the block, or a kernel I2C adapter. */
enum { HX_DDC_NONE, HX_DDC_GPIO, HX_DDC_ADAPTER };
extern u8 hx_ddc_bus;
extern struct mhal_line hx_ddc_scl, hx_ddc_sda;
void hx_ddc_idle(void);
bool hx_ddc_read(u8 addr, u8 offset, u8 *buf, u32 len);
bool hx_ddc_segment(u8 seg);
bool hx_edid_block(u8 n, u8 *buf);
u32 hx_ddc_count_for(u32 khz);
bool hx_edid_check(void);
void hx_sink_clear(void);
bool hx_sink_y420(u8 vic);

/* ---- the output (hx_drv.c) ---- */
void hx_post(u32 ev);
bool hx_init(void);
void hx_exit(void);
void hx_apply_mode(void);
void hx_apply_color(void);
void hx_apply_timing(void);
void hx_apply_audio(void);
void hx_set_video(bool on);
void hx_set_audio(bool on);
void hx_channel_status(void);
void hx_set_avmute(bool on);
void hx_set_tmds(bool on);
void hx_exhibit(void);
void hx_turn(bool on);
bool hx_power_state(bool resume);
void hx_bypass(void);
void hx_drive_apply(const u8 cur[11]);
u8 hx_fsm_public(void);
bool hx_rx_ok(void);

/* ---- helpers for the exported calls ---- */
void hx_lock(void);
void hx_unlock(void);
void hx_ddc_set_adapter(u32 nr);
void hx_clk_query(bool *on, u32 *rate);
void hx_clk_request(bool on, u32 rate);
void hx_clk_put(void);
extern u32 hx_mhal_dbg;

/* ---- exported calls used inside the block ---- */
u8 MApi_HDMITx_Init(void);
u8 MApi_HDMITx_Exit(void);
void MApi_HDMITx_TurnOnOff(u8 on);
void MApi_HDMITx_Exhibit(void);
void MApi_HDMITx_SetHDMITxMode(u32 mode);
void MApi_HDMITx_SetHDMITxMode_CD(u32 mode, u32 depth);
u8 MApi_HDMITx_ForceHDMIOutputMode(u8 force, u32 mode);
u8 MApi_HDMITx_ForceHDMIOutputColorFormat(u8 force, u32 color);
void MApi_HDMITx_SetColorFormat(u32 in, u32 out);
void MApi_HDMITx_SetVideoOutputTiming(u32 t);
void MApi_HDMITx_SetAudioConfiguration(u32 rate, u32 ch, u32 coding);
void MApi_HDMITx_SetAudioSourceFormat(u32 fmt);
void MApi_HDMITx_SetAudioFrequency(u32 rate);
void MApi_HDMITx_SetVideoOnOff(u8 on);
void MApi_HDMITx_SetAudioOnOff(u8 on);
void MApi_HDMITx_SetAVMUTE(u8 on);
void MApi_HDMITx_DisableAvMuteCtrl(u8 off);
void MApi_HDMITx_SetTMDSOnOff(u8 on);
void MApi_HDMITx_DisableTMDSCtrl(u8 off);
u32 MApi_HDMITx_GetFsmStatus(void);
u8 MApi_HDMITx_GetRxStatus(void);
u8 MApi_HDMITx_EdidChecking(void);
u8 MApi_HDMITx_GetEDIDData(u8 *buf, u8 block);
u8 MApi_HDMITx_EDID_HDMISupport(u8 *hdmi);
u8 MApi_HDMITx_GetColorFormatFromEDID(u32 t, u32 *fmt);
u8 MApi_HDMITx_SetDbgLevel(u16 level);
void MApi_HDMITx_SetHPDGpioPin(u8 pin);
u8 MApi_HDMITx_PKT_Content_Define(u32 type, const u8 *data, u8 len);
void MApi_HDMITx_PKT_User_Define(u32 type, u8 own, u32 process, u8 frames);
void MApi_HDMITX_SetAnalogDrvCur(const u8 *cur);
u8 MhalHdmitxSetDebugLevel(void *h, u32 level);

/* hx_api.c */
u32 MApi_HDMITx_SetPowerState(u32 state);
void MApi_HDMITx_SetRBChannelSwap(u8 on);
void MApi_HDMITx_SetVideoOutputAsepctRatio(u32 ar);
void MApi_HDMITx_SetVideoOutputOverscan_AFD(u8 on, u32 scan, u32 afd);
void MApi_HDMITx_SetVideoOutputOverscan_AFD_II(u8 on, u32 scan, u32 afd, u8 valid);
u8 MApi_HDMITx_SetAVIInfoExtColorimetry(u32 ext, u32 ycc);
void MApi_HDMITx_Set_VS_InfoFrame(u32 fmt, u32 s3d, u32 vic);
u32 MApi_HDMITx_GetAudioCTS(void);
void MApi_HDMITx_MuteAudioFIFO(u8 on);
u8 MApi_HDMITx_GetAVMUTEStatus(void);
void MApi_HDMITx_EnablePacketGen(u8 on);
u8 MApi_HDMITx_RxBypass_Mode(u32 freq, u8 on);
u8 MApi_HDMITx_Disable_RxBypass(void);
u8 MApi_HDMITx_SSC_Enable(u8 on);
void MApi_HDMITx_PKT_User_Define_Clear(void);
u8 MApi_HDMITx_GetRxDCInfoFromEDID(u32 *depth);
u8 MApi_HDMITx_GetRxVideoFormatFromEDID(u8 *buf, u8 size);
u8 MApi_HDMITx_GetVICListFromEDID(u8 *buf, u8 size);
u8 MApi_HDMITx_GetDataBlockLengthFromEDID(u8 *len, u8 tag);
u8 MApi_HDMITx_GetRxAudioFormatFromEDID(u8 *buf, u8 size);
u8 MApi_HDMITx_GetRxIDManufacturerName(u8 *name);
void MApi_HDMITx_GetEDIDPhyAdr(u8 *pa);
u8 MApi_HDMITx_GetRx3DStructureFromEDID(u32 t, u32 *s3d);
u8 MApi_HDMITx_GetEdidDataBlocks(u32 tag, u32 ext, u8 *buf, u32 len, u32 *real);
u8 MApi_HDMITx_GetInfo(u8 *info);
u8 MApi_HDMITx_GetStatus(u8 *st);
u8 MApi_HDMITx_GetChipCaps(u32 cap, u32 *val, u32 size);
u8 MApi_HDMITx_DisableRegWrite(u8 off);
void MApi_HDMITx_SetCECOnOff(u8 on);
u8 MApi_HDMITx_GetCECStatus(void);
u8 MApi_HDMITx_GeneralCtrl(u32 cmd, u8 *buf, u32 size);
void MApi_HDMITx_AnalogTuning(void *tuning);
void MApi_HDMITx_SetHDCPOnOff(u8 on);
void MApi_HDMITx_GetHdcpKey(u8 internal, u8 *key);
u8 MApi_HDMITx_GetBksv(u8 *ksv);
u8 MApi_HDMITx_GetAksv(u8 *ksv);
u32 MApi_HDMITx_GetHDCPStatus(void);
void MApi_HDMITx_HDCP_StartAuth(u8 on);
u32 MApi_HDMITx_GetINTHDCPStatus(void);
u32 MApi_HDMITx_GetHDCP_PreStatus(void);
void MApi_HDMITx_UnHDCPRxControl(u32 ctl);
void MApi_HDMITx_HDCPRxFailControl(u32 ctl);
u8 MApi_HDMITx_IsHDCPRxValid(void);
u8 MApi_HDMITx_SetAksv2R0Interval(u32 ms);
u32 MApi_HDMITx_GetKSVList(u8 *bstatus, u8 *list, u16 len, u16 *got);
u8 MApi_HDMITx_HDCP_RevocationKey_List(u8 *list, u16 size);
u32 MApi_HDMITx_HDCP_RevocationKey_Check(void);
u8 MApi_HDMITx_HDCP_IsSRMSignatureValid(u8 *srm, u32 size);
u8 MApi_HDMITx_HDCP2AccessX74(u8 port, u8 offset, u8 op, u8 *rd, u16 rdlen, u8 *wr, u16 wrlen);
void MApi_HDMITx_HDCP2TxInit(u8 port, u8 on);
void MApi_HDMITx_HDCP2TxEnableEncrypt(u8 port, u8 on);
void MApi_HDMITx_HDCP2TxFillCipherKey(u8 port, u8 *riv, u8 *ks);

/* hx_ddc.c */
u8 MHal_HDMITx_AdjustDDCFreq(u32 khz);
u32 MHal_HDMITx_GetDDCDelayCount(void);
u8 i2cBurstReadBytes(u8 addr, u8 offset, u8 *buf, u16 len);
u8 _MHal_HDMITx_EdidSetSegment(u8 seg);

/* hx_mhal.c */
struct mh_attr;
struct mh_infoframe;
struct mh_mute;
struct mh_sink;
u8 MhalHdmitxCreateInstance(void **out, u32 id);
u8 MhalHdmitxGetInstance(void **out, u32 id);
u8 MhalHdmitxDestroyInstance(void *h);
u8 MhalHdmitxSetAttrBegin(void *h);
u8 MhalHdmitxSetAttr(void *h, const struct mh_attr *a);
u8 MhalHdmitxSetAttrEnd(void *h);
u8 MhalHdmitxSetSignal(void *h, const u8 *on);
u8 MhalHdmitxSetMute(void *h, const struct mh_mute *m);
u8 MhalHdmitxGetSinkInfo(void *h, struct mh_sink *s);
u8 MhalHdmitxSetInfoFrame(void *h, const struct mh_infoframe *f);
u8 MhalHdmitxSetAnalogDrvCur(void *h, const u8 *cur);
u8 MhalHdmitxSetHpdConfig(void *h, const u8 *pin);

/* hx_sys.c */
void *DrvHdmitxOsMemAlloc(u32 size);
void DrvHdmitxOsMemRelease(void *p);
u32 DrvHdmitxOsGetSystemTime(void);

#endif /* MHAL_HDMITX_H */
