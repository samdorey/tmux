#!/bin/sh

# Remote mounting, see remote-mount.py.

[ -z "$TEST_TMUX" ] && TEST_TMUX=$(readlink -f ../tmux)
export TEST_TMUX
command -v python3 >/dev/null || { echo "python3 not found, skipped"; exit 0; }
exec python3 ./remote-mount.py
