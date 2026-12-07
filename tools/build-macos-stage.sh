#!/bin/bash
# build-macos-stage.sh -- rebuild the XeGfx stack and repack the bare-metal stage payload. Run ON macOS.
#
# It builds the four kexts whose sources changed (XeGfx 0.0.49 without the folded NMXAccel,
# XeGfxAccel 0.9, XeGfxIntelFB 0.21, XeGfxAGDC 0.1.1), refuses a base that still exports NMXAccel,
# then replaces those four inside xegfx-stage.tar.gz and writes it to baremetal/stage/ (plus the
# ESP and the sibling usb-stage-payload directory when they are present).
#
#   tools/build-macos-stage.sh                 # build, repack
#   XEGFX_STAGE_TAR=... tools/build-macos-stage.sh   # use another tar as the source
#
# The 224 MB of prebuilt userland (NVMTLDriver.bundle, nvmtl/) cannot live in git; on a fresh
# clone it is downloaded from the release asset of the GitHub repo (XEGFX_GITHUB_REPO) unless a
# local tar exists. After the build, upload the new payload with
#   gh release upload <tag> baremetal/stage/xegfx-stage.tar.gz --clobber
#
# Environment: OUTROOT (default ~/src/XeGfx-build/kexts) for the per-kext build scripts,
# SDKROOT for build_xegfxintelfb.sh, XEGFX_GITHUB_REPO, XEGFX_STAGE_TAR.
# <wtl> project: xegfx | author: watchthelight </wtl>
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
BARE="$ROOT/baremetal"
OUTROOT=${OUTROOT:-$HOME/src/XeGfx-build/kexts}
BASE="$ROOT/out/XeGfx.kext"
ACCEL="$OUTROOT/XeGfxAccel/26/XeGfxAccel.kext"
INTELFB="$OUTROOT/XeGfxIntelFB/XeGfxIntelFB.kext"
AGDC="$OUTROOT/XeGfxAGDC/XeGfxAGDC.kext"
GH_REPO=${XEGFX_GITHUB_REPO:-pratygotsomerealtaste-create/xegfx-baremetal}
ASSET=xegfx-stage.tar.gz
STAGE_OUT="$BARE/stage"
STAGE_TAR="$STAGE_OUT/$ASSET"

# The payload directory next to the MACOSVM checkout; the ESP copy is updated too when it is
# there. On a plain clone only $BARE/stage exists.
REPO="$ROOT/../.."; if [ -d "$REPO" ]; then REPO=$(cd "$REPO" && pwd); fi
REPO_PAYLOAD=""
[ -d "$REPO/usb-stage-payload/EFI/xegfx" ] && REPO_PAYLOAD="$REPO/usb-stage-payload/EFI/xegfx"
ESP=/Volumes/EFI/EFI/xegfx
SRC_TAR=${XEGFX_STAGE_TAR:-}

