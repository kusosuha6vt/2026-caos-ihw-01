#!/usr/bin/env bash
# Комплексные интеграционные автотесты ИДЗ № 5 (UDP: уровни 4-5, 6-7, 8, >8, TTL, потери пакетов, сигналы).
set -euo pipefail
cd "$(dirname "$0")/.."

TMP="$(mktemp -d "${TMPDIR:-/tmp}/hw5_tests.XXXXXX")"
PASS=0
FAIL=0
BASE_PORT=16200

cleanup() {
    pkill -P $$ 2>/dev/null || true
    rm -rf "$TMP"
}
trap cleanup EXIT

next_port() {
    BASE_PORT=$((BASE_PORT + 1))
    echo "$BASE_PORT"
}

assert_ok() {
    local desc="$1"
    shift
    if "$@"; then
        echo "  [PASS] $desc"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] $desc"
        FAIL=$((FAIL + 1))
    fi
}

check_all_9_events() {
    local logfile="$1"
    local missing=0
    for tag in ARRIVE WAIT_ENTRANCE PERMIT ENTER CHOOSE WAIT_PAINTING START_VIEW END_VIEW LEAVE; do
        if ! grep -q "\[$tag\]" "$logfile"; then
            echo "    отсутствует событие [$tag] в $logfile"
            missing=1
        fi
    done
    return "$missing"
}

wait_log() {
    local logfile="$1" pattern="$2"
    for ((i = 0; i < 200; ++i)); do
        if [[ -f "$logfile" ]] && grep -q "$pattern" "$logfile"; then return 0; fi
        sleep 0.01
    done
    return 1
}

echo "=== 1. Проверка чистого POSIX fd I/O (без FILE*/stdio) ==="
assert_ok "Нет fopen/fprintf/printf в include/, src/, app/" \
    bash -c '! grep -rnE "\b(fopen|fclose|fread|fwrite|fgets|fputs|fprintf|printf|puts|putchar)\s*\(" include src app'

echo "=== 2. Уровень 4-5 (UDP): 120 посетителей, без наблюдателя, раздельный вывод ==="
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/default.conf -l "$TMP/t45_srv.log" -q &
SP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -l "$TMP/t45_watch.log" -q &
WP=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --count 120 --id-from 1 --arrival-min 1 --arrival-max 4 -l "$TMP/t45_vis.log" -q &
VP=$!
assert_ok "Сервер 4-5 завершился с кодом 0" wait "$SP"
assert_ok "Вахтёр 4-5 получил SHUTDOWN и вышел 0" wait "$WP"
assert_ok "Посетители 4-5 завершились с кодом 0" wait "$VP"
assert_ok "4-5: ALL INVARIANTS OK" grep -q "ALL INVARIANTS OK" "$TMP/t45_srv.log"
assert_ok "4-5: все 120 посетителей осмотрели картины" grep -q "Осмотрели все картины:[[:space:]]*120" "$TMP/t45_srv.log"
assert_ok "4-5: ровно 600 осмотров картин" grep -q "Всего осмотров картин:[[:space:]]*600" "$TMP/t45_srv.log"
assert_ok "4-5: сервер не печатает интегрированные события [START_VIEW]" bash -c "! grep -q '\[START_VIEW\]' '$TMP/t45_srv.log'"
assert_ok "4-5: вахтёр видит только вход (нет [START_VIEW])" bash -c "grep -q '\[PERMIT\]' '$TMP/t45_watch.log' && ! grep -q '\[START_VIEW\]' '$TMP/t45_watch.log'"

echo "=== 3. Уровень 6-7 (UDP): 1 наблюдатель, 120 посетителей, все 9 событий ==="
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/default.conf -q &
SP=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/t67_obs.log" -q &
OP=$!
wait_log "$TMP/t67_obs.log" "\[OBSERVER\]"
./gallery_watchman -H 127.0.0.1 -P "$P" -q &
WP=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --count 120 --id-from 1 --arrival-min 1 --arrival-max 3 -q &
VP=$!
assert_ok "6-7: сервер вышел 0" wait "$SP"
assert_ok "6-7: наблюдатель вышел 0" wait "$OP"
assert_ok "6-7: вахтёр вышел 0" wait "$WP"
assert_ok "6-7: посетители вышли 0" wait "$VP"
assert_ok "6-7: в логе наблюдателя есть все 9 событий" check_all_9_events "$TMP/t67_obs.log"
assert_ok "6-7: в логе наблюдателя есть сводка (SNAPSHOT)" grep -q "Сводка \[" "$TMP/t67_obs.log"
assert_ok "6-7: наблюдатель получил 600 осмотров и ALL INVARIANTS OK" \
    bash -c "grep -q 'Всего осмотров картин:[[:space:]]*600' '$TMP/t67_obs.log' && grep -q 'ALL INVARIANTS OK' '$TMP/t67_obs.log'"

