#!/usr/bin/env bash
# UniXNU-sheng packaging entrypoint.
# Builds and packages boot.img, payload.img, kernel.macho and package.manifest.json
# via UniXNU's "unixnu release" pipeline.
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: scripts/package.sh [OPTIONS] [-- EXTRA_UNIXNU_ARGS...]

Options:
  --os <macos|macos-27|27|26|17|PROFILE>
                          Target OS profile (default: macos-27). "macos" aliases "macos-27".
  --unixnu <path>         Path to UniXNU checkout (overrides UNIXNU_ROOT and board.toml).
  --page-size <16k|4k>    CPU page size (default: 16k for macos/27, 4k for 26/17).
                          GPU SMMU always uses 4 KiB pages (16K/4K hybrid on 16k).
  --gpu-backend <native|m2v>
                          Metal GPU backend (default: native [NativeMetal]).
  --ram <8gb|12gb|16gb|all>
                          UEFI RAM memory-map target (default: 8gb; "all" builds
                          boot-8gb.img, boot-12gb.img and boot-16gb.img).
  --uefi <path>           Path to uefi-sheng checkout (forwarded to unixnu).
  --init-data             Create a new installation Data seed if none exists (forwarded).
  --vendor-source <path>  Optional vendor firmware dump directory/image for extract-files.py.
  --skip-extract          Skip extract-files.py and allow missing optional proprietary firmware
                          (sets UNIXNU_ALLOW_MISSING_FIRMWARE=1 for clean OSS CI).
  --dry-run               Print resolved paths, defconfig and command without building.
  -h, --help              Show this help text and exit.

Any other options (such as --no-deps, --check, --unique-chip-id, --data-ramdisk, --ipsw)
are forwarded directly to "unixnu release".
EOF
}

DEVICE=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OS_RAW=""
UNIXNU_ARG="${UNIXNU_ROOT:-}"
PAGE_SIZE_RAW=""
GPU_BACKEND="${UNIXNU_GPU_BACKEND:-native}"
RAM_RAW="${SHENG_RAM_GB:-8gb}"
UEFI_ARG="${UNIXNU_UEFI:-}"
INIT_DATA=0
SKIP_EXTRACT=0
VENDOR_SOURCE="${SHENG_VENDOR_SOURCE:-}"
DRY_RUN=0
NO_DEPS=0
EXTRA_ARGS=()

while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help)
      usage
      exit 0
      ;;
    --os)
      [ $# -ge 2 ] || { echo "error: --os requires a value" >&2; exit 2; }
      OS_RAW="$2"; shift 2
      ;;
    --os=*)
      OS_RAW="${1#*=}"; shift
      ;;
    --unixnu)
      [ $# -ge 2 ] || { echo "error: --unixnu requires a path" >&2; exit 2; }
      UNIXNU_ARG="$2"; shift 2
      ;;
    --unixnu=*)
      UNIXNU_ARG="${1#*=}"; shift
      ;;
    --page-size)
      [ $# -ge 2 ] || { echo "error: --page-size requires 16k or 4k" >&2; exit 2; }
      PAGE_SIZE_RAW="$2"; shift 2
      ;;
    --page-size=*)
      PAGE_SIZE_RAW="${1#*=}"; shift
      ;;
    --gpu-backend)
      [ $# -ge 2 ] || { echo "error: --gpu-backend requires native or m2v" >&2; exit 2; }
      GPU_BACKEND="$2"; shift 2
      ;;
    --gpu-backend=*)
      GPU_BACKEND="${1#*=}"; shift
      ;;
    --ram)
      [ $# -ge 2 ] || { echo "error: --ram requires 8gb, 12gb, 16gb, or all" >&2; exit 2; }
      RAM_RAW="$2"; shift 2
      ;;
    --ram=*)
      RAM_RAW="${1#*=}"; shift
      ;;
    --uefi)
      [ $# -ge 2 ] || { echo "error: --uefi requires a path" >&2; exit 2; }
      UEFI_ARG="$2"; shift 2
      ;;
    --uefi=*)
      UEFI_ARG="${1#*=}"; shift
      ;;
    --init-data)
      INIT_DATA=1; shift
      ;;
    --skip-extract)
      SKIP_EXTRACT=1; shift
      ;;
    --vendor-source)
      [ $# -ge 2 ] || { echo "error: --vendor-source requires a path" >&2; exit 2; }
      VENDOR_SOURCE="$2"; shift 2
      ;;
    --vendor-source=*)
      VENDOR_SOURCE="${1#*=}"; shift
      ;;
    --dry-run)
      DRY_RUN=1; shift
      ;;
    --no-deps)
      NO_DEPS=1
      EXTRA_ARGS+=("$1"); shift
      ;;
    --)
      shift
      EXTRA_ARGS+=("$@")
      break
      ;;
    *)
      EXTRA_ARGS+=("$1"); shift
      ;;
  esac
