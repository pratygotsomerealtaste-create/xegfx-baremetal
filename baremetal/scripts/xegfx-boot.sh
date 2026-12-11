#!/bin/bash
# xegfx-boot.sh -- bare-metal XeGfx bring-up, run by org.local.xegfx-boot at boot.
# Order matters: the read-only stage 2 probe and its IORegistry dump first, then stages
# 3-7, publish XeGfxIntelFramebuffer on the live GOP aperture (debug.xeintelfbfb=1),
# bring AGDC/K5 up against that framebuffer, register it with XeGfxAccel (nvaccelfb=1/3), accept
# WindowServer's frames (nvaccel_iop=1), then restart WindowServer.
# A run that is not confirmed blocks the next one; a WindowServer crash loop disarms
# the Metal path before launchd's watchdog can panic.
PATH=/usr/bin:/bin:/usr/sbin:/sbin
D=/Library/XeGfx
L=$D/boot.log
mkdir -p "$D"
exec >>"$L" 2>&1
log(){ echo "[$(date '+%F %T')] $*"; }
off(){ touch "$D/autostart-off"; log "autostart OFF: $*  (remove $D/autostart-off to retry)"; sync; exit 0; }

log "boot start (kernel $(uname -r))"
log "boot-args: $(sysctl -n kern.bootargs 2>/dev/null)"
[ -e "$D/autostart-off" ] && { log "off ($D/autostart-off exists): nothing done"; exit 0; }
[ "$(sysctl -n kern.safeboot 2>/dev/null)" = 1 ] && { log "Safe Mode: nothing done"; exit 0; }
case " $(sysctl -n kern.bootargs) " in *" -xegfxnoauto "*) log "boot-arg -xegfxnoauto: nothing done"; exit 0 ;; esac
# the install config still has NootedGreen driving the panel; never run the stages on it
case " $(sysctl -n kern.bootargs) " in *"ngreen"*) log "NootedGreen boot-args (install config): nothing done"; exit 0 ;; esac
if kextstat 2>/dev/null | grep -i nootedgreen > /dev/null; then log "NootedGreen is loaded (install config): nothing done"; exit 0; fi

# a previous automatic start that was never confirmed (hang, panic, power button)
if [ "$(nvram xegfx-auto-pending 2>/dev/null | cut -f2)" = 1 ]; then
  nvram xegfx-auto-pending=0
  off "the previous automatic start was never confirmed"
fi

# The base XeGfx.kext is in the AuxKC and loaded by kextd at boot; XeGfxAccel.kext is the
# only NMXAccel personality. Never load either with `kmutil load -p` here: kexts outside the
# AuxKC are rejected with Code=27, and a second copy must not race kextd.
for i in $(seq 1 60); do sysctl -n debug.xegfx_stage > /dev/null 2>&1 && break; sleep 2; done
if ! sysctl -n debug.xegfx_stage > /dev/null 2>&1; then
  log "XeGfx sysctls absent: the base is not loaded from the AuxKC (check install.log and kmutil inspect)"
  exit 1
fi
log "XeGfx ready: $(kextstat 2>/dev/null | grep -i watchthelight | tr '\n' ' ')"

# WindowServer must be up (it is restarted below), and nobody may be logged in yet
for i in $(seq 1 60); do pgrep -x WindowServer > /dev/null && break; sleep 2; done
cu=$(stat -f %Su /dev/console 2>/dev/null)
case "$cu" in ""|root|_windowserver|_*) ;; *) log "$cu is logged in: not restarting WindowServer (run the steps by hand)"; exit 0 ;; esac

results(){ sysctl -b debug.xegfx_results 2>/dev/null | od -An -v -t d4 | tr -s ' \n' ' ' | sed 's/^ //'; }

