XeGfx bare-metal stage -- XeGfxIntelFB 0.21 (GOP-aperture scanout)
====================================================================

Contents
  kexts/     XeGfx 0.0.49, XeGfxIntelFB 0.21, XeGfxAccel 0.9, XeGfxAGDC 0.1.1
  userland/  NVMTLDriver.bundle, nvmtl/, nvmtl-allow.txt
  bin/       mtlprobe, mtlbench (prebuilt, for verification without Xcode)
  scripts/   install-xegfx-baremetal.sh, xegfx-boot.sh,
             org.local.xegfx-boot.plist, nvmtl-allow.txt

Before installing -- rebuild the payload ON macOS
  The XeGfx.kext (0.0.48, folded NMXAccel) and XeGfxIntelFB.kext (0.20)
  copies inside this tarball predate the passive-base changes. Run
    cd /path/to/MACOSVM/vendor/WTLIntelGfx && tools/build-macos-stage.sh
  It builds XeGfx.kext 0.0.49 (no NMXAccel in it, verified with nm -gU),
  XeGfxAccel.kext 0.9 and XeGfxIntelFB.kext 0.21, and repacks
  xegfx-stage.tar.gz in the repo payload dir and on /Volumes/EFI if it is
  mounted. XeGfxAGDC's sources are unchanged, so its 0.1.1 stays in the tar.
  The installer refuses a base that still exports NMXAccel, which is what
  the old 0.0.48 copy in here does.

Install (on the bare-metal macOS install, p4)
  1. Mount the ESP and extract this tarball to /tmp/xegfx-stage:
       diskutil mount disk0s1
       sudo tar -xzf /Volumes/EFI/EFI/xegfx/xegfx-stage.tar.gz -C /tmp
  2. Run the standalone installer from the ESP (it uses /tmp/xegfx-stage):
       sudo bash /Volumes/EFI/EFI/xegfx/install-xegfx-baremetal.sh
     It copies the kexts to /Library/Extensions, the userland to
     /Library/GPUBundles, the boot script to /Library/XeGfx, installs the
     LaunchDaemon, then builds the AuxKC with kmutil create + kcditto. The old
     collection is backed up under /Library/XeGfx/backup-*. It never touches
     OpenCore, the ESP config or the boot-args.
     XeGfx.kext is passive and no longer exports NMXAccel; XeGfxAccel.kext is
     the only accelerator. All four kexts go into the AuxKC, where kextd loads
     them at boot (the base matches IOResources/IOKit, so no runtime kmutil load
     is needed -- those fail with Code=27). The installer refuses a folded base
     that still exports NMXAccel; rebuild it from the source before rerun.
  3. After the installer prints "== DONE ==", switch the ESP config and reboot:
       sudo cp /Volumes/EFI/EFI/OC/config-xegfx.plist /Volumes/EFI/EFI/OC/config.plist
       sudo diskutil unmount /Volumes/EFI
     The boot script runs stages 1-7, publishes the framebuffer on the live GOP
     aperture, arms XeGfxAccel, restarts WindowServer, and confirms frames reach
     the panel. Logs: /Library/XeGfx/boot.log, /Library/XeGfx/install.log.

Recovery
  - Probe only, no mutating stages: add -xegfxprobeonly to boot-args
  - Disable the automatic start:  sudo touch /Library/XeGfx/autostart-off
  - Clear a stuck guard:          sudo nvram xegfx-auto-pending=0
  - Reset the framebuffer guard:  sudo nvram xeintelfb-starts=%00
  - Restore the previous AuxKC:   sudo cp -p /Library/XeGfx/backup-*/AuxiliaryKernelExtensions.kc \
                                    /Library/KernelCollections/ && sudo kcditto
    (use the newest backup), then boot the NootedGreen install config.
  - Remove the stack:             boot the NootedGreen install config, remove
    /Library/Extensions/XeGfx*.kext and the /Library/GPUBundles userland, and
    rebuild the AuxKC with the same kmutil create command recorded in
    /Library/XeGfx/install.log. The installer's backup stays under /Library/XeGfx.
  - If WindowServer crash-loops, the guard writes -WindowServer to
    /Library/GPUBundles/nvmtl-allow.txt; the next WindowServer uses the
    software path. Re-enable with "!WindowServer" after fixing the cause.

Expected first-boot lines in /Library/XeGfx/boot.log
  XeGfx ready: ...org.watchthelight.XeGfx... (all four in the AuxKC)
  --- stage 2 (read-only probe) ---
  console: "XeGfxConsole" = {"base"=...,"rowbytes"=11520,...}
  probe: "XeGfxProbe" = {"plane-surf-1-a"=...,"ggtt-pte-surf"=...}
  framebuffer before stage 4: "plane-surf-1-a"=...
  XeGfxIntelFB: scan-out: live GOP console 2880x1800 row bytes 11520 at phys 0x... (no fVBuf)
  XeGfxIntelFB: 0.20 published (... aperture 0x... len 20736000 live GOP ...)
  NMXAccel: boot framebuffer XeGfxIntelFramebuffer ... (CPU copy target)
  confirmed: N frames on the panel, 1 WindowServer start(s)
