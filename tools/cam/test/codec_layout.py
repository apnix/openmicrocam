#!/usr/bin/env python3
"""The codec group's seam structs: our fields against the vendor's offsets.

Usage: codec_layout.py [--check] [STRUCT ...]   prints the map of each struct (all when none), --check fails on a field
       of either side that has no partner and no reason, on a vendor offset the vendor's run contradicts, and on a word
       of the open parameter the vendor sends to the firmware that no field of ours carries.
       --check: from openmicrocam/, MICROCAM_VENDOR_LAYOUTS set, uv run --with-requirements
       tools/cam/test/requirements.txt python3 tools/cam/test/codec_layout.py --check

Our side is read from the built headers (blocks/codec/include/, the target compiler's DWARF), never typed. The vendor
side is the StarFive vpuapi layout of each struct with SigmaStar's shifts and the StarFive fields it does not have
(docs/firmware/components/mhal-vcodec.md §2.5, §7.2, §7.10, §8.2); the layouts are read from the private tree (MICROCAM_VENDOR_LAYOUTS, a directory of
sf-<Struct>.txt). A test translates a vendor struct read from emulator memory into our fields with translate().

The vendor half is confirmed by the vendor's mhal.ko under codec_world.py against StarFive's host library, which names
the register of each field (sf-regs.txt beside the layouts). A result struct (enc_out, dec_init): the firmware answers
with a distinct value in every result register, twice with other values, and each vendor offset must hold its field's
register value. An open parameter (open, wave): at the entry of the vendor's SET_PARAM build (Wave5VpuEncInitSeq) and
ENC_PIC build (Wave5VpuEncode), the build runs again from the memory and register window of the entry, once per word
of the open parameter with that word changed; the registers a field's word moves must include one StarFive writes the
field to, and a word that moves any must be carried by a field of ours or named in NOT_CARRIED; H.264 and H.265 each.
"""
import os, re, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
INC = os.path.normpath(os.path.join(HERE, '../../../kmods/microcam-mhal/blocks/codec/include'))
CC = os.environ.get('CROSS_COMPILE', 'arm-linux-gnueabihf-')

# the vendor structs: (layout file, base offset inside the struct the seam hands over, shifts [(from, by)]: from a
# StarFive offset on, the SigmaStar offset is StarFive's + by)
VENDOR = {
	# one SigmaStar word before MESearchRange; from cacheBypass on + 0x14: waveParam is 0x10 bytes longer (§7.2)
	'open': ('sf-EncOpenParam.txt', 0, [(0x34, 4), (0x3b8, 0x14)]),
	'wave': ('sf-EncWaveParam.txt', 0xa0, [(0x2c0, -4)]),	# waveParam at open +0xa0; no avcIdrPeriod (ABSENT)
	'enc_out': ('sf-EncOutputInfo.txt', 0, [(0x64, 8)]),	# reconFrame 8 bytes longer: +8 from rdPtr (§7.10)
	'dec_init': ('sf-DecInitialInfo.txt', 0, []),
	'dec_out': ('sf-DecOutputInfo.txt', 0, []),
}
# StarFive fields SigmaStar's build does not have [R the vendor's Wave5VpuEncInitSeq / Wave5VpuEncode / CreateInstance]:
# its SET_PARAM 0x130 has only the HEVC form, and rdoSkip sits at StarFive's avcIdrPeriod [I which word of +0x348…+0x35c
# is missing: avcIdrPeriod, the one no build reads]; 0x16c and 0x1b8 come from SigmaStar's words +0x460… / +0x46c, and
# +0x3a4…+0x3c8 hold SigmaStar's own words where StarFive has vuiParam and larc*; from cacheBypass to picHeightBL the
# vendor reads StarFive's fields at + 0x14, and ring_input stands where rcWeightFactor would
ABSENT = {
	'wave': 'avcIdrPeriod rcWeightParam rcWeightBuf vuiParam larcPass larcSize larcWeight',
	'open': 'rcWeightFactor',
}
# SigmaStar's own words of the open parameter and the device info, by offset (spec sections named)
SIGMASTAR = {
	# +0x3a4…+0x3c8: only CreateInstance writes them (0, 10, 20, 30, 40, 0, 0, 0, 0x20, 0x10); named by what the
	# vendor builds from them: ENC_PIC 0x128 bit 1 and the gate of 0x130, the bytes of ENC_PIC 0x130 and 0x140 (H.265),
	# the two 7-bit halves of SET_PARAM 0x1c4 (H.265) [R]
	'open': {0x34: 'sigmastar_word', 0x3a4: 'pic128_on', 0x3a8: 'pic130_b24', 0x3ac: 'pic130_b16', 0x3b0: 'pic130_b8',
		 0x3b4: 'pic130_b0', 0x3b8: 'pic140_b16', 0x3bc: 'pic140_b0', 0x3c0: 'pic140_b8', 0x3c4: 'seq1c4_lo',
		 0x3c8: 'seq1c4_hi', 0x428: 'ring_input', 0x42c: 'ring_mode', 0x44c: 'vui_on', 0x458: 'change',
		 0x460: 'change_pos', 0x468: 'reencode_w0', 0x46c: 'reencode_w1', 0x47c: 'min_still_percent',
		 0x464: 'ip_qp_delta', 0x470: 'max_i_size', 0x474: 'max_p_size', 0x478: 'max_ip_prop',
		 0x480: 'motion_sensitivity', 0x484: 'avbr_motion_resp', 0x485: 'avbr_md_down_ratio', 0x486: 'avbr_still_comp',
		 0x488: 'rc_submode', 0x490: 'gradient_level'},
	# the result words past encVclNut sit where the register table of §7.10 puts them, not at StarFive + 8 [R run]
	'enc_out': {0x94: 'r18c', 0xa4: 'r160', 0xa8: 'pic_number', 0xac: 'errorReason', 0xb0: 'warnInfo',
		    0xe4: 'frameCycle', 0xec: 'ticks', 0x110: 'prepareCycle', 0x114: 'processing', 0x118: 'EncodedCycle',
		    0x11c: 'picDistortionLow', 0x120: 'picDistortionHigh', 0x124: 'r170', 0x12c: 'r190'},
	# each region is size, address, mapping; the SRAM size before its address [R run: w5's VPU init, the vendor's
	# writes of 0x11c / 0x120, 0x124 / 0x128, 0x144, 0x148 / 0x14c, 0x150]
	'devinfo': {0x14: 'reg_phys', 0x18: 'reg_va', 0x34: 'sram_size', 0x38: 'sram_base', 0x40: 'product_code',
		    0x44: 'mode', 0x88: 'code.size', 0x8c: 'code.vpu', 0x90: 'code.va', 0x94: 'task.size', 0x98: 'task.vpu',
		    0x9c: 'task.va', 0xa0: 'temp.size', 0xa4: 'temp.vpu', 0xa8: 'temp.va', 0xdc: 'spare.size',
		    0xe0: 'spare.vpu', 0xe4: 'spare.va', 0xe8: 'blk.size', 0xec: 'blk.vpu', 0xf0: 'blk.va',
		    0xf4: 'ramlog.size', 0xf8: 'ramlog.vpu', 0xfc: 'ramlog.va', 0x144: 'vcpu_hz', 0x148: 'uart_on'},
}