# Read-only first: the console snapshot XeGfxResident published at load, then the read-only
# stage 2 probe (PLANE_SURF/STRIDE/CTL, the GGTT PTE, BAR0). This is the record the early-boot
# striation diagnosis needs, and neither of them writes to MMIO, DSM or the GGTT.
log "console: $(ioreg -l -w0 -r -c XeGfxResident 2>/dev/null | grep -o '"XeGfxConsole" = {[^}]*}' | head -1)"
stage=$(sysctl -n debug.xegfx_stage 2>/dev/null || echo 0)
if [ "${stage:-0}" -lt 2 ]; then
  # HuC is embedded (link.sh FWS); keep the NVRAM trace and forcewake held from here on (I-116), GuC on (3).
  sysctl -w debug.xegfx_env="xegfx.nvram_trace=1 xegfx.gtawake=2 compat.linuxkpi.i915_disable_display=1 compat.linuxkpi.i915_enable_guc=3" 2>/dev/null || true
  log "--- stage 2 (read-only probe) ---"
  sysctl -w debug.xegfx_stage=2 2>&1 | tail -1
  t=0
  while [ "$(sysctl -n debug.xegfx_running 2>/dev/null)" != 0 ] && [ $t -lt 150 ]; do sleep 1; t=$((t+1)); done
  read -r -a A <<< "$(results)"
  if [ "${A[2]:-0}" != 1 ]; then
    log "results s0..s7: $(results)"
    off "read-only probe failed (result ${A[2]:-?})"
  fi
fi
log "probe: $(ioreg -l -w0 -r -c XeGfxResident 2>/dev/null | grep -o '"XeGfxProbe" = {[^}]*}' | head -1)"
log "framebuffer before stage 4: $(ioreg -l -w0 -r -c XeGfxResident 2>/dev/null | grep -o '"plane-surf-1-a"=[0-9]*' | head -1)"
case " $(sysctl -n kern.bootargs) " in *" -xegfxprobeonly "*)
  log "boot-arg -xegfxprobeonly: probe logged, no mutating stages run"; sync; exit 0 ;; esac
