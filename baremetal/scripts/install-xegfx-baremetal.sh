#!/bin/bash
# install-xegfx-baremetal.sh -- run on the bare-metal macOS install (the APFS volume on p4).
#
#   sudo bash install-xegfx-baremetal.sh [--dry-run] [--inspect] [/tmp/xegfx-stage]
#
#   (no flag)   install: XeGfx 0.0.49, XeGfxIntelFB 0.28, XeGfxAccel 0.10, XeGfxAGDC 0.1.1 all
#               four into the AuxKC (kmutil create + kcditto), the userland into
#               /Library/GPUBundles, the boot script + LaunchDaemon into /Library/XeGfx and
#               /Library/LaunchDaemons, and a timestamped rollback directory with a restore.sh
#               that puts the old AuxKC, the old kexts and the moved drivers back.
#   --inspect   read-only, no root: what is installed, what is loaded, the AuxKC contents, the
#               ESP boot config's GPU entries and the boot-args. Changes nothing.
#   --dry-run   print every move, copy, kmutil command and nvram change without running it.
#
# It never touches OpenCore, the ESP, the boot-collection or the boot-args. Only the
# Auxiliary Kernel Collection is replaced, and only after kmutil has built and kmutil inspect
# has verified a new one.
#
# The stage payload must be built ON macOS first: tools/build-macos-stage.sh builds the three
# changed kexts, refuses a base that still exports NMXAccel, and repacks xegfx-stage.tar.gz in
# the repo payload directory and on /Volumes/EFI if it is mounted.
#   EXPECT_OVERRIDE="XeGfx=0.0.50 XeGfxIntelFB=0.22" overrides the expected versions.
set -euo pipefail

DRY=0
INSPECT=0
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run|-n) DRY=1 ;;
    --inspect|-i) INSPECT=1 ;;
    -h|--help) sed -n '2,18p' "$0" | sed 's/^#[ ]\{0,1\}//'; exit 0 ;;
    *) break ;;
  esac
  shift
done
S=${1:-}
# A pasted "# ..." comment reaches this script as an argument on macOS zsh; a stage dir that
# is not a directory falls back to the standard location instead of failing the install.
if [ -n "$S" ] && [ ! -d "$S" ]; then
  printf '  note: %s is not a directory; using /tmp/xegfx-stage\n' "'$S'"
fi
[ -n "$S" ] || S=/tmp/xegfx-stage
[ -d "$S" ] || S=/tmp/xegfx-stage

E=/Library/Extensions
G=/Library/GPUBundles
D=/Library/XeGfx
KC=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
KB=/System/Library/KernelCollections/BootKernelExtensions.kc
KS=/System/Library/KernelCollections/SystemKernelExtensions.kc
K=/System/Library/Kernels/kernel
KEXTS="XeGfx XeGfxIntelFB XeGfxAccel XeGfxAGDC"
PLISTBUDDY=${PLISTBUDDY:-/usr/libexec/PlistBuddy}
DT=""
# macOS /bin/bash is 3.2: no associative arrays. The expected version per kext is a case
# statement, with EXPECT_OVERRIDE="k=v k=v" on top.
EXPECT_OVERRIDE="${EXPECT_OVERRIDE:-}"
ver_of_override(){ printf '%s\n' $EXPECT_OVERRIDE | awk -F= -v k="$1" '$1 == k {print $2}'; }
expect_ver(){
  local ov; ov=$(ver_of_override "$1")
  if [ -n "$ov" ]; then printf '%s\n' "$ov"; return 0; fi
  case "$1" in
    XeGfx) printf '0.0.49\n' ;;
    XeGfxIntelFB) printf '0.28\n' ;;
    XeGfxAccel) printf '0.10\n' ;;
    XeGfxAGDC) printf '0.1.1\n' ;;
    *) printf '\n' ;;
  esac
}

say(){ printf '%s\n' "$*"; }
# execute the command, or print it verbatim under --dry-run
run(){ if [ "$DRY" = 1 ]; then printf '  [dry-run] %s\n' "$*"; else printf '  >> %s\n' "$*"; "$@"; fi; }
ver_of(){ $PLISTBUDDY -c 'Print :CFBundleShortVersionString' "$1" 2>/dev/null || true; }

