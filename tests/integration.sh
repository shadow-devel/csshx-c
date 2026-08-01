#!/bin/sh
# End-to-end test: run csshx-c inside an isolated tmux server with /bin/cat
# standing in for ssh, then verify the master broadcasts to the slave panes.
set -e

BIN=${BIN:-./csshx-c}
[ -x "$BIN" ] || { echo "integration: $BIN not built"; exit 1; }
command -v tmux >/dev/null || { echo "integration: tmux not found (skip)"; exit 0; }

# Isolated tmux server so we never touch a real session.
export TMUX_TMPDIR=$(mktemp -d)
export CSSHX_NO_ATTACH=1
unset TMUX
trap 'tmux kill-server 2>/dev/null || true; rm -rf "$TMUX_TMPDIR"' EXIT

fail() { echo "integration: FAIL - $1"; tmux kill-server 2>/dev/null; exit 1; }

# "ssh" = env sh -c cat <hostname>: ignores the hostname, cats stdin.
"$BIN" --ssh /usr/bin/env --ssh_args 'sh -c cat' fake1 fake2 fake3 \
    >/dev/null 2>&1 || fail "launcher exited non-zero"

sleep 2

SESSION=$(tmux list-sessions -F '#{session_name}' | head -1)
[ -n "$SESSION" ] || fail "no tmux session created"

NPANES=$(tmux list-panes -t "$SESSION" | wc -l | tr -d ' ')
[ "$NPANES" = "4" ] || fail "expected 4 panes (master+3), got $NPANES"

# master pane = top-left
MASTER=$(tmux list-panes -t "$SESSION" \
    -F '#{pane_top} #{pane_left} #{pane_id}' | sort -n | head -1 | awk '{print $3}')
[ -n "$MASTER" ] || fail "no master pane found"

# master shows its prompt?
tmux capture-pane -p -t "$MASTER" | grep -q "Input to terminal" \
    || fail "master prompt not shown"

# type into the master; every slave's cat should echo it
tmux send-keys -t "$MASTER" -l 'broadcast-check-42'
tmux send-keys -t "$MASTER" Enter
sleep 1

FOUND=0
for PANE in $(tmux list-panes -t "$SESSION" -F '#{pane_id}'); do
    [ "$PANE" = "$MASTER" ] && continue
    if tmux capture-pane -p -t "$PANE" | grep -q "broadcast-check-42"; then
        FOUND=$((FOUND + 1))
    fi
done
[ "$FOUND" = "3" ] || fail "broadcast reached $FOUND/3 slave panes"

# layout: master strip on top spans full width
MASTER_H=$(tmux display-message -p -t "$MASTER" '#{pane_height}')
WIN_W=$(tmux display-message -p -t "$MASTER" '#{window_width}')
MASTER_W=$(tmux display-message -p -t "$MASTER" '#{pane_width}')
[ "$MASTER_W" = "$WIN_W" ] || fail "master pane not full width ($MASTER_W/$WIN_W)"
[ "$MASTER_H" -le 6 ] || fail "master pane too tall ($MASTER_H rows)"

# a slave "logging out" (EOF makes cat exit) closes its pane, and the
# master notices and retiles the survivors back into an even grid
FAKE2=$(tmux list-panes -t "$SESSION" -F '#{pane_id} #{pane_title}' \
    | awk '$2 == "fake2" { print $1 }')
[ -n "$FAKE2" ] || fail "fake2 pane not found by title"
tmux send-keys -t "$FAKE2" C-d
sleep 2
NPANES=$(tmux list-panes -t "$SESSION" | wc -l | tr -d ' ')
[ "$NPANES" = "3" ] || fail "expected 3 panes after slave logout, got $NPANES"
# retiled = the two survivors share the space evenly; tmux's own collapse
# would instead hand the dead pane's rows to a single neighbour
HDIFF=$(tmux list-panes -t "$SESSION" -F '#{pane_id} #{pane_height}' \
    | awk -v m="$MASTER" '$1 != m { print $2 }' \
    | sort -n | awk 'NR==1{min=$1} {max=$1} END{print max-min}')
[ "$HDIFF" -le 1 ] || fail "survivors not retiled evenly (height spread $HDIFF)"

# Ctrl-A x in the master should close everything
tmux send-keys -t "$MASTER" C-a x
sleep 1
if tmux has-session -t "$SESSION" 2>/dev/null; then
    fail "session still alive after Ctrl-A x"
fi

echo "integration: OK (4 panes, broadcast 3/3, layout, retile-on-logout, exit)"
