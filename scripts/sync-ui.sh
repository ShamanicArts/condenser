#!/usr/bin/env bash
# Syncs the verified Blood 0.0.28 `ui*` packages from Blood's local cache into gitignored
# `vendor/` workspace members so Linux `wgpu-native v29` links cleanly via scripts/wgpu-clang.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BLOOD_BIN="${BLOOD:-$HOME/.blood/toolchains/v0.0.28/blood}"
CACHE_DIR="${BLOOD_CACHE_DIR:-$HOME/.cache/blood}/v1/pkgs"
TMP_FETCH="$ROOT/target/.ui-fetch"

# Ensure the current toolchain's ui* packages exist in the local Blood cache.
find_latest_pkg() {
  local want="$1"
  local best="" best_mt=0 f mt
  for f in "$CACHE_DIR"/*/package.blood; do
    [ -f "$f" ] || continue
    if grep -qE "^[[:space:]]+name: \"$want\"[[:space:]]*$" "$f" 2>/dev/null; then
      mt="$(stat -c '%Y' "$f" 2>/dev/null || echo 0)"
      if [ "$mt" -ge "$best_mt" ]; then
        best_mt="$mt"
        best="$(dirname "$f")"
      fi
    fi
  done
  if [ -z "$best" ]; then
    return 1
  fi
  printf '%s\n' "$best"
}

if ! find_latest_pkg "ui" >/dev/null 2>&1 || [ "${1:-}" = "--refresh" ]; then
  rm -rf "$TMP_FETCH"
  mkdir -p "$TMP_FETCH"
  cat > "$TMP_FETCH/package.blood" <<'EOF'
Package {
    name: "ui_fetch_probe"
    deps: [
        Dep { name: "ui", source: .Blood }
        Dep { name: "ui.app", source: .Blood }
    ]
}
EOF
  (cd "$TMP_FETCH" && "$BLOOD_BIN" pkg fetch >/dev/null 2>&1 || "$BLOOD_BIN" pkg lock >/dev/null 2>&1 || true)
  rm -rf "$TMP_FETCH"
fi

PKGS=(ui ui.app ui.authority ui.doc ui.handoff ui.render_plan ui.tokens)
chmod -R u+w "$ROOT/vendor" 2>/dev/null || true
rm -rf "$ROOT/vendor"
mkdir -p "$ROOT/vendor"

for p in "${PKGS[@]}"; do
  src="$(find_latest_pkg "$p")" || { echo "sync-ui: package '$p' not found in $CACHE_DIR" >&2; exit 1; }
  dir="${p//./_}"
  mkdir -p "$ROOT/vendor/$dir"
  rsync -a --exclude '*_tests.blood' --exclude 'tests/' "$src/" "$ROOT/vendor/$dir/"
done
chmod -R u+w "$ROOT/vendor"

# Pure awk rewrite: drop test_deps and ensure non-local deps specify `source: .Blood`.
for f in "$ROOT"/vendor/*/package.blood; do
  [ -f "$f" ] || continue
  awk '
    /^[[:space:]]*test_deps:/ { next }
    {
      line = $0
      if (match(line, /Dep \{[[:space:]]*name:[[:space:]]*"([^"]+)"/, m)) {
        name = m[1]
        is_local = (name == "ui" || name == "ui.app" || name == "ui.authority" || name == "ui.doc" || name == "ui.handoff" || name == "ui.render_plan" || name == "ui.tokens")
        if (!is_local && index(line, "source:") == 0) {
          sub("name:[[:space:]]*\"" name "\"", "name: \"" name "\", source: .Blood", line)
        }
      }
      print line
    }
  ' "$f" > "$f.tmp" && mv "$f.tmp" "$f"
done

echo "sync-ui: synced ${#PKGS[@]} verified Blood 0.0.28 ui* packages into gitignored vendor/"