# ---------------------------------------------------------------- read-only state of the Mac
say "=== inspect (read-only) $(date '+%F %T') ==="
say "  macOS $(sw_vers -productVersion) build $(sw_vers -buildVersion)   SIP: $(csrutil status 2>&1 | head -1)"
say "  boot-args: $(sysctl -n kern.bootargs 2>/dev/null)"
say "  XeGfx stack in /Library/Extensions:"
for k in $KEXTS; do
  if [ -d "$E/$k.kext" ]; then say "    installed  $k $(ver_of "$E/$k.kext/Contents/Info.plist")"
  else say "    absent     $k"; fi
done
say "  loaded kexts (kextstat, GPU/graphics):"
kextstat 2>/dev/null | awk 'NR==1 || $6 ~ /watchthelight|nootedgreen|whatevergreen|IntelFB|NMX|AppleIntelTGL/' | sed 's/^/    /' || true
say "  kmutil showloaded:"
kmutil showloaded 2>/dev/null | sed 's/^/    /' | head -40 || true
say "  the drivers this installer would move out of $E:"
for k in NMIntelFB NMXGPU NMXAccel NootedGreen WhateverXe; do
  if [ -d "$E/$k.kext" ]; then say "    PRESENT  $k.kext ($(ver_of "$E/$k.kext/Contents/Info.plist"))"
  else say "    absent   $k.kext"; fi