ver(){ /usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$1/Contents/Info.plist" 2>/dev/null; }

# ---------------------------------------------------------------- the base payload to rebuild
pick_src_tar(){
  local tag
  [ -n "$SRC_TAR" ] && { echo "$SRC_TAR"; return; }
  [ -f "$STAGE_TAR" ] && { echo "$STAGE_TAR"; return; }          # a previous build in this clone
  [ -f "$ESP/$ASSET" ] && { echo "$ESP/$ASSET"; return; }        # a mounted ESP
  [ -n "$REPO_PAYLOAD" ] && [ -f "$REPO_PAYLOAD/$ASSET" ] && { echo "$REPO_PAYLOAD/$ASSET"; return; }
  tag=${XEGFX_STAGE_TAG:-}
  [ -z "$tag" ] && [ -x "$(command -v gh)" ] && tag=$(gh release view --repo "$GH_REPO" --json tagName --jq .tagName 2>/dev/null)
  [ -z "$tag" ] && tag=$(curl -fsSI -o /dev/null -w '%{redirect_url}' "https://github.com/$GH_REPO/releases/latest" 2>/dev/null | sed 's#.*/tag/##')
  [ -n "$tag" ] || return 1
  mkdir -p "$STAGE_OUT"
  echo "  no local payload: downloading $ASSET from $GH_REPO release $tag ..." >&2
  if curl -fSL --progress-bar -o "$STAGE_TAR" "https://github.com/$GH_REPO/releases/download/$tag/$ASSET" >&2; then
    echo "$STAGE_TAR"; return
  fi
  echo "  download FAILED ($tag) -- mount the ESP or set XEGFX_STAGE_TAR=/path/to/$ASSET" >&2
  return 1
}
SRC_TAR=$(pick_src_tar) || exit 1
[ -f "$SRC_TAR" ] || { echo "STOP: no $ASSET to rebuild from (tried $STAGE_TAR, $ESP, $REPO_PAYLOAD and $GH_REPO)"; exit 1; }

echo "== build =="
"$ROOT/build/build_xegfx.sh" || { echo "build_xegfx.sh failed (XeGfx.kext)"; exit 1; }
"$ROOT/build/build_xegfxaccel.sh" || { echo "build_xegfxaccel.sh failed"; exit 1; }
[ -d "$ACCEL" ] || { echo "STOP: $ACCEL missing; export OUTROOT=<dir> (default ~/src/XeGfx-build/kexts)"; exit 1; }
"$ROOT/build/build_xegfxintelfb.sh" || { echo "build_xegfxintelfb.sh failed"; exit 1; }
[ -d "$INTELFB" ] || { echo "STOP: $INTELFB missing; export OUTROOT=<dir>"; exit 1; }
"$ROOT/build/build_xegfxagdc.sh" || { echo "build_xegfxagdc.sh failed"; exit 1; }
[ -d "$AGDC" ] || { echo "STOP: $AGDC missing; export OUTROOT=<dir>"; exit 1; }

# The base must be the passive build. A folded NMXAccel class takes over the accelerator and,
# with XeGfxAccel in the same AuxKC, kills that kext's load with the duplicate-class error.
if nm -gU "$BASE/Contents/MacOS/XeGfx" | grep -q NMXAccel; then
  echo "STOP: XeGfx.kext still exports NMXAccel (folded build)."
  echo "      The fold is removed in kext/Info.plist, tools/link.sh and"
  echo "      kexts/XeGfxAccel/accel/nvrm-accel.cpp; rebuild with a clean out/."
  exit 1
fi
if ! nm -gU "$ACCEL/Contents/MacOS/XeGfxAccel" | grep -q NMXAccel; then
  echo "STOP: XeGfxAccel.kext does not export NMXAccel; nothing would match the accelerator"
  echo "      personality (check build/build_xegfxaccel.sh -DNMX_ACCEL -DNMX_XEGFX)."
  exit 1
fi
printf '  XeGfx %s (%s B) base exports no NMXAccel\n' "$(ver "$BASE")" "$(stat -f %z "$BASE/Contents/MacOS/XeGfx")"
printf '  XeGfxAccel %s (%s B)\n' "$(ver "$ACCEL")" "$(stat -f %z "$ACCEL/Contents/MacOS/XeGfxAccel")"
printf '  XeGfxIntelFB %s (%s B)\n' "$(ver "$INTELFB")" "$(stat -f %z "$INTELFB/Contents/MacOS/XeGfxIntelFB")"
printf '  XeGfxAGDC %s (%s B)\n' "$(ver "$AGDC")" "$(stat -f %z "$AGDC/Contents/MacOS/XeGfxAGDC")"

echo "== repack $(basename "$SRC_TAR") =="
WORK=$(mktemp -d) || exit 1
trap 'rm -rf "$WORK"' EXIT
tar -xzf "$SRC_TAR" -C "$WORK" || exit 1
[ -d "$WORK/xegfx-stage" ] || { echo "STOP: the extracted payload has no xegfx-stage/"; exit 1; }
for k in XeGfx XeGfxAccel XeGfxIntelFB XeGfxAGDC; do
  rm -rf "$WORK/xegfx-stage/kexts/$k.kext"
  case "$k" in
    XeGfx) src="$BASE" ;;
    XeGfxAccel) src="$ACCEL" ;;
    XeGfxIntelFB) src="$INTELFB" ;;
    XeGfxAGDC) src="$AGDC" ;;
  esac
  ditto --norsrc --noextattr "$src" "$WORK/xegfx-stage/kexts/$k.kext" || exit 1
  find "$WORK/xegfx-stage/kexts/$k.kext" -name '._*' -delete
  echo "  replaced $k.kext ($(ver "$WORK/xegfx-stage/kexts/$k.kext"))"
