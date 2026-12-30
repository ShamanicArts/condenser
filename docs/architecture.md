# Condenser Architecture — Ports, Adapters, Runners & Adaptive Routing

> **Status:** Target public `0.1.0` architecture (pre-0.1 Semver; current codebase is `0.0.x`).
> **Design goal:** A fast, native Blood/Vulkan Wayland launcher and configurable action runner with **Neovim-grade extensibility**, **zero hardcoded LLM/BB/DE lock-in**, and **simple adaptive local memory**.

---

## 1. Core Principles

1. **Ports & Adapters all the way down:** Core owns the typed domain contract (`Item`, `Action`, `Slot`, `GenOp`, `BlastRadius`, `Decision`), the pure-Blood hybrid search + `blink-8M` semantic engine, the Vulkan UI, and the policy gate. Everything environment- or ecosystem-specific (WM, terminal, clipboard, voice STT, BB, text editors, AI CLIs) connects through a typed port.
2. **Zero hardcoded personal, host, or provider assumptions:** Core never assumes Hyprland, Kitty, `uwsm-app`, `bb`, or any specific LLM/model. BB itself ships as an optional plugin (`plugins/bb/`) using the exact same public extension surface any third-party tool (e.g. a text editor or tmux harness) uses.
3. **No fragile string-mangling heuristics:** Fuzzy/ambiguous input is NOT solved by vowel-stripping tricks. Fast deterministic + semantic routing handles what it knows with high confidence; anything genuinely ambiguous escalates to the configured agent, which can **kick it back deterministically** to a typed runner/action and optionally teach local memory so future invocations stay local (~1 ms, zero LLM).
4. **One authoritative policy gate (`BlastRadius`):** `read | reversible | external | irreversible` is evaluated in one place across keyboard UI, voice, CLI, custom runners, and MCP.

---

## 2. The 7 Typed Ports

```
                     ┌──────────────────────────────────────┐
                     │          Condenser Core              │
                     │  Contract · Hybrid+Blink-8M · UI     │
                     │  Grammar Engine · BlastRadius Gate   │
                     └──────────────────┬───────────────────┘
         ┌───────────┬───────────┬──────┴──────┬───────────┬───────────┐
         ▼           ▼           ▼             ▼           ▼           ▼
   ProviderPort  RunnerPort  GrammarPort  DesktopPort  AgentPort   MemoryPort
   (NDJSON Items)([runners]) ([grammar])  (WM/Term/    (Any CLI/   (brain.tsv,
                                           Clip/Voice)  Kickback)   aliases,
                                                                    routes)
                                                                       +
                                                                   ThemePort
                                                               (TOML / CSS)
```

### 2.1 `ProviderPort` — Pluggable Data Sources
Any executable or script declared under `~/.config/condenser/plugins/<name>/plugin.toml` emits flat NDJSON `Item` records on stdout (or over a Unix socket for live push):

```json
{"id":"ed:buf:42","kind":"buffer","title":"main.blood","subtitle":"~/dev/condenser · line 118","keywords":["buffer","editor"],"action":{"runner":"editor-rpc","target":"focus_buffer","args":{"buf":"42"}}}
```

- Built-in core providers: `.desktop` apps, local files/folders, configured actions.
- Desktop adapters (via `DesktopPort`): open windows, clipboard history.
- External plugins: `plugins/bb/` (threads, projects, fleet, quotas), `plugins/editor/` (open buffers, diagnostics, symbols), `plugins/tmux/`, etc.
- **Every provider's items enter the exact same pure-Blood hybrid + `blink-8M` index** automatically.

### 2.2 `RunnerPort` — Custom Execution Backends (`[runners.<name>]`)
Instead of a fixed enum of hardcoded launchers, Condenser defines built-in runners (`shell`, `terminal`, `widget`, `copy`, `open`, `wm-focus`, `agent`) AND lets users define **arbitrary custom runners** in `~/.config/condenser/config.toml` or plugins:

```toml
[runners.editor-rpc]
# Invoked whenever any action or provider item sets `runner = "editor-rpc"`
cmd = "my-editor-ctl rpc --method {{target}} --args {{args_json}}"
mode = "silent"       # silent | widget | copy | terminal
blast = "reversible"  # default blast floor for this runner

[runners.tmux-send]
cmd = "tmux send-keys -t {{pane}} {{text}} Enter"
mode = "silent"
blast = "external"
```

- Any runner with `mode = "widget"` streams flat Condenser NDJSON (`header`, `stat`, `control`, `meter`, `row`, `kv`, `code`, `action`, `done`) straight onto the native Vulkan canvas.
- Built-in system/desktop commands are NOT special — they execute through the exact same runner contract.

### 2.3 `GrammarPort` — Declarative Action Grammars (`[grammar]`)
Replaces hardcoded `if has_prefix(lo, ...)` chains in `pkg/decision/decision.blood` with composable **Verb × Object × Slot × Runner** rules:

```toml
[[grammar]]
id = "focus-window"
verbs = ["focus", "switch to", "go to"]
target_kind = "window"        # resolves against indexed items of this kind
runner = "wm-focus"
blast = "reversible"
auto_threshold = 0.85         # high-confidence auto-exec; below -> ShowMatches

[[grammar]]
id = "send-to-editor"
verbs = ["edit", "jump to", "open in editor"]
target_kind = "file"
runner = "editor-rpc"
blast = "reversible"

[[grammar]]
id = "teach-alias"
pattern = "alias {spoken} to {target}"
runner = "memory-learn"
blast = "reversible"
```

- Actions can also be standalone parameterized commands (`[[action]]` + `[[action.arg]]` inline slots, static `choices` or dynamic `choices_cmd`), or chained pipelines (`pipe = [...]`).

### 2.4 `DesktopPort` — Zero Hardcoded DE / WM / Terminal / Voice Lock-In
Configured once in `[desktop]`, `[wm]`, `[clipboard]`, `[voice]` (with sensible auto-detection on Linux):

```toml
[desktop]
terminal = "kitty"                 # or alacritty, ghostty, foot, wezterm
terminal_exec = "{terminal} -e {cmd}"
launcher_prefix = ""               # e.g. "uwsm-app --" on systemd/Omarchy, empty elsewhere
file_manager = "xdg-open"          # or yazi, lf, ranger, thunar
media_player = "mpv --force-window=yes"

[wm]
adapter = "auto"                   # auto | hyprland-lua | hyprland | sway | niri | custom
# list_cmd = "..."
# focus_cmd = "..."

[clipboard]
adapter = "auto"                   # auto | cliphist | wl-paste | elephant | custom

[voice]
record_cmd = "pw-record --rate 16000 --channels 1 --format s16 {wav}"
transcribe_cmd = ""                # e.g. "whisper-cli -m ... -f {wav} --prompt {vocab}" or "bb voice transcribe {file} --prompt {vocab}"
```

### 2.5 `AgentPort` — Provider-Agnostic Agent + Deterministic Kickback
Configured in `[agent]` (`auto` | `agy` | `claude` | `codex` | `opencode` | `pi` | `custom`, optional `model = ""`).

**Key capability — Deterministic Kickback (`condenser_resolve` MCP tool):**
When a fuzzy, ambiguous, or misheard request misses the fast local path and escalates to the configured agent, the agent receives the live desktop context + available actions/runners/windows and can **kick the request back deterministically** instead of acting like a chatbot:

```json
{
  "tool": "condenser_resolve",
  "arguments": {
    "kind": "action",
    "action_id": "focus-window",
    "target": "bb-desktop",
    "learn_alias": { "spoken": "bibi", "target": "bb" },
    "learn_route": { "phrase": "focus bibi", "route": "action:focus-bb" }
  }
}
```

Condenser then:
1. Validates `BlastRadius` through the single deterministic policy gate (confirming if `external`/`irreversible`).
2. Executes the real deterministic runner (`wm-focus` / `editor-rpc` / etc.) cleanly.
3. Persists the learned alias / semantic exemplar into `MemoryPort` so **every future invocation resolves locally in ~1 ms with zero LLM call**.