done
shopt -s nullglob
for p in "$E"/*.kext; do
  id=$($PLISTBUDDY -c 'Print :CFBundleIdentifier' "$p/Contents/Info.plist" 2>/dev/null || true)
  case "$id" in *.driver.AppleIntelTGLGraphics*) say "    PRESENT  $(basename "$p") ($id)" ;; esac
done
shopt -u nullglob
say "  GPU drivers still injected by the ESP config (OpenCore Kernel->Add):"
if [ -f /Volumes/EFI/EFI/OC/config.plist ]; then
  $PLISTBUDDY -c 'Print :Kernel:Add' /Volumes/EFI/EFI/OC/config.plist 2>/dev/null \
    | grep -i 'BundlePath' | grep -iE 'nootedgreen|whatever|xeintelfb|xegfx|intel' | sed 's/^/    /' || say "    (none)"
else
  say "    /Volumes/EFI not mounted; the ESP config was not read"
fi
say "  current AuxKC third-party contents:"
kmutil inspect -a x86_64 -A "$KC" 2>/dev/null | awk -F'\t' '$1 !~ /^com\.apple\./ && $1 !~ /^org\.watchthelight\./ {printf "    %s\n", $1}' || say "    (cannot read $KC)"
say "  XeGfx daemon: $(launchctl list 2>/dev/null | grep -i xegfx || echo 'org.local.xegfx-boot not loaded')"
say "  last boot.log lines:"
tail -20 "$D/boot.log" 2>/dev/null | sed 's/^/    /' || say "    (none)"
[ "$INSPECT" = 1 ] && { say "=== inspect done: nothing was changed ==="; exit 0; }

say "=== mode: $([ "$DRY" = 1 ] && echo 'DRY RUN, nothing is written' || echo 'INSTALL') from $S ==="
[ -d "$S/kexts" ] || { say "stage dir $S/kexts missing (extract xegfx-stage.tar.gz to /tmp/xegfx-stage, or pass the path as \$1)" >&2; exit 1; }
# ------------------------------------------------------------------- verify the payload
if [ "$DRY" != 1 ]; then
  [ "$(id -u)" = 0 ] || { say "run with sudo: sudo bash $0 $*" >&2; exit 2; }
  trap 'say "  install-xegfx-baremetal: FAILED at line $LINENO: $BASH_COMMAND" >&2' ERR
  DT=$(date +%Y%m%d-%H%M%S)
  install -d "$D"
  exec > >(tee "$D/install-$DT.log") 2>&1
fi
say "  install log: $D/install-$DT.log"
say "  ESP: $(mount | grep -E 'on /Volumes/EFI' || echo '/Volumes/EFI not mounted')"
# Nothing is moved, copied or installed until every check below passes.
say "== payload verification (before anything is touched) =="
for k in $KEXTS; do
  [ -d "$S/kexts/$k.kext" ] || { say "  missing $k.kext in $S"; exit 1; }
  got=$(ver_of "$S/kexts/$k.kext/Contents/Info.plist")
  want=$(expect_ver "$k")
  bin="$S/kexts/$k.kext/Contents/MacOS/$k"
  uuid=$(dwarfdump --uuid "$bin" 2>/dev/null | awk '/UUID:/{printf "%s ", $2}' | tr -d ' ' | sed 's/ $//')
  [ -n "$uuid" ] || uuid="(dwarfdump produced nothing)"
  if [ "$got" != "$want" ]; then
    say "  $k is $got, expected $want -- STOPPING."
    say "     Rebuild the payload with tools/build-macos-stage.sh, or override with"
    say "     EXPECT_OVERRIDE=\"$k=<version> ...\"."
    exit 1
  fi
  say "  $k $got  $bin"
  say "    LC_UUID(s): $uuid"
  say "    NMXAccel symbols in $(basename "$bin"): $(nm -gU "$bin" 2>/dev/null | grep -c NMXAccel || true)"
  say "    XeGfxResident IOResourceMatch: $($PLISTBUDDY -c 'Print :IOKitPersonalities:XeGfxResident:IOResourceMatch' "$S/kexts/$k.kext/Contents/Info.plist" 2>/dev/null || echo '(not this kext)')"
done
nmx=$(nm -gU "$S/kexts/XeGfx.kext/Contents/MacOS/XeGfx" 2>/dev/null | grep -c NMXAccel || true)
if [ "${nmx:-0}" != "0" ]; then
  say "  XeGfx.kext exports NMXAccel: the old folded build. An AuxKC around it cannot load"
  say "  XeGfxAccel at all (duplicate meta-class). Rebuild and rerun. STOPPING."
  exit 1
fi
res=$($PLISTBUDDY -c 'Print :IOKitPersonalities:XeGfxResident:IOResourceMatch' \
       "$S/kexts/XeGfx.kext/Contents/Info.plist" 2>/dev/null || true)
if [ "$res" != IOKit ]; then
  say "  XeGfx.kext matches IOResourceMatch '$res'. Only its own _start publishes that name, so"
  say "  nothing ever loads it from the AuxKC and every boot reports \"XeGfx sysctls absent\"."
  say "  Rebuild with tools/build-macos-stage.sh (0.0.49 matches IOResources/IOKit). STOPPING."
  exit 1
fi
if nm -gU "$S/kexts/XeGfxAccel.kext/Contents/MacOS/XeGfxAccel" 2>/dev/null | grep -q NMXAccel; then
  say "  XeGfxAccel.kext exports NMXAccel: correct, it is the accelerator"
else
  say "  XeGfxAccel.kext does NOT export NMXAccel: nothing would match its personality. STOPPING."
  exit 1
fi
say "  payload OK: XeGfx passive (no NMXAccel, IOResources/IOKit), XeGfxAccel owns NMXAccel"

# --------------------------------------------------------------------- one rollback directory
TS=$(date +%Y%m%d-%H%M%S)
BK="$D/backup-install-$TS"
say "== rollback directory: $BK =="
if [ "$DRY" = 1 ]; then
  say "  [dry-run] mkdir -p $BK/kexts $BK/disabled"
  say "  [dry-run] cp -p $KC $BK/AuxiliaryKernelExtensions.kc   (the live AuxKC)"
  for k in $KEXTS; do
    [ -d "$E/$k.kext" ] && say "  [dry-run] cp -a $E/$k.kext $BK/kexts/   (the copy installed now)"
  done
  say "  [dry-run] capture nvram -p of xegfx-auto-pending and xeintelfb-starts into $BK/nvram-before.txt"
  say "  [dry-run] write $BK/restore.sh (the script pasted under 'restore script' below)"
else
  mkdir -p "$BK/kexts" "$BK/disabled"
  cp -p "$KC" "$BK/AuxiliaryKernelExtensions.kc" 2>/dev/null || say "  (no existing AuxKC to back up)"
  for k in $KEXTS; do
    if [ -d "$E/$k.kext" ]; then cp -a "$E/$k.kext" "$BK/kexts/"; say "  backed up $k.kext"; fi
  done
  { echo "# captured by install-xegfx-baremetal.sh at $TS (name=value; '(unset)' means absent)"
    for v in xegfx-auto-pending xeintelfb-starts; do
      val=$(nvram -p 2>/dev/null | awk -F'\t' -v n="$v" '$1 == n {print $2}')
      printf '%s=%s\n' "$v" "${val:-(unset)}"
    done
  } > "$BK/nvram-before.txt"
  say "  nvram captured in $BK/nvram-before.txt (restore.sh prints it)"
fi

# --------------------------------------------------------------------- conflicting drivers
# They claim the same iGPU, export classes XeGfx defines, or publish a framebuffer that
# competes with XeGfxIntelFramebuffer for Apple's IOFramebuffer slot on 0xa7ab8086. They are
# MOVED into $BK/disabled, never deleted, and restore.sh puts them back.
say "== conflicting GPU drivers (moved into $BK/disabled, never deleted) =="
MOVED_IDS=()
for k in NMIntelFB NMXGPU NMXAccel NootedGreen WhateverXe; do
  if [ -d "$E/$k.kext" ]; then
    id=$($PLISTBUDDY -c 'Print :CFBundleIdentifier' "$E/$k.kext/Contents/Info.plist" 2>/dev/null || true)
    [ -n "$id" ] && MOVED_IDS+=("$id")
    run mv "$E/$k.kext" "$BK/disabled/$k.kext"
    [ "$DRY" = 1 ] || printf '%s\n' "$k.kext" > "$BK/disabled/$k.kext.name"
    say "  $k.kext${id:+ ($id)} -> $BK/disabled/"
  fi
done
shopt -s nullglob
for p in "$E"/*.kext; do
  [ -d "$p" ] || continue
  id=$($PLISTBUDDY -c 'Print :CFBundleIdentifier' "$p/Contents/Info.plist" 2>/dev/null || true)
  case "$id" in
    *.driver.AppleIntelTGLGraphics*)
      b=$(basename "$p")
      MOVED_IDS+=("$id")
      run mv "$p" "$BK/disabled/$b"
      [ "$DRY" = 1 ] || printf '%s\n' "$b" > "$BK/disabled/$b.name"
      say "  $b ($id) -> $BK/disabled/"
      ;;
  esac
done
shopt -u nullglob

# --------------------------------------------------------------------- the four kexts
say "== kexts =="
for k in $KEXTS; do
  run rm -rf "$E/$k.kext.new"
  run ditto --norsrc --noextattr "$S/kexts/$k.kext" "$E/$k.kext.new"
  [ "$DRY" = 1 ] || { find "$E/$k.kext.new" -name '._*' -delete
                      xattr -cr "$E/$k.kext.new" 2>/dev/null || true; }
  run rm -rf "$E/$k.kext"
  run mv "$E/$k.kext.new" "$E/$k.kext"
  run chown -R root:wheel "$E/$k.kext"
  run chmod -R 755 "$E/$k.kext"
  say "  installed $k $(expect_ver "$k") -> $E/$k.kext"
done
# a stale copy left by the old split recipe: kextd must only see the AuxKC one. A missing
# directory is normal, so this never aborts the run (rmdir's exit status is 0 here).
run rm -rf "$D/kexts/XeGfx.kext"
run rmdir "$D/kexts" 2>/dev/null || true
say "  (no /Library/XeGfx/kexts left over)"

say "== userland =="
run rm -rf "$G/NVMTLDriver.bundle.new" "$G/nvmtl.new"
run ditto --norsrc --noextattr "$S/userland/NVMTLDriver.bundle" "$G/NVMTLDriver.bundle.new"
run ditto --norsrc --noextattr "$S/userland/nvmtl" "$G/nvmtl.new"
[ "$DRY" = 1 ] || { find "$G/NVMTLDriver.bundle.new" "$G/nvmtl.new" -name '._*' -delete 2>/dev/null || true
                    xattr -cr "$G/NVMTLDriver.bundle.new" "$G/nvmtl.new" 2>/dev/null || true; }
run rm -rf "$G/NVMTLDriver.bundle" "$G/nvmtl"
run mv "$G/NVMTLDriver.bundle.new" "$G/NVMTLDriver.bundle"
run mv "$G/nvmtl.new" "$G/nvmtl"
run cp "$S/scripts/nvmtl-allow.txt" "$G/nvmtl-allow.txt"
run chown -R root:wheel "$G/NVMTLDriver.bundle" "$G/nvmtl" "$G/nvmtl-allow.txt"
run chmod -R 755 "$G/NVMTLDriver.bundle" "$G/nvmtl"
run chmod 644 "$G/nvmtl-allow.txt"
run codesign -s - -f "$G/NVMTLDriver.bundle" || say "  note: ad-hoc signing failed; continuing"

say "== boot script and daemon =="
run cp "$S/scripts/xegfx-boot.sh" "$D/xegfx-boot.sh"
run chmod 755 "$D/xegfx-boot.sh"
run cp "$S/scripts/org.local.xegfx-boot.plist" /Library/LaunchDaemons/org.local.xegfx-boot.plist
run chown root:wheel /Library/LaunchDaemons/org.local.xegfx-boot.plist
run chmod 644 /Library/LaunchDaemons/org.local.xegfx-boot.plist
if [ -f /Library/LaunchDaemons/org.local.xegfx-desktop.plist ]; then
  run launchctl bootout system/org.local.xegfx-desktop || true
  run rm -f /Library/LaunchDaemons/org.local.xegfx-desktop.plist
fi

# --------------------------------------------------------------------- auxiliary kernel collection
say "== auxiliary kernel collection =="
# Every kext still in a repository must survive the rebuild. Ours come and go, and a driver
# moved by THIS run -- or by an earlier run on a re-install -- has no .kext left in the
# repository, so it is not required in the new collection (it sits in a backup's disabled/).
repo_ids=""
for d in "$E" /Library/Apple/System/Library/Extensions; do
  [ -d "$d" ] || continue
  for p in "$d"/*.kext; do
    [ -d "$p" ] || continue
    id=$($PLISTBUDDY -c 'Print :CFBundleIdentifier' "$p/Contents/Info.plist" 2>/dev/null || true)
    [ -n "$id" ] && repo_ids="$repo_ids $id"
  done
done
OLD=$(kmutil inspect -a x86_64 -A "$KC" 2>/dev/null | awk -F'\t' -v ids="$repo_ids" '
        BEGIN { n = split(ids, a, " "); for (i = 1; i <= n; i++) keep[a[i]] = 1 }
        $1 ~ /^[a-z]+\.[A-Za-z0-9.-]+$/ && $1 !~ /^com\.apple\./ && $1 !~ /^org\.watchthelight\./ && $1 !~ /^org\.local\./ && keep[$1] {print $1}' || true)
for id in ${MOVED_IDS[@]+"${MOVED_IDS[@]}"}; do
  OLD=$(printf '%s\n' "$OLD" | grep -v -x "$id" || true)
done
say "  third-party kexts in the old collection that are still in a repository: ${OLD:-none}"
NEW="$KC.xegfx-new"
KARG=(--allow-missing-kdk)
[ -f "$K" ] && KARG+=(--kernel "$K")
REPOS=(--repository "$E")
[ -d /Library/Apple/System/Library/Extensions ] && REPOS+=(--repository /Library/Apple/System/Library/Extensions)
say "    would run: kmutil create -n aux --volume-root / ${KARG[*]} -B $KB -S $KS ${REPOS[*]} -A $NEW -z > $BK/kmutil.log"
say "    would run: kmutil inspect -a x86_64 -A $NEW   (all four present, every old one kept)"
say "    would run: cp -f $NEW $KC ; rm -f $NEW ; kcditto"
if [ "$DRY" != 1 ]; then
  rm -f "$NEW"
  if ! kmutil create -n aux --volume-root / "${KARG[@]}" -B "$KB" -S "$KS" "${REPOS[@]}" -A "$NEW" -z > "$BK/kmutil.log" 2>&1; then
    cp "$BK/kmutil.log" "$D/kmutil.log" 2>/dev/null || true
    say "  AuxKC build FAILED; the live collection is untouched. Log: $D/kmutil.log"
    grep -i -E 'error|unresolved|symbol' "$BK/kmutil.log" | head -20 || true
    exit 1
  fi
  INS=$(kmutil inspect -a x86_64 -A "$NEW" 2>/dev/null) || { say "  cannot inspect the new collection"; exit 1; }
  printf '%s\n' "$INS" > "$D/new-collection.txt"
  for k in $KEXTS; do
    id=$($PLISTBUDDY -c 'Print :CFBundleIdentifier' "$E/$k.kext/Contents/Info.plist" 2>/dev/null)
    if [ -z "$id" ] || ! printf '%s\n' "$INS" | grep -q "^$id[[:space:]]"; then
      say "  $k ($id) is missing from the new collection -- stopping, the live collection is untouched"
      exit 1
    fi
  done
  for b in $OLD; do
    if ! printf '%s\n' "$INS" | grep -q "^$b[[:space:]]"; then
      say "  $b was in the old collection but is missing from the new one -- stopping"
      exit 1
    fi
  done
  say "  new collection holds all four XeGfx kexts and every other third-party kext"
  cp -f "$NEW" "$KC" && rm -f "$NEW"
  if ! kcditto > "$BK/kcditto.log" 2>&1; then
    say "  kcditto FAILED: restoring the collection from $BK and stopping"
    cp -p "$BK/AuxiliaryKernelExtensions.kc" "$KC"
    kcditto > "$BK/kcditto-retry.log" 2>&1 || true
    cp "$BK/kcditto.log" "$D/kcditto.log" 2>/dev/null || true
    exit 1
  fi
  cp "$BK/kcditto.log" "$D/kcditto.log" 2>/dev/null || true
  say "  AuxKC replaced; kcditto updated it"
fi

# A fresh start for both guards. They are XeGfx's own NVRAM variables, not macOS's: a stale
# xegfx-auto-pending=1 makes xegfx-boot.sh refuse to run at all, and xeintelfb-starts is
# XeGfxIntelFB's two-strike framebuffer guard. Deleting an unset name is a no-op, and it needs
# SIP off (csr-active-config e7030000) -- otherwise the command fails and is ignored.
say "== nvram =="
run nvram -d xegfx-auto-pending 2>/dev/null || true
run nvram -d xeintelfb-starts 2>/dev/null || true
run sync

# --------------------------------------------------------------------- restore script
say "== restore script =="
if [ "$DRY" = 1 ]; then
  say "  [dry-run] would write $BK/restore.sh (executable, root-only):"
  say "    - moves every driver in $BK/disabled back to /Library/Extensions"
  say "    - restores the four kexts from $BK/kexts (or removes them if they were absent)"
  say "    - copies $BK/AuxiliaryKernelExtensions.kc back and runs kcditto"
  say "    - prints the nvram values captured in $BK/nvram-before.txt"
else
  cat > "$BK/restore.sh" <<'EOF'
#!/bin/bash
# restore.sh -- undo one install-xegfx-baremetal.sh run. Written next to the backups it
# needs. Run as root:
#   sudo bash /Library/XeGfx/backup-install-<timestamp>/restore.sh
set -uo pipefail
BK=$(cd "$(dirname "$0")" && pwd)
E=/Library/Extensions
KC=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
[ "$(id -u)" = 0 ] || { echo "run with sudo: sudo bash $0" >&2; exit 2; }
echo "== restoring $BK =="
restored=()

# 1. the drivers this install moved out of /Library/Extensions
for f in "$BK/disabled"/*.name; do
  [ -e "$f" ] || continue
  orig=$(cat "$f")
  base="${f%.name}"
  if [ -d "$base" ]; then
    rm -rf "$E/$orig"
    mv "$base" "$E/$orig"
    restored+=("$orig -> moved back to /Library/Extensions")
  else
    restored+=("$orig -> backup missing, SKIPPED")
  fi
done

# 2. the kexts this install replaced
for k in XeGfx XeGfxIntelFB XeGfxAccel XeGfxAGDC; do
  if [ -d "$BK/kexts/$k.kext" ]; then
    rm -rf "$E/$k.kext"
    cp -a "$BK/kexts/$k.kext" "$E/$k.kext"
    restored+=("$k.kext -> the pre-install copy from $BK/kexts")
  else
    rm -rf "$E/$k.kext"
    restored+=("$k.kext -> was not installed before, removed")
  fi
done

# 3. the Auxiliary Kernel Collection as it was
if [ -f "$BK/AuxiliaryKernelExtensions.kc" ]; then
  cp -p "$BK/AuxiliaryKernelExtensions.kc" "$KC"
  if kcditto > "$BK/restore-kcditto.log" 2>&1; then
    restored+=("AuxiliaryKernelExtensions.kc -> from $BK, kcditto updated it")
  else
    restored+=("AuxiliaryKernelExtensions.kc -> copied, but kcditto FAILED (see restore-kcditto.log);")
  fi
fi
# the boot-collection was never touched by the installer, so nothing to restore there

# 4. the NVRAM values that existed before the install.
# The installer deletes xegfx-auto-pending and xeintelfb-starts (its own guard variables), so
# the pre-install values are put back where they were set.
nvram -d xegfx-auto-pending 2>/dev/null || true
nvram -d xeintelfb-starts 2>/dev/null || true
if [ -f "$BK/nvram-before.txt" ]; then
  grep -v '^#' "$BK/nvram-before.txt" | while IFS='=' read -r name value; do
    if [ -n "$name" ] && [ "$value" != "(unset)" ] && [ -n "$value" ]; then
      nvram "$name=$value" >/dev/null 2>&1 && echo "    nvram $name=$value (restored from before the install)" || \
        echo "    nvram $name=$value (could not be written)"
    fi
  done
  restored+=("NVRAM: reopened $BK/nvram-before.txt above; both flags deleted then the pre-install values rewritten")
fi

echo "== restored =="
if [ "${#restored[@]}" -eq 0 ]; then
  echo "  (nothing to restore in $BK)"
else
  printf '  %s\n' "${restored[@]}"
fi
echo "== done: reboot and boot the same config as before =="
echo "   to leave the XeGfx daemon off without removing anything:"
echo "     sudo touch /Library/XeGfx/autostart-off"
echo "   to remove it:"
echo "     sudo launchctl bootout system/org.local.xegfx-boot; sudo rm /Library/LaunchDaemons/org.local.xegfx-boot.plist"
EOF
  chmod 755 "$BK/restore.sh"
  say "  wrote (executable): $BK/restore.sh"
fi

[ "$DRY" = 1 ] && { say "=== DRY RUN COMPLETE: nothing was written ==="; exit 0; }

say "== verify =="
for k in $KEXTS; do printf '  %-14s %s\n' "$k" "$(ver_of "$E/$k.kext/Contents/Info.plist")"; done
printf '%s\n' "$INS" | grep 'org.watchthelight' | sed 's/^/  /'
say "  firmware: $(ls "$E/XeGfx.kext/Contents/Resources/" 2>/dev/null | tr '\n' ' ')"
say "  all four are in the AuxKC; XeGfx stays passive until a stage is requested"
say "== DONE =="
say "  rollback directory (old AuxKC, old kexts, moved drivers, restore script): $BK"
say "     sudo bash $BK/restore.sh"
say "  boot with the same config that boots this machine now. Do NOT add XeGfx to OpenCore"
say "  Kernel->Add: it would be a second copy of a kext already in the AuxKC, and the same for"
say "  NootedGreen/WhateverXe -- both must be out of the injection list for the XeGfx boot."
say "  remove -xegfxnoauto from boot-args, or use -xegfxprobeonly for a read-only first pass."
say "  logs: $D/install-$DT.log and $D/boot.log"