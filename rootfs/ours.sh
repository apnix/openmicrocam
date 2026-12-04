# Sourced by the release root's rcS, which runs our modules on 7.3: the one list
# of our modules in their order, and the register writes the stock rcS makes after its boot script. The caller
# defines `ko NAME [PARAMETER...]`, which loads extra/NAME.ko of this kernel's modules.

ours() {
	# the parts the stock kernel has built in and this one takes as our modules first
	ko microcam_usbphy
	ko microcam_sdmmc
	ko microcam_miu
	ko microcam_msys
	ko microcam_voltage
	ko microcam_i2c
	# the stock list from mhal on, ours in place of each vendor module
	ko mhal
	ko microcam_common
	ko microcam_sys cmdQBufSize=3072 logBufSize=256
	for n in sensor mipitx gfx rgn scl vdec hdmi isp ipu shadow jpd ao ldc vif venc panel disp ai; do
		ko microcam_$n
	done
	ko microcam_vdisp vdisp_bufq_depth=4
	ko microcam_canvas
	[ -e /dev/mi_poll ] || mknod /dev/mi_poll c $(awk '$2 == "mi_poll" { print $1 }' /proc/devices) 0
	ko drv_ms_cus_gc8613_MIPI chmap=1 lane_num=4
	ko udc-msb250x
}

# The stock rcS's 22 writes, in its order (the intermediate values kept: whether they matter is not known), each a
# 16-bit store to RIU bank B register R at 0x1F000000 + B·0x200 + R·4: the MIU arbiter's groups 2 and 3 (bank 0x1012),
# bank 0x1013 register 0x3F, bank 0x1011 register 0x75, display device 0's MOPG (bank 0x1170)
# (docs/firmware/components/rootfs-customer.md §5).
riu_writes() {
	while read b r v; do
		devmem $((0x1F000000 + b * 0x200 + r * 4)) 16 $v
	done <<-EOF
	0x1012 0x5c 0xFEFF
	0x1012 0x41 0x3818
	0x1012 0x51 0x5838
	0x1011 0x75 0xA008
	0x1012 0x51 0x4020
	0x1170 0x04 0x0056
	0x1170 0x05 0x0056
	0x1012 0x5E 0xF000
	0x1013 0x3F 0xF000
	0x1012 0x5C 0x0FFF
	0x1012 0x54 0x0FFF
	0x1012 0x40 0x801D
	0x1012 0x41 0x4020
	0x1012 0x50 0x801D
	0x1012 0x51 0x1008
	0x1012 0x44 0x03FF
	0x1012 0x54 0xFFFD
	0x1012 0x5a 0x8022
	0x1012 0x50 0x811D
	0x1012 0x4a 0x4010
	0x1012 0x40 0x811D
	0x1012 0x51 0x3018
	EOF
}
