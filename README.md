# music_control

Media control for Linux, built as a module of the Ayni orchestrator. It wraps
[`playerctl`](https://github.com/altdesktop/playerctl) (MPRIS over D-Bus) in a small,
hardened C library and a one-shot CLI, `musicctl`, that prints one JSON object per call.

It is designed to be driven remotely (for example over SSH from a phone), so it works
without a desktop session attached and never needs a shell.

- **Library:** `music_control.c` / `music_control.h`, a stateless C API (`mc_*`).
- **CLI:** `musicctl.c`, a thin one-shot wrapper over the library.
- **Backend:** the `playerctl` binary, started with `fork` + `execve`.

## Requirements

- Linux with a systemd user session (the D-Bus session bus must exist at
  `/run/user/<uid>/bus`)
- `playerctl` (default path `/usr/bin/playerctl`)
- A C11 compiler and `make`

Arch: `sudo pacman -S playerctl base-devel`

The user session has to be running (logged in, or lingering) for the bus to exist.

## Build

```sh
make                  # builds build/libmusic_control.a and build/musicctl
sudo make install     # optional: installs musicctl to /usr/local/bin (PREFIX=... to change)
make clean
```

Compile-time options (pass with `CPPFLAGS`, e.g. `make CPPFLAGS=-DMC_TIMEOUT_MS=3000`):

| Macro               | Default              | Meaning                                  |
|---------------------|----------------------|------------------------------------------|
| `MC_PLAYERCTL_PATH` | `"/usr/bin/playerctl"` | Absolute path of the playerctl binary  |
| `MC_TIMEOUT_MS`     | `2000`               | Hard timeout for every playerctl call    |

To use the library from another module, compile with `-I<path>/music_control/include`, link
`build/libmusic_control.a` and `#include "music_control.h"`. There is no `main()` in the
library.

## CLI: `musicctl`

```
musicctl [-p PLAYER] <command> [args]
```

`-p NAME` (also `--player NAME` or `--player=NAME`) targets a specific player and skips
auto-selection. Without it, the player is auto-selected and reported in the `player` field.

| Command                       | Description                                              |
|-------------------------------|----------------------------------------------------------|
| `play`                        | Resume playback                                          |
| `pause`                       | Pause playback                                           |
| `toggle`                      | Play/pause                                               |
| `stop`                        | Stop playback                                            |
| `next`, `prev`                | Next / previous track                                    |
| `status`                      | `Playing`, `Paused` or `Stopped`                         |
| `now`                         | Status, artist, title, album and position                |
| `players`                     | All players with their states, plus which one is selected |
| `select`                      | Which player auto-selection would pick                   |
| `volume [N \| +N \| -N]`      | Get, set or adjust the player's own volume, in percent (0-100) |
| `seek <+N \| -N>`             | Seek relative to the current position, in seconds        |
| `position [N]`                | Get the position, or jump to second N                    |
| `shuffle on\|off`             | Set shuffle                                              |
| `loop none\|track\|playlist`  | Set loop mode                                            |

### Output

Every call prints exactly one JSON object on stdout.

Success:

```json
{"ok":true,"cmd":"toggle","player":"spotify"}
{"ok":true,"cmd":"now","player":"spotify","status":"Playing","artist":"Art","title":"Song","album":"Alb","position":12.50}
{"ok":true,"cmd":"volume","player":"spotify","volume":60}
{"ok":true,"cmd":"players","selected":"spotify","players":[{"name":"firefox.instance99","status":"Paused"},{"name":"spotify","status":"Playing"}]}
```

Failure:

```json
{"ok":false,"error":"NO_PLAYER","message":"no player is playing or paused"}
```

`error` is one of `INVALID_ARG`, `NO_PLAYER`, `TIMEOUT`, `BACKEND`, `SYSTEM` (the library's
status names) or `USAGE` (bad command line).

### Exit codes

| Code | Meaning        |
|------|----------------|
| 0    | OK             |
| 1    | Runtime error  |
| 2    | Usage error    |

### Over SSH

```sh
ssh pc musicctl toggle
ssh pc musicctl volume +5
ssh pc musicctl now
```

## Player selection

When no player is named (`player == NULL` in the library, no `-p` in the CLI), the module
chooses one on every call:

1. The first player whose state is `Playing`.
2. Otherwise the first `Paused` player.
3. Otherwise `NO_PLAYER`.

Consequences:

- `play` with nothing playing resumes a paused player instead of failing.
- A player that is only `Stopped` is never auto-selected.
- If several players are playing, the first one on the bus wins.
- An explicit player name always bypasses the policy.

The module is stateless on purpose: it keeps no "last player" between calls. Pinning or
stickiness is the job of a higher layer (the future daemon).

One `playerctl --all-players metadata --format '{{playerInstance}} {{status}}'` spawn is used
per selection. Instance names such as `firefox.instance1234` are used, so two instances of
the same program stay distinct.

## Library API

Declared in `include/music_control.h`. Every function taking `player` accepts `NULL` for
auto-selection.

```c
typedef enum { MC_OK, MC_ERR_INVALID_ARG, MC_ERR_NO_PLAYER,
               MC_ERR_TIMEOUT, MC_ERR_BACKEND, MC_ERR_SYSTEM } mc_status;
```

| Status               | Meaning                                                   |
|----------------------|-----------------------------------------------------------|
| `MC_OK`              | Success                                                   |
| `MC_ERR_INVALID_ARG` | Bad argument (player name, number out of range, NULL)     |
| `MC_ERR_NO_PLAYER`   | No suitable player (see selection policy)                 |
| `MC_ERR_TIMEOUT`     | playerctl did not finish in `MC_TIMEOUT_MS`; it was killed |
| `MC_ERR_BACKEND`     | playerctl failed, or its output was unusable              |
| `MC_ERR_SYSTEM`      | pipe/fork/wait failure                                    |

| Group     | Functions |
|-----------|-----------|
| Discovery | `mc_select_player`, `mc_list_players`, `mc_list_states` |
| Transport | `mc_play`, `mc_pause`, `mc_play_pause`, `mc_stop`, `mc_next`, `mc_previous` |
| Queries   | `mc_get_status`, `mc_now_playing`, `mc_get_metadata` |
| Volume    | `mc_set_volume`, `mc_get_volume` (0.0 to 1.0, the player's own volume) |
| Position  | `mc_get_position`, `mc_set_position`, `mc_seek` (seconds) |
| Modes     | `mc_set_shuffle`, `mc_set_loop` |
| Misc      | `mc_status_name` |

Notes:

- `mc_select_player` needs an output buffer of at least `MC_MAX_PLAYER_LEN + 1` bytes.
- `mc_get_metadata` fills an `mc_metadata` (`artist`, `title`, `album`, each
  `MC_FIELD_LEN` bytes) with one spawn.
- Volume here is the player's own volume. System (master) volume is not handled by this module.

### Notes for callers

- Open your own file descriptors with `O_CLOEXEC` so they are not inherited by playerctl.
- Do not call `setlocale()`: numbers are parsed with `strtod()`, which must see the `C` locale.
- Do not set `SIGCHLD` to `SIG_IGN`: the module must be able to `waitpid()` its child.

## Security notes

This module is meant to sit behind a network entry point, so inputs are treated as hostile.

- **No shell.** playerctl is started with `fork` + `execve` and an argument array.
- **Player names are validated:** 1 to 64 characters, first character alphanumeric, the rest
  `A-Z a-z 0-9 . _ -`. The name is passed as the single argument `--player=NAME`, so it can
  never be read as a separate option. Names that come back from playerctl are re-validated
  before they are reused.
- **Fixed format strings.** The `--format` strings are constants and never come from a caller.
- **Numbers are range-checked.** NaN and out-of-range values are rejected before they reach
  an argument.
- **Minimal environment.** The child gets only `XDG_RUNTIME_DIR`, `DBUS_SESSION_BUS_ADDRESS`
  (derived from the real uid), `PATH` and `LC_ALL=C`.
- **Hard timeout.** A hung playerctl is killed after `MC_TIMEOUT_MS`.
- **Untrusted output.** Text from players (titles, artists) has control characters replaced
  with spaces, so a track title cannot inject terminal escape sequences. JSON output escapes
  quotes, backslashes and control characters.

When exposing this over SSH, consider a `command="..."` forced command in `authorized_keys`
for the phone's key, so that key can only run `musicctl`.

## Known issues

- **`seek` ignores the offset size.** Over SSH from a phone, `musicctl seek <N>` moves about
  5 seconds regardless of N. Not yet diagnosed. A first check is running
  `playerctl position 30+` directly: if that behaves the same, the cause is the player or
  playerctl, not this module.
- **"No player" detection depends on playerctl's error text** (it looks for `No player`).
  Verify it against your installed playerctl version.
- **Selection depends on playerctl behavior.** It assumes
  `--all-players metadata --format ...` lists a paused player even when no track is loaded.
  Verify on your setup.
- **Invalid UTF-8 from players** is passed through to the JSON output unchanged.

## Not included (by design)

- Pinning or sticky player choice (belongs in the daemon layer)
- Event streaming (`playerctl --follow`)
- System master volume (a separate backend, such as `wpctl` or `pactl`)
- Direct MPRIS over D-Bus (the playerctl wrapper sits behind the `mc_*` API, so it can be
  swapped later)

## Layout

```
music_control/
  include/music_control.h     public API only
  src/music_control.c         library implementation
  src/musicctl.c              CLI
  Makefile
  README.md
```

Only what other modules may call goes in `include/`. Private headers, if any are added, belong
in `src/`.