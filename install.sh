#!/usr/bin/env bash
# Stage a matched, immutable Condenser release under ~/.local/opt/condenser/releases/<rev>,
# smoke-check it before activation, atomically swap the `current` symlink, and link ~/.local/bin/*.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
OPT_DIR="${HOME}/.local/opt/condenser"
BIN_DIR="${HOME}/.local/bin"

if [ ! -x "$ROOT/target/condenser" ]; then
  echo "install.sh: missing built binary at $ROOT/target/condenser — build first." >&2
  exit 1
fi

REV="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || date +%Y%m%d-%H%M%S)"
STAMP="$(date +%Y%m%d-%H%M%S)"
REL_DIR="$OPT_DIR/releases/${REV}-${STAMP}"
STAGE_DIR="$OPT_DIR/releases/.staging-${REV}-${STAMP}"

rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR/target" "$STAGE_DIR/scripts" "$STAGE_DIR/actions" "$STAGE_DIR/themes" "$STAGE_DIR/plugins"

cp -a "$ROOT/target/condenser" "$STAGE_DIR/target/condenser"
chmod 755 "$STAGE_DIR/target/condenser"
if [ -x "$ROOT/target/condenser-rtc" ]; then
  cp -a "$ROOT/target/condenser-rtc" "$STAGE_DIR/target/condenser-rtc"
  chmod 755 "$STAGE_DIR/target/condenser-rtc"
fi
cp -a "$ROOT/scripts/." "$STAGE_DIR/scripts/"
chmod +x "$STAGE_DIR/scripts/"* 2>/dev/null || true
cp -a "$ROOT/actions/." "$STAGE_DIR/actions/"
cp -a "$ROOT/themes/." "$STAGE_DIR/themes/"
cp -a "$ROOT/plugins/." "$STAGE_DIR/plugins/"

# Pre-activation safety check: binary must answer --version cleanly and fail closed on unknown args.
export LD_LIBRARY_PATH="${HOME}/.local/opt/wgpu-29/lib:${LD_LIBRARY_PATH:-}"
"$STAGE_DIR/target/condenser" --version >/dev/null
if "$STAGE_DIR/target/condenser" __invalid_smoke_subcommand__ >/dev/null 2>&1; then
  echo "install.sh: refusing to install binary that does not fail closed on unknown subcommands!" >&2
  rm -rf "$STAGE_DIR"
  exit 1
fi
"$STAGE_DIR/scripts/condenser-actions" validate >/dev/null

mv "$STAGE_DIR" "$REL_DIR"
ln -sfn "$REL_DIR" "$OPT_DIR/current"

mkdir -p "$BIN_DIR"
SCRIPTS=(
  condenserctl
  condenser-actions
  condenser-agent
  condenser-cua-bg
  condenser-dictate
  condenser-emoji
  condenser-gif
  condenser-mcp
  condenser-preview
  condenser-record
  condenser-tool
  condenser-voice-call
  run-condenser
)

for s in "${SCRIPTS[@]}"; do
  if [ -f "$OPT_DIR/current/scripts/$s" ]; then
    ln -sf "$OPT_DIR/current/scripts/$s" "$BIN_DIR/$s"
  fi
done

echo "Installed immutable Condenser release $REL_DIR -> $OPT_DIR/current (${#SCRIPTS[@]} CLIs in $BIN_DIR)"

if [ "${1:-}" = "--systemd" ]; then
  UNIT_DIR="${HOME}/.config/systemd/user"
  mkdir -p "$UNIT_DIR"
  sed "s|@CONDENSER_RELEASE@|$OPT_DIR/current|g" "$ROOT/contrib/condenserd.service" > "$UNIT_DIR/condenserd.service"
  systemctl --user daemon-reload
  systemctl --user enable --now condenserd.service
  echo "Installed and started condenserd.service (bound to $OPT_DIR/current)"
fi
