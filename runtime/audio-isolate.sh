#!/usr/bin/env bash
# PipeWire / PulseAudio automatic audio isolation sink for Parsec streaming.
# Creates a virtual null-sink ("Parsec Stream Audio") looped back to the user's real
# default output so games routed to "Parsec Stream Audio" are heard locally and captured
# by Parsec, while Discord/voice apps on the default output stay excluded from the stream.
#
# Never kills or restarts PipeWire; only loads/unloads its own modules via pactl.
# Usage: runtime/audio-isolate.sh setup|teardown|status
set -euo pipefail

SINK_NAME="plh_parsec_stream"
STATE_FILE="${XDG_RUNTIME_DIR:-/tmp}/plh-audio-iso-$(id -u).mods"

sink_exists() {
    command -v pactl >/dev/null 2>&1 || return 1
    pactl list short sinks 2>/dev/null | awk -v s="$SINK_NAME" '$2 == s { found = 1 } END { exit !found }'
}

cmd_setup() {
    if ! command -v pactl >/dev/null 2>&1; then
        echo "audio-isolate: pactl not found" >&2
        exit 1
    fi

    if sink_exists; then
        echo "$SINK_NAME"
        exit 0
    fi

    local default_sink null_mod loop_mod
    default_sink="$(pactl get-default-sink 2>/dev/null || true)"

    null_mod="$(pactl load-module module-null-sink \
        "sink_name=$SINK_NAME" \
        sink_properties=device.description=Parsec_Stream_Audio)"
    if [ -z "$null_mod" ]; then
        echo "audio-isolate: failed to load module-null-sink" >&2
        exit 1
    fi

    (
        umask 077
        printf '%s\n' "$null_mod" >"$STATE_FILE"
    )
    chmod 600 "$STATE_FILE" 2>/dev/null || true

    if [ -n "$default_sink" ] && [ "$default_sink" != "$SINK_NAME" ]; then
        loop_mod="$(pactl load-module module-loopback \
            "source=${SINK_NAME}.monitor" \
            "sink=$default_sink" \
            latency_msec=20 2>/dev/null || true)"
        if [ -n "$loop_mod" ]; then
            printf '%s\n' "$loop_mod" >>"$STATE_FILE"
        fi
    fi

    echo "$SINK_NAME"
}

cmd_teardown() {
    if [ ! -f "$STATE_FILE" ]; then
        exit 0
    fi

    local mods=() line i
    while IFS= read -r line; do
        [ -n "$line" ] && mods+=("$line")
    done <"$STATE_FILE"

    if command -v pactl >/dev/null 2>&1; then
        for (( i = ${#mods[@]} - 1; i >= 0; i-- )); do
            pactl unload-module "${mods[$i]}" >/dev/null 2>&1 || true
        done
    fi

    rm -f "$STATE_FILE"
}

cmd_status() {
    if sink_exists; then
        echo "active"
        exit 0
    else
        echo "inactive"
        exit 1
    fi
}

case "${1:-}" in
    setup) cmd_setup ;;
    teardown) cmd_teardown ;;
    status) cmd_status ;;
    *)
        echo "usage: $0 setup|teardown|status" >&2
        exit 2
        ;;
esac
