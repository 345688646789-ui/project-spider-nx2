#!/usr/bin/env bash
# Strict DMCA / cleanliness audit of the files tracked by git in this repository.
set -uo pipefail
cd "$(git rev-parse --show-toplevel)"
fail=0
bad() { echo "FAIL: $*"; fail=1; }

mapfile -t files < <(git ls-files)
echo "Tracked files: ${#files[@]}"

for f in "${files[@]}"; do
  low="${f,,}"
  case "$low" in
    *.xex|*.xexp|*.dll|*.pkz|*.iso|*.xiso|*.nro|*.nro.xz|*.elf|*.o|*.a|*.so|*.dylib|*.log|*.nacp|*.jpg|*.jpeg|*.png|*.pak|*.bik|*.usm|*.xma|*.fsb)
      bad "forbidden extension: $f" ;;
  esac
  case "$low" in
    generated/*|recompiled/*|input/*|data/*|dump/*|*/generated/*|*backup*/*)
      bad "forbidden directory: $f" ;;
  esac
  [ -f "$f" ] || continue
  size=$(stat -c %s "$f")
  if [ "$size" -gt 5242880 ]; then bad "file larger than 5 MB: $f ($size bytes)"; fi
  if ! grep -Iq . "$f" && [ "$size" -gt 0 ]; then bad "binary (non-text) file: $f"; fi
  # Recompiled PowerPC code markers
  if [[ "$f" != templates/* ]] && grep -qE '^\s*(DEFINE_REX_FUNC\(|PPC_FUNC_IMPL\(|PPC_FUNC\()' "$f"; then bad "recompiled PPC code marker: $f"; fi
  # Personal paths / secrets
  if [[ "$f" != scripts/audit_dmca.sh ]] && grep -qE '/workspace/|/home/[a-z]|/Users/|ghp_[A-Za-z0-9]{20,}|github_pat_|BEGIN [A-Z ]*PRIVATE KEY|AKIA[0-9A-Z]{16}' "$f"; then
    bad "personal path or secret pattern: $f"
  fi
done

# Known copyrighted game binaries, compared by content hash
for f in "${files[@]}"; do
  h=$(sha256sum "$f" | cut -d' ' -f1)
  case "$h" in
    02fc7df33afb94fb2e3a0cf7ccfbf59cc357beb6351cc3c906a60e56aaf487f4|fee24e5257c3c735ba0a8a01dbe9d01fa8a2abb97d48ed5d90f7350ce8179fc6)
      bad "game executable content: $f" ;;
  esac
done

if [ "$fail" -eq 0 ]; then echo "AUDIT PASSED: no game files, binaries, recompiled code, logs, personal paths or secrets tracked."; else echo "AUDIT FAILED"; fi
exit $fail
