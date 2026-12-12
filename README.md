# qllama · Qt + llama.cpp Local LLM Chat Client

A local LLM chat client built with **Qt 6 Widgets** (macOS / Apple Silicon) that talks directly
to the **llama.cpp 0.9.0** C API. Metal accelerated, streaming and fully offline.

## Features

- Streaming Markdown chat: token-by-token output with syntax-highlighted code blocks, theme-aware tables, quotes and task lists
- KV reuse for long chats; automatic omission of older messages when the context fills up, or one-click compression into a summary
- Message-level edit / regenerate: branch from any user or assistant message and reuse the shared KV prefix instead of recomputing the whole conversation
- Multimodal image Q&A after loading an mmproj projector (multiple images per message; images are downscaled to a 1280 px long edge, capped in visual tokens, and older images become text to save context)
- Multi-session management: new / switch / rename / delete, auto-saved and restored on launch; export to Markdown or JSON
- Hugging Face model manager: search and download GGUF files (automatic fallback to a mirror)
- Three themes (light / dark / pink) and live Chinese / English switching
- Status-bar system monitor and file logging; `./pack.sh` builds a DMG, with GitHub Actions automation

## Screenshots

![Chat in the dark theme](docs/screenshots/chat-dark.png)

| Basic settings | Advanced settings |
| --- | --- |
| ![Settings dialog in basic mode](docs/screenshots/settings-basic-dark.png) | ![Settings dialog in advanced mode](docs/screenshots/settings-dark.png) |

![Model manager](docs/screenshots/model-manager.png)

## Requirements

- macOS / Apple Silicon (Metal; macOS only for now)
- Qt 6 (Widgets / Network) ≥ 6.5, plus `qtsvg` (Homebrew `qt qtsvg`)
- llama.cpp 0.9.0 (including `tools/mtmd`), with `build/bin/*.dylib` built first
- CMake ≥ 3.21 and Ninja

## Build & Run

```bash
# Build llama.cpp first (anywhere)
cd <llama.cpp source dir> && cmake -B build && cmake --build build

# Build and run qllama
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DLLAMA_CPP_DIR=<llama.cpp source dir>
cmake --build build
open build/qllama.app
```

## Usage

1. Pick a GGUF model and click "Load Model", or download one from Hugging Face via "Manage Models";
2. Adjust sampling, context, theme, language and projector settings in "Settings" (some changes require a model reload);
3. `Enter` sends, `Shift+Enter` inserts a newline, `↑`/`↓` recall previously sent messages (`Esc` restores the draft); stop generation at any time; attach multiple images;
4. Use the session list on the left to create / switch / rename / export (Markdown or JSON) / delete conversations. Chats are saved automatically and restored on restart.

## Packaging

`./pack.sh` builds, deploys dependencies, signs and produces `dist/qllama-<version>-<arch>.dmg`;
use `--no-build` / `--no-verify` to skip the build or launch check. Pushing a `v*` tag makes
GitHub Actions build and publish the DMG. The bundle is ad-hoc signed: if Gatekeeper blocks the
first launch, allow it under System Settings → Privacy & Security.

## Tests & Data

- `ctest --test-dir build --output-on-failure`: model-free core tests; `build/qllama_smoke` is a headless smoke test
- `QLLAMA_TEST_MODEL=<model.gguf> ctest --test-dir build -R qllama_kv --output-on-failure`: KV branch tests for regenerate / edit / follow-up (skipped when the variable is unset)
- GUI end-to-end self-test (needs a model): `QLLAMA_TEST_MODEL=<model.gguf> build/qllama.app/Contents/MacOS/qllama --self-test "Say hi in one word."`; add `QLLAMA_TEST_REGENERATE=1` or `QLLAMA_TEST_EDIT=1` to exercise the message-level branch links
- Logs: `~/Library/Logs/qllama/qllama.log`
- Sessions: `~/Library/Application Support/qllama/qllama/sessions/`

## Known Limitations

- macOS only (Metal dependency);
