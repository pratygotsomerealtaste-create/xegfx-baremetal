# XeGfx bare-metal bring-up guide (for the macOS-side agent)

Goal: run the **VM XeGfx stack** (passive `XeGfx.kext` 0.0.49 shim +
`XeGfxIntelFB` 0.21 + `XeGfxAccel` 0.9 + `XeGfxAGDC` 0.1.1) on this
machine's macOS install (APFS p4), publishing the framebuffer on the
live GOP aperture. This is **not** the WhateverXe stack — do not load
WhateverXe/NootedGreen at the same time as the XeGfx stages.

## Files you need (already on this USB)

ESP (`/Volumes/EFI` in macOS):

- `EFI/OC/config-xegfx.plist` — the XeGfx ESP config. Activate it
  **only after** the installer has built the AuxKC (step 3 below):
  `cp /Volumes/EFI/EFI/OC/config-xegfx.plist /Volumes/EFI/EFI/OC/config.plist`
  - boot-args: base set only (`keepsyms=1 -no_compat_check -v debug=0x100 … msgbuf=8388608`), no `-wex-*` args
  - Kernel.Add: WhateverXe **disabled**, NootedGreen **disabled** (XeGfx loads from the AuxKC, not OpenCore)
- `EFI/xegfx/xegfx-stage.tar.gz` (74 MB) — payload: kexts, `userland/NVMTLDriver.bundle` + `nvmtl/`, `bin/mtlprobe|mtlbench`, scripts
- `EFI/xegfx/install-xegfx-baremetal.sh`, `EFI/xegfx/xegfx-baremetal-README.txt`
- Rollback configs on the same ESP: `config-nootedgreen.plist` (install/display config),
  `config.plist.pre-xegfx-*` (previous active config backup)

## Sequence

### 1. Boot macOS with a working display

Boot the USB OpenCore with the **NootedGreen install config** active
(`config-nootedgreen.plist` → `config.plist` on the ESP). You need a
visible Terminal for steps 2–3. Expected: login screen via NootedGreen.

### 2. Run the installer (from the ESP tarball)

```sh
diskutil mount disk0s1
sudo tar -xzf /Volumes/EFI/EFI/xegfx/xegfx-stage.tar.gz -C /tmp
sudo bash /Volumes/EFI/EFI/xegfx/install-xegfx-baremetal.sh
```

It copies kexts to `/Library/Extensions`, userland to
`/Library/GPUBundles`, the boot script to `/Library/XeGfx`, installs
the `org.local.xegfx-boot` LaunchDaemon, and builds the AuxKC
(`kmutil create` + `kcditto`). Old collection backed up under
`/Library/XeGfx/backup-*`. It refuses a base that still exports
`NMXAccel` (folded 0.0.48) — if refused, rebuild the stage from
`/path/to/MACOSVM/vendor/WTLIntelGfx/tools/build-macos-stage.sh` on macOS.

Verify before reboot:

```sh
kextstat | grep -i watchthelight        # XeGfx base loaded from AuxKC
sudo kmutil inspect | grep -i xegfx     # AuxKC contents
```

Never `kmutil load -p` these kexts — AuxKC-external loads fail Code=27 by design.

### 3. Activate the XeGfx ESP config and reboot

```sh
sudo cp /Volumes/EFI/EFI/OC/config-xegfx.plist /Volumes/EFI/EFI/OC/config.plist
sudo diskutil unmount /Volumes/EFI
sudo reboot
```

### 4. Boot script stages 1–7 — what to expect

`/Library/XeGfx/xegfx-boot.sh` runs at boot (LaunchDaemon), logging to
`/Library/XeGfx/boot.log`. Guards first: it **refuses to run stages if
NootedGreen is driving** (ngreen boot-args/kext) or if
`/Library/XeGfx/autostart-off` exists. Then:

- **Stage 2 (read-only probe)**: dumps `XeGfxResident` console/probe
  state (PLANE_SURF/STRIDE/CTL, GGTT PTE, BAR0). No MMIO writes.
  Expect `results s2 = 1`.
