#!/usr/bin/env bash
# Symlink Condenser helper CLIs into ~/.local/bin and optionally install the systemd user daemon.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BIN_DIR="${HOME}/.local/bin"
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
  condenser-tool
  run-condenser
)

for s in "${SCRIPTS[@]}"; do
  if [ -f "$ROOT/scripts/$s" ]; then
    chmod +x "$ROOT/scripts/$s"
    ln -sf "$ROOT/scripts/$s" "$BIN_DIR/$s"
  fi
done

echo "Linked ${#SCRIPTS[@]} Condenser CLIs into $BIN_DIR"

if [ "${1:-}" = "--systemd" ]; then
  UNIT_DIR="${HOME}/.config/systemd/user"
  mkdir -p "$UNIT_DIR"
  sed "s|@CONDENSER_ROOT@|$ROOT|g" "$ROOT/contrib/condenserd.service" > "$UNIT_DIR/condenserd.service"
  systemctl --user daemon-reload
  systemctl --user enable --now condenserd.service
  echo "Installed and started condenserd.service"
fi