# our field <- vendor struct.field; '-' on the right: ours only, with the reason after '#'
MAP = {
	'enc_cfg': '''
	width=open.picWidth height=open.picHeight bs_vpu=open.bitstreamBuffer bs_size=open.bitstreamBufferSize
	codec=open.bitstreamFormat fps_info=open.frameRateInfo fps_int=open.MESearchRangeX vbv_size=open.vbvBufferSize
	bitrate=open.bitRate rc_on=open.rcEnable cbcr_interleave=open.cbcrInterleave frame_endian=open.frameEndian
	source_endian=open.sourceEndian packed_fmt=open.packedFormat nv21=open.nv21 ring_input=open.ring_input
	ring_mode=open.ring_mode vui_on=open.vui_on change=open.change change_pos=open.change_pos
	reencode_w0=open.reencode_w0 reencode_w1=open.reencode_w1 min_still_percent=open.min_still_percent
	motion_sensitivity=open.motion_sensitivity avbr_motion_resp=open.avbr_motion_resp ip_qp_delta=open.ip_qp_delta
	max_i_size=open.max_i_size max_p_size=open.max_p_size max_ip_prop=open.max_ip_prop
	avbr_md_down_ratio=open.avbr_md_down_ratio avbr_still_comp=open.avbr_still_comp rc_submode=open.rc_submode
	gradient_level=open.gradient_level
	profile=wave.profile still_picture=wave.enStillPicture level=wave.level tier=wave.tier
	bit_depth=wave.internalBitDepth lossless=wave.losslessEnable const_intra=wave.constIntraPredFlag
	gop_preset=wave.gopPresetIdx refresh_type=wave.decodingRefreshType intra_qp=wave.intraQP initial_qp=wave.initialRcQp
	intra_period=wave.intraPeriod forced_idr_header=wave.forcedIdrHeaderEnable conf_win[0]=wave.confWinTop
	conf_win[1]=wave.confWinBot conf_win[2]=wave.confWinLeft conf_win[3]=wave.confWinRight
	indep_slice_mode=wave.independSliceMode indep_slice_arg=wave.independSliceModeArg dep_slice_mode=wave.dependSliceMode
	dep_slice_arg=wave.dependSliceModeArg refresh_mode=wave.intraRefreshMode refresh_arg=wave.intraRefreshArg
	recommend=wave.useRecommendEncParam scaling_list_on=wave.scalingListEnable cu_size_mode=wave.cuSizeMode
	tmvp=wave.tmvpEnable wpp=wave.wppEnable max_merge=wave.maxNumMerge dblk_off=wave.disableDeblk
	lf_cross_slice=wave.lfCrossSliceBoundaryEnable dblk_beta=wave.betaOffsetDiv2 dblk_alpha=wave.tcOffsetDiv2
	skip_intra_trans=wave.skipIntraTrans sao=wave.saoEnable intra_nxn=wave.intraNxNEnable bit_alloc=wave.bitAllocMode
	fixed_ratio=wave.fixedBitRatio cu_rc=wave.cuLevelRCEnable hvs_qp=wave.hvsQPEnable hvs_scale=wave.hvsQpScale
	hvs_max_delta=wave.hvsMaxDeltaQp gop=wave.gopParam roi_on=wave.roiEnable units_in_tick=wave.numUnitsInTick
	time_scale=wave.timeScale ticks_poc_diff=wave.numTicksPocDiffOne cb_qp_offset=wave.chromaCbQpOffset
	cr_qp_offset=wave.chromaCrQpOffset nr_on[0]=wave.nrYEnable nr_on[1]=wave.nrCbEnable nr_on[2]=wave.nrCrEnable
	nr_intra_w[0]=wave.nrIntraWeightY nr_intra_w[1]=wave.nrIntraWeightCb nr_intra_w[2]=wave.nrIntraWeightCr
	nr_inter_w[0]=wave.nrInterWeightY nr_inter_w[1]=wave.nrInterWeightCb nr_inter_w[2]=wave.nrInterWeightCr
	nr_est=wave.nrNoiseEstEnable nr_sigma[0]=wave.nrNoiseSigmaY nr_sigma[1]=wave.nrNoiseSigmaCb
	nr_sigma[2]=wave.nrNoiseSigmaCr long_term=wave.useLongTerm monochrome=wave.monochromeEnable
	strong_intra_smooth=wave.strongIntraSmoothEnable weight_pred=wave.weightPredEnable bg_detect=wave.bgDetectEnable
	bg_thr_diff=wave.bgThrDiff bg_thr_mean=wave.bgThrMeanDiff bg_lambda_qp=wave.bgLambdaQp bg_delta_qp=wave.bgDeltaQp
	lambda_on=wave.customLambdaEnable md_on=wave.customMDEnable pu_delta=wave.pu04DeltaRate
	pu_intra_delta=wave.pu04IntraPlanarDeltaRate cu_delta=wave.cu08IntraDeltaRate coef_clear_off=wave.coefClearDisable
	qp_min_i=wave.minQpI qp_max_i=wave.maxQpI qp_min_p=wave.minQpP qp_max_p=wave.maxQpP qp_min_b=wave.minQpB
	qp_max_b=wave.maxQpB lambda_vpu=wave.customLambdaAddr scaling_list_vpu=wave.userScalingListAddr
	rdo_skip=wave.rdoSkip
	lambda_scaling=wave.lambdaScalingEnable transform_8x8=wave.transform8x8Enable avc_slice_mode=wave.avcSliceMode
	avc_slice_arg=wave.avcSliceArg mb_refresh_mode=wave.intraMbRefreshMode mb_refresh_arg=wave.intraMbRefreshArg
	mb_rc=wave.mbLevelRcEnable entropy=wave.entropyCodingMode s2fme_off=wave.s2fmeDisable
	pix_fmt=- #the RESOLUTION id's format, kept by the wrapper outside open [I]
	crop_x=- crop_y=- #CROP: the wrapper's, inst +0x110 / +0x114
	gop_pics=- ref_mode=- ref_base=- ref_enhance=- ref_pred=- rc_mode=- #wrapper state (inst), §7.3–§7.8
	reencode=- smart_still=- smart_frames=- #inst / module parameters
	split_rows=- split_ll=- roi=- bg_src_fps=- bg_dst_fps=- map_vpu=- map_on=- #inst, §7.3, §7.8
	src_w=- src_h=- roi_used=- #inst +0x118 / +0x11c, +0x18 (§7.3)
	vui=- vui_len=- sei=- #"ven_inst_<idx>" areas, §7.12
	''',
	'enc_result': '''
	pic_type=enc_out.picType slices=enc_out.numOfSlices recon_idx=enc_out.reconFrameIndex rd=enc_out.rdPtr
	wr=enc_out.wrPtr skipped=enc_out.picSkipped n_intra=enc_out.numOfIntra n_merge=enc_out.numOfMerge
	n_skip=enc_out.numOfSkipBlock avg_qp=enc_out.avgCtuQp bytes=enc_out.encPicByte gop_idx=enc_out.encGopPicIdx
	poc=enc_out.encPicPoc src_idx=enc_out.encSrcIdx
	nut_vcl=enc_out.encVclNut pic_count=enc_out.pic_number err=enc_out.errorReason warn=enc_out.warnInfo
	cycle_frame=enc_out.frameCycle tick=enc_out.ticks cycle_prepare=enc_out.prepareCycle
	cycle_process=enc_out.processing cycle_encode=enc_out.EncodedCycle dist_lo=enc_out.picDistortionLow
	dist_hi=enc_out.picDistortionHigh
	release_src=enc_out.r18c r160=enc_out.r160 r170=enc_out.r170 r190=enc_out.r190
	r140=- #ctx_info's firmware times read 0x140 (§7.10); its place in the vendor's result is not mapped
	''',
	'dec_seq': '''
	width=dec_init.picWidth height=dec_init.picHeight fps_num=dec_init.fRateNumerator fps_den=dec_init.fRateDenominator
	crop_l=dec_init.picCropRect min_fb=dec_init.minFrameBufferCount fb_delay=dec_init.frameBufDelay
	max_sub_layers=dec_init.maxSubLayers profile=dec_init.profile level=dec_init.level tier=dec_init.tier
	interlace=dec_init.interlace max_ref_flag=dec_init.maxNumRefFrmFlag max_ref=dec_init.maxNumRefFrm
	aspect=dec_init.aspectRateInfo bitrate=dec_init.bitRate chroma_idc=dec_init.chromaFormatIDC
	luma_depth=dec_init.lumaBitdepth chroma_depth=dec_init.chromaBitdepth err=dec_init.seqInitErrReason
	warn=dec_init.warnInfo rd=dec_init.rdPtr wr=dec_init.wrPtr vui=dec_init.avcVuiInfo seq_no=dec_init.sequenceNo
	out_depth=dec_init.outputBitDepth vlc_size=dec_init.vlcBufSize param_size=dec_init.paramBufSize
	crop_t=- crop_r=- crop_b=- #the other words of picCropRect
	''',
	'w5_mem': '''
	code.vpu=devinfo.code.vpu code.va=devinfo.code.va code.size=devinfo.code.size task.vpu=devinfo.task.vpu
	task.va=devinfo.task.va task.size=devinfo.task.size temp.vpu=devinfo.temp.vpu temp.va=devinfo.temp.va
	temp.size=devinfo.temp.size spare.vpu=devinfo.spare.vpu spare.va=devinfo.spare.va spare.size=devinfo.spare.size
	blk.vpu=devinfo.blk.vpu blk.va=devinfo.blk.va blk.size=devinfo.blk.size ramlog.vpu=devinfo.ramlog.vpu
	ramlog.va=devinfo.ramlog.va ramlog.size=devinfo.ramlog.size sram_base=devinfo.sram_base sram_size=devinfo.sram_size
	vcpu_hz=devinfo.vcpu_hz mode=devinfo.mode
	task_count=- task_size=- vlc_size=- cinfo_size=- features=- uart_div=- #constants or preset values (§2.5, §4.2)
	''',
}
# vendor fields no struct of ours carries, with the reason
NOT_CARRIED = {
	'devinfo': 'reg_phys reg_va product_code uart_on # w5 owns the window and the product code (w5_info); core the UART'
		   ' flag (fw_log_ctrl), which it turns into uart_div',
	'open': 'EncStdParam srcFormat outputFormat pic128_on pic130_b24 pic130_b16 pic130_b8 pic130_b0 pic140_b16 pic140_b0'
		' pic140_b8 seq1c4_lo seq1c4_hi ringBufferEnable linear2TiledEnable linear2TiledMode MESearchRangeY rcGopIQpOffsetEn rcGopIQpOffset'
		' MESearchRange frameSkipDisable gopSize idrInterval meBlkMode sliceMode intraRefreshNum'
		' ConscIntraRefreshEnable userQpMax maxIntraSize userMaxDeltaQp userMinDeltaQp userQpMin MEUseZeroPmv'
		' intraCostWeight rcIntraQp userGamma rcIntervalMode mbInterval bitRateBL rcInitDelay cacheBypass'
		' cbcrOrder streamEndian bwbEnable lineBufIntEn srcBitDepth coreIdx enablePTS lowLatencyMode'
		' enableNonRefFbcWrite picWidthBL picHeightBL sourceBufCount streamBufCount streamBufSize # the union is waveParam (wave); srcFormat / outputFormat follow from'
		' pix_fmt; the pic* / seq1c4 words are constants of CreateInstance, which w5enc writes as such; the rest no MHAL'
		' id sets: they keep their defaults, and the open check\'s rules on them cannot be reached',
	'wave': 'svcEnable svcMode lumaDcQpOffset chromaDcQpOffset chromaAcQpOffset ' + ' '.join(f'pu{n:02d}DeltaRate pu{n:02d}IntraPlanarDeltaRate pu{n:02d}IntraDcDeltaRate pu{n:02d}IntraAngleDeltaRate'
			 for n in (4, 8, 16, 32)) + ' ' + ' '.join(f'cu{n:02d}{k}DeltaRate' for n in (8, 16, 32)
			 for k in ('Intra', 'Inter', 'Merge')) + ' # pu_delta / pu_intra_delta / cu_delta, in the vendor order; svc* and the DC / AC offsets no MHAL id'
			 ' sets',
	'dec_init': 'mp4DataPartitionEnable mp4ReversibleVlcEnable mp4ShortVideoHeader h263AnnexJEnable normalSliceSize'
		    ' worstSliceSize constraint_set_flag direct8x8Flag vc1Psf isExtSAR thoScaleInfo vp8ScaleInfo mp2LowDelay'
		    ' mp2DispVerSize mp2DispHorSize userDataHeader userDataNum userDataSize userDataBufFull mp2BardataInfo'
		    ' spatialSvcEnable spatialSvcMode # other standards and options this decoder (AVC / HEVC, §4.5) leaves'
		    ' unset; mhal passes none of them on (§8.2)',
	'enc_out': 'bitstreamBuffer bitstreamSize bitstreamWrapAround reconFrame mbInfo mvInfo sliceInfo pts cyclePerTick'
		   ' isSvcLayerEL encPrepareStartTick encPrepareEndTick encProcessingStartTick encProcessingEndTick'
		   ' encEncodeStartTick encEncodeEndTick # not passed on, or in tick[] (§7.10)',
}


