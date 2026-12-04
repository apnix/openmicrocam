//! MI_ISP: device, channel, output port, IQ bin (prototypes: `mi_isp.h`, written by us).

use std::ffi::CString;

use microcam_core::Rect;
use mi_sys as ffi;

use crate::{check, rect, Result, PIXEL_NV12};

/// The vendor app's IQ-bin user key: the last argument it passes to `MI_ISP_API_CmdLoadBinFile` when it loads the IQ file.
const IQ_USER_KEY: u32 = 0x4d2;

pub fn create_device(dev: u32) -> Result<()> {
    let mut a = ffi::MI_ISP_DevAttr_t { u32DevStitchMask: 1 };
    check("MI_ISP_CreateDevice", unsafe { ffi::MI_ISP_CreateDevice(dev, &mut a) })
}

pub fn destroy_device(dev: u32) -> Result<()> {
    check("MI_ISP_DestoryDevice", unsafe { ffi::MI_ISP_DestoryDevice(dev) })
}

pub fn create_channel(dev: u32, chn: u32, pad: u32) -> Result<()> {
    let mut a: ffi::MI_ISP_ChannelAttr_t = Default::default();
    a.u32SensorBindId = 1 << pad;
    check("MI_ISP_CreateChannel", unsafe { ffi::MI_ISP_CreateChannel(dev, chn, &mut a) })
}

pub fn destroy_channel(dev: u32, chn: u32) -> Result<()> {
    check("MI_ISP_DestroyChannel", unsafe { ffi::MI_ISP_DestroyChannel(dev, chn) })
}

pub fn set_chn_param(dev: u32, chn: u32, nr3d: u8) -> Result<()> {
    let mut p: ffi::MI_ISP_ChnParam_t = Default::default();
    p.eHDRType = ffi::MI_ISP_HDRType_e::E_MI_ISP_HDR_TYPE_OFF;
    p.e3DNRLevel = nr3d as u32;
    p.bMirror = 0;
    p.bFlip = 0;
    p.eRot = ffi::MI_ISP_Rotate_e::E_MI_ISP_ROTATE_NONE;
    check("MI_ISP_SetChnParam", unsafe { ffi::MI_ISP_SetChnParam(dev, chn, &mut p) })
}

pub fn start_channel(dev: u32, chn: u32) -> Result<()> {
    check("MI_ISP_StartChannel", unsafe { ffi::MI_ISP_StartChannel(dev, chn) })
}

pub fn stop_channel(dev: u32, chn: u32) -> Result<()> {
    check("MI_ISP_StopChannel", unsafe { ffi::MI_ISP_StopChannel(dev, chn) })
}

/// Output port: `crop` None = the whole input (all-zero rect, as the vendor app passes), NV12.
pub fn set_port_param(dev: u32, chn: u32, port: u32, crop: Option<Rect>) -> Result<()> {
    let mut p: ffi::MI_ISP_OutPortParam_t = Default::default();
    if let Some(c) = crop {
        p.stCropRect = rect(c);
    }
    p.ePixelFormat = PIXEL_NV12;
    check("MI_ISP_SetOutputPortParam", unsafe { ffi::MI_ISP_SetOutputPortParam(dev, chn, port, &mut p) })
}

pub fn enable_port(dev: u32, chn: u32, port: u32) -> Result<()> {
    check("MI_ISP_EnableOutputPort", unsafe { ffi::MI_ISP_EnableOutputPort(dev, chn, port) })
}

pub fn disable_port(dev: u32, chn: u32, port: u32) -> Result<()> {
    check("MI_ISP_DisableOutputPort", unsafe { ffi::MI_ISP_DisableOutputPort(dev, chn, port) })
}

pub fn input_crop(dev: u32, chn: u32) -> Result<Rect> {
    let mut r: ffi::MI_SYS_WindowRect_t = Default::default();
    check("MI_ISP_GetInputPortCrop", unsafe { ffi::MI_ISP_GetInputPortCrop(dev, chn, &mut r) })?;
    Ok(Rect { x: r.u16X as u32, y: r.u16Y as u32, w: r.u16Width as u32, h: r.u16Height as u32 })
}