### 2.6 `MemoryPort` — Simple, Inspectable Adaptive Local Memory
All local learning lives in three transparent, human-editable files under `~/.cache/condenser/` (with inspect + forget commands):
1. **`brain.tsv`** — Frecency (global + per-query launch boosts with time decay).
2. **`learned-aliases.json`** — Speech/typo → canonical target mappings learned from:
   - Agent `condenser_resolve` kickbacks (active immediately)
   - Repeated implicit user picks after a search/voice miss (active after 2 confirmations)
   - Explicit teaching (`alias X to Y`)
   - Time-decayed / prunable via `condenser-actions aliases` & `forget`.
3. **`learned-routes.jsonl`** — Dynamic `blink-8M` semantic router exemplars:
   - Every configured `[[action]]` and `[[grammar]]` seeds prototypes from its `triggers` & `keywords`.
   - Every confirmed `condenser_resolve` kickback or repeated user selection appends a real user phrasing exemplar (`{"phrase":"pull up my mixer","route":"action:audio-routing","hits":3,"updated_at":...}`).
   - Loaded into pure-Blood `SemanticRouter` on startup/refresh — genuine adaptive semantic routing over time with zero model fine-tuning.

### 2.7 `ThemePort` — Full Visual Configurability
Loads themes from `~/.config/condenser/themes/*.toml` (and optional `*.css` compatibility directories):
- Full palette tokens (`canvas`, `surface`, `recessed`, `ink`, `muted`, `primary`, `ok`, `warn`, `danger`, `opacity`)
- Layout & density tokens (`width`, `height`, `row_height`, `radius`, `font_sans`, `font_mono`, `font_size`)
- Hot-reloadable and switchable via a built-in `Theme` action.

---

## 3. Plugin Example — How BB and a Text Editor Both Plug In

Both use the **exact same plugin directory convention** (`~/.config/condenser/plugins/<name>/plugin.toml`):

- **`plugins/bb/plugin.toml`** (optional official pack — zero BB code required in core):
  - `provider` → streams active BB threads & projects
  - `runner.bb-spawn` → spawns a BB thread with `project`/`provider`/`model` slots
  - `actions` → `BB Fleet`, `AI Quotas`, `Promote Handoff to BB`
  - `voice` → optional `bb voice transcribe` adapter
- **`plugins/editor/plugin.toml`** (e.g. Neovim / Helix / custom editor):
  - `provider` → streams open buffers, workspaces, diagnostics
  - `runner.editor-rpc` → sends jump/edit/insert/ai-context commands straight into the editor over its RPC socket without bolting an AI harness onto the editor itself
  - `grammar` → `"edit <file>"`, `"buffer <name>"`, `"send selection to agent"`

---

## 4. Phased Implementation Plan

- **Phase 1 — Decouple Core & Rename Internal Symbols:**
  - Normalize internal agent runner symbols to provider-agnostic `Agent*` across `pkg/`.
  - Add `[desktop]`, `[wm]`, `[clipboard]`, `[voice]` config parsing so zero `uwsm-app`/`kitty`/`yazi`/`bb voice`/`hyprctl`/`elephant` calls are hardcoded.
  - Extract BB (`bb.db`, fleet/quota, thread spawn, `Ctrl+B` promote) into `plugins/bb/`.
- **Phase 2 — Custom Runners (`[runners.<name>]`) + Pluggable Providers (`plugins/*/provider`):**
  - Generic NDJSON provider loader feeding Condenser's hybrid + `blink-8M` index.
  - User-defined custom runners callable from actions, provider items, and MCP.
- **Phase 3 — Declarative Action Grammars + Agent Deterministic Kickback (`condenser_resolve`):**
  - Move hardcoded verb branches out of `decision.blood` into `[grammar]` rules.
  - Add `condenser_resolve` MCP tool so any configured agent can kick fuzzy utterances back to deterministic runners and teach local memory.
- **Phase 4 — Adaptive Semantic Memory (`learned-routes.jsonl`) + TOML Theme Engine:**
  - Load dynamic `blink-8M` user/action exemplars with decay & forget UI.
  - Full `~/.config/condenser/themes/*.toml` palette + typography + layout token support.