echo "=== 4. Уровень 8 (UDP): множество наблюдателей, динамическое отключение и подключение ==="
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/small.conf --view-min 80 --view-max 130 -q &
SP=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/t8_o1.log" -q &
O1=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/t8_o2.log" -q &
O2=$!
wait_log "$TMP/t8_o1.log" "\[OBSERVER\]"
wait_log "$TMP/t8_o2.log" "\[OBSERVER\]"
./gallery_watchman -H 127.0.0.1 -P "$P" -q &
WP=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --count 12 --id-from 1 --arrival-min 25 --arrival-max 40 -q &
VP=$!
sleep 0.2
kill -INT "$O2" 2>/dev/null || true
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/t8_o3.log" -q &
O3=$!
wait "$O2" 2>/dev/null || true
assert_ok "8: сервер завершился без сбоя после отключения O2 и подключения O3" wait "$SP"
assert_ok "8: O1 завершился с кодом 0" wait "$O1"
assert_ok "8: O3 (подключённый на ходу) завершился с кодом 0" wait "$O3"
wait "$WP" || true
wait "$VP" || true
assert_ok "8: O1 получил ALL INVARIANTS OK (12/12)" \
    bash -c "grep -q 'ALL INVARIANTS OK' '$TMP/t8_o1.log' && grep -q 'Осмотрели все картины:[[:space:]]*12' '$TMP/t8_o1.log'"
assert_ok "8: O3 получил SNAPSHOT при подключении и итоговый ALL INVARIANTS OK" \
    bash -c "grep -q 'Сводка \[' '$TMP/t8_o3.log' && grep -q 'ALL INVARIANTS OK' '$TMP/t8_o3.log'"

echo "=== 5. Уровень >8 (бонус 1): переподключение watchman и visitor (BYE и аварийный SIGKILL + TTL) ==="
# Эталонный прогон без разрывов
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -g 3 -p 4 -m 2 -n 6 --view-min 25 --view-max 45 --seed 55 -l "$TMP/base_srv.log" -q &
SP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -q & WP=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --count 6 --id-from 1 --arrival-min 5 --arrival-max 10 -q & VP=$!
wait "$SP"; wait "$WP"; wait "$VP"

# 5a. Штатное отключение (SIGINT -> BYE) и повторный запуск watchman и visitor #2
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -g 3 -p 4 -m 2 -n 6 --view-min 120 --view-max 180 --seed 55 -l "$TMP/rec_srv.log" -q &
SP=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/rec_obs.log" -q & OP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -q & W1=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 1 -q & V1=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 2 -l "$TMP/rec_v2_a.log" -q & V2A=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 3 -q & V3=$!
sleep 0.25
kill -INT "$W1" "$V2A" 2>/dev/null || true
wait "$W1" || true
wait "$V2A" || true
./gallery_visitor -H 127.0.0.1 -P "$P" --id 4 -q & V4=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 5 -q & V5=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 6 -q & V6=$!
sleep 0.15
./gallery_watchman -H 127.0.0.1 -P "$P" -q & W2=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 2 -l "$TMP/rec_v2_b.log" -q & V2B=$!
assert_ok ">8 reconnect (BYE): сервер завершился с кодом 0" wait "$SP"
assert_ok ">8 reconnect (BYE): наблюдатель вышел 0" wait "$OP"
assert_ok ">8 reconnect (BYE): новый вахтёр вышел 0" wait "$W2"
assert_ok ">8 reconnect (BYE): переподключённый visitor #2 вышел 0" wait "$V2B"
wait "$V1" "$V3" "$V4" "$V5" "$V6" || true
assert_ok ">8 reconnect (BYE): зафиксированы WATCHMAN_OFFLINE и WATCHMAN_ONLINE" \
    bash -c "grep -q '\[WATCHMAN_OFFLINE\]' '$TMP/rec_obs.log' && grep -q '\[WATCHMAN_ONLINE\]' '$TMP/rec_obs.log'"
assert_ok ">8 reconnect (BYE): зафиксированы VISITOR_OFFLINE и VISITOR_RECONNECT для #2" \
    bash -c "grep -q '\[VISITOR_OFFLINE\].*#2' '$TMP/rec_obs.log' && grep -q '\[VISITOR_RECONNECT\].*#2' '$TMP/rec_obs.log'"
assert_ok ">8 reconnect (BYE): ровно 6 посетителей и 24 осмотра без дублей (совпадение с эталоном)" \
    bash -c "grep -q 'Осмотрели все картины:[[:space:]]*6' '$TMP/rec_obs.log' && grep -q 'Всего осмотров картин:[[:space:]]*24' '$TMP/rec_obs.log' && grep -q 'ALL INVARIANTS OK' '$TMP/rec_obs.log' && grep -q 'Всего осмотров картин:[[:space:]]*24' '$TMP/base_srv.log'"

