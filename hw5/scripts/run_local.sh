#!/usr/bin/env bash
# Полный локальный UDP-запуск (уровень 6-8): сервер, вахтёр, наблюдатель и посетители.
set -euo pipefail
cd "$(dirname "$0")/.."

CFG="configs/small.conf"
HOST="127.0.0.1"
PORT="5050"
EXTRA=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        -c|--config) CFG="$2"; shift 2 ;;
        -H|--host) HOST="$2"; shift 2 ;;
        -P|--port) PORT="$2"; shift 2 ;;
        *) EXTRA+=("$1"); shift ;;
    esac
done

get_cfg() {
    awk -F'=' -v k="$1" '$1 ~ "^[[:space:]]*" k "[[:space:]]*$" { sub(/#.*/, "", $2); gsub(/[[:space:]]+/, "", $2); print $2; exit }' "$CFG"
}

TOTAL="$(get_cfg total_visitors)"; TOTAL="${TOTAL:-12}"
AMIN="$(get_cfg arrival_min_ms)"; AMIN="${AMIN:-15}"
AMAX="$(get_cfg arrival_max_ms)"; AMAX="${AMAX:-35}"

PIDS=()
cleanup() {
    for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
    wait 2>/dev/null || true
}
trap cleanup EXIT INT TERM

./gallery_server -H "$HOST" -P "$PORT" -c "$CFG" -q "${EXTRA[@]+"${EXTRA[@]}"}" &
SPID=$!; PIDS+=("$SPID")

./gallery_observer -H "$HOST" -P "$PORT" &
OPID=$!; PIDS+=("$OPID")

./gallery_watchman -H "$HOST" -P "$PORT" -q &
WPID=$!; PIDS+=("$WPID")

./gallery_visitor -H "$HOST" -P "$PORT" --count "$TOTAL" --id-from 1 \
    --arrival-min "$AMIN" --arrival-max "$AMAX" -q &
VPID=$!; PIDS+=("$VPID")

wait "$SPID"
wait "$OPID" || true
wait "$WPID" || true
wait "$VPID" || true
