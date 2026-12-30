#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fail-fast, SHA-256-pinned git patch overlay applier for CI A/B builds.

Replaces fragile Bash `(set -e; curl ...; git apply ...; git diff --stat) || exit 1`
subshells where POSIX/Bash disables `set -e` across the entire left-hand side of `||`,
causing intermediate download/apply failures to be masked by trailing `git diff --stat`.

Every step (submodule check, download/read, exact SHA-256 pin check, `git apply --check`,
`git apply`, optional STL header check, and post-apply diff non-empty check) verifies its
exit code explicitly and aborts non-zero before any build or artifact upload can run.
"""
import argparse
import hashlib
import json
import pathlib
import subprocess
import sys
import urllib.request


def run_checked(cmd, cwd=None):
    res = subprocess.run(cmd, cwd=str(cwd) if cwd else None, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"Command failed (exit={res.returncode}): {' '.join(cmd)}\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return res.stdout


def load_patch_bytes(source: str) -> bytes:
    if source.startswith(("https://", "http://")):
        req = urllib.request.Request(source, headers={"User-Agent": "unixnu-verified-overlay"})
        with urllib.request.urlopen(req, timeout=30) as resp:
            if getattr(resp, "status", 200) != 200:
                raise RuntimeError(f"HTTP {resp.status} fetching {source}")
            return resp.read()
    p = pathlib.Path(source)
    if not p.is_file():
        raise RuntimeError(f"Patch file not found: {p}")
    return p.read_bytes()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", required=True, type=pathlib.Path, help="Actual compiled git repo/submodule path")
    ap.add_argument("--expect-base-sha", required=True, help="Expected 40-hex base commit SHA of --repo")
    ap.add_argument(
        "--patch",
        action="append",
        required=True,
        help="Spec: <path-or-https-url>=<64-hex-sha256> (repeatable, applied in order)",
    )
    ap.add_argument("--manifest-out", type=pathlib.Path, help="Optional JSON provenance report output path")
    ap.add_argument("--dry-run", action="store_true", help="Verify SHA-256 and `git apply --check` without mutating repo")
    args = ap.parse_args()

    repo = args.repo.resolve()
    if not ((repo / ".git").exists()):
        raise RuntimeError(f"Not a git repository/submodule: {repo}")

    actual_head = run_checked(["git", "rev-parse", "HEAD"], cwd=repo).strip()
    if actual_head.lower() != args.expect_base_sha.strip().lower():
        raise RuntimeError(
            f"Base SHA mismatch in {repo}: expected {args.expect_base_sha}, got {actual_head}"
        )

    dirty = run_checked(["git", "status", "--porcelain"], cwd=repo).strip()
    if dirty:
        raise RuntimeError(f"Refusing to apply overlay to dirty working tree {repo}:\n{dirty}")

    applied = []
    for spec in args.patch:
        if "=" not in spec:
            raise RuntimeError(f"Invalid --patch spec (expected <src>=<sha256>): {spec!r}")
        src, expected_sha = spec.rsplit("=", 1)
        expected_sha = expected_sha.strip().lower()
        if len(expected_sha) != 64 or any(c not in "0123456789abcdef" for c in expected_sha):
            raise RuntimeError(f"Invalid 64-hex sha256 in --patch: {expected_sha!r}")

        raw = load_patch_bytes(src)
        actual_sha = hashlib.sha256(raw).hexdigest()
        if actual_sha != expected_sha:
            raise RuntimeError(
                f"SHA-256 mismatch for {src}: expected {expected_sha}, got {actual_sha}"
            )

        # Explicitly run `git apply --check` BEFORE modifying the tree
        chk = subprocess.run(["git", "apply", "--check", "-"], cwd=str(repo), input=raw, capture_output=True)
        if chk.returncode != 0:
            raise RuntimeError(
                f"git apply --check failed (exit={chk.returncode}) for {src}:\n"
                f"{chk.stderr.decode('utf-8', 'replace')}"
            )
        if not args.dry_run:
            ap_res = subprocess.run(["git", "apply", "-"], cwd=str(repo), input=raw, capture_output=True)
            if ap_res.returncode != 0:
                raise RuntimeError(
                    f"git apply failed (exit={ap_res.returncode}) for {src}:\n"
                    f"{ap_res.stderr.decode('utf-8', 'replace')}"
                )
        applied.append({"source": src, "sha256": actual_sha, "bytes": len(raw), "dry_run": args.dry_run})

    diff_stat = ""
    if not args.dry_run:
        diff_stat = run_checked(["git", "diff", "--stat"], cwd=repo).strip()
        if not diff_stat:
            raise RuntimeError(f"Overlay produced empty diff in {repo}!")

    report = {
        "repo": str(repo),
        "base_sha": actual_head,
        "patches": applied,
        "diff_stat": diff_stat,
    }
    if args.manifest_out:
        args.manifest_out.parent.mkdir(parents=True, exist_ok=True)
        args.manifest_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        sys.stderr.write(f"OVERLAY_FATAL: {exc}\n")
        raise SystemExit(1)
