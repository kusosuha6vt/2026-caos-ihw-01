#!/usr/bin/env bash
# Комплексные интеграционные автотесты ИДЗ № 4 (уровни 4-5, 6-7, 8, >8, сигналы, инварианты).
set -euo pipefail
cd "$(dirname "$0")/.."

TMP="$(mktemp -d "${TMPDIR:-/tmp}/hw4_tests.XXXXXX")"
PASS=0
FAIL=0
BASE_PORT=15100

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

echo "=== 1. Проверка чистого POSIX fd I/O (без FILE*/stdio) ==="
assert_ok "Нет fopen/fprintf/printf в include/, src/, app/" \
    bash -c '! grep -rnE "\b(fopen|fclose|fread|fwrite|fgets|fputs|fprintf|printf|puts|putchar)\s*\(" include src app'

echo "=== 2. Уровень 4-5: 120 посетителей, без наблюдателя, раздельный вывод ==="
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

echo "=== 3. Уровень 6-7: 1 наблюдатель, 120 посетителей, все 9 событий ==="
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/default.conf -q &
SP=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/t67_obs.log" -q &
OP=$!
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

echo "=== 4. Уровень 8: множество наблюдателей, динамическое отключение и подключение ==="
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/small.conf --view-min 40 --view-max 70 -q &
SP=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/t8_o1.log" -q &
O1=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/t8_o2.log" -q &
O2=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -q &
WP=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --count 12 --id-from 1 --arrival-min 20 --arrival-max 35 -q &
VP=$!
sleep 0.25
kill -INT "$O2" 2>/dev/null || true
wait "$O2" || true
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/t8_o3.log" -q &
O3=$!
assert_ok "8: сервер завершился без сбоя после отключения O2 и подключения O3" wait "$SP"
assert_ok "8: O1 завершился с кодом 0" wait "$O1"
assert_ok "8: O3 (подключённый на ходу) завершился с кодом 0" wait "$O3"
wait "$WP" || true
wait "$VP" || true
assert_ok "8: O1 получил ALL INVARIANTS OK (12/12)" bash -c "grep -q 'ALL INVARIANTS OK' '$TMP/t8_o1.log' && grep -q 'Осмотрели все картины:[[:space:]]*12' '$TMP/t8_o1.log'"
assert_ok "8: O3 получил SNAPSHOT при подключении и итоговый ALL INVARIANTS OK" \
    bash -c "grep -q 'Сводка \[' '$TMP/t8_o3.log' && grep -q 'ALL INVARIANTS OK' '$TMP/t8_o3.log'"

echo "=== 5. Уровень >8 (бонус 1): переподключение watchman и visitor --id K ==="
# Эталонный прогон без разрывов
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -g 3 -p 4 -m 2 -n 6 --view-min 25 --view-max 45 --seed 55 -l "$TMP/base_srv.log" -q &
SP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -q & WP=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --count 6 --id-from 1 --arrival-min 5 --arrival-max 10 -q & VP=$!
wait "$SP"; wait "$WP"; wait "$VP"

# Прогон с отключением и повторным подключением watchman и visitor #2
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
# Прибытие #4..#6 при отключённом вахтёре
./gallery_visitor -H 127.0.0.1 -P "$P" --id 4 -q & V4=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 5 -q & V5=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 6 -q & V6=$!
sleep 0.15
# Проверка: повторный запуск уже завершившегося не ломает; переподключаем W2 и V2B
./gallery_watchman -H 127.0.0.1 -P "$P" -q & W2=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 2 -l "$TMP/rec_v2_b.log" -q & V2B=$!
assert_ok ">8 reconnect: сервер завершился с кодом 0" wait "$SP"
assert_ok ">8 reconnect: наблюдатель вышел 0" wait "$OP"
assert_ok ">8 reconnect: новый вахтёр вышел 0" wait "$W2"
assert_ok ">8 reconnect: переподключённый visitor #2 вышел 0" wait "$V2B"
wait "$V1" "$V3" "$V4" "$V5" "$V6" || true
assert_ok ">8 reconnect: зафиксированы WATCHMAN_OFFLINE и WATCHMAN_ONLINE" \
    bash -c "grep -q '\[WATCHMAN_OFFLINE\]' '$TMP/rec_obs.log' && grep -q '\[WATCHMAN_ONLINE\]' '$TMP/rec_obs.log'"
assert_ok ">8 reconnect: зафиксированы VISITOR_OFFLINE и VISITOR_RECONNECT для #2" \
    bash -c "grep -q '\[VISITOR_OFFLINE\].*#2' '$TMP/rec_obs.log' && grep -q '\[VISITOR_RECONNECT\].*#2' '$TMP/rec_obs.log'"
assert_ok ">8 reconnect: visitor #2 осмотрел ровно 4 картины без дублей (24 осмотра, совпадение с эталоном)" \
    bash -c "grep -q 'Осмотрели все картины:[[:space:]]*6' '$TMP/rec_obs.log' && grep -q 'Всего осмотров картин:[[:space:]]*24' '$TMP/rec_obs.log' && grep -q 'ALL INVARIANTS OK' '$TMP/rec_obs.log'"
