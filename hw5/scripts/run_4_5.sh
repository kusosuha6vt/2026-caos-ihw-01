#!/usr/bin/env bash
# Запуск уровня 4-5 (UDP): сервер, вахтёр и посетители (без наблюдателя, раздельные логи).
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

LOGDIR="$(mktemp -d "${TMPDIR:-/tmp}/hw5_45.XXXXXX")"
PIDS=()
cleanup() {
    for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
    wait 2>/dev/null || true
}
trap cleanup EXIT INT TERM

./gallery_server -H "$HOST" -P "$PORT" -c "$CFG" -l "$LOGDIR/server.log" "${EXTRA[@]+"${EXTRA[@]}"}" &
SPID=$!; PIDS+=("$SPID")

./gallery_watchman -H "$HOST" -P "$PORT" -l "$LOGDIR/watchman.log" -q &
WPID=$!; PIDS+=("$WPID")

./gallery_visitor -H "$HOST" -P "$PORT" --count "$TOTAL" --id-from 1 \
    --arrival-min "$AMIN" --arrival-max "$AMAX" -l "$LOGDIR/visitors.log" -q &
VPID=$!; PIDS+=("$VPID")

wait "$SPID"
wait "$WPID" || true
wait "$VPID" || true

echo "Логи UDP-уровня 4-5 сохранены в $LOGDIR (server.log, watchman.log, visitors.log)"
