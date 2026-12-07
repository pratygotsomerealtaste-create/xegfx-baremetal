# XeGfx bare-metal stage — clone, build, install

Intel iGPU `0xa7ab` (Raptor Lake-P) on macOS 15.8.3 (24H241), panel 2880×1800.
This folder turns a fresh clone of the repo into a `/Library/Extensions` + AuxKC install,
with no OpenCore injection and no runtime `kmutil load`.

```
vendor/WTLIntelGfx            the kext sources (XeGfx, XeGfxAccel, XeGfxIntelFB, XeGfxAGDC)
├── baremetal/
│   ├── scripts/              install-xegfx-baremetal.sh, xegfx-boot.sh, the LaunchDaemon,
│   │                         nvmtl-allow.txt, README-baremetal.txt
│   ├── bin/                  mtlprobe, mtlbench (verification tools, run on the Mac)
│   └── stage/                where tools/build-macos-stage.sh writes xegfx-stage.tar.gz
├── tools/
│   ├── link.sh               builds XeGfx.kext  (the base)
│   └── build-macos-stage.sh  builds all three changed kexts and repacks the payload
└── build/                    the per-kext build scripts
```

The 224 MB of prebuilt userland (`NVMTLDriver.bundle`, `nvmtl/`) is a **release asset**, not a
repo file: `xegfx-stage.tar.gz` from this repo's releases. Everything else is in git.

## Build the payload on the Mac

```bash
git clone https://github.com/pratygotsomerealtaste-create/xegfx-baremetal
cd xegfx-baremetal
tools/build-macos-stage.sh          # builds XeGfx 0.0.49, XeGfxAccel 0.9, XeGfxIntelFB 0.21
                                    # and repacks baremetal/stage/xegfx-stage.tar.gz
```

It stops, with the reason printed, if `XeGfx.kext` still exports `NMXAccel` or its
`XeGfxResident` personality still matches `XeGfxArm`, or if `XeGfxAccel` lost `NMXAccel`.
Missing inputs are named on the way out:

| input | where it comes from |
|---|---|
| Xcode 15 SDK | `/Library/Developer/CommandLineTools/SDKs/MacOSX15.5.sdk` |
| `adlp_guc_70.bin`, `tgl_huc.bin` | `~/src/xe-src/linux-firmware` (set `XEGFX_FW`) |
| `open-gpu-kernel-modules` headers + `OUTROOT` | `~/src/XeGfx-build/kexts` (set `OUTROOT`) for `XeGfxAccel` |
| `NVMTLDriver.bundle`, `nvmtl/` | inside the release-asset payload it downloads |

Rebuild `XeGfxAGDC` too only if you touch `kexts/XeGfxAGDC` (`build/build_xegfxagdc.sh`) — its
0.1.1 copy in the payload is otherwise reused as is.

## Check the payload before installing

```bash
sudo rm -rf /tmp/xegfx-stage && sudo tar -xzf baremetal/stage/xegfx-stage.tar.gz -C /tmp
sudo bash baremetal/scripts/install-xegfx-baremetal.sh --inspect /tmp/xegfx-stage   # read-only
sudo bash baremetal/scripts/install-xegfx-baremetal.sh --dry-run /tmp/xegfx-stage   # prints every change
```

`--inspect` answers "what is installed, what is loaded, which GPU drivers are still injected by
the ESP config" and changes nothing. `--dry-run` prints every move, copy, `kmutil` command and
`nvram` change without running it. The installer refuses to run at all unless

* `XeGfx` is 0.0.49, `XeGfxIntelFB` 0.21, `XeGfxAccel` 0.9, `XeGfxAGDC` 0.1.1 (override with `EXPECT_OVERRIDE`),
* the base exports **no** `NMXAccel` symbol and matches `IOResources/IOKit` (so kextd loads it from the AuxKC without a runtime `kmutil load`),
* `XeGfxAccel` **does** export `NMXAccel` (it is the accelerator).

## Install

```bash
sudo bash /tmp/xegfx-stage/scripts/install-xegfx-baremetal.sh
```

* `/Library/Extensions/` gets all four kexts, and the **AuxKC** is rebuilt with
  `kmutil create` + `kcditto` — the boot collection and the ESP config are never touched,
  and `XeGfx` is never added to OpenCore `Kernel → Add`.
* Drivers that fight for the same iGPU (`NMIntelFB`, `NMXGPU`, `NMXAccel`, `NootedGreen`,
  `WhateverXe`, `*.driver.AppleIntelTGLGraphics*`) are **moved** into
  `/Library/XeGfx/backup-install-<timestamp>/disabled/`, never deleted.
* The old AuxKC, the four kexts it replaces and the captured NVRAM values live in the same
  timestamped folder, together with an executable `restore.sh`:

```bash
sudo bash /Library/XeGfx/backup-install-<timestamp>/restore.sh
```

## Boot

Use the config this machine already boots with — with `-xegfxnoauto` **removed** from
boot-args (or `-xegfxprobeonly` for a pass that logs the read-only probe and touches nothing).
The LaunchDaemon runs `/Library/XeGfx/xegfx-boot.sh`, which dumps the console/GPU probe into
`/Library/XeGfx/boot.log` first, then stages 3–7, publishes `XeGfxIntelFramebuffer`
on the live GOP aperture, brings AGDC/K5 up against it, arms `XeGfxAccel`, restarts WindowServer
and confirms frames.

Read `baremetal/scripts/README-baremetal.txt` for the expected log lines, the guards
(`autostart-off`, `-xegfxnoauto`, `-xegfxprobeonly`, the crash-loop guard) and the recovery steps.

## Verified

The whole chain was rehearsed on a no-iGPU macOS VM (build machine, `Sequoia-Build`, headless): build
`XeGfx 0.0.49` + `XeGfxIntelFB 0.21` + `XeGfxAccel 0.9` -> install -> AuxKC rebuild -> reboot, and after the
reboot `kextstat` shows `org.watchthelight.XeGfx (0.0.49) 881BA000-140E-35A2-B363-E30021489A4C <20 18 9 7 6 3 1>`
loaded from the AuxKC with no `kmutil load` and no OpenCore injection, `sysctl debug.xegfx_stage` answers, and
`boot.log` shows the read-only probe dumped first:

```
console: "XeGfxConsole" = {…}
--- stage 2 (read-only probe) ---
results s0..s7: 0 1 -19 0 0 0 0 0
autostart OFF: read-only probe failed (result -19)
```

The `-19` is only "no iGPU in that VM" (the loader for `XeGfxIntelFB` also does not match without
`0xa7ab8086`); on the machine with the GPU stage 2 returns 1 and stages 3 to 7 run. The guards behave as
designed: a probe that cannot find the GPU disarms the autostart instead of touching anything.

## Verify the Metal path

```bash
sudo /tmp/xegfx-stage/bin/mtlprobe         # Metal device, GPUSelection, one triangle
sudo /tmp/xegfx-stage/bin/mtlbench         # sustained frame rate
sysctl debug.nvaccel_iop debug.xegfx_stage debug.xeintelfbfb
```

## Publishing a rebuilt payload

```bash
gh release upload <tag> baremetal/stage/xegfx-stage.tar.gz --clobber
```