assert_ok ">8 reconnect: эталонный прогон дал те же 6 посетителей и 24 осмотра" \
    bash -c "grep -q 'Осмотрели все картины:[[:space:]]*6' '$TMP/base_srv.log' && grep -q 'Всего осмотров картин:[[:space:]]*24' '$TMP/base_srv.log'"

echo "=== 6. Уровень >8 (бонус 2): остановка сервера (SIGTERM + замороженный SIGSTOP observer) и SIGKILL ==="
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

# Проверка аварийного убийства сервера (SIGKILL): клиенты должны вернуть ненулевой код!
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/infinite.conf -q & SP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -l "$TMP/kill_w.log" -q & WP=$!
./gallery_observer -H 127.0.0.1 -P "$P" -l "$TMP/kill_o.log" -q & OP=$!
sleep 0.2
kill -KILL "$SP"
wait "$SP" 2>/dev/null || true
set +e
wait "$WP"; WRC=$?
wait "$OP"; ORC=$?
set -e
assert_ok "SIGKILL сервера: watchman и observer распознали разрыв EOF (rc != 0)" \
    test "$WRC" -ne 0 -a "$ORC" -ne 0

echo "=== 7. SIGUSR1 (мягкое закрытие входа), стратегии, crowded, boundary, защита ролей, порядок запуска ==="
# SIGUSR1 в бесконечном режиме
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

# crowded.conf (sequential + wait) и boundary.conf (1/1/1, least_crowded) + клиенты стартуют РАНЬШЕ сервера!
for cfg_name in crowded boundary; do
    P="$(next_port)"
    TOT=$(awk -F'=' '/total_visitors/{sub(/#.*/,"",$2); gsub(/[[:space:]]+/,"",$2); print $2}' "configs/${cfg_name}.conf")
    # Клиенты запускаются раньше сервера (--wait 5)
    ./gallery_watchman -H 127.0.0.1 -P "$P" --wait 5 -q & WP=$!
    ./gallery_observer -H 127.0.0.1 -P "$P" --wait 5 -l "$TMP/${cfg_name}_obs.log" -q & OP=$!
    sleep 0.15
    ./gallery_server -H 127.0.0.1 -P "$P" -c "configs/${cfg_name}.conf" -q & SP=$!
    ./gallery_visitor -H 127.0.0.1 -P "$P" --wait 5 --count "$TOT" --id-from 1 --arrival-min 1 --arrival-max 4 -q & VP=$!
    assert_ok "Сценарий $cfg_name (старт клиентов до сервера): сервер вышел 0" wait "$SP"
    wait "$WP" "$OP" "$VP" || true
    assert_ok "Сценарий $cfg_name: ALL INVARIANTS OK и все $TOT завершили" \
        bash -c "grep -q 'ALL INVARIANTS OK' '$TMP/${cfg_name}_obs.log' && grep -q 'Осмотрели все картины:[[:space:]]*$TOT' '$TMP/${cfg_name}_obs.log'"
done

# Отклонение дублирующего вахтёра, дублирующего онлайн-посетителя, повторного входа ALREADY_DONE и невалидных аргументов
P="$(next_port)"
./gallery_server -H 127.0.0.1 -P "$P" -c configs/infinite.conf --view-min 150 --view-max 200 -q & SP=$!
./gallery_watchman -H 127.0.0.1 -P "$P" -q & W1=$!
./gallery_visitor -H 127.0.0.1 -P "$P" --id 7 -q & V7=$!
sleep 0.15
set +e
./gallery_watchman -H 127.0.0.1 -P "$P" --wait 2 -q 2>/dev/null; DUP_W=$?
./gallery_visitor -H 127.0.0.1 -P "$P" --id 7 --wait 2 -q 2>/dev/null; DUP_V=$?
./gallery_server --port 99999 2>/dev/null; BAD_CLI=$?
set -e
wait "$V7" || true
# Посетитель #7 уже завершил визит -> повторный вход должен получить ALREADY_DONE и выйти 0
./gallery_visitor -H 127.0.0.1 -P "$P" --id 7 --wait 2 -l "$TMP/done_v7.log" -q; REPLAY_V=$?
kill -TERM "$SP"; wait "$SP" || true; wait "$W1" || true
assert_ok "Защита ролей: второй вахтёр отклонён (rc != 0)" test "$DUP_W" -ne 0
assert_ok "Защита ролей: дублирующий онлайн visitor #7 отклонён (rc != 0)" test "$DUP_V" -ne 0
assert_ok "Защита инварианта: повторный запуск завершившего #7 получает ALREADY_DONE (rc = 0)" \
    bash -c "test '$REPLAY_V' -eq 0 && grep -q 'уже завершил осмотр ранее' '$TMP/done_v7.log'"
assert_ok "CLI: невалидный порт 99999 отклонён (rc != 0)" test "$BAD_CLI" -ne 0

echo "=================================================="
echo "ИТОГО: PASS=$PASS, FAIL=$FAIL"
[[ "$FAIL" -eq 0 ]]
