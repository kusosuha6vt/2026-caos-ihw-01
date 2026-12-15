#!/usr/bin/env bash
# Комплексные автотесты для всех 4 уровней реализации ИДЗ №3 (4-5, 6, 7-8, >8).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$ROOT_DIR"

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS_COUNT=0
FAIL_COUNT=0
OS_NAME="$(uname -s)"

pass() {
    echo "  [PASS] $1"
    PASS_COUNT=$((PASS_COUNT + 1))
}

fail() {
    echo "  [FAIL] $1"
    FAIL_COUNT=$((FAIL_COUNT + 1))
}

assert_grep() {
    local file="$1"
    local pattern="$2"
    local label="$3"
    if grep -qE "$pattern" "$file"; then
        pass "$label"
    else
        fail "$label (не найдено: $pattern)"
        tail -n 25 "$file" || true
    fi
}

check_no_ipc_leaks() {
    local label="$1"
    local leaked=0
    if [[ -d /dev/shm ]]; then
        if ls /dev/shm/g_* /dev/shm/sem.g_* /dev/shm/sem.g9_* >/dev/null 2>&1; then
            leaked=1
        fi
    fi
    if ls /tmp/gal9_*.fifo >/dev/null 2>&1; then
        leaked=1
    fi
    if [[ "$leaked" -eq 0 ]]; then
        pass "$label: утечек IPC нет"
    else
        fail "$label: обнаружены незачищенные IPC-ресурсы"
        ls -la /dev/shm/g_* /dev/shm/sem.g_* /dev/shm/sem.g9_* /tmp/gal9_*.fifo 2>/dev/null || true
    fi
}