done

case "${OS_RAW:-macos}" in
  macos|macos-27|macos-27.3-26C5035r)
    OS_ARG="macos-27"
    OS_PROFILE="macos-27.3-26C5035r"
    DEFAULT_PAGE_SIZE="16k"
    ;;
  27|ipados-27|ipados-27.0.1-24A446)
    OS_ARG="27"
    OS_PROFILE="ipados-27.0.1-24A446"
    DEFAULT_PAGE_SIZE="16k"
    ;;
  26|ipados-26|ipados-26.2-23F84)
    OS_ARG="26"
    OS_PROFILE="ipados-26.2-23F84"
    DEFAULT_PAGE_SIZE="4k"
    ;;
  17|ipados-17|ipados-17.0-21A5248v)
    OS_ARG="17"
    OS_PROFILE="ipados-17.0-21A5248v"
    DEFAULT_PAGE_SIZE="4k"
    ;;
  *)
    OS_ARG="$OS_RAW"
    OS_PROFILE="$OS_RAW"
    DEFAULT_PAGE_SIZE="16k"
    ;;
esac

case "${PAGE_SIZE_RAW:-$DEFAULT_PAGE_SIZE}" in
  16k|16K|16384)
    PAGE_SIZE_LABEL="16k"
    PAGE_SIZE_BYTES="16384"
    ;;
  4k|4K|4096)
    PAGE_SIZE_LABEL="4k"
    PAGE_SIZE_BYTES="4096"
    ;;
  *)
    echo "error: unsupported --page-size '${PAGE_SIZE_RAW}' (expected 16k or 4k)" >&2
    exit 2
    ;;
esac

case "$GPU_BACKEND" in
  native|m2v) ;;
  *)
    echo "error: unsupported --gpu-backend '${GPU_BACKEND}' (expected native or m2v)" >&2
    exit 2
    ;;
esac

case "$RAM_RAW" in
  8|8gb|8GB)
    RAM_LABEL="8gb"
    RAM_TARGETS=(8)
    ;;
  12|12gb|12GB)
    RAM_LABEL="12gb"
    RAM_TARGETS=(12)
    ;;
  16|16gb|16GB)
    RAM_LABEL="16gb"
    RAM_TARGETS=(16)
    ;;
  all|ALL)
    RAM_LABEL="all"
    RAM_TARGETS=(8 12 16)
    ;;
  *)
    echo "error: unsupported --ram '${RAM_RAW}' (expected 8gb, 12gb, 16gb, or all)" >&2
    exit 2
    ;;
esac
PRIMARY_RAM_GB="${RAM_TARGETS[0]}"

if [ "$OS_ARG" = "17" ] || [ "$OS_ARG" = "26" ]; then
  if [ "$PAGE_SIZE_LABEL" = "16k" ]; then
    echo "error: --page-size 16k is only supported for macOS 27 and iPadOS 27 (got --os ${OS_ARG})" >&2
    exit 2
  fi
fi

# Resolve defconfig override only when explicitly choosing optional 4K CPU on 16K-default profiles.
DEFCONFIG_OVERRIDE=""
if [ "$PAGE_SIZE_LABEL" = "4k" ]; then
  case "$OS_ARG" in
    macos-27) DEFCONFIG_OVERRIDE="sheng_macos_4k_defconfig" ;;
    27) DEFCONFIG_OVERRIDE="sheng_ipados27_4k_defconfig" ;;
  esac
fi

if [ -n "$UNIXNU_ARG" ]; then
  UNIXNU="$UNIXNU_ARG"
else
  UNIXNU=$(python3 - "$DEVICE/board.toml" <<'PY'
import sys, tomllib
package = tomllib.load(open(sys.argv[1], 'rb')).get('package', {})
if 'unixnu' not in package:
    sys.exit('board.toml needs [package] unixnu = "<path of the UniXNU checkout, relative to this repository>"')
print(package['unixnu'])
PY
  )
