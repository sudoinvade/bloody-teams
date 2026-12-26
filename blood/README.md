# Bloody Teams

A rebuild of this repository's Teams client in [Blood](https://github.com/anomalyco/blood), a language that is still pre-alpha. It is a fun project and stands on its own: nothing here is part of the Rust build.

It runs on demo data only. It cannot sign in to Teams yet.

![The window with demo data](docs/window.png)

## Run it

You need Blood 0.0.23, clang 19 and lld 19. On Linux you also need the development packages of Wayland, xcb, xkbcommon, FreeType, HarfBuzz and Fontconfig, a Vulkan driver, and wgpu-native v29 in `/usr/local`.

```sh
sh setup.sh        # once: fetches Blood's window toolkit into pkg/
export BLOOD_CC=/usr/bin/clang-19
mkdir -p out && blood build --dev app/main.blood -o out/bloody-teams
./out/bloody-teams
```

Tests: `blood test core`, `blood test store`, `blood test app`.

## What is here

| Folder | What it does | Rust original |
|---|---|---|
| `core/` | Turns message HTML into formatted text, and typed text into message HTML | `crates/core/src/spans.rs` |
| `store/` | Chats, messages and full-text search in SQLite | `crates/store/` |
| `app/` | The window: chat list, conversation, search, sending | `crates/ui/` |

`pkg/` is not checked in. Blood compiles fetched packages without inline assembly, which its toolkit needs on Linux, so `setup.sh` copies the toolkit into the workspace instead.

## What is missing

- Sign-in, sync and sending to Teams. Sent messages stay in the local database, which lives in memory.
- Calls and meetings: Blood has no WebRTC package yet.
- Channels, calendar, settings, notifications, attachments. Pictures show as `[Image]`.
- Reply quotes show no time, and subscript and superscript are only smaller. Formatting does not go on past the end of a wrongly nested element.
- Links do not open. Tables are plain rows, without columns that line up.
- Most emoji show as an empty box on Linux, and italic text only gets a softer color, because the toolkit has neither yet.
- A conversation shows 50 messages at a time. Older ones are only reachable through search.
- Search sorts by date. The original sorts by relevance.
