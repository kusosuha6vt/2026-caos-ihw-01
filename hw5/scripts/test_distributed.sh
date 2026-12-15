#!/usr/bin/env bash
# Распределённый сетевой UDP-тест в отдельной Docker-сети:
# 5 разных контейнеров (разные Linux network namespaces и IPv4-адреса):
#   1) сервер (gal-server)
#   2) вахтёр (gal-watchman)
#   3) группа посетителей #1..#15 (gal-vis-a)
#   4) группа посетителей #16..#30 (gal-vis-b)
#   5) два наблюдателя (gal-obs)
set -euo pipefail
cd "$(dirname "$0")/.."

IMAGE="${HW5_DOCKER_IMAGE:-ihw-hw2:local}"
NET="hw5-dist-$$"
PORT=5070

cleanup() {
    docker rm -f "$NET-srv" "$NET-watch" "$NET-vis-a" "$NET-vis-b" "$NET-obs" >/dev/null 2>&1 || true
    docker network rm "$NET" >/dev/null 2>&1 || true
    rm -rf build gallery_server gallery_watchman gallery_visitor gallery_observer \
        dist_server.log dist_obs1.log dist_obs2.log dist_watchman.log
}
trap cleanup EXIT INT TERM

# Собираем Linux-бинарники внутри контейнера перед запуском распределённого теста
docker run --rm -v "$PWD:/work/hw5" -w /work/hw5 "$IMAGE" \
    bash -c 'make clean && make all' >/dev/null

docker network create "$NET" >/dev/null

docker run -d --name "$NET-srv" --network "$NET" -v "$PWD:/work/hw5" -w /work/hw5 "$IMAGE" \
    ./gallery_server -H 0.0.0.0 -P "$PORT" -c configs/crowded.conf --seed 77 -l /work/hw5/dist_server.log >/dev/null

SRV_IP="$(docker inspect -f '{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}' "$NET-srv")"
echo "Распределённый UDP-тест: сервер запущен в контейнере $NET-srv (IP=$SRV_IP:$PORT)"

docker run -d --name "$NET-obs" --network "$NET" -v "$PWD:/work/hw5" -w /work/hw5 "$IMAGE" \
    bash -c "./gallery_observer -H $SRV_IP -P $PORT -l /work/hw5/dist_obs1.log -q &
             ./gallery_observer -H $SRV_IP -P $PORT --no-board -l /work/hw5/dist_obs2.log -q &
             wait" >/dev/null

docker run -d --name "$NET-watch" --network "$NET" -v "$PWD:/work/hw5" -w /work/hw5 "$IMAGE" \
    ./gallery_watchman -H "$SRV_IP" -P "$PORT" -l /work/hw5/dist_watchman.log -q >/dev/null

docker run -d --name "$NET-vis-a" --network "$NET" -v "$PWD:/work/hw5" -w /work/hw5 "$IMAGE" \
    ./gallery_visitor -H "$SRV_IP" -P "$PORT" --count 15 --id-from 1 --arrival-min 2 --arrival-max 6 -q >/dev/null

docker run -d --name "$NET-vis-b" --network "$NET" -v "$PWD:/work/hw5" -w /work/hw5 "$IMAGE" \
    ./gallery_visitor -H "$SRV_IP" -P "$PORT" --count 15 --id-from 16 --arrival-min 2 --arrival-max 6 -q >/dev/null

SRV_RC="$(docker wait "$NET-srv")"
OBS_RC="$(docker wait "$NET-obs")"
WATCH_RC="$(docker wait "$NET-watch")"
VA_RC="$(docker wait "$NET-vis-a")"
VB_RC="$(docker wait "$NET-vis-b")"

echo "Коды возврата контейнеров: srv=$SRV_RC watch=$WATCH_RC visA=$VA_RC visB=$VB_RC obs=$OBS_RC"
[[ "$SRV_RC" -eq 0 && "$OBS_RC" -eq 0 && "$WATCH_RC" -eq 0 && "$VA_RC" -eq 0 && "$VB_RC" -eq 0 ]]

grep -q "ALL INVARIANTS OK" dist_obs1.log
grep -q "Осмотрели все картины:[[:space:]]*30" dist_obs1.log
grep -q "Всего осмотров картин:[[:space:]]*120" dist_obs1.log
grep -q "ALL INVARIANTS OK" dist_obs2.log
grep -q "SHUTDOWN" dist_watchman.log

echo "Распределённый UDP-тест (5 контейнеров, IP=$SRV_IP:$PORT): PASS (30 посетителей, 120 осмотров, ALL INVARIANTS OK)"