# 5b. Аварийное падение клиентов (SIGKILL без BYE) -> освобождение UDP-сессии по TTL и reconnect
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -g 2 -p 4 -m 2 -n 4 --ttl-ms 500 --view-min 180 --view-max 240 --seed 91 -l "$TMP/ttl_srv.log" -q &
SP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" --ttl-ms 500 -q & W1=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --ttl-ms 500 --id 1 -q & V1=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --ttl-ms 500 --id 2 -q & V2A=$!
sleep 0.2
kill -KILL "$W1" "$V2A" 2>/dev/null || true
wait "$W1" 2>/dev/null || true
wait "$V2A" 2>/dev/null || true
sleep 0.65
./gallery_watchman -H 127.0.0.1 -P "$P" --ttl-ms 500 -q & W2=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --ttl-ms 500 --id 2 -q & V2B=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --ttl-ms 500 --id 3 -q & V3=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --ttl-ms 500 --id 4 -q & V4=$!
assert_ok ">8 reconnect (SIGKILL + TTL): сервер завершился с кодом 0" wait "$SP"
wait "$W2" "$V1" "$V2B" "$V3" "$V4" || true
assert_ok ">8 reconnect (SIGKILL + TTL): сервер обнаружил таймаут UDP и сохранил ALL INVARIANTS OK (16 осмотров)" \
    bash -c "grep -q 'таймаут UDP' '$TMP/ttl_srv.log' && grep -q 'Всего осмотров картин:[[:space:]]*16' '$TMP/ttl_srv.log' && grep -q 'ALL INVARIANTS OK' '$TMP/ttl_srv.log'"

echo "=== 6. Уровень >8 (бонус 2): остановка сервера (SIGTERM + SIGSTOP observer) и аварийный SIGKILL сервера ==="
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/infinite.conf --view-min 80 --view-max 150 -l "$TMP/sig_srv.log" -q &
SP=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/sig_o1.log" -q & O1=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/sig_o2.log" -q & O2=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -l "$TMP/sig_w.log" -q & WP=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --count 0 --arrival-min 25 --arrival-max 40 -l "$TMP/sig_v.log" -q & VP=$!
sleep 0.25
kill -STOP "$O2" 2>/dev/null || true
T0="$(date +%s)"
kill -TERM "$SP"
assert_ok "SIGTERM: сервер корректно завершился" wait "$SP"
T1="$(date +%s)"
assert_ok "SIGTERM: сервер не завис на замороженном SIGSTOP-наблюдателе (<= 3с)" test $((T1 - T0)) -le 3
assert_ok "SIGTERM: активный наблюдатель O1 получил SHUTDOWN и вышел 0" wait "$O1"
assert_ok "SIGTERM: вахтёр получил SHUTDOWN и вышел 0" wait "$WP"
assert_ok "SIGTERM: пакетный генератор посетителей вышел 0" wait "$VP"
kill -CONT "$O2" 2>/dev/null || true
wait "$O2" || true
assert_ok "SIGTERM: лог O1 и вахтёра содержат SHUTDOWN" \
    bash -c "grep -q '\[SHUTDOWN\]' '$TMP/sig_o1.log' && grep -q '\[SHUTDOWN\]' '$TMP/sig_w.log'"

# Проверка аварийного исчезновения UDP-сервера (SIGKILL): клиенты распознают потерю связи по PING/PONG TTL
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/infinite.conf --ttl-ms 600 -q & SP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" --ttl-ms 600 -l "$TMP/kill_w.log" -q & WP=$!
./gallery_observer -H 127.0.0.1 -P "$P" --ttl-ms 600 -l "$TMP/kill_o.log" -q & OP=$!
sleep 0.2
kill -KILL "$SP"
wait "$SP" 2>/dev/null || true
set +e
wait "$WP"; WRC=$?
wait "$OP"; ORC=$?
set -e
assert_ok "SIGKILL UDP-сервера: watchman и observer распознали потерю связи по TTL (rc != 0)" \
    test "$WRC" -ne 0 -a "$ORC" -ne 0

echo "=== 7. Устойчивость UDP-протокола при 15% случайных потерь пакетов (--drop-pct 15) ==="
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -g 5 -p 4 -m 2 -n 25 --view-min 8 --view-max 18 \
    --drop-pct 15 --ttl-ms 3000 -l "$TMP/loss_srv.log" -q & SP=$!
./gallery_observer -H 127.0.0.1 -P "$P" --drop-pct 15 --ttl-ms 3000 -l "$TMP/loss_obs.log" -q & OP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" --drop-pct 15 --ttl-ms 3000 -q & WP=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --drop-pct 15 --ttl-ms 3000 --count 25 --id-from 1 \
    --arrival-min 2 --arrival-max 6 -q & VP=$!