for s in 3 4 5 6 7; do
  log "--- stage $s ---"
  sysctl -w debug.xegfx_stage=$s 2>&1 | tail -1
  t=0
  while [ "$(sysctl -n debug.xegfx_running 2>/dev/null)" != 0 ] && [ $t -lt 150 ]; do sleep 1; t=$((t+1)); done
  log "  stage$s waited=${t}s running=$(sysctl -n debug.xegfx_running 2>/dev/null) progress=$(sysctl -n debug.xegfx_progress 2>/dev/null)"
  read -r -a A <<< "$(results)"
  if [ "${A[$s]:-0}" != 1 ]; then
    log "results s0..s7: $(results)"
    log "stage $s failed; fbmove: $(ioreg -l -w0 -r 2>/dev/null | grep -o '"xegfx-fbmove" = "[^"]*"' | head -1)"
    log "gt: $(ioreg -l -w0 -r -c XeGfxResident 2>/dev/null | grep -o '"XeGfxGt" = {[^}]*}' | head -1)"
    sysctl -b debug.xegfx_log 2>/dev/null | strings | grep -iE 'guc|huc|firmware|wedg|drmn0' | tail -40 | while IFS= read -r l; do log "klog: $l"; done
    off "stage $s failed (result ${A[$s]:-?})"
  fi
done
log "results s0..s7: $(results)"
log "fbmove: $(ioreg -l -w0 -r 2>/dev/null | grep -o '"xegfx-fbmove" = "[^"]*"' | head -1)"

# Publish the framebuffer on the live GOP aperture, then wait for WindowServer to open it. AGDC
# matches XeGfxIntelFramebuffer by class, so the publish must come first: otherwise its step 1
# finds no framebuffer and debug.xegfx_agdc reads -1 (igpu-20261207-181412 serial line 1369).
log "publishing XeGfxIntelFramebuffer on the live GOP aperture"
sysctl -w debug.xeintelfbfb=1 2>&1 | tail -1
log "framebuffer: $(ioreg -r -c XeGfxIntelFramebuffer -d 2 2>/dev/null | grep -E '\+-o |published' | head -3 | tr '\n' ' ')"
log "framebuffer slot: $(ioreg -r -c XeGfxIntelFramebuffer -d 2 2>/dev/null | grep -o '"IOFBDependentIndex" = [0-9]*' | head -1)"
nvram xeintelfb-starts=%00 2>/dev/null

# AGDC: CoreDisplay's display-link query needs the panel timing (K5), and it matches our published
# framebuffer by class, so this runs after the publish.
log "AGDC up"
sysctl -w debug.xegfx_agdc=1 2>&1 | tail -1
for i in $(seq 1 20); do [ "$(sysctl -n debug.xegfx_agdc 2>/dev/null)" = 1 ] && break; sleep 0.5; done
[ "$(sysctl -n debug.xegfx_agdc 2>/dev/null)" = 1 ] || off "AGDC did not come up (debug.xegfx_agdc=$(sysctl -n debug.xegfx_agdc 2>/dev/null))"
sysctl -w debug.xegfx_agdc_k5=1 2>&1 | tail -1
[ "$(sysctl -n debug.xegfx_agdc_k5 2>/dev/null)" = 1 ] || off "AGDC K5 did not stay 1"
log "AGDC map: $(sysctl -n debug.xegfx_agdc_fbmap 2>/dev/null)"

for i in $(seq 1 60); do ioreg -r -c XeGfxIntelFramebuffer -d 2 2>/dev/null | grep -F '"IOFBDependentIndex" = 0' > /dev/null && break; sleep 2; done
if ! ioreg -r -c XeGfxIntelFramebuffer -d 2 2>/dev/null | grep -F '"IOFBDependentIndex" = 0' > /dev/null; then
  log "the panel did not reach XeGfxIntelFramebuffer in 2 minutes (no IOFBDependentIndex=0; bare metal publishes without a display0 string)"
  log "  nvram xeintelfb-starts=$(nvram xeintelfb-starts 2>/dev/null | cut -f2)"
  ioreg -r -c XeGfxIntelFramebuffer -d 2 2>/dev/null | head -40 | while IFS= read -r l; do log "xifb: $l"; done
  sysctl -b debug.xegfx_log 2>/dev/null | strings | grep -iE 'publish|intelfb|framebuffer|display0' | tail -50 | while IFS= read -r l; do log "klog: $l"; done
  off "no display0 on XeGfxIntelFramebuffer"
fi

# Register the framebuffer with the accelerator, then open the scanout pipe
log "registering the boot framebuffer with XeGfxAccel"
sysctl -w debug.nvaccelfb=1 2>&1 | tail -1
sleep 1
sysctl -w debug.nvaccelfb=3 2>&1 | tail -1
sleep 1
armed=$(sysctl -n debug.nvaccelfb 2>/dev/null)
[ "${armed:-0}" -ge 1 ] || off "the accelerator is not armed (debug.nvaccelfb=${armed:-?})"
log "accepting WindowServer's frames"
sysctl -w debug.nvaccel_iop=1 2>&1 | tail -1
[ "$(sysctl -n debug.nvaccel_iop 2>/dev/null)" = 1 ] || off "debug.nvaccel_iop did not stay 1"
{ sysctl debug.nvaccelfb debug.nvaccel_iop debug.xegfx_agdc debug.xegfx_agdc_k5 debug.xegfx_agdc_fbmap debug.xegfx_stage 2>&1
  ioreg -l -w0 -r -c NMXAccel 2>/dev/null; } > "$D/state-before-restart.txt" 2>&1

# crash-loop guard: deny WindowServer the Intel GPU if it keeps restarting
G=$D/guard.log
cat > "$D/guard.sh" <<'GUARD'
#!/bin/bash
AL=/Library/GPUBundles/nvmtl-allow.txt; G=$1; last=$(pgrep -x WindowServer | head -1); starts=0
echo "$(date +%T) guard up, WindowServer pid $last" >> "$G"
for i in $(seq 1 600); do
  sleep 1; now=$(pgrep -x WindowServer | head -1)
  if [ -n "$now" ] && [ "$now" != "$last" ]; then starts=$((starts+1)); echo "$(date +%T) WindowServer start #$starts (pid $now)" >> "$G"; last=$now; fi
  if [ $starts -gt 2 ]; then
    _al=$(mktemp /tmp/nvmtl-allow.XXXXXX); printf '# disarmed by the xegfx-boot crash-loop guard %s: WindowServer restarted %d times\n-WindowServer\n' "$(date)" $starts > "$_al" && install -m 0644 -o root -g wheel "$_al" "$AL"; rm -f "$_al"
    echo "$(date +%T) CRASH LOOP: allow-list set to -WindowServer; the next WindowServer runs on the software path" >> "$G"; sync; exit 0
  fi
done
echo "$(date +%T) guard done: $starts WindowServer start(s) in 10 minutes" >> "$G"; sync
GUARD
chmod 755 "$D/guard.sh"
nohup bash "$D/guard.sh" "$G" > /dev/null 2>&1 < /dev/null &
disown
log "guard: $(ls -l "$G" 2>&1 | sed 's/^ */  /')  pgrep: $(pgrep -f 'guard\.sh' | tr '\n' ' ')"

nvram xegfx-auto-pending=1
log "restarting WindowServer"
old=$(pgrep -x WindowServer | head -1)
killall WindowServer
sleep 5
new=$(pgrep -x WindowServer | head -1)
if [ "$new" != "$old" ]; then
  log "WindowServer restarted: pid $old -> $new"
else
  log "WindowServer did NOT restart on its own (pid $old); kicking it"
  launchctl kickstart -k system/com.apple.WindowServer
  sleep 5
  log "after kickstart: pid $old -> $(pgrep -x WindowServer | head -1)"
fi

sleep 180
frames=$(sysctl -n debug.nvaccel_iop_ok_h4 2>/dev/null); frames=${frames:-0}
starts=$(grep -c 'WindowServer start #' "$G" 2>/dev/null); starts=${starts:-0}

# Why did no frame reach the panel? Everything below is read-only, and it runs
# only on the failing path, so a pass costs nothing.
noframes_diag(){
  local f=$D/diag-noframes.log
  {
    echo "== guard =="; ls -l "$G" 2>&1; pgrep -af 'guard\.sh' 2>&1
    echo "== WindowServer =="
    local w; w=$(pgrep -x WindowServer | head -1)
    [ -n "$w" ] && ps -o pid,ppid,%cpu,etime,comm -p "$w" 2>&1
    echo "== counters =="
    sysctl debug.nvaccel_pipe_perform debug.nvaccel_iop debug.nvaccel_iop_ok debug.nvaccel_iop_ok_h4 \
          debug.nvaccel_iop_blank debug.nvaccelfb debug.xegfx_stage debug.xegfx_agdc debug.xegfx_agdc_fbmap 2>&1
    echo "== our framebuffer (attach / slot / display0) =="
    ioreg -r -c XeGfxIntelFramebuffer -l -w0 2>/dev/null | grep -E '\+-o |IOFBDependentIndex|"display0"|IOFBConfig|AppleMCCS' | head -25
    echo "== what CoreDisplay reaches for instead (first 40 lines) =="
    ioreg -r -c IONDRVFramebuffer -l -w0 2>/dev/null | head -40
    echo "== displays / connectors =="
    ioreg -r -c IODisplay -w0 2>&1 | head -20
    echo "== display pipe user clients =="
    ioreg -r -c IOAccelDisplayPipeUserClient2 -w0 2>&1 | head -20
    echo "== WindowServer stack: sample 5s =="
    if command -v sample > /dev/null 2>&1; then sample WindowServer 5 2>&1 | head -100; else echo "no sample(1)"; fi
  } > "$f" 2>&1
  log "no-frame diagnostics written to $f"
}

if [ "${frames:-0}" -gt 0 ] && [ "${starts:-0}" -le 1 ]; then
  nvram xegfx-auto-pending=0
  log "confirmed: $frames frames on the panel, $starts WindowServer start(s)"
else
  noframes_diag
  nvram xegfx-auto-pending=0
  log "autostart OFF: not confirmed after 3 minutes: $frames frames on the panel, $starts WindowServer start(s) (see $D/diag-noframes.log)"
  touch "$D/autostart-off"
fi
sync
# The run is over, so let the guest power off: nothing here ever tells the VM to stop, so QEMU
# used to idle at the login window until SESSION_MAX expired and force-killed it -- an unclean
# guest death that leaves the qcow2 overlay inconsistent. This block is only reached from a run
# that did real work; the early-exit paths above (autostart-off, NootedGreen, a logged-in user)
# are ordinary boots and return before it, so they keep the VM up. XEGFX_KEEPUP=1 in the guest's
# environment keeps this one up too, to inspect a run without rebooting.
if [ "${XEGFX_KEEPUP:-}" != 1 ]; then
  log "run complete; powering the guest off so the overlay is written cleanly"
  sync; shutdown -h now
fi
log "keep-up requested (XEGFX_KEEPUP=1): the guest stays up"