check_all_nine_events() {
    local file="$1"
    local prefix="$2"
    local missing=()
    for tag in ARRIVE WAIT_ENTRANCE PERMIT ENTER CHOOSE WAIT_PAINTING START_VIEW END_VIEW LEAVE; do
        if ! grep -q "\[$tag\]" "$file"; then
            missing+=("$tag")
        fi
    done
    if [[ ${#missing[@]} -eq 0 ]]; then
        pass "$prefix: все 9 обязательных событий присутствуют"
    else
        fail "$prefix: отсутствуют события: ${missing[*]}"
    fi
}

echo "=== 1. Рекомендуемый прогон на 120 посетителей (все 4 уровня) ==="

run_120_check() {
    local name="$1"
    local log_file="$TMP_DIR/${name}_120.log"
    shift
    "$@" --log "$log_file" -q > "$TMP_DIR/${name}_120.out"
    assert_grep "$log_file" "ALL INVARIANTS OK" "$name (120): инварианты"
    assert_grep "$log_file" "Осмотрели все картины:[[:space:]]+120" "$name (120): завершили все 120"
    assert_grep "$log_file" "Всего осмотров картин:[[:space:]]+600" "$name (120): ровно 600 осмотров"
    check_all_nine_events "$log_file" "$name (120)"
    check_no_ipc_leaks "$name (120)"
}

if [[ "$OS_NAME" == "Linux" ]]; then
    run_120_check "tier_4_5" ./gallery_4_5 -c configs/default.conf --arrival-min 0 --arrival-max 2 --view-min 5 --view-max 12
else
    echo "  [SKIP] tier_4_5 (sem_init не поддерживается в $OS_NAME)"
fi

run_120_check "tier_6" ./gallery_6 -c configs/default.conf --arrival-min 0 --arrival-max 2 --view-min 5 --view-max 12
run_120_check "tier_7_8" ./scripts/run_7_8.sh --session t78a -c configs/default.conf --arrival-min 0 --arrival-max 2 --view-min 5 --view-max 12
run_120_check "tier_9" ./scripts/run_9.sh --session t9a -c configs/default.conf --arrival-min 0 --arrival-max 2 --view-min 5 --view-max 12

echo ""
echo "=== 2. Стратегии (sequential+wait, least_crowded+switch) и граничный случай ==="

./gallery_6 -c configs/crowded.conf -q > "$TMP_DIR/crowded.out"
assert_grep "$TMP_DIR/crowded.out" "ALL INVARIANTS OK" "crowded (sequential/wait): инварианты"
assert_grep "$TMP_DIR/crowded.out" "Переключений на др\. картину:[[:space:]]+0" "crowded (wait): 0 переключений"
assert_grep "$TMP_DIR/crowded.out" "Ожиданий у картин:[[:space:]]+[1-9]" "crowded (wait): были ожидания у картин"

./scripts/run_9.sh --session t9b -c configs/boundary.conf -q > "$TMP_DIR/boundary_9.out"
assert_grep "$TMP_DIR/boundary_9.out" "ALL INVARIANTS OK" "boundary (tier >8): инварианты"
assert_grep "$TMP_DIR/boundary_9.out" "Пик посетителей в галерее:[[:space:]]+1 / 1" "boundary (tier >8): пик галереи 1/1"
assert_grep "$TMP_DIR/boundary_9.out" "Пик зрителей у одной картины:[[:space:]]+1 / 1" "boundary (tier >8): пик картины 1/1"
check_no_ipc_leaks "boundary (tier >8)"

if [[ "$OS_NAME" == "Linux" ]]; then
    ./gallery_4_5 -c configs/boundary.conf -q > "$TMP_DIR/boundary_45.out"
    assert_grep "$TMP_DIR/boundary_45.out" "ALL INVARIANTS OK" "boundary (tier 4-5): инварианты"
    check_no_ipc_leaks "boundary (tier 4-5)"
fi

echo ""
echo "=== 3. Порядок запуска независимых процессов (visitor раньше watchman) ==="

./gallery_7_8_visitor --session early78 --id 1 > /dev/null &
V78_PID=$!
sleep 0.15
./gallery_7_8_watchman --session early78 -g 2 -p 2 -m 1 -n 1 --view-min 5 --view-max 10 -q > "$TMP_DIR/early78.out"
wait "$V78_PID"
assert_grep "$TMP_DIR/early78.out" "Осмотрели все картины:[[:space:]]+1" "early visitor (tier 7-8): дождался watchman"
check_no_ipc_leaks "early visitor (tier 7-8)"

./gallery_9_visitor --session early9 --id 1 > /dev/null &
V9_PID=$!
sleep 0.15
./gallery_9_watchman --session early9 -g 2 -p 2 -m 1 -n 1 --view-min 5 --view-max 10 -q > "$TMP_DIR/early9.out"
wait "$V9_PID"
assert_grep "$TMP_DIR/early9.out" "Осмотрели все картины:[[:space:]]+1" "early visitor (tier >8): дождался watchman"
check_no_ipc_leaks "early visitor (tier >8)"

echo ""
echo "=== 4. Сигналы SIGUSR1 (закрытие входа) и SIGINT (аварийная остановка) ==="

# SIGUSR1 в бесконечном режиме (tier 6)
./gallery_6 -c configs/infinite.conf -q > "$TMP_DIR/usr1_6.out" &
PID_U6=$!
sleep 0.3
kill -USR1 "$PID_U6"
wait "$PID_U6"
assert_grep "$TMP_DIR/usr1_6.out" "SIGUSR1" "SIGUSR1 (tier 6): корректное закрытие входа"
assert_grep "$TMP_DIR/usr1_6.out" "ALL INVARIANTS OK" "SIGUSR1 (tier 6): инварианты после досмотра"
check_no_ipc_leaks "SIGUSR1 (tier 6)"

# SIGUSR1 в независимой версии >8
./gallery_9_watchman --session usr1_9 -c configs/infinite.conf -q > "$TMP_DIR/usr1_9.out" &
W9_PID=$!
sleep 0.1
VPIDS=()
for i in 1 2 3 4 5 6 7 8; do
    ./gallery_9_visitor --session usr1_9 --id "$i" &
    VPIDS+=($!)
done
sleep 0.1
kill -USR1 "$W9_PID"
wait "$W9_PID"
for p in "${VPIDS[@]}"; do wait "$p" 2>/dev/null || true; done
assert_grep "$TMP_DIR/usr1_9.out" "SIGUSR1" "SIGUSR1 (tier >8): корректное закрытие входа"
assert_grep "$TMP_DIR/usr1_9.out" "ALL INVARIANTS OK" "SIGUSR1 (tier >8): инварианты"
check_no_ipc_leaks "SIGUSR1 (tier >8)"

# SIGINT в бесконечном режиме для tier 4-5 (Linux), tier 6, tier 7-8 и tier >8
if [[ "$OS_NAME" == "Linux" ]]; then
    ./gallery_4_5 -c configs/infinite.conf -q > "$TMP_DIR/int_45.out" &
    PID_I45=$!
    sleep 0.25
    kill -INT "$PID_I45"
    wait "$PID_I45"
    assert_grep "$TMP_DIR/int_45.out" "SIGINT/SIGTERM" "SIGINT (tier 4-5): завершение по сигналу"
    check_no_ipc_leaks "SIGINT (tier 4-5)"
fi

./gallery_6 -c configs/infinite.conf -q > "$TMP_DIR/int_6.out" &
PID_I6=$!
sleep 0.25
kill -INT "$PID_I6"
wait "$PID_I6"
assert_grep "$TMP_DIR/int_6.out" "SIGINT/SIGTERM" "SIGINT (tier 6): завершение по сигналу"
check_no_ipc_leaks "SIGINT (tier 6)"

./gallery_7_8_watchman --session int78 -c configs/infinite.conf -q > "$TMP_DIR/int_78.out" &
W78_PID=$!
sleep 0.1
VP78=()
for i in 1 2 3 4 5 6; do
    ./gallery_7_8_visitor --session int78 --id "$i" &
    VP78+=($!)
done
sleep 0.15
kill -INT "$W78_PID"
wait "$W78_PID"
for p in "${VP78[@]}"; do wait "$p" 2>/dev/null || true; done
assert_grep "$TMP_DIR/int_78.out" "SIGINT/SIGTERM" "SIGINT (tier 7-8): завершение по сигналу"
check_no_ipc_leaks "SIGINT (tier 7-8)"

./gallery_9_watchman --session int9 -c configs/infinite.conf -q > "$TMP_DIR/int_9.out" &
W9I_PID=$!
sleep 0.1
VP9I=()
for i in 1 2 3 4 5 6; do
    ./gallery_9_visitor --session int9 --id "$i" &
    VP9I+=($!)
done
sleep 0.15
kill -INT "$W9I_PID"
wait "$W9I_PID"
for p in "${VP9I[@]}"; do wait "$p" 2>/dev/null || true; done
assert_grep "$TMP_DIR/int_9.out" "SIGINT/SIGTERM" "SIGINT (tier >8): завершение по сигналу"
check_no_ipc_leaks "SIGINT (tier >8)"

echo ""
echo "========================================"
echo "ИТОГО: PASS=$PASS_COUNT, FAIL=$FAIL_COUNT"
echo "========================================"
[[ "$FAIL_COUNT" -eq 0 ]]