def vendor_fields(name):
	"""{field: offset} of a vendor struct as the SigmaStar build lays it out."""
	if name == 'devinfo':
		return {v: k for k, v in SIGMASTAR['devinfo'].items()}
	fn, base, shift = VENDOR[name]
	d = os.environ.get('MICROCAM_VENDOR_LAYOUTS')
	if not d:
		sys.exit('codec_layout: MICROCAM_VENDOR_LAYOUTS=<directory of sf-<Struct>.txt> is not set')
	out = {}
	for line in open(os.path.join(d, fn)):
		p = line.split()
		if len(p) < 3 or not p[0].startswith('0x') or p[2].startswith(('#', '?')):
			continue
		off = int(p[0], 16)
		f = re.sub(r'\[.*', '', p[2])
		if f in ABSENT.get(name, '').split():
			continue
		off += next((by for at, by in reversed(shift) if off >= at), 0)
		out.setdefault(f, base + off)
	if name == 'enc_out':
		for f in ('releaseSrcFlag', 'encNumNut', 'encPicCnt', 'errorReason', 'warnInfo', 'picDistortionLow',
			  'picDistortionHigh', 'frameCycle', 'prepareCycle', 'processing', 'EncodedCycle') + tuple(f for f in list(out) if f.startswith('enc') and f.endswith('Tick')):
			out.pop(f, None)
	for off, f in SIGMASTAR.get(name, {}).items():
		out[f] = base + off
	return out


