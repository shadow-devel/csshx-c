# csshx-c — Cluster SSH for Linux (and macOS) using tmux

A portable C port of [csshx-swift](https://github.com/shadow-devel/csshx-swift)
(itself a rewrite of the classic macOS
[csshX](https://github.com/brockgr/csshx)). One **master pane** broadcasts
every keystroke to a grid of **slave ssh panes** — with tmux providing the
window management that AppleScript provided on macOS.

Built primarily for **Raspberry Pi OS** (arm64/amd64 Debian), but runs
anywhere with a C compiler and tmux ≥ 2.9: any Linux distro, macOS, BSDs.
Because it lives in tmux, it works headless, over SSH, on Wayland, X11, or
a bare console — there is no GUI dependency at all.

```
┌─ csshx master ──────────────────────────────────┐
│ Input to terminal: (Ctrl-A for control mode)    │
├─ web1 ─────────┬─ web2 ─────────┬─ web3 ────────┤
│ web1$ uptime   │ web2$ uptime   │ web3$ uptime  │
├─ db1 ──────────┼─ db2 ──────────┼─ db3 ─────────┤
│ db1$ uptime    │ db2$ uptime    │ db3$ uptime   │
└────────────────┴────────────────┴───────────────┘
```

Type in the master pane → all enabled hosts receive it. Click/switch into
any slave pane → talk to that host alone. Detach with tmux (`C-b d`) and
the whole cluster session keeps running.

## Install

Dependencies: a C compiler, make, and tmux.

```bash
# Raspberry Pi OS / Debian / Ubuntu
sudo apt install gcc make tmux

git clone https://github.com/shadow-devel/csshx-c
cd csshx-c
make
sudo make install          # installs /usr/local/bin/csshx-c
```

macOS: `brew install tmux`, then the same `make && sudo make install`.

Run the tests (they use an isolated tmux server, safe alongside real
sessions):

```bash
make test
```

## Usage

```bash
csshx-c host1 host2 host3
csshx-c -l root web[1-8] db[1-4]
csshx-c --ping_test 10.0.0.0/24
csshx-c mycluster
csshx-c --hosts hosts.txt
```

Run it from a normal shell (it creates and attaches a tmux session) or
from inside tmux (it adds a "cluster" window to your current session).

Press **Ctrl-A** in the master pane for the action menu:

| Key | Action |
|---|---|
| `c` | Connect to another host (prompts) |
| `Ctrl-A` | Send a literal Ctrl-A |
| `r` | Retile panes (also unhides and unzooms) |
| `g` / `G` | More / fewer grid columns |
| `e` | Selection mode (arrows/hjkl; then `e`/`d`/`t`/`o`/`O`) |
| `n` / `t` | Enable all / toggle all |
| `Space` | Next host (when exactly one enabled) |
| `s` | Send text menu (hostname, connection string, pane id, slave id) |
| `o` | Sort order menu |
| `m` / `h` | Hide slave panes into background windows |
| `x` | Close everything and exit |
| `Esc` | Back to input mode |

Host ranges: `host[1-10]`, `host[a-f]`, `h[1,3,7]`, `192.168.0.0/24`,
`10.0.0.[1-9]`, `user@host[1-4]:2222`, `localhost+4`.

## Configuration

Reads the same files as csshX and csshx-swift: `/etc/clusters`,
`/etc/csshrc`, `~/.csshrc`, plus `--config FILE` — so one config can serve
your Macs and your Pis.

```
# ~/.csshrc
clusters = web db
web = web1 web2 web3
db  = db1 db2
tile_x = 3
master_rows = 4              # csshx-c: master pane height in rows
color_master_background = {38036,0,0}
action_key = \001
ssh_args = -o ConnectTimeout=5
```

`master_height` (macOS pixels) is ignored; use `master_rows`. Colors map
to tmux pane styles, so the master pane is red, disabled panes gray out,
and the selection cursor is blue — same scheme as the originals.

`csshx-c --man` lists every option and key.

## How it works

Same three-process architecture as its ancestors, over a Unix domain
socket:

- **launcher** — expands clusters/ranges, optionally TCP-ping-tests, then
  creates a tmux session with a master pane and one pane per host.
- **master** — raw-reads keystrokes in the top pane and broadcasts them to
  every enabled slave; drives layout by generating native tmux layout
  strings (master strip + tiled grid), and pane colors via pane styles.
- **slave** — one per pane: runs ssh under its own pty and feeds it both
  the pane's direct input and the master's broadcasts.

No libraries beyond POSIX; the only runtime dependency is tmux.

## Verified platforms

- Debian 12 "Bookworm" arm64 (= Raspberry Pi OS 64-bit userland), gcc 12, tmux 3.3a
- Debian 12 amd64
- macOS 26 (Apple Silicon), clang, tmux 3.7

## License

[Artistic License 2.0](LICENSE), matching csshx-swift and the spirit of
the original csshX (copyright Gavin Brock).