done
# The payload's scripts and tools come from THIS repo, not from the release asset: a release
# asset is only the binaries, and a script fix in the repo must reach the payload.
rm -rf "$WORK/xegfx-stage/scripts" "$WORK/xegfx-stage/bin"
ditto --norsrc --noextattr "$BARE/scripts" "$WORK/xegfx-stage/scripts" || exit 1
ditto --norsrc --noextattr "$BARE/bin" "$WORK/xegfx-stage/bin" || exit 1
find "$WORK/xegfx-stage/scripts" "$WORK/xegfx-stage/bin" -name '._*' -delete
echo "  replaced scripts/ and bin/ from $BARE ($(ls "$WORK/xegfx-stage/scripts" | wc -l | tr -d ' ') files)"
# deterministic so every copy hashes the same: same owner, no extended attributes
NEW="$WORK/$ASSET"
( cd "$WORK" && COPYFILE_DISABLE=1 tar --uid=0 --gid=0 --numeric-owner -czf "$NEW" xegfx-stage ) || exit 1
S=$(shasum -a 256 "$NEW" | cut -d' ' -f1)

mkdir -p "$STAGE_OUT"
cp "$NEW" "$STAGE_TAR"
write_back(){
  local d="$1"
  [ -n "$d" ] && [ -d "$d" ] || return 2
  cp "$NEW" "$d/$ASSET" || return 1
  printf '  %s  %s\n' "$(shasum -a 256 "$d/$ASSET" | cut -d' ' -f1)" "$d/$ASSET"
}
write_back "$REPO_PAYLOAD" || echo "  (no repo payload dir next to the checkout; skipped)"
if [ -d "$ESP" ] && [ -w "$ESP" ]; then
  write_back "$ESP" || echo "  (ESP copy failed)"
else
  echo "  ($ESP not mounted; the ESP copy is stale until you copy $STAGE_TAR over)"
fi
echo "  new payload: $STAGE_TAR ($S)"

cat <<EOF

== next ================================================================
1. Sanity-check the payload (read-only, changes nothing):
     sudo bash $BARE/scripts/install-xegfx-baremetal.sh --inspect /tmp/xegfx-stage
     sudo bash $BARE/scripts/install-xegfx-baremetal.sh --dry-run  /tmp/xegfx-stage
   with the payload extracted first:
     sudo rm -rf /tmp/xegfx-stage && sudo tar -xzf $STAGE_TAR -C /tmp
2. Install (all four kexts into the AuxKC, no OpenCore injection, no runtime load):
     sudo bash /tmp/xegfx-stage/scripts/install-xegfx-baremetal.sh
   It refuses a base that still exports NMXAccel or matches XeGfxArm, and writes a timestamped
   rollback directory with a restore.sh.
3. Boot with the config this machine already boots, without -xegfxnoauto in boot-args
   (or -xegfxprobeonly for a read-only first pass). Log: /Library/XeGfx/boot.log.
4. Publish the rebuilt payload for the next clone:
     gh release upload <tag> $STAGE_TAR --clobber
=======================================================================
EOF