def ours():
	"""{struct: {field: (offset, size)}} from the headers built with the target compiler."""
	shim = tempfile.mkdtemp()
	os.makedirs(os.path.join(shim, 'linux'))
	open(os.path.join(shim, 'linux/types.h'), 'w').write(
		'typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32;'
		'typedef unsigned long long u64; typedef signed int s32; typedef _Bool bool;'
		'typedef unsigned int size_t; typedef int ssize_t;\n')
	src = os.path.join(shim, 'l.c')
	open(src, 'w').write(''.join(f'#include "{h}"\n' for h in ('codec.h', 'w5.h', 'w5enc.h', 'w5dec.h', 'venc_cfg.h'))
			     + ''.join(f'struct {s} *keep_{s};\n' for s in MAP))
	obj = os.path.join(shim, 'l.o')
	subprocess.run([CC + 'gcc', '-c', '-g', '-O0', '-std=gnu89', '-march=armv7-a', '-mfloat-abi=soft', '-nostdinc', '-I', shim,
			'-I', INC, '-o', obj, src], check=True)
	dump = subprocess.run([CC + 'readelf', '--debug-dump=info', obj], capture_output=True, text=True,
			      env=dict(os.environ, LC_ALL='C')).stdout
	res, cur, depth = {}, None, {}
	for m in re.finditer(r'<(\d+)><[0-9a-f]+>: Abbrev Number: \d+ \((DW_TAG_\w+)\)((?:\n(?!\s*<\d+><).*)*)', dump):
		lvl, tag, body = int(m.group(1)), m.group(2), m.group(3)
		name = re.search(r'DW_AT_name\s*:\s*(?:\(.*?\): )?(\w+)', body)
		if tag == 'DW_TAG_structure_type' and lvl == 1 and name and name.group(1) in MAP:
			cur = name.group(1); res[cur] = {}
		elif tag == 'DW_TAG_structure_type' and lvl == 1:
			cur = None
		elif tag == 'DW_TAG_member' and lvl == 2 and cur and name:
			loc = re.search(r'DW_AT_data_member_location\s*:\s*(\d+)', body)
			res[cur][name.group(1)] = int(loc.group(1))
	return res