assert_ok "15% потерь UDP: сервер вышел 0" wait "$SP"
assert_ok "15% потерь UDP: наблюдатель вышел 0" wait "$OP"
assert_ok "15% потерь UDP: вахтёр вышел 0" wait "$WP"
assert_ok "15% потерь UDP: все посетители вышли 0" wait "$VP"
assert_ok "15% потерь UDP: все 25 посетителей, ровно 100 осмотров без дублей и ALL INVARIANTS OK" \
    bash -c "grep -q 'Осмотрели все картины:[[:space:]]*25' '$TMP/loss_obs.log' && grep -q 'Всего осмотров картин:[[:space:]]*100' '$TMP/loss_obs.log' && grep -q 'ALL INVARIANTS OK' '$TMP/loss_obs.log'"

echo "=== 8. SIGUSR1, crowded, boundary, старт клиентов до сервера, защита ролей ==="
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/infinite.conf -l "$TMP/usr1_srv.log" -q & SP=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/usr1_obs.log" -q & OP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -q & WP=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --count 0 --arrival-min 20 --arrival-max 40 -q & VP=$!
sleep 0.3
kill -USR1 "$SP"
assert_ok "SIGUSR1: сервер мягко закрыл вход, выпустил вошедших и вышел 0" wait "$SP"
wait "$OP" "$WP" "$VP" || true
assert_ok "SIGUSR1: ALL INVARIANTS OK" grep -q "ALL INVARIANTS OK" "$TMP/usr1_obs.log"

for cfg_name in crowded boundary; do
    P="$(next_port)"
    TOT=$(awk -F'=' '/total_visitors/{sub(/#.*/,"",$2); gsub(/[[:space:]]+/,"",$2); print $2}' "configs/${cfg_name}.conf")
    # Клиенты запускаются раньше UDP-сервера (--wait 5)
    ./gallery_watchman -H 127.0.0.1 -P "$P" --wait 5 -q & WP=$!
    ./gallery_observer -H 127.0.0.1 -P "$P" --wait 5 -l "$TMP/${cfg_name}_obs.log" -q & OP=$!
    sleep 0.15
    ./gallery_server -H 127.0.0.1 -P "$P" -c "configs/${cfg_name}.conf" -q & SP=$!
    ./gallery_visitor -H 127.0.0.1 -P "$P" --wait 5 --count "$TOT" --id-from 1 --arrival-min 1 --arrival-max 4 -q & VP=$!
    assert_ok "Сценарий $cfg_name (старт клиентов до UDP-сервера): сервер вышел 0" wait "$SP"
    wait "$WP" "$OP" "$VP" || true
    assert_ok "Сценарий $cfg_name: ALL INVARIANTS OK и все $TOT завершили" \
        bash -c "grep -q 'ALL INVARIANTS OK' '$TMP/${cfg_name}_obs.log' && grep -q 'Осмотрели все картины:[[:space:]]*$TOT' '$TMP/${cfg_name}_obs.log'"
done

P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/infinite.conf --view-min 350 --view-max 450 -q & SP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -q & W1=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 7 -l "$TMP/live_v7.log" -q & V7=$!
wait_log "$TMP/live_v7.log" "\[START_VIEW\]"
set +e
./gallery_watchman -H 127.0.0.1 -P "$P" --wait 2 -q 2>/dev/null; DUP_W=$?
./gallery_visitor -H 127.0.0.1 -P "$P" --id 7 --wait 2 -q 2>/dev/null; DUP_V=$?
./gallery_server --port 99999 2>/dev/null; BAD_CLI=$?
set -e
wait "$V7" || true
./gallery_visitor -H 127.0.0.1 -P "$P" --id 7 --wait 2 -l "$TMP/done_v7.log" -q; REPLAY_V=$?
kill -TERM "$SP"; wait "$SP" || true; wait "$W1" || true
assert_ok "Защита ролей: второй активный вахтёр отклонён (rc != 0)" test "$DUP_W" -ne 0
assert_ok "Защита ролей: дублирующий онлайн visitor #7 отклонён (rc != 0)" test "$DUP_V" -ne 0
assert_ok "Защита инварианта: повторный запуск завершившего #7 получает ALREADY_DONE (rc = 0)" \
    bash -c "test '$REPLAY_V' -eq 0 && grep -q 'уже завершил осмотр ранее' '$TMP/done_v7.log'"
assert_ok "CLI: невалидный порт 99999 отклонён (rc != 0)" test "$BAD_CLI" -ne 0

echo "=================================================="
echo "ИТОГО: PASS=$PASS, FAIL=$FAIL"
[[ "$FAIL" -eq 0 ]]