fi
case "$UNIXNU" in
  /*) ROOT="$UNIXNU" ;;
  *) ROOT=$(cd "$DEVICE/$UNIXNU" && pwd) ;;
esac
[ -f "$ROOT/unixnu" ] || { echo "error: UniXNU entrypoint not found at $ROOT/unixnu" >&2; exit 1; }

export UNIXNU_PAGE_SIZE="$PAGE_SIZE_BYTES"
export UNIXNU_GPU_BACKEND="$GPU_BACKEND"
export UNIXNU_UNIQUE_CHIP_ID="${UNIXNU_UNIQUE_CHIP_ID:-00000001}"
export SHENG_RAM_GB="$PRIMARY_RAM_GB"
if [ -n "${UNIXNU_FIRMWARE_DEFINES:-}" ]; then
  BASE_FW_DEFINES="${UNIXNU_FIRMWARE_DEFINES},"
else
  BASE_FW_DEFINES=""
fi
export UNIXNU_FIRMWARE_DEFINES="${BASE_FW_DEFINES}SHENG_RAM_GB=${PRIMARY_RAM_GB}"
if [ "$SKIP_EXTRACT" = 1 ]; then
  export UNIXNU_ALLOW_MISSING_FIRMWARE=1
fi

RELEASE_ARGS=(release -D "$DEVICE" --os "$OS_ARG" --gpu-backend "$GPU_BACKEND")
[ -n "$UEFI_ARG" ] && RELEASE_ARGS+=(--uefi "$UEFI_ARG")
[ "$INIT_DATA" = 1 ] && RELEASE_ARGS+=(--init-data)
[ ${#EXTRA_ARGS[@]} -gt 0 ] && RELEASE_ARGS+=("${EXTRA_ARGS[@]}")

if [ "$DRY_RUN" = 1 ]; then
  echo "device:        $DEVICE"
  echo "unixnu:        $ROOT"
  echo "os:            $OS_ARG ($OS_PROFILE)"
  echo "page_size:     $PAGE_SIZE_LABEL ($PAGE_SIZE_BYTES bytes)"
  echo "gpu_backend:   $GPU_BACKEND"
  echo "ram_target:    $RAM_LABEL (SHENG_RAM_GB=${RAM_TARGETS[*]})"
  echo "defconfig:     ${DEFCONFIG_OVERRIDE:-<board.toml default>}"
  echo "skip_extract:  $SKIP_EXTRACT"
  echo "command:       python3 $ROOT/unixnu ${RELEASE_ARGS[*]}"
  exit 0
fi

# Prepare Ath12kWifi upstream Linux driver sources when Wi-Fi is enabled.
WIFI_FETCH="$DEVICE/drivers/Ath12kWifi/tools/fetch-sources.py"
if [ "$NO_DEPS" = 0 ] && [ -f "$WIFI_FETCH" ]; then
  if [ ! -d "$DEVICE/drivers/Ath12kWifi/deps/linux" ]; then
    python3 "$WIFI_FETCH"
  fi
fi

# Handle proprietary vendor firmware extraction cleanly (uses @fetch mirror when VENDOR_SOURCE is unset).
if [ "$SKIP_EXTRACT" = 0 ] && [ -f "$DEVICE/scripts/extract-files.py" ]; then
  if [ -n "$VENDOR_SOURCE" ]; then
    python3 "$DEVICE/scripts/extract-files.py" "$VENDOR_SOURCE" --device "$DEVICE"
  else
    python3 "$DEVICE/scripts/extract-files.py" --device "$DEVICE"
  fi
fi

# [B2 v1.1.2] Fix ISS #387: extract Touch ID TAs (fpcsheng.mbn + keymint.mbn) BEFORE runtime build.
if [ "$SKIP_EXTRACT" = 0 ] && [ -f "$DEVICE/scripts/download-sheng-firmware.py" ] && [ -f "$DEVICE/scripts/extract-sheng-firmware.py" ]; then
  UNIXNU_DEVICE="$DEVICE" python3 "$DEVICE/scripts/download-sheng-firmware.py"
  UNIXNU_DEVICE="$DEVICE" python3 "$DEVICE/scripts/extract-sheng-firmware.py" --delete-archive
  for _ta in fpcsheng.mbn keymint.mbn; do
    [ -f "$DEVICE/.cache/firmware/qcom/sm8550/sheng/$_ta" ] || { echo "FATAL: missing Touch ID TA: $_ta" >&2; exit 1; }
  done
  export UNIXNU_REQUIRE_FINGERPRINT_TA=1
fi

# [B2 v1.1.2] Force fresh NativeMetal #155 (2ff51c48) dylib build instead of reusing older cached dylibs.
rm -rf "$ROOT/out/sheng/$OS_PROFILE/sheng_macos/tree/build/native-metal"

# [B2 v1.1.2] Apply verified QcomDwc3#8 deep-sleep RPMh quiesce overlay & run Apple Clang host tests.
if [ -f "$DEVICE/patches/b2_overlay/qcomdwc3_sleep_v5.patch" ] && [ -f "$DEVICE/patches/b2_overlay/SHA256SUMS" ]; then
  _sha_dwc3=$(awk '$2=="patches/b2_overlay/qcomdwc3_sleep_v5.patch"{print $1}' "$DEVICE/patches/b2_overlay/SHA256SUMS")
  if ! grep -q "qcom_dwc3_sleep_quiesce" "$DEVICE/drivers/QcomDwc3/QcomDwc3.cpp" 2>/dev/null; then
    git -C "$DEVICE/drivers/QcomDwc3" fetch origin main
    git -C "$DEVICE/drivers/QcomDwc3" checkout --force 7a21e1b48442ff8db3d055eef04764955649837f
    python3 "$DEVICE/tools/apply_verified_overlay.py" \
      --repo "$DEVICE/drivers/QcomDwc3" \
      --expect-base-sha 7a21e1b48442ff8db3d055eef04764955649837f \
      --patch "$DEVICE/patches/b2_overlay/qcomdwc3_sleep_v5.patch=$_sha_dwc3"
  fi
  if [ "$(uname -s)" = "Darwin" ]; then
    echo "=== [B2] Running Apple Clang ASan+UBSan host tests (QcomDwc3#8 + #388 + OS4.0.4.0 + #332) ==="
    for _t in dwc3_sleep_host ucsi_host usb_host_guard_host; do
      xcrun clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
        -I"$DEVICE/drivers/QcomDwc3" "$DEVICE/drivers/QcomDwc3/tests/$_t.cpp" -o "/tmp/$_t"
      "/tmp/$_t"
    done
    python3 "$DEVICE/scripts/check-sheng-sleep-host.py"
    python3 "$DEVICE/scripts/check-qsh-als-host.py"
    python3 "$DEVICE/scripts/check-lid-clamshell-host.py"
    python3 "$DEVICE/scripts/check-power-policy-host.py"
    python3 "$DEVICE/scripts/check-battery-host.py"
    python3 "$DEVICE/scripts/check-sheng-dp-host.py"
    echo "=== [Cand1] Running Apple Clang ASan+UBSan responsiveness host tests (full DPU9 + standby.py + swap-diag + GPU wake + CPU HID wake) ==="
    grep -q "sheng_gpu_note_submit" "$ROOT/drivers/Adreno740/NativeAdrenoPublish.cpp" || { echo "FATAL: Adreno740 0001 hook missing before build!" >&2; exit 1; }
    python3 "$DEVICE/scripts/check-swap-diag-host.py" --unixnu "$ROOT"
    python3 "$DEVICE/scripts/check-gpu-dcvs-policy-host.py"
    python3 "$DEVICE/scripts/check-cpufreq-snapshot-host.py"
    _sm_kit="$ROOT/out/sheng/$OS_PROFILE/sheng_macos/tree/kits/Sm8550Platform"
    if [ -d "$_sm_kit" ]; then
      python3 "$DEVICE/scripts/check-sheng-dpu9-frontend-host.py" --gop "$ROOT/drivers/GopFramebuffer" --kit "$_sm_kit"
    else
      python3 "$DEVICE/scripts/check-sheng-dpu9-frontend-host.py" --gop "$ROOT/drivers/GopFramebuffer" --frontend-only
    fi
  fi
fi

run_unixnu() {
  if [ -n "$DEFCONFIG_OVERRIDE" ]; then
    python3 - "$ROOT" "$DEVICE" "$DEFCONFIG_OVERRIDE" "$@" <<'PY'
import sys
from pathlib import Path

root, device, defconfig, *argv = sys.argv[1:]
sys.path.insert(0, str(Path(root) / 'scripts'))
from unixnu import cli, config as cfg

board_path = (Path(device) / 'board.toml').resolve()
orig_load_toml = cfg.load_toml


def patched_load_toml(path):
    data = orig_load_toml(path)
    if Path(path).resolve() == board_path:
        pkg = data.setdefault('package', {}).setdefault('defconfig', {})
        for key in list(pkg):
            if defconfig.startswith('sheng_macos') and key.startswith('macos-'):
                pkg[key] = defconfig
            elif defconfig.startswith('sheng_ipados27') and key.startswith('ipados-27'):
                pkg[key] = defconfig
    return data


cfg.load_toml = patched_load_toml
cli.main(argv)
PY
  else
    python3 "$ROOT/unixnu" "$@"
  fi
}

run_unixnu "${RELEASE_ARGS[@]}"

# Resolve active work directory and emit explicit boot-<ram>gb.img target(s).
CONFIG_DIR_NAME="${DEFCONFIG_OVERRIDE%_defconfig}"
if [ -z "$CONFIG_DIR_NAME" ]; then
  case "$OS_ARG" in
    macos-27) CONFIG_DIR_NAME="sheng_macos" ;;
    27) CONFIG_DIR_NAME="sheng_ipados27" ;;
    26) CONFIG_DIR_NAME="sheng_ipados26" ;;
    17) CONFIG_DIR_NAME="sheng" ;;
  esac
fi
WORK_DIR="$ROOT/out/sheng/$OS_PROFILE/$CONFIG_DIR_NAME"
if [ -f "$WORK_DIR/boot/boot.img" ]; then
  cp -f "$WORK_DIR/boot/boot.img" "$WORK_DIR/boot/boot-${PRIMARY_RAM_GB}gb.img"
  for RAM_GB in "${RAM_TARGETS[@]:1}"; do
    export SHENG_RAM_GB="$RAM_GB"
    export UNIXNU_FIRMWARE_DEFINES="${BASE_FW_DEFINES}SHENG_RAM_GB=${RAM_GB}"
    FW_ARGS=(build firmware -D "$DEVICE" --os "$OS_ARG" --skip-preflight)
    IMG_ARGS=(bootimg -D "$DEVICE" --os "$OS_ARG" -o "$WORK_DIR/boot/boot-${RAM_GB}gb.img")
    if [ -n "$UEFI_ARG" ]; then
      FW_ARGS+=(--uefi "$UEFI_ARG")
      IMG_ARGS+=(--uefi "$UEFI_ARG")
    fi
    run_unixnu "${FW_ARGS[@]}"
    run_unixnu "${IMG_ARGS[@]}"
  done
fi

# [B2 v1.1.2] Strict post-build binary provenance audit before artifact upload.
if [ -f "$WORK_DIR/kernel/kernel.macho" ] && [ -f "$WORK_DIR/payload/payload.img" ]; then
  xcrun nm -j "$WORK_DIR/kernel/kernel.macho" > /tmp/nm_b2_pkg.txt
  python3 - "$WORK_DIR" /tmp/nm_b2_pkg.txt <<'PY'
import hashlib, pathlib, sys, zlib
work = pathlib.Path(sys.argv[1])
nm = set(pathlib.Path(sys.argv[2]).read_text().splitlines())
kbytes = (work / 'kernel/kernel.macho').read_bytes()
for sym in ('_sheng_usb_sleep_quiescing', '_sheng_video_sleep_quiesce', '_qcom_dwc3_sleep_quiesce',
            '_sheng_cursor_defer_snapshot_v1', '_sheng_gpu_note_submit', '_sheng_cpufreq_note_hid'):
    assert sym in nm, f'Cand1 kernel missing required symbol: {sym}'
for s in (b'native-ufs-partition=unixnu', b'dp-always-reg', b'sheng_ext_display_publish_dt',
          b'dpu-cursor-defer-us', b'gpu-dcvs-submit-wake', b'gpu-dcvs-wake-level', b'cpufreq-hid-wake'):
    assert s in kbytes, f'Cand1 kernel missing {s!r}'
pdata = (work / 'payload/payload.img').read_bytes()
idx = pdata.find(b'NGPUADD2')
assert idx >= 0, 'NGPUADD2 missing from payload.img'
ga = pdata[idx : idx + 32 * 1024 * 1024]
pos, saw_155, saw_134, saw_196 = 0, False, False, False
while True:
    z = ga.find(b'\x78\xda', pos)
    if z < 0: break
    try:
        dec = zlib.decompressobj().decompress(ga[z:])
        if b'NATIVE_METAL_DISABLE_CS_TEX_UCHE' in dec: saw_155 = True
        if b'NM_AIR_CS_NOSALU' in dec: saw_134 = True
        if b'NMV2CounterSampleBuffer' in dec: saw_196 = True
    except Exception:
        pass
    pos = z + 2
assert saw_155 and not saw_134 and not saw_196, f'Cand1 NativeMetal isolation mismatch: 155={saw_155} 134={saw_134} 196={saw_196}'
assert b'keymint.mbn' in ga and b'fpcsheng.mbn' in ga, 'Touch ID TAs missing from NGPUADD2!'
print('CAND1_PROVENANCE_AUDIT=PASS', 'kernel_sha256=' + hashlib.sha256(kbytes).hexdigest())
PY
fi