def field_off(our, path):
	"""our offset of 'a', 'a[2]' or 'a.b' (w5_region members are vpu 0, va 8, size 12)."""
	m = re.fullmatch(r'(\w+)(?:\[(\d+)\])?(?:\.(\w+))?', path)
	base = our[m.group(1)]
	if m.group(2):
		base += 4 * int(m.group(2))
	if m.group(3):
		base += {'vpu': 0, 'va': 8, 'size': 12}[m.group(3)]
	return base


def pairs(struct):
	"""[(our field, our offset, vendor struct, vendor field, vendor offset or None)]"""
	our = ours()[struct]
	out = []
	for tok in re.sub(r'#[^\n]*', '', MAP[struct]).split():
		f, v = tok.split('=')
		if v == '-':
			out.append((f, field_off(our, f), None, None, None))
			continue
		vs, vf = v.split('.', 1)
		out.append((f, field_off(our, f), vs, vf, vendor_fields(vs).get(vf)))
	return out


def translate(struct, read32):
	"""{our field: value} of a vendor struct, read32(vendor struct, offset) reading the emulator's memory."""
	return {f: read32(vs, vo) for f, _, vs, _, vo in pairs(struct) if vs}


def sf_regs():
	"""StarFive's register of each field: ({(struct, field): {(command, register)}}, {(struct, field): (reg, shift, mask)})."""
	ins, outs = {}, {}
	for line in open(os.path.join(os.environ['MICROCAM_VENDOR_LAYOUTS'], 'sf-regs.txt')):
		p = line.split('#')[0].split()
		if p and p[0] == 'in':
			ins.setdefault((p[1], p[2]), set()).update((int(p[3], 16), int(r, 16)) for r in p[4:])
		elif p and p[0] == 'out':
			outs[(p[1], p[2])] = (int(p[3], 16), int(p[4]), int(p[5], 16))
	return ins, outs


# SigmaStar names of result words, the StarFive field that is their register's (or the register itself, rNNN)
SF_NAME = {('enc_out', 'pic_number'): 'encPicCnt', ('enc_out', 'ticks'): 'encHostCmdTick'}
# result fields SigmaStar's firmware answers in another register than StarFive's: (register, shift, mask) [R the vendor's
# Wave5VpuDecGetSeqInfo]
SS_OUT = {('dec_init', 'maxSubLayers'): (0x120, 21, 0x7)}
# StarFive's cycle counts: (end tick, start tick) times cyclePerTick (Wave5VpuEncGetResult, the first frame)
SF_CYCLES = {'frameCycle': (0x1d0, 0x1b8), 'prepareCycle': (0x1c0, 0x1bc), 'processing': (0x1c8, 0x1c4),
	     'EncodedCycle': (0x1d0, 0x1cc)}
# the answers the host checks: success (planting 2: failure), and the encoder's reconstructed index (into the frame pool)
HELD = {'enc_out': {0x1dc: (1, 1, 0), 0x12c: (1, 0, 1)}, 'dec_init': {0x1dc: (1, 1, 0)}}
ERR_REG = 0x1d8		# the error reason, read only on failure
PAINT = 0xa5a5a5a5


