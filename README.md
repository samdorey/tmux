# tmux + remote session mounting

> A fork of [tmux](https://github.com/tmux/tmux) that lets you **mount tmux
> sessions from a remote host over SSH** and use them as if they were local —
> `prefix + w` to switch to them, split and resize their panes, scroll their
> history, all live.

## What it does

Normally, to use tmux on a remote machine you SSH in and attach to its tmux — a
tmux *inside* your local tmux, with its own prefix and a nested world. This fork
instead **mirrors** the remote sessions into your local tmux: each remote
session shows up as a local session named `host/session`, its windows and panes
rendered locally, its output streamed in real time over an SSH control‑mode
connection.

So `prefix + w` lists your local sessions *and* every remote one together. You
move between local and remote panes with the same keys — no nesting, no second
prefix.

## Quick start

Build it (it's a normal tmux build — needs a C compiler, `make`, `autoconf`,
`automake`, `pkg-config`, libevent and ncurses):

```sh
git clone -b remote-tree-mount-v1 https://github.com/samdorey/tmux.git
cd tmux
sh autogen.sh && ./configure && make
```

Run it and mount a host (the remote needs `tmux` and must be reachable over
SSH — ideally key-based, e.g. via `~/.ssh/config`):

```
$ ./tmux
# then, inside tmux:
:remote-add myhost user@host
```

The remote's sessions now appear locally as `myhost/<session>`. Press
`prefix + w` to see them in the tree and switch in.

## Commands

| command | what it does |
| --- | --- |
| `remote-add <name> <ssh-target> [session]` | mount a host's sessions as `<name>/<session>` |
| `remote-list` | show mounted hosts and their connection state |
| `remote-refresh [name]` | re-sync the session tree |
| `remote-open <name>[:session]` | switch to a mounted session |
| `remote-remove <name>` | unmount a host |

## Features

- **All sessions stream**, not just one — a control‑mode connection per remote
  session, multiplexed over a single shared SSH connection.
- **Reconnects by itself** — if the link drops (sleep, Wi-Fi change) the remote
  keeps running, the local sessions stay where they are with a red status line,
  and they catch up when the connection returns.
- **Stock tmux on the remote** — nothing to install there.
- **Multi-pane windows** mirrored with the remote's exact geometry.
- **Live everything** — output, keystrokes, mouse, and UTF‑8 input.
- **Size sync** — resize your terminal and the remote window follows; panes
  reflow 1:1.
- **Splits, new windows, and `Ctrl-D` close** propagate both directions, and
  sessions, windows and names changed by another client on the remote show up
  locally.
- **Scrollback** — the last 1000 lines of each pane are fetched on mounting.
- Mounting an **empty/fresh remote** bootstraps a session for you.

## How it works

Each remote session is driven by a `tmux -C` (control mode) client over SSH.
Local "proxy" panes have no process: their on‑screen content is fed from the
remote's `%output`, and your keystrokes are sent back with `send-keys`. The
remote's `window_layout` is the source of truth for pane geometry and identity,
and control mode notifications keep everything in sync.

While a connection is down, input is refused rather than queued. Retries back
off to every 30 seconds and stop if SSH wants a password or refuses the key; use
`remote-refresh` to retry at once or to sign in again. The session option
`@remote_state` is `connected` or `disconnected`, for use in formats.

Names and layouts sent by the remote are treated as untrusted data and never
become part of a local command.

## Tests

`regress/remote-mount.sh` runs end-to-end tests using a second local tmux as the
remote, so no SSH server is needed. Set `REMOTE_TMUX` to choose its version.

## Status

In daily use; see [Releases](https://github.com/samdorey/tmux/releases) for
versions and changes. Built on tmux `next-3.7`; tested against remotes running
tmux `3.5a` and `3.8a`.

Zoom is shared: zooming a pane (`prefix + z`) zooms it on the remote too, so
programs like vim redraw at the full size, and zooming on the remote shows here.

Kill means kill: killing a pane (`prefix + x`), window (`prefix + &`) or session
kills it on the remote too, and is refused while disconnected. To stop viewing a
host but leave it running, use `remote-remove`; killing the local tmux server
also leaves remotes running.

Known rough edges: resizing a pane by hand is not sent to the remote. Pane
titles show the local host.

---

This is a fork of tmux. For tmux itself — full build dependencies, the manual,
and upstream documentation — see upstream at <https://github.com/tmux/tmux>.