- **Stages 3–7** (mutating, one `sysctl -w debug.xegfx_stage=$s` each;
  script polls `debug.xegfx_running` up to 150 s per stage, then logs
  `stage$s waited=<t>s running=… progress=…` and checks
  `debug.xegfx_results[s] == 1`). Any failure → `off`: writes
  `autostart-off`, exits. FB move is reported as `xegfx-fbmove` in ioreg.
- **AGDC/K5**: `debug.xegfx_agdc=1`, then `debug.xegfx_agdc_k5=1` (must stay 1).
- **Publish**: `debug.xeintelfbfb=1`; script waits ≤2 min for
  `display0` on `XeGfxIntelFramebuffer`. Clears `xeintelfb-starts` nvram.
- **Accel**: `debug.nvaccelfb=1` then `=3` (must read back 1), then
  `debug.nvaccel_iop=1`. State snapshot → `/Library/XeGfx/state-before-restart.txt`.
- **WindowServer restart** with crash-loop guard
  (`/Library/XeGfx/guard.sh`): denies WindowServer the Intel GPU if it
  keeps restarting (writes `-WindowServer` to `nvmtl-allow.txt`).

Success = login screen on the panel at native 2880×1800 (loader/GOP
aperture scanout via XeGfxIntelFB), Metal accel armed.

## If it hangs or freezes at a stage

Read `/Library/XeGfx/boot.log` first — the last `--- stage N ---` plus
the `stageN waited=… running=… progress=…` line tells you where:

- **Stuck with `running=1` past 150 s**: driver-side stage hung
  (progress value shows how far it got). Hard-reboot, boot the
  NootedGreen config, read boot.log, then remove the autostart block
  before retrying (below). Do not just retry blind — note the
  `results s0..s7` line and `fbmove` value from the log.
- **Machine freeze at a stage** (likely a mutating stage): hard reboot →
  NootedGreen config → boot.log → recovery steps below.
- **Previous start never confirmed**: boot script clears
  `nvram xegfx-auto-pending` and sets `autostart-off` permanently.
  To retry: `sudo nvram xegfx-auto-pending=0; sudo rm -f /Library/XeGfx/autostart-off`.
- **Probe only (no mutation)**: add `-xegfxprobeonly` to boot-args —
  runs stage 2 and exits.
- **Disable autostart entirely**: `sudo touch /Library/XeGfx/autostart-off`.
- **Safe Mode** (`-x`): script does nothing.
- **Restore previous AuxKC**: `sudo cp -p /Library/XeGfx/backup-*/AuxiliaryKernelExtensions.kc /Library/KernelCollections/ && sudo kcditto`, then boot the NootedGreen config.
- **Remove the stack**: boot NootedGreen config, delete
  `/Library/Extensions/XeGfx*.kext` and `/Library/GPUBundles` userland,
  rebuild AuxKC per `/Library/XeGfx/install.log`.

## Copy diagnostics back for the Fedora side

After any failure, copy these to this STELA partition (`/Volumes/STELA`)
so they can be read from Fedora:

```sh
cp /Library/XeGfx/boot.log /Library/XeGfx/install.log /Volumes/STELA/ 2>/dev/null
sync
```

Plus, if available: `sysctl debug.xegfx_stage debug.xegfx_running debug.xegfx_progress`
and `ioreg -l -w0 -r -c XeGfxResident | grep -E 'plane-surf|fbmove|XeGfxConsole|XeGfxProbe'`.

## Panel/link expectations (for sanity checks)

- Native timing: 2880×1800, totals 3080×3840, pixel clock 709.632 MHz, 60 Hz (EDID preferred).
- Link: HBR2 ×4, 8 bpc, DSC off (DPCD `0x100=0x14`, `0x115=2`; live lane status
  typically `77 77 01 05` in the VM transplant — bare metal should train all lanes).
- GOP-aperture scanout surface: 800×600 stride 3200 at GGTT offset 0 in the VM;
  on bare metal the boot script publishes on the live GOP aperture.
- Backlight: AUX nits (DPCD `0x354`) + PPS BLC enable; if the panel is
  pitch black with correct dumps, suspect driver backlight-duty programming
  (see boot.log stage that ran just before the blanking).
