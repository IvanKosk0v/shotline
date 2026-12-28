#!/bin/sh
set -eu

shotline=$1
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' 0
trap 'exit 1' HUP INT TERM
export XDG_CONFIG_HOME="$scratch/config" XDG_RUNTIME_DIR="$scratch/runtime"
export WAYLAND_DISPLAY="$scratch/no-compositor"
unset WAYLAND_SOCKET
mkdir -p "$XDG_CONFIG_HOME/shotline" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"

run() {
    expected=$1
    shift
    status=0
    "$shotline" "$@" >"$scratch/stdout" 2>"$scratch/stderr" || status=$?
    if [ "$status" -ne "$expected" ]; then
        printf 'shotline %s: expected status %s, got %s\n' "$*" "$expected" "$status" >&2
        cat "$scratch/stderr" >&2
        exit 1
    fi
}

reject() {
    status=$1
    diagnostic=$2
    shift 2
    run "$status" "$@"
    if [ -s "$scratch/stdout" ] || ! grep -Fq -- "$diagnostic" "$scratch/stderr"; then
        printf 'shotline %s: expected empty stdout and diagnostic containing %s\n' "$*" "$diagnostic" >&2
        cat "$scratch/stderr" >&2
        exit 1
    fi
}

# Help and version must work even if the user's config is broken.
printf 'accent = invalid\n' >"$XDG_CONFIG_HOME/shotline/config"
run 0 --help
grep -q '^Usage:' "$scratch/stdout"
grep -Fq 'Steps (6)' "$scratch/stdout"
test ! -s "$scratch/stderr"
cp "$scratch/stdout" "$scratch/help"
run 0
cmp "$scratch/help" "$scratch/stdout"
test ! -s "$scratch/stderr"
run 0 --version
grep -Eq '^shotline [0-9]+\.[0-9]+\.[0-9]+$' "$scratch/stdout"
test ! -s "$scratch/stderr"

reject 2 'expected region, monitor, or monitors' invalid
reject 2 'monitors takes no arguments' monitors --stdout
reject 2 'missing value for --monitor' monitor --monitor --stdout
reject 2 'choose one output destination' monitor --copy --stdout
reject 2 'unknown option: --edit' monitor --edit
reject 1 'cannot read config:' monitor --config "$scratch/missing" --stdout
reject 1 'config:1: accent must be #RRGGBB' monitor --stdout

printf 'accent = #61DEBD\n' >"$scratch/valid-config"
reject 1 'cannot connect to a Wayland compositor' monitor --config "$scratch/valid-config" --stdout
printf 'Shotline CLI checks passed.\n'
