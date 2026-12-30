#!/usr/bin/env bash
# Syncs the verified Blood 0.0.26 `ui*` packages from Blood's local cache into gitignored
# `vendor/` workspace members (exact bloodshot pattern) so Linux `wgpu-native v29` in
# ~/.local/opt/wgpu-29 links cleanly via scripts/wgpu-clang without touching /usr/local.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CACHE_DIR="${BLOOD_CACHE_DIR:-$HOME/.cache/blood}/v1/pkgs"

find_pkg() {
  local want="$1"
  local f
  for f in "$CACHE_DIR"/*/package.blood; do
    if grep -qE "^[[:space:]]+name: \"$want\"[[:space:]]*$" "$f" 2>/dev/null; then
      dirname "$f"
      return 0
    fi
  done
  echo "sync-ui: package '$want' not found in $CACHE_DIR" >&2
  exit 1
}

PKGS=(ui ui.app ui.authority ui.doc ui.handoff ui.render_plan ui.tokens)
chmod -R u+w "$ROOT/vendor" 2>/dev/null || true
rm -rf "$ROOT/vendor"
mkdir -p "$ROOT/vendor"

for p in "${PKGS[@]}"; do
  src="$(find_pkg "$p")"
  dir="${p//./_}"
  mkdir -p "$ROOT/vendor/$dir"
  rsync -a --exclude '*_tests.blood' --exclude 'tests/' "$src/" "$ROOT/vendor/$dir/"
done
chmod -R u+w "$ROOT/vendor"

python3 - "$ROOT/vendor" <<'PY'
import os, re, sys

vendor = sys.argv[1]
local_ui = {"ui", "ui.app", "ui.authority", "ui.doc", "ui.handoff", "ui.render_plan", "ui.tokens"}

for d in os.listdir(vendor):
    m = os.path.join(vendor, d, "package.blood")
    if not os.path.isfile(m):
        continue
    with open(m) as f:
        s = f.read()
    # Strip test_deps so `blood test` runs only Condenser's own suite
    s = re.sub(r'^\s*test_deps:.*$', '', s, flags=re.M)
    # Any non-local dep needs `source: .Blood`
    def repl(match):
        name = match.group(1)
        rest = match.group(2) or ""
        if name in local_ui:
            return match.group(0)
        if "source:" in rest:
            return match.group(0)
        return f'Dep {{ name: "{name}", source: .Blood{rest} }}'
    s = re.sub(r'Dep \{\s*name:\s*"([^"]+)"([^}]*)\}', repl, s)
    with open(m, "w") as f:
        f.write(s)
PY

echo "sync-ui: synced ${#PKGS[@]} verified Blood 0.0.26 ui* packages into gitignored vendor/"
