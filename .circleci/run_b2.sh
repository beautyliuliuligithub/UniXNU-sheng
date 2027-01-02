#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# CircleCI M4 Pro (Xcode 26.6.0) helper for sheng v1.1.2 dual-boot 12GB B2.
set -euo pipefail

STEP="${1:-}"
REPO_DIR="${CIRCLE_WORKING_DIRECTORY:-$PWD}"
REPO_DIR="${REPO_DIR/#\~/$HOME}"
cd "$REPO_DIR"

step_probe() {
  uname -a
  echo "ncpu=$(sysctl -n hw.ncpu) mem_gb=$(( $(sysctl -n hw.memsize) / 1073741824 ))"
  df -h
  xcodebuild -version
  xcrun --sdk iphoneos --show-sdk-version
  xcrun --sdk macosx --show-sdk-version
}

step_setup() {
  mkdir -p "$REPO_DIR/out_artifacts"

  echo "=== Verify B2 & Candidate 2 overlay SHA-256 manifests ==="
  shasum -a 256 -c "$REPO_DIR/patches/b2_overlay/SHA256SUMS" | tee "$REPO_DIR/out_artifacts/00_b2_patches.sha256"
  shasum -a 256 -c "$REPO_DIR/patches/cand2_overlay/SHA256SUMS" | tee "$REPO_DIR/out_artifacts/00_cand2_patches.sha256"

  echo "=== Init board submodules & apply ShengUfs dual-boot unixnu patch ==="
  git submodule update --init --recursive
  git -C drivers/ShengUfs apply --check "$REPO_DIR/patches/dualboot-shengufs-unixnu.patch"
  git -C drivers/ShengUfs apply "$REPO_DIR/patches/dualboot-shengufs-unixnu.patch"

  PIN_UNIXNU="114d5fa7cfd0a8108a5c40e95dea0fd6c6aa1197"
  PIN_NM="ec57ce5b9e57eba06d177687e16e5bde364b2ba6"
  PIN_UEFI="f8cd5789f33614fabee0901fbb512b050efbaa58"

  echo "=== Clone pinned UniXNU & uefi-sheng ==="
  rm -rf "$REPO_DIR/UniXNU" "$REPO_DIR/uefi-sheng"
  git clone --filter=blob:none https://github.com/UniXNU/UniXNU.git "$REPO_DIR/UniXNU"
  git -C "$REPO_DIR/UniXNU" checkout --force "$PIN_UNIXNU"
  git -C "$REPO_DIR/UniXNU" submodule update --init --recursive

  echo "=== Apply verified UniXNU#486 (0005) & checkout NativeMetal#196 ($PIN_NM) ==="
  SHA_UNIXNU486=$(awk '$2=="patches/cand2_overlay/0005-unixnu-pr486-nativemetal-cpp-compile.patch"{print $1}' "$REPO_DIR/patches/cand2_overlay/SHA256SUMS")
  [ -n "$SHA_UNIXNU486" ] || { echo "FATAL: missing SHA for 0005 patch" >&2; exit 1; }
  python3 "$REPO_DIR/tools/apply_verified_overlay.py" \
    --repo "$REPO_DIR/UniXNU" \
    --expect-base-sha "$PIN_UNIXNU" \
    --patch "$REPO_DIR/patches/cand2_overlay/0005-unixnu-pr486-nativemetal-cpp-compile.patch=$SHA_UNIXNU486"
  git -C "$REPO_DIR/UniXNU/drivers/NativeMetal" fetch origin "$PIN_NM"
  git -C "$REPO_DIR/UniXNU/drivers/NativeMetal" checkout --force "$PIN_NM"
  # Commit updated gitlink + build-native-metal-plugin.py locally so unixnu fetch/feeds.py preserves ec57ce5b!
  git -C "$REPO_DIR/UniXNU" add scripts/build-native-metal-plugin.py drivers/NativeMetal
  git -C "$REPO_DIR/UniXNU" -c user.name=ci -c user.email=ci@local commit -m "ci(cand2): pin NativeMetal#196 ec57ce5b + UniXNU#486"

  git clone --filter=blob:none https://github.com/UniXNU/uefi-sheng.git "$REPO_DIR/uefi-sheng"
  git -C "$REPO_DIR/uefi-sheng" checkout --force "$PIN_UEFI"

  GOT_UNIXNU_BASE=$(git -C "$REPO_DIR/UniXNU" rev-parse HEAD~1)
  GOT_NM=$(git -C "$REPO_DIR/UniXNU/drivers/NativeMetal" rev-parse HEAD)
  GOT_IRIS=$(git -C "$REPO_DIR/drivers/QcomIris" rev-parse HEAD)
  GOT_UEFI=$(git -C "$REPO_DIR/uefi-sheng" rev-parse HEAD)
  echo "UniXNU_base=$GOT_UNIXNU_BASE"
  echo "NativeMetal=$GOT_NM"
  echo "QcomIris=$GOT_IRIS"
  echo "uefi-sheng=$GOT_UEFI"
  [ "$GOT_UNIXNU_BASE" = "$PIN_UNIXNU" ] || { echo "FATAL: UniXNU base SHA mismatch" >&2; exit 1; }
  [ "$GOT_NM" = "$PIN_NM" ] || { echo "FATAL: NativeMetal SHA mismatch" >&2; exit 1; }
  [ "$GOT_IRIS" = "3944d594347d39c4723e6fb41ac37018483e13e5" ] || { echo "FATAL: QcomIris SHA mismatch" >&2; exit 1; }
  [ "$GOT_UEFI" = "$PIN_UEFI" ] || { echo "FATAL: uefi-sheng SHA mismatch" >&2; exit 1; }

  echo "=== Install missing Homebrew build tools (without downgrading preinstalled formulas) ==="
  export PATH="/opt/homebrew/bin:/opt/homebrew/sbin:$HOME/.cargo/bin:$HOME/.local/bin:/usr/local/bin:$PATH"
  export HOMEBREW_NO_INSTALLED_DEPENDENTS_CHECK=1
  MISSING_PKGS=()
  for pkg in dtc llvm lld cmake mtools ninja bison pkgconf unifdef openssl@3 zstd glslang; do
    if brew list --formula "$pkg" >/dev/null 2>&1; then
      echo "brew: $pkg already installed"
    else
      MISSING_PKGS+=("$pkg")
    fi
  done
  # Only install python@3.14 if existing python3 lacks >=3.11 / tomllib (avoids ca-certificates relink conflict)
  if ! python3 -c 'import sys, tomllib; assert sys.version_info >= (3, 11)' >/dev/null 2>&1; then
    brew unlink ca-certificates >/dev/null 2>&1 || true
    MISSING_PKGS+=(python@3.14)
  else
    echo "python3 already >=3.11 with tomllib: $(command -v python3) ($(python3 --version))"
  fi
  if [ ${#MISSING_PKGS[@]} -gt 0 ]; then
    echo "brew: installing ${MISSING_PKGS[*]}"
    brew install "${MISSING_PKGS[@]}"
  fi
  brew link --overwrite ca-certificates >/dev/null 2>&1 || true

  echo "=== Install ipsw 3.1.763 (macOS arm64) ==="
  IPSW_VERSION="3.1.763"
  mkdir -p "$HOME/.local/bin" /tmp/ipsw-dl
  curl -fsSL --retry 6 --retry-delay 5 --retry-all-errors \
    "https://github.com/blacktop/ipsw/releases/download/v${IPSW_VERSION}/ipsw_${IPSW_VERSION}_macOS_arm64.tar.gz" \
    -o /tmp/ipsw.tar.gz
  tar -xzf /tmp/ipsw.tar.gz -C /tmp/ipsw-dl
  IPSW_BIN="$(find /tmp/ipsw-dl -type f -name ipsw | head -n 1)"
  [ -n "$IPSW_BIN" ] || { echo "FATAL: ipsw binary not found" >&2; exit 1; }
  install -m 0755 "$IPSW_BIN" "$HOME/.local/bin/ipsw"
  "$HOME/.local/bin/ipsw" version

  echo "=== Configure CLANG_BIN for EDK II CLANGPDB ==="
  LLVM_PREFIX=$(brew --prefix llvm)
  LLD_PREFIX=$(brew --prefix lld)
  TOOLCHAIN_DIR="$REPO_DIR/uefi-toolchain"
  mkdir -p "$TOOLCHAIN_DIR"
  for name in clang llvm-lib llvm-rc llvm-nm llvm-objcopy; do
    ln -sf "$LLVM_PREFIX/bin/$name" "$TOOLCHAIN_DIR/$name"
  done
  ln -sf "$LLD_PREFIX/bin/lld-link" "$TOOLCHAIN_DIR/lld-link"

  echo "=== Install pinned Rust toolchain + rust-src ==="
  PY3="/opt/homebrew/opt/python@3.14/bin/python3"
  [ -x "$PY3" ] || PY3="$(command -v python3)"
  RUST_CHANNEL="stable"
  TC_FILE="$REPO_DIR/UniXNU/drivers/NativeMetal/rust-toolchain.toml"
  if [ -f "$TC_FILE" ]; then
    PARSED=$("$PY3" - "$TC_FILE" <<'PY'
import tomllib, sys
from pathlib import Path
tc = tomllib.loads(Path(sys.argv[1]).read_text()).get('toolchain', {})
print(tc.get('channel', 'stable'))
PY
    )
    [ -n "$PARSED" ] && RUST_CHANNEL="$PARSED"
  fi
  curl -fsSL --retry 6 --retry-delay 5 --retry-all-errors https://sh.rustup.rs -o /tmp/rustup-init.sh
  sh /tmp/rustup-init.sh -y --no-modify-path --profile minimal \
    --default-toolchain "$RUST_CHANNEL" --component rust-src
  export PATH="$HOME/.cargo/bin:$PATH"
  cargo --version
  rustc --version
  rustup component list --installed | grep -q '^rust-src'

  cat >> "$BASH_ENV" <<EOF
export PATH="/opt/homebrew/opt/python@3.14/bin:/opt/homebrew/opt/bison/bin:/opt/homebrew/opt/unifdef/bin:/opt/homebrew/bin:/opt/homebrew/sbin:\$HOME/.cargo/bin:\$HOME/.local/bin:/usr/local/bin:\$PATH"
export CLANG_BIN="$TOOLCHAIN_DIR/"
export CARGO_TARGET_DIR="$REPO_DIR/NativeMetal/target"
export NATIVE_METAL_DIR="$REPO_DIR/UniXNU/drivers/NativeMetal"
export UNIXNU_NATIVEMETAL_DIR="$REPO_DIR/UniXNU/drivers/NativeMetal"
export UNIXNU_ROOT="$REPO_DIR/UniXNU"
export UNIXNU_DEVICE="$REPO_DIR"
EOF
  df -h
}

step_prep() {
  grep -q '^"data_gib" = 61$' "$REPO_DIR/board.toml"

  echo "=== Pre-extracting vendor firmware & Touch ID TAs (fpcsheng.mbn + keymint.mbn) ==="
  python3 "$REPO_DIR/scripts/extract-files.py" --device "$REPO_DIR"
  python3 "$REPO_DIR/scripts/download-sheng-firmware.py"
  python3 "$REPO_DIR/scripts/extract-sheng-firmware.py" --delete-archive
  for ta in fpcsheng.mbn keymint.mbn; do
    f="$REPO_DIR/.cache/firmware/qcom/sm8550/sheng/$ta"
    [ -f "$f" ] || { echo "FATAL: Missing Touch ID TA: $f" >&2; exit 1; }
    shasum -a 256 "$f" | tee -a "$REPO_DIR/out_artifacts/01_touchid_tas.sha256"
  done

  cd "$REPO_DIR/UniXNU"
  ./unixnu defconfig sheng_macos_defconfig -D "$REPO_DIR" --os macos-27
  ./unixnu fetch --os macos-27

  python3 - "$REPO_DIR" "$UNIXNU_DATA_VOLUME_UUID" "$UNIXNU_LAB_PASSWORD" <<'PY'
import json, os, subprocess, sys
from pathlib import Path
device = Path(sys.argv[1]).resolve()
pinned_uuid = sys.argv[2].strip().upper()
password = sys.argv[3]
root = device / 'UniXNU'
sys.path.insert(0, str(root / 'scripts'))
from unixnu.cli import parser as cli_parser, prepare
from unixnu.config import Context
from unixnu.ipsw import Ipsw
from unixnu.runtime import seed_uuid
ctx = Context(cli_parser().parse_args(['build', 'kernel', '-D', str(device), '--os', 'macos-27']))
prepare(ctx, ['kernel'])
runtime = ctx.work / 'runtime'
runtime.mkdir(parents=True, exist_ok=True)
seed = runtime / 'data.dbr'
if seed.is_file():
    cur = seed_uuid(ctx.tree, seed)
    if cur == pinned_uuid:
        print(f'Reusing data.dbr with exact UUID {cur}')
        raise SystemExit(0)
    seed.unlink()
os_img = Ipsw(ctx).disk_image('OS')
subprocess.run([
    'sudo', sys.executable, str(root / 'scripts/make-macos-data-seed.py'),
    str(os_img), str(seed),
    '--gib', str(ctx.board['payload']['runtime']['data_gib']),
    '--skip-setup', '--user-stdin', '--auto-login',
    '--volume-uuid', pinned_uuid,
], input=json.dumps({'name': 'unixnu', 'password': password}).encode(), check=True)
subprocess.run(['sudo', 'chown', str(os.getuid()), str(seed)], check=True)
got = seed_uuid(ctx.tree, seed)
assert got == pinned_uuid, f'Expected {pinned_uuid}, got {got}'
print(f'Created data.dbr with exact pinned UUID {got}')
PY
  python3 "$REPO_DIR/scripts/prepare-macos-install.py" --reuse-policies
  df -h
}

step_build() {
  cd "$REPO_DIR"
  GOT_NM=$(git -C "$REPO_DIR/UniXNU/drivers/NativeMetal" rev-parse HEAD)
  [ "$GOT_NM" = "ec57ce5b9e57eba06d177687e16e5bde364b2ba6" ] || { echo "FATAL: NativeMetal drifted to $GOT_NM before build!" >&2; exit 1; }
  echo "=== [Cand2] Running NativeMetal#196 C++ ASan+UBSan host tests ==="
  python3 "$REPO_DIR/UniXNU/drivers/NativeMetal/tools/run_cpp_tests.py"
  ./scripts/package.sh \
    --os macos-27 \
    --page-size 16k \
    --ram 12gb \
    --gpu-backend native \
    --unixnu "$REPO_DIR/UniXNU" \
    --uefi "$REPO_DIR/uefi-sheng" 2>&1 | tee "$REPO_DIR/b2_build.log"
  df -h
}

step_pack() {
  WORK_DIR="$REPO_DIR/UniXNU/out/sheng/macos-27.3-26C5035r/sheng_macos"
  STAGE="$REPO_DIR/dist_b2"
  OUT="$REPO_DIR/out_artifacts"
  rm -rf "$STAGE"
  mkdir -p "$STAGE" "$OUT"

  cp "$WORK_DIR/boot/boot-12gb.img" "$WORK_DIR/payload/payload.img" "$WORK_DIR/package.manifest.json" "$STAGE/"
  [ -f "$WORK_DIR/runtime/data.dbr" ] && cp "$WORK_DIR/runtime/data.dbr" "$STAGE/"

  python3 - "$STAGE" "$UNIXNU_DATA_VOLUME_UUID" <<'PY'
import json, pathlib, sys
stage = pathlib.Path(sys.argv[1])
expected_uuid = sys.argv[2].strip().upper()
m = json.loads((stage / 'package.manifest.json').read_text(encoding='utf-8'))
got_uuid = m.get('runtime', {}).get('data_volume_uuid')
assert got_uuid == expected_uuid, f'UUID mismatch: {got_uuid} != {expected_uuid}'
revs = m.get('revisions', {})
assert revs.get('driver:NativeMetal') == 'ec57ce5b9e57eba06d177687e16e5bde364b2ba6', revs
assert revs.get('driver:QcomIris') == '3944d594347d39c4723e6fb41ac37018483e13e5', revs
print(f'CAND2_MANIFEST_AUDIT=PASS uuid={got_uuid} nm={revs.get("driver:NativeMetal")[:10]} iris={revs.get("driver:QcomIris")[:10]}')
PY

  (cd "$STAGE" && shasum -a 256 boot-12gb.img payload.img package.manifest.json) | tee "$OUT/SHA256SUMS.txt"
  cp "$STAGE/package.manifest.json" "$OUT/package.manifest.json"
  grep -E 'CAND2_PROVENANCE_AUDIT|B2_V112_PROVENANCE_AUDIT|PASS|FAIL|host tests|Checks|total=|objc_NMV2BinaryArchiveCodec' "$REPO_DIR/b2_build.log" | tail -n 160 > "$OUT/cand2_audit_excerpt.txt" || true

  tar -cf - -C "$STAGE" . | zstd -T0 -12 -o "$OUT/sheng-v112-resp-cand2-nm196-12gb.tar.zst"
  shasum -a 256 "$OUT/sheng-v112-resp-cand2-nm196-12gb.tar.zst" | tee -a "$OUT/SHA256SUMS.txt"
  ls -lh "$STAGE" "$OUT"
}

case "$STEP" in
  probe) step_probe ;;
  setup) step_setup ;;
  prep)  step_prep ;;
  build) step_build ;;
  pack)  step_pack ;;
  *) echo "Usage: $0 {probe|setup|prep|build|pack}" >&2; exit 2 ;;
esac
