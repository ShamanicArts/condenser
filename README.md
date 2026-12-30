# Condenser

A fast, native Blood + Vulkan/Wayland (`zwlr_layer_shell_v1`) desktop launcher, configurable action runner, voice command pill, and composable NDJSON mini-widget cockpit (`0.0.x`, pre-0.1 Semver — expect breaking changes).

- **Flat command bar + instant Home Deck**: Opens as a top-anchored `720×58` floating command bar so results expand downward with zero vertical jump. Type immediately, or press `Ctrl+→` / `Ctrl+←` to cycle `Command Bar → Bento → Clipboard → Emojis → GIFs`.
- **Native GPU media & grids**: Scrollable 8-column full-color Emoji GPU grid (`:`), scrollable 4-column animated 10 FPS GIF grid (`;`), live Wayland clipboard history with inline thumbnails (`$`), split media/folder 2×2 contact mosaics, and `Ctrl+K` Action Sheet.
- **Ports & adapters all the way down**: Swap window managers (Hyprland, Sway, Niri, custom), terminals, clipboard backends, STT engines, AI agent CLIs, TOML themes, and plugins without editing core code.
- **Local hybrid search**: Pure-Blood phonetic/fuzzy matching + local `blink-8M` semantic routing + adaptive local route memory.

## Quick Controls

| Shortcut / Prefix | Action |
|---|---|
| `Super+Space` (`condenserctl toggle`) | Open / close flat command bar |
| `Ctrl+→` / `Ctrl+←` | Cycle Home Deck: `Command Bar ↔ Bento ↔ Clipboard ↔ Emojis ↔ GIFs` |
| `↓` (on empty bar) | Expand Bento cockpit (`Active & Recent` · `Clipboard & Apps` · Pinned Dock) |
| `Ctrl+K` | Open searchable Actions sheet for selected item |
| `Tab` / `→` | Cycle Preview → Details & POSIX Permissions → Close |
| `:` / `:fire` / `:gen <prompt>` | Scrollable 8-column Emoji grid / search / custom PNG emote generator |
| `;` / `;cat` | Scrollable 4-column animated GIF grid (`Enter` pastes, `Ctrl+K` copies URL) |
| `$` | Live Wayland clipboard history (text + image thumbnails) |
| `.` / `>` / `=` / `@` / `/` | Files / Shell runner / Calculator / Web search / Mode directory |
| `? <question>` / `Ctrl+M` | Configured AI agent canvas / inline voice dictation |

## Composable Layout (`~/.config/condenser/layout.toml`)

Every cockpit pane, startup mode, pinned dock widget, and grid density is user-mutable via TOML:

```toml
[window]
position = "top"       # "top" | "center" | "bottom"
margin_top = 180

[layout]
start_mode = "bar"     # "bar" (flat command bar, Ctrl+Right for Bento) | "bento"
bento_home = true
left_kinds = ["window", "media", "thread", "file"]
right_kinds = ["clipboard", "folder", "app", "harness"]
right_clip_max = 3
dock = ["audio-routing", "system-stats", "disk-usage", "listening-ports", "git-repos"]
emoji_cols = 8
gif_cols = 4
```

## Themes (`~/.config/condenser/themes/*.toml`)

Drop any TOML theme file into `~/.config/condenser/themes/` (see [themes/obsidian.toml](themes/obsidian.toml) and [themes/paper.toml](themes/paper.toml)). Condenser derives hover, selection, hairlines, optical top rim, and soft status accents automatically.

## Plugins, Custom Runners & Generative Widgets

Create `~/.config/condenser/plugins/<name>/plugin.toml` (see [plugins/editor-example/plugin.toml](plugins/editor-example/plugin.toml) and [docs/architecture.md](docs/architecture.md)):

- **Providers**: Emit flat NDJSON `Item` lines from any executable script.
- **Custom Runners (`[runners.<name>]`)**: Define reusable execution templates with typed `BlastRadius` (`read`, `reversible`, `external`, `irreversible`).
- **Action Grammars (`[[grammar]]`)**: Bind verbs (`focus`, `play`, `edit`, ...) to target kinds and runners.
- **Generative Mini-Widgets**: Stream NDJSON ops (`header`, `stats`, `meters`, `controls`, `table`, `grid`, `kv`, `code`, `text`, `actions`, `done`) straight into Condenser's native Vulkan renderer.

## Build, Install & Verify

Prerequisites: Blood `0.0.26` toolchain, `wgpu-native v29`, Python 3.11+ (`Pillow`), Wayland (`wl-clipboard`).

```bash
# 1. Sync Blood UI workspace packages into gitignored vendor/
./scripts/sync-ui.sh

# 2. Build native binary and run tests + hygiene suite
export BLOOD="$HOME/.blood/toolchains/v0.0.26/blood" WGPU_HOME="$HOME/.local/opt/wgpu-29"
export BLOOD_TOOLCHAIN=local BLOOD_CC="$PWD/scripts/wgpu-clang"
export LIBRARY_PATH="$WGPU_HOME/lib" LD_LIBRARY_PATH="$WGPU_HOME/lib:${LD_LIBRARY_PATH:-}"
"$BLOOD" build condenser.app.main -o "$PWD/target/condenser"
./scripts/check

# 3. Symlink helper CLIs into ~/.local/bin (add --systemd to enable condenserd.service)
./install.sh
```

## License

[MIT](LICENSE)
