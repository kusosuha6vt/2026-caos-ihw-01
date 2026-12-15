#!/usr/bin/env bash
# Демонстрация бонуса >8 (UDP): отключение и повторное подключение observer, watchman и visitor #2.
set -euo pipefail
cd "$(dirname "$0")/.."

PORT="${1:-5066}"
PIDS=()
cleanup() {
    for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
    wait 2>/dev/null || true
}
trap cleanup EXIT INT TERM

echo "=== Демонстрация переподключения UDP-клиентов (порт $PORT) ==="
./gallery_server -H 127.0.0.1 -P "$PORT" -g 3 -p 4 -m 2 -n 6 \
    --view-min 180 --view-max 260 --seed 55 -q &
SPID=$!; PIDS+=("$SPID")

./gallery_observer -H 127.0.0.1 -P "$PORT" &
O1=$!; PIDS+=("$O1")

./gallery_watchman -H 127.0.0.1 -P "$PORT" -q &
W1=$!; PIDS+=("$W1")

./gallery_visitor -H 127.0.0.1 -P "$PORT" --id 1 -q & PIDS+=("$!")
./gallery_visitor -H 127.0.0.1 -P "$PORT" --id 2 -q & V2=$!; PIDS+=("$V2")
./gallery_visitor -H 127.0.0.1 -P "$PORT" --id 3 -q & PIDS+=("$!")
sleep 0.35

echo "--- [DEMO] Отключаем вахтёра и посетителя #2, подключаем второго наблюдателя ---"
kill -INT "$W1" 2>/dev/null || true
kill -INT "$V2" 2>/dev/null || true
wait "$W1" 2>/dev/null || true
wait "$V2" 2>/dev/null || true

./gallery_observer -H 127.0.0.1 -P "$PORT" --no-board -q &
O2=$!; PIDS+=("$O2")

# Новые посетители #4..#6 приходят, пока вахтёр отключён
./gallery_visitor -H 127.0.0.1 -P "$PORT" --id 4 -q & PIDS+=("$!")
./gallery_visitor -H 127.0.0.1 -P "$PORT" --id 5 -q & PIDS+=("$!")
./gallery_visitor -H 127.0.0.1 -P "$PORT" --id 6 -q & PIDS+=("$!")
sleep 0.3

echo "--- [DEMO] Переподключаем вахтёра и посетителя #2, отключаем второго наблюдателя ---"
kill -INT "$O2" 2>/dev/null || true
./gallery_watchman -H 127.0.0.1 -P "$PORT" -q & W2=$!; PIDS+=("$W2")
./gallery_visitor -H 127.0.0.1 -P "$PORT" --id 2 -q & V2B=$!; PIDS+=("$V2B")

wait "$SPID"
wait "$O1" || true
wait "$W2" || true
wait "$V2B" || true
echo "=== Демонстрация UDP завершена ==="
