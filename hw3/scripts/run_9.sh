#!/usr/bin/env bash
# Запуск независимых программ версии >8 (POSIX FIFO + именованные POSIX-семафоры, без SHM).
# Использование: ./scripts/run_9.sh [-c configs/small.conf] [--session demo] [доп. опции watchman]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

WATCHMAN="$ROOT_DIR/gallery_9_watchman"
VISITOR="$ROOT_DIR/gallery_9_visitor"

SESSION="s9_$$"
VISITORS=""
ARR_MIN=""
ARR_MAX=""
CONFIG_FILE=""
PASS_ARGS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --session)     SESSION="$2"; shift 2 ;;
        -n|--visitors) VISITORS="$2"; PASS_ARGS+=("$1" "$2"); shift 2 ;;
        --arrival-min) ARR_MIN="$2"; PASS_ARGS+=("$1" "$2"); shift 2 ;;
        --arrival-max) ARR_MAX="$2"; PASS_ARGS+=("$1" "$2"); shift 2 ;;
        -c|--config)   CONFIG_FILE="$2"; PASS_ARGS+=("$1" "$2"); shift 2 ;;
        *)             PASS_ARGS+=("$1"); shift ;;
    esac
done

read_conf() {
    local key_re="$1"
    awk -F= -v re="^[[:space:]]*(${key_re})[[:space:]]*=" \
        '$0 ~ re {sub(/#.*/, "", $2); gsub(/[[:space:]]+/, "", $2); v=$2} END{print v}' "$CONFIG_FILE"
}

if [[ -n "$CONFIG_FILE" && -f "$CONFIG_FILE" ]]; then
    [[ -z "$VISITORS" ]] && VISITORS="$(read_conf 'total_visitors|visitors')"
    [[ -z "$ARR_MIN" ]]  && ARR_MIN="$(read_conf 'arrival_min_ms')"
    [[ -z "$ARR_MAX" ]]  && ARR_MAX="$(read_conf 'arrival_max_ms')"
fi
VISITORS="${VISITORS:-12}"
ARR_MIN="${ARR_MIN:-10}"
ARR_MAX="${ARR_MAX:-30}"
(( ARR_MAX < ARR_MIN )) && ARR_MAX="$ARR_MIN"

sleep_arrival() {
    if (( ARR_MAX > 0 )); then
        local span=$((ARR_MAX - ARR_MIN + 1))
        local ms=$((ARR_MIN + RANDOM % span))
        if (( ms > 0 )); then
            local sec
            printf -v sec "%d.%03d" $((ms / 1000)) $((ms % 1000))
            sleep "$sec"
        fi
    fi
}

WATCH_PID=""
VISITOR_PIDS=()

cleanup() {
    if [[ -n "$WATCH_PID" ]] && kill -0 "$WATCH_PID" 2>/dev/null; then
        kill -TERM "$WATCH_PID" 2>/dev/null || true
    fi
    for pid in "${VISITOR_PIDS[@]:-}"; do
        [[ -n "$pid" ]] && wait "$pid" 2>/dev/null || true
    done
    [[ -n "$WATCH_PID" ]] && wait "$WATCH_PID" 2>/dev/null || true
}
trap 'cleanup; exit 130' INT TERM

"$WATCHMAN" --session "$SESSION" "${PASS_ARGS[@]}" &
WATCH_PID=$!

# Ждём создания общего канала запросов вахтёром
for _ in $(seq 1 40); do
    [[ -p "/tmp/gal9_${SESSION}_req.fifo" ]] && break
    sleep 0.02
done

if [[ "$VISITORS" -eq 0 ]]; then
    id=1
    while kill -0 "$WATCH_PID" 2>/dev/null; do
        "$VISITOR" --session "$SESSION" --id "$id" &
        VISITOR_PIDS+=($!)
        id=$((id + 1))
        sleep_arrival
    done
else
    for ((i = 1; i <= VISITORS; ++i)); do
        kill -0 "$WATCH_PID" 2>/dev/null || break
        "$VISITOR" --session "$SESSION" --id "$i" &
        VISITOR_PIDS+=($!)
        (( i < VISITORS )) && sleep_arrival
    done
fi

for pid in "${VISITOR_PIDS[@]:-}"; do
    [[ -n "$pid" ]] && wait "$pid" 2>/dev/null || true
done
wait "$WATCH_PID"