def planted(st, n):
	"""The firmware's result registers, a distinct value in each (n = 0, 1; 2 is 0 with the failure)."""
	held = HELD[st]
	return {r: held[r][n] if r in held else (r * (0x9e37, 0x7f4b)[n % 2] & 0xffff) << 16 | (r, r ^ 0xff)[n % 2]
		for r in range(0x114, 0x200, 4)}


def at_return(w, fn, take):
	"""take(u, entry args) at the return of the vendor's fn, the first call only."""
	from unicorn import UC_HOOK_CODE
	from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_R0, UC_ARM_REG_R1
	got = []

	def entry(u, addr, size, _):
		if got:
			return
		lr = u.reg_read(UC_ARM_REG_LR)
		if lr & ~1 == w._tramp & ~1:
			lr = w._frames[-1][1]
		got.append([u.reg_read(UC_ARM_REG_R0), u.reg_read(UC_ARM_REG_R1)])
		w.u.hook_add(UC_HOOK_CODE, lambda u, a, s, _: len(got) == 1 and got.append(take(u, got[0])),
			     begin=lr & ~1, end=lr & ~1)
	w.u.hook_add(UC_HOOK_CODE, entry, begin=w.ko.syms[fn] & ~1, end=w.ko.syms[fn] & ~1)
	return got


