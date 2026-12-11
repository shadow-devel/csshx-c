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

# ---------------------------------------------------------------------
# Failure handling. The fake "ssh" fails at once for hosts named bad*
# (exit 255, like ssh's own errors) or quick* (exit 1, like a remote
# command failing), and cats stdin for everything else.
FAKE_SSH_ARGS="sh -c 'case \$0 in bad*) echo cannot resolve \$0; exit 255;; quick*) exit 1;; esac; cat'"

start_cluster() {
    tmux kill-server 2>/dev/null || true
    "$BIN" --ssh /usr/bin/env --ssh_args "$FAKE_SSH_ARGS" "$@" \
        >/dev/null 2>&1 || fail "launcher exited non-zero for: $*"
    sleep 3
    SESSION=$(tmux list-sessions -F '#{session_name}' 2>/dev/null | head -1)
    [ -n "$SESSION" ] || fail "no session for: $*"
}

pane_of() {
    tmux list-panes -t "$SESSION" -F '#{pane_id} #{pane_title}' \
        | awk -v h="$1" '$2 == h { print $1 }'
}

# panes per slave row, top to bottom, e.g. "5 5" (master row dropped)
row_shape() {
    tmux list-panes -t "$SESSION" -F '#{pane_top}' | sort -n | uniq -c \
        | awk 'NR > 1 { printf "%s%s", sep, $1; sep = " " }'
}

# A failing first host must not take the whole cluster down, and its
# pane must stay open with the error until a key is pressed there.
start_cluster bad1 g1 g2
NPANES=$(tmux list-panes -t "$SESSION" | wc -l | tr -d ' ')
[ "$NPANES" = "4" ] || fail "failing first host: expected 4 panes, got $NPANES"
BAD=$(pane_of bad1)
[ -n "$BAD" ] || fail "failed host's pane was not kept open"
tmux capture-pane -p -t "$BAD" | grep -q "cannot resolve bad1" \
    || fail "failed host's error text not visible"
tmux send-keys -t "$BAD" x
sleep 2
NPANES=$(tmux list-panes -t "$SESSION" | wc -l | tr -d ' ')
[ "$NPANES" = "3" ] || fail "key press did not close the failed pane ($NPANES panes)"
SHAPE=$(row_shape)
[ "$SHAPE" = "2" ] || fail "survivors not retiled after closing failed pane (rows: $SHAPE)"

# A slave that dies before the launcher reports its pane must not leave
# a phantom grid cell: 10 live panes tile 5+5, not 4+4+2.
start_cluster g1 quick1 g2 g3 g4 g5 g6 g7 g8 g9 g10
SHAPE=$(row_shape)
[ "$SHAPE" = "5 5" ] || fail "phantom cell after early death (rows: $SHAPE, want 5 5)"

# After logouts, the automatic column count follows the survivors:
# 9 panes tile 3x3; with 4 left they must tile 2x2, not 3+1.
start_cluster h1 h2 h3 h4 h5 h6 h7 h8 h9
for H in h2 h4 h6 h8 h9; do tmux send-keys -t "$(pane_of $H)" C-d; done
sleep 3
SHAPE=$(row_shape)
[ "$SHAPE" = "2 2" ] || fail "grid did not shrink after logouts (rows: $SHAPE, want 2 2)"

echo "integration: OK (4 panes, broadcast 3/3, layout, retile-on-logout, exit," \
     "failed-host hold, no phantom cells, grid shrink)"