pub fn load_iq_bin(dev: u32, chn: u32, path: &str) -> Result<()> {
    let c = CString::new(path).map_err(|_| crate::MiError { call: "MI_ISP_API_CmdLoadBinFile", code: -1 })?;
    // SAFETY: the library reads the path (it takes `char*` but does not write it).
    check("MI_ISP_API_CmdLoadBinFile", unsafe { ffi::MI_ISP_API_CmdLoadBinFile(dev, chn, c.as_ptr() as *mut _, IQ_USER_KEY) })
}

/// Poll the 3A until AE, AWB and AF are ready (the vendor polls up to 101 × 10 ms before loading the IQ bin).
/// `CUS3A_GetAlgoStatus` marks AF running on enable, before its first frame creates the AF handle, so once all three
/// report running we also probe `MI_ISP_AF_QueryInfo` until AF serves it. Returns how many polls it took, or None if
/// the 3A never became ready within the budget.
pub fn wait_3a_ready(dev: u32, chn: u32, polls: u32) -> Option<u32> {
    poll_3a_ready(
        polls,
        || {
            let mut st = [0u32; 3];
            // SAFETY: the library fills three words.
            unsafe { ffi::CUS3A_GetAlgoStatus(dev, chn, st.as_mut_ptr()) };
            st
        },
        || {
            let mut info = ffi::MI_ISP_AF_QUERY_INFO_TYPE_t::default();
            // SAFETY: pure 8-byte read from the AF algorithm once its handle exists.
            unsafe { ffi::MI_ISP_AF_QueryInfo(dev, chn, &mut info) == 0 }
        },
        || std::thread::sleep(std::time::Duration::from_millis(10)),
    )
}

fn poll_3a_ready(
    polls: u32,
    mut status: impl FnMut() -> [u32; 3],
    mut af_ready: impl FnMut() -> bool,
    mut sleep: impl FnMut(),
) -> Option<u32> {
    for i in 0..polls {
        if status() == [1, 1, 1] && af_ready() {
            return Some(i);
        }
        if i + 1 < polls {
            sleep();
        }
    }
    None
}

#[cfg(test)]
mod tests {
    use super::poll_3a_ready;

    #[test]
    fn waits_for_af_status_and_af_handle() {
        let states = [
            ([1, 1, 0], false), // AE+AWB running, AF not yet
            ([1, 1, 1], false), // AF marked running on enable, lazy handle still absent
            ([1, 1, 1], false), // still before first frame
            ([1, 1, 1], true),  // first frame created the AF handle
        ];
        let idx = std::cell::Cell::new(0usize);
        let mut af_probes = 0;
        let mut sleeps = 0;
        let got = poll_3a_ready(
            10,
            || {
                let i = idx.get();
                idx.set(i + 1);
                states[i].0
            },
            || {
                af_probes += 1;
                states[idx.get() - 1].1
            },
            || sleeps += 1,
        );
        assert_eq!(got, Some(3));
        assert_eq!(af_probes, 3, "AF query is skipped while CUS3A_GetAlgoStatus has AF = 0");
        assert_eq!(sleeps, 3);
    }

    #[test]
    fn returns_none_when_budget_runs_out() {
        let mut sleeps = 0;
        let got = poll_3a_ready(4, || [1, 1, 1], || false, || sleeps += 1);
        assert_eq!(got, None);
        assert_eq!(sleeps, 3);
    }

    #[test]
    fn ready_on_first_poll_does_not_sleep() {
        let mut sleeps = 0;
        let got = poll_3a_ready(10, || [1, 1, 1], || true, || sleeps += 1);
        assert_eq!(got, Some(0));
        assert_eq!(sleeps, 0);
    }
}