def run_outputs():
	"""{struct: {vendor offset: (value of planting 0, of planting 1)}} of enc_out and dec_init, read where the vendor's
	VPU_EncGetOutputInfo / VPU_DecCompleteSeqInit return."""
	import codec_world as cw
	words = {}
	def take(st):
		def t(u, a):
			return w.ko.read(a[1], 0x140)
		return t

	def paint(fn):
		from unicorn import UC_HOOK_CODE
		from unicorn.arm_const import UC_ARM_REG_R1
		w.u.hook_add(UC_HOOK_CODE, lambda u, a, sz, _: w.ko.write(u.reg_read(UC_ARM_REG_R1), struct.pack('<I', PAINT) * 0x50),
			     begin=w.ko.syms[fn] & ~1, end=w.ko.syms[fn] & ~1)
	for n in (0, 1, 2):
		w = cw.World(); cw.probe(w)
		s = cw.Step(w)
		dev, inst = cw.enc_open(w, s, 'MHAL_MFE_', 0, 1920, 1088)
		s('MHAL_MFE_SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
		bufs = (w.mma_alloc('mi_in', 1920 * 1088 * 3 // 2), w.mma_alloc('mi_bs', 0x100000), w.mma_alloc('imi_sram', cw.SRAM_SIZE))
		s('MHAL_MFE_EncodeOneFrame', inst, cw.enc_input(bufs, 0, 1920, 1088))
		w.raise_irq(0x100, (w.inst_index(),))
		w.script[(0x4000, 2)] = [planted('enc_out', n)]
		paint('VPU_EncGetOutputInfo')
		got = at_return(w, 'VPU_EncGetOutputInfo', take('enc_out'))
		try:
			s('MHAL_MFE_EncodeFrameDone', inst, bytes(0x58), expect=None)
		except RuntimeError:
			pass				# what the planted result does after the read is not this check's
		words.setdefault('enc_out', []).append(got[1])

		w = cw.World(); cw.probe(w)
		s = cw.Step(w)
		dev = cw.dec_dev(w, s)
		instp = w.ko.alloc(bytes(4))
		s('MHAL_VDEC_CreateInstance', dev, 0, instp)
		inst = w.ko.u32(instp)
		es = w.mma_alloc('vdec_es', 0x200000)
		s('MHAL_VDEC_StreamOn', inst, cw.vstruct(0x40, 2, 0, 0, es, 0, 0x200000, 0, 0, 0, 0, 0, 0, 4, 3, 0))
		s('MHAL_VDEC_SetBSRdPtr', inst, es, 1)
		s('MHAL_VDEC_UpdateBSBuffer', inst, 0x1000)
		s('MHAL_VDEC_SeqInit', inst, cw.vstruct(0x68, 2))
		w.raise_irq(0x40, (w.inst_index(),))
		w.script[(0x4000, 2)] = [planted('dec_init', n)]
		paint('VPU_DecCompleteSeqInit')
		got = at_return(w, 'VPU_DecCompleteSeqInit', take('dec_init'))
		try:
			s('MHAL_VDEC_CompletSeqInit', inst, cw.vstruct(0x68, 2), expect=None)
		except RuntimeError:
			pass				# what the planted sequence does after the read is not this check's
		words.setdefault('dec_init', []).append(got[1])
	return {st: {o: tuple(struct.unpack_from('<I', b, o)[0] for b in bs) for o in range(0, 0x140, 4)}
		for st, bs in words.items()}


def check_outputs(st, words):
	"""[(our field, vendor field, offset, verdict)] for a result struct."""
	_, outs = sf_regs()
	regs = [planted(st, n) for n in (0, 1, 2)]
	cpt = 32768		# cyclePerTick, the vendor's VPU_EncOpen sets it [R run: the counts are tick differences times it]
	expect = {}
	for f, _, vs, vf, vo in pairs({'enc_out': 'enc_result', 'dec_init': 'dec_seq'}[st]):
		if vs is None:
			continue
		sf = SF_NAME.get((st, vf), vf)
		src = SS_OUT.get((st, vf)) or outs.get((st, sf)) or outs.get((st, sf + '.left'))
		if not src and re.fullmatch(r'r[0-9a-f]{3}', vf):
			src = (int(vf[1:], 16), 0, 0xffffffff)
		if src:
			val = tuple(regs[2 if src[0] == ERR_REG else n][src[0]] >> src[1] & src[2] for n in (0, 1))
		elif st == 'enc_out' and vf in SF_CYCLES:
			e, b = SF_CYCLES[vf]
			val = tuple((regs[n][e] - regs[n][b]) * cpt & 0xffffffff for n in (0, 1))
		else:
			val = None
		expect[f] = (vf, vo, val, src and src[0] == ERR_REG)
	out = []
	for f, (vf, vo, val, err) in expect.items():
		got = words[vo][2] if err else words[vo][:2]
		got = (got,) * 2 if err else got
		if val is None:
			out.append((f, vf, vo, 'no register source in StarFive\'s result read' +
				    ('; the vendor leaves it unwritten' if got == (PAINT, PAINT) else '')))
			continue
		if got == (PAINT, PAINT):
			out.append((f, vf, vo, 'not written by the vendor\'s read'))
		elif got != val:
			src = [hex(r) for r in range(0x114, 0x200, 4) if tuple(regs[n][r] for n in (0, 1)) == got]
			if err:
				got = (got[0], got[0])
			out.append((f, vf, vo, f'MISMATCH: holds {got[0]:#x} / {got[1]:#x}' + (f' (register {src[0]})' if src else '')))
		else:
			alike = [g for g, (_, _, v, _) in expect.items() if g != f and v == val]
			out.append((f, vf, vo, 'ok' + (f', not told apart from {alike}' if alike else '')))
	return out


def run_inputs():
	"""{codec: {vendor offset in open: {(command, register) the change of that word moves}}}, the vendor's run."""
	import codec_world as cw
	from koload import HEAP, IMAGE
	from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_SP
	from unicorn import UC_HOOK_CODE
	# every word, and the byte fields: a word the vendor sends that no field of ours carries is a gap of ours
	offs = sorted(set(range(0, 0x498, 4)) | {vo for _, _, vs, _, vo in pairs('enc_cfg') if vs in ('open', 'wave') and vo is not None})
	res = {}
	for codec in (0, 1):
		w = cw.World(); cw.probe(w)
		u = w.u
		moved = res[codec] = {}
		state = {}
		unstable = res.setdefault('unstable', set())

		def rerun(fn, args, patch=None):
			"""fn(args) once more inside its own entry, on a stack below, from the memory of the entry with patch
			(address, word) written; the commands it issued."""
			for a, b in state['mem']:
				u.mem_write(a, b)
			if patch:
				w.ko.write(patch[0], struct.pack('<I', patch[1]))
			ctx = u.context_save()
			n = len(w.log)
			sp = (u.reg_read(UC_ARM_REG_SP) - 0x800) & ~7
			for r, v in zip((UC_ARM_REG_R0, UC_ARM_REG_R1), args):
				u.reg_write(r, v)
			u.reg_write(UC_ARM_REG_SP, sp)
			u.reg_write(UC_ARM_REG_LR, cw.RET | 1)
			try:
				u.emu_start(w.ko.syms[fn] | 1, cw.RET, count=4_000_000)
			finally:
				u.context_restore(ctx)
			cmds, seen = {}, {}
			for e in w.log[n:]:
				if e[0] == 'cmd':
					k = (e[2], e[3], seen.setdefault((e[2], e[3]), 0))
					seen[(e[2], e[3])] += 1
					cmds[k] = e[6]
			del w.log[n:]
			return cmds

		def flips(fn):
			def h(uc, addr, size, _):
				if fn in state:
					return
				args = [uc.reg_read(UC_ARM_REG_R0), uc.reg_read(UC_ARM_REG_R1)]
				# the vendor's EncInfo (CodecInst +0x20) points to the open parameter, no copy [R Wave5VpuEncInitSeq]
				o = w.ko.u32(w.ko.u32(args[0] + 0x20))
				state[fn] = 1
				# a rerun starts from the module's memory and the host register window at the entry: a register
				# a command does not write holds the last command's value
				state['mem'] = [(a, bytes(uc.mem_read(a, n))) for a, n in
						((IMAGE, w.ko.stubs - IMAGE), (HEAP, w.ko.hp - HEAP), (cw.VPU_VA, 0x800))]
				base = rerun(fn, args)

				def diff(a_, b_):
					return {(k[0], 0x100 + 4 * i) for k in set(a_) | set(b_) for i in range(64)
						if a_.get(k) is None or b_.get(k) is None or a_[k][i] != b_[k][i]}
				again = rerun(fn, args)
				if set(again) != set(base):
					state['error'] = f'{fn} issues other commands when run again'
					return
				unstable.update(diff(base, again))	# what changes from one run to the next by itself
				for vo in offs:
					got = rerun(fn, args, (o + vo, w.ko.u32(o + vo) ^ 1))
					d = diff(base, got) - unstable
					if d:
						moved.setdefault(vo, set()).update(d)
				for a, b in state['mem']:
					uc.mem_write(a, b)
			return h
		for fn in ('Wave5VpuEncInitSeq', 'Wave5VpuEncode'):
			u.hook_add(UC_HOOK_CODE, flips(fn), begin=w.ko.syms[fn] & ~1, end=w.ko.syms[fn] & ~1)
		pre = ('MHAL_MFE_', 'MHAL_MHE_')[codec]
		s = cw.Step(w)
		dev, inst = cw.enc_open(w, s, pre, codec, 1920, 1088)
		s(pre + 'SetParam', inst, 0x80030004, cw.vstruct(0x100, 1))
		bufs = (w.mma_alloc('mi_in', 1920 * 1088 * 3 // 2), w.mma_alloc('mi_bs', 0x100000), w.mma_alloc('imi_sram', cw.SRAM_SIZE))
		s(pre + 'EncodeOneFrame', inst, cw.enc_input(bufs, 0, 1920, 1088))
		if 'error' in state or 'Wave5VpuEncode' not in state:
			sys.exit('codec_layout: ' + state.get('error', 'the vendor run did not reach Wave5VpuEncode'))
	return res


def covered():
	"""The open words a field of ours or a reason of NOT_CARRIED covers: each vendor field up to the next one."""
	fs = sorted({(o, f) for vs in ('open', 'wave') for f, o in vendor_fields(vs).items() if f != 'EncStdParam'})
	used = {vf for _, _, vs, vf, _ in pairs('enc_cfg') if vs}
	used |= {f for vs in ('open', 'wave') for f in NOT_CARRIED[vs].split('#')[0].split()}
	return {w for i, (o, f) in enumerate(fs) if f in used
		for w in range(o & ~3, fs[i + 1][0] if i + 1 < len(fs) else o + 4, 4)} | {o & ~3 for o, f in fs if f in used}


def check_inputs(moved):
	"""[(our field, vendor field, offset, verdict)] for the open parameter, then the words no field of ours carries."""
	ins, _ = sf_regs()
	out = []
	for f, _, vs, vf, vo in pairs('enc_cfg'):
		if vs is None:
			continue
		got = moved[0].get(vo, set()) | moved[1].get(vo, set())
		want = ins.get((vs, vf), set())
		regs = ' '.join(f'{c:#x}:{r:#x}' for c, r in sorted(got))
		if not want:
			out.append((f, vf, vo, f'no register in StarFive\'s builds; moves {regs or "nothing"}'))
		elif got & want:
			out.append((f, vf, vo, 'ok'))
		elif not got:
			out.append((f, vf, vo, 'moves nothing in this run (StarFive: ' +
				    ' '.join(f'{c:#x}:{r:#x}' for c, r in sorted(want)) + ')'))
		else:
			out.append((f, vf, vo, f'MISMATCH: moves {regs}, StarFive writes it to ' +
				    ' '.join(f'{c:#x}:{r:#x}' for c, r in sorted(want))))
	cov = covered()
	for vo in sorted(set(moved[0]) | set(moved[1])):
		if vo % 4 == 0 and vo not in cov:
			regs = ' '.join(f'{c:#x}:{r:#x}' for c, r in sorted(moved[0].get(vo, set()) | moved[1].get(vo, set())))
			out.append(('-', '-', vo, f'UNCARRIED: the vendor sends it ({regs}), no field of ours carries it'))
	return out


def vendor_half():
	"""Prints the vendor's run against each vendor offset; returns the number of contradictions."""
	sys.path.insert(0, HERE)
	words = run_outputs()
	rows = [('enc_result', r) for r in check_outputs('enc_out', words['enc_out'])]
	rows += [('dec_seq', r) for r in check_outputs('dec_init', words['dec_init'])]
	moved = run_inputs()
	rows += [('enc_cfg', r) for r in check_inputs(moved)]
	bad = 0
	for s, (f, vf, vo, verdict) in rows:
		print(f'  {s:10} {f:22} {vf:28} {vo:#06x}  {verdict}')
		bad += verdict.startswith(('MISMATCH', 'UNCARRIED'))
	n = {}
	for _, (*_, v) in rows:
		k = v.split(':')[0].split(',')[0].split(';')[0].split(' (')[0]
		n[k] = n.get(k, 0) + 1
	print('vendor half: ' + ', '.join(f'{k} {c}' for k, c in sorted(n.items())) + '; registers a build changes by itself, '
	      'not compared: ' + (' '.join(f'{c:#x}:{r:#x}' for c, r in sorted(moved['unstable'])) or 'none'))
	return bad


def main(argv):
	check = '--check' in argv
	want = [a for a in argv if not a.startswith('-')] or list(MAP)
	bad = 0
	our_all = ours()
	for s in want:
		ps = pairs(s)
		print(f'== {s}')
		for f, fo, vs, vf, vo in ps:
			print(f'  {f:24} {fo:#06x}  <- ' + (f'{vs}.{vf} {vo:#06x}' if vo is not None else
							      (f'{vs}.{vf} NOT IN THE VENDOR LAYOUT' if vs else 'ours only')))
			bad += vs is not None and vo is None
		named = {re.match(r'\w+', f).group(0) for f, *_ in ps}
		for f in our_all[s]:
			if f not in named:
				print(f'  {f:24} NO PARTNER AND NO REASON'); bad += 1
		for vs in sorted({p[2] for p in ps if p[2]}):
			used = {p[3] for p in ps if p[2] == vs}
			skip = set(NOT_CARRIED.get(vs, '').split('#')[0].split())
			for vf in vendor_fields(vs):
				if vf not in used and vf not in skip and vf != 'sigmastar_word':
					print(f'  vendor {vs}.{vf} carried by no field of {s}')
	if check:
		print('== the vendor\'s run')
		mism = vendor_half()
	if check and (bad or mism):
		sys.exit(f'codec_layout: {bad} field(s) without a partner, {mism} vendor offset(s) contradicted')


if __name__ == '__main__':
	main(sys.argv[1:])
