/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * MIPI CSI-2 receiver block of mhal: four receivers, each a MAC, a D-PHY
 * analog bank and a D-PHY digital bank, with their clocks in the clock
 * generator (bank 1038). Receivers 0 and 1 are the 4-lane design (five D-PHY
 * channels), 2 and 3 the 2-lane one (three channels, plus a pin-mux bank).
 *
 * Specification: docs/firmware/components/mhal-csi-snr.md §4.
 */
#ifndef MHAL_CSI_H
#define MHAL_CSI_H

#include <linux/types.h>
#include <mhal/clocks.h>

#define CSI_PADS		4
#define CSI_CHANNELS		5	/* D-PHY channels of a 4-lane receiver */
#define CSI_ERR_BITS		15	/* MAC error interrupt sources */

/* One receiver as the board wires it (DT) and its register banks. */
struct csi_rx {
	void __iomem *mac;
	void __iomem *ana;
	void __iomem *dig;
	void __iomem *mux;	/* 2-lane receivers only */
	bool wide;		/* the 4-lane design */
	u8 lanes;		/* DT csi_srN_lane_num */
	u32 chan[CSI_CHANNELS];	/* DT lane_select: D-PHY channel of the clock lane, then data lanes 0..3 */
	u32 pol[CSI_CHANNELS];	/* DT lane_pn_swap, per D-PHY channel */
	u32 errors[CSI_ERR_BITS];
	struct mhal_clk clk[3];	/* LP-TX, MAC, ns where the generator is the clock framework's */
};

extern struct csi_rx csi_rxs[CSI_PADS];
extern void __iomem *csi_clkgen;
extern u32 csi_sr0_mode;	/* DT sr0_mipi_mode: 2 = a 2-lane sensor on channels 1..3 of receiver 0 */

/* The SNR-facing entry points (the sensor driver's ISensorIfAPI and SNR's own calls). */
int Drv_CSISetClk(u32 pad, u32 khz);
int Drv_CSISetLane(u32 pad, u16 lanes, u8 on);
int Drv_CSISetLongPacket(u32 pad, u16 dt0, u16 dt1, u16 dt2);
int Drv_CSISetClkDataSkip(u32 pad, u8 clk_skip, u8 data_skip);
int Drv_CSISetHDRMode(u16 pad, u32 type, u8 on);
int Drv_CSISetYUVOrderSwap(u32 pad, u8 swap);
int Drv_CSIQueryLaneNum(u32 pad, u8 *lanes);

/* csi_rx.c: what /dev/csi, sysfs and the interrupt reach besides those. */
int csirx_set_hsync_mode(u16 pad, u32 vc, u16 mode);
void csirx_service_errors(void);
int csirx_print_errors(u32 pad, char *buf, int room);
u16 csirx_err_mask(u32 pad);
void csirx_set_err_mask(u32 pad, u16 mask);

#endif /* MHAL_CSI_H */
