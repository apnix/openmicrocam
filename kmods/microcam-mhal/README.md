# microcam-mhal — how to add a hardware block

`microcam-mhal` builds one kernel module (`mhal.ko`) for the YIZHAN 4K microscope camera
(SigmaStar SSC8836 / Mercury6). The module frame lives in `include/mhal/` and `core/`; each
hardware block lives in its own directory under `blocks/<block>/` so parallel authors do not
edit any shared file.

## 1. Where a block's sources go

Create `blocks/<block>/` with:
- `<block>.c` (and any private headers / `.c` files). Do **not** add `MODULE_LICENSE` or
  `module_init` / `module_exit` in block files — `core/module.c` owns them for `mhal.ko`.
- `block.mk`: one line that appends the block's objects to `mhal-blocks-y`, e.g.:
  ```makefile
  mhal-blocks-y += blocks/<block>/<block>.o
  ```
  The top-level `Kbuild` auto-includes `blocks/*/block.mk`; never edit `Kbuild`.

`kmods/build-ko.sh kmods/microcam-mhal` builds the whole module with your block in it.

## 2. Using the frame (single ownership)

Include headers from `include/mhal/`:
- `<mhal/core.h>`: RIU helpers (`mhal_riu_ptr`, `mhal_riu_direct`), platform kernel externs
  (`msys_get_sysfs_class`, `get_core_voltage`, `Chip_MIU_to_Phys`, etc.), direct init/exit
  prototypes, and `#undef memset` (the target 4.9.227 kernel exports `memset`, not ARM
  `__memzero`; `core/module.c` also provides a fallback `__memzero` for inline kernel helpers).
- `<mhal/dt.h>`: device-tree lookups, IRQ/reg reads, and clock enable/disable helpers on
  standard Linux 4.9 OF/CCF APIs.
- `<mhal/dev.h>`: misc + sysfs-twin (`mhal_misc_dev_register`) and cdev/sysfs
  (`mhal_chr_dev_register`) helpers. Register only your own block's devices inside its own
  init/probe function so each device has one owner.
- `<mhal/isrcb.h>`: shared 60x8 interrupt-callback registry (`ISRCB_*` / `mhal_irq_cb_*`).
- `<mhal/imi_heap.h>`: 128 KiB IMI offset allocator (`ImiHeapMalloc/Free/QueryMaxFree`).
- `<mhal/params.h>`: all 33 module parameters, already declared in `core/params/<block>.c`
  under their vendor `__param` names. Read `mhal_param_*` directly; do **not** declare
  `module_param*` in your block.

Init/exit hooks:
- Direct hooks (`mhal-core.md` §3.2–§3.3): define the exact strong symbol (e.g.
  `DrvJPDModuleInit`); `core/module.c` calls it.
- String-looked-up hooks (`drv_venc_init`, `DRV_LDC_Init_KernelModule`, `_DrvGeModuleInit`,
  `_DrvMipiTxCsiModuleInit`, `RgnSysfsInit`, `DRV_DIVP_PROC_Init` and their exits): export
  the symbol with `EXPORT_SYMBOL(...)`.
- Exports: use `EXPORT_SYMBOL(...)` (not `_GPL`) for every vendor-exported symbol in
  `mhal-core.md` §2.4 so `__ksymtab` matches the vendor ABI.

## 3. Emulator compare test (no shared-file edits)

Put your block's fast unit compare test in `tools/cam/test/mhal_<block>_compare.py` (see
`tools/cam/test/mhal_ipu_compare.py` as the reference).

Import `MhalEmu` from `tools/cam/test/mhal_emu.py`. Pass block-specific pieces at construction
time instead of editing `mhal_emu.py` or `koload.py`:
- **Register model**: RIU (`0x1F000000` / VA `0xFD000000`, 8 MiB) is mapped by default. Add
  any extra physical MMIO window via `extra_mmio=[(phys, size, va)]`. Attach stateful hardware
  behavior (polling delays, W1C status bits, trigger-write snapshots) via `env.on_mmio_read`
  and `env.on_mmio_write`.
- **Imports**: standard kernel, OF, CCF, mutex/spinlock, device, and CamOs stubs are built in.
  Supply any extra import handlers or data symbols via `extra_handlers={...}` and
  `extra_data={...}`.
- **Device tree**: pass `dt={compat: {prop: val, ...}}` (merged over the board's default
  media DT table).
- **Events (deferred)**: `request_threaded_irq` / `CamOsIrqRequest` and `queue_work_on` record
  handlers without running them inline. Drive them explicitly from your test with
  `env.fire_irq(irq)` and `env.run_work()` so waits, timeouts, and DMA ordering are tested.
  A fired handler, or a call through `env.call_in_irq(fn, args)`, runs in interrupt context:
  `env.irq_sleeps` lists the calls it made that may sleep (a mutex, a sleep, a semaphore down).

Compare identical calls, inputs, and initial register states on the vendor `mhal.ko` and on
the built `mhal.ko`, checking return values, output buffers, final register state, and
hardware-dictated trigger/ordering sequences.
