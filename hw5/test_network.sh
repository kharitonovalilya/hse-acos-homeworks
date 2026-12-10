#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

work=$(mktemp -d)
pids=()

cleanup() {
    if (("${#pids[@]}")); then
        kill "${pids[@]}" 2>/dev/null || true
        wait 2>/dev/null || true
    fi
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

wait_text() {
    local file=$1 pattern=$2
    for ((attempt=0; attempt<250; attempt++)); do
        if [[ -f $file ]] && grep -Fq "$pattern" "$file"; then return; fi
        sleep 0.02
    done
    printf 'Missing %s in %s\n' "$pattern" "$file" >&2
    cat "$file" >&2
    return 1
}

check_exit() {
    local pid=$1 expected=$2 actual=0
    for ((attempt=0; attempt<500; attempt++)); do
        if ! kill -0 "$pid" 2>/dev/null; then
            wait "$pid" || actual=$?
            if [[ $actual == "$expected" ]]; then return; fi
            printf 'PID %s exited with %s, expected %s\n' "$pid" "$actual" "$expected" >&2
            return 1
        fi
        sleep 0.02
    done
    printf 'Timed out waiting for PID %s\n' "$pid" >&2
    return 1
}

start() {
    local role=$1 output=$2
    shift 2
    "./railway_$role" 127.0.0.1 "$port" "$@" > "$output.log" 2>&1 &
    pid=$!
    pids+=("$pid")
}

check_events() {
    local count=$1 capacity=$2 gap=$3 group=$4 travel=$5 peak=$6
    awk -v n="$count" -v cap="$capacity" -v gap="$gap" -v limit="$group" \
        -v travel="$travel" -v peak="$peak" '
        BEGIN { last = -gap }
        /^time=/ {
            split($1, t, "="); split($2, e, "="); split($3, id, "=")
            split($4, d, "="); split($5, o, "=")
            minute = t[2] + 0; event = e[2]; train = id[2] + 0; way = d[2]; occupied = o[2] + 0
            if (event == "DIRECTION") {
                if (active) bad = 1
                direction = way; group = 0
            } else if (event == "PERMIT") {
                permit[train] = 1
            } else if (event == "REVOKE") {
                delete permit[train]
            } else if (event == "ENTER") {
                if (!(train in permit) || (train in entry) || direction != way ||
                    minute - last < gap || ++group > limit) bad = 1
                entry[train] = last = minute; active++; entered++
                delete permit[train]
            } else if (event == "EXIT") {
                if (!(train in entry) || (train in exited) || minute - entry[train] < travel ||
                    direction != way) bad = 1
                exited[train] = 1; active--; finished++
            }
            if (active != occupied || active > cap || active < 0) bad = 1
            if (active > busiest) busiest = active
        }
        END {
            if (bad || entered != n || finished != n || active || busiest != peak) exit 1
        }' railway.log
}

simple() {
    local watcher id
    local trains=()
    start observer observer
    watcher=$pid
    wait_text observer.log SNAPSHOT
    for id in {1..4}; do
        start train "train$id" "$id"
        trains+=("$pid")
    done
    check_exit "$server" 0
    check_exit "$watcher" 0
    for id in {1..4}; do
        check_exit "${trains[id-1]}" 0
        grep -Fq 'Сервер завершил работу' "train$id.log"
        awk -v train="$id" '
            /train=[0-9]+/ {split($0, part, "train="); if (part[2]+0 != train) exit 1}
        ' "train$id.log"
    done
    check_events 4 1 2 1 5 1
    grep -Fq 'SUMMARY reason=completed finished=4/4' observer.log
    tail -n 1 railway.log
}

reconnect() {
    local old watcher joined train1 train2 train3
    start observer old
    old=$pid
    start observer observer
    watcher=$pid
    wait_text old.log SNAPSHOT
    wait_text observer.log SNAPSHOT
    kill -INT "$old"
    check_exit "$old" 4

    ./udp_probe hold "$port" > permit.log
    grep -Fq 'GO ' permit.log
    wait_text observer.log event=REVOKE
    start observer joined
    joined=$pid
    wait_text joined.log 'state=WAITING connected=0'
    start train train1 1
    train1=$pid
    wait_text train1.log event=ENTER
    kill -KILL "$train1"
    check_exit "$train1" 137
    start train train2 2
    train2=$pid
    wait_text train2.log event=ENTER
    start train train1again 1
    train1=$pid
    wait_text train1again.log state=3
    start train train3 3
    train3=$pid

    check_exit "$server" 0
    for client in "$watcher" "$joined" "$train1" "$train2" "$train3"; do
        check_exit "$client" 0
    done
    check_events 3 2 2 3 60 2
    [[ $(grep -c 'event=REGISTER.*train=001' railway.log) == 3 ]]
    grep -Fq 'SUMMARY reason=completed finished=3/3' joined.log
    grep -Fq event=ENTER observer.log
    grep -Fq event=ENTER joined.log
    tail -n 1 railway.log
}

stop_server() {
    local reason=$1 code=$2 watcher train
    start observer observer
    watcher=$pid
    start train train 1
    train=$pid
    start train invalid 2
    check_exit "$pid" 1
    grep -Fq ERROR invalid.log
    wait_text observer.log SNAPSHOT
    wait_text train.log REGISTERED
    if [[ $reason == interrupted ]]; then kill -TERM "$server"; fi
    check_exit "$server" "$code"
    check_exit "$watcher" 0
    check_exit "$train" 0
    grep -Fq 'Сервер завершил работу' train.log
    grep -Fq "reason=$reason" observer.log
}

server_crash() {
    local watcher train
    start observer observer
    watcher=$pid
    start train train 1
    train=$pid
    wait_text observer.log SNAPSHOT
    wait_text train.log REGISTERED
    kill -KILL "$server"
    check_exit "$server" 137
    check_exit "$watcher" 1
    check_exit "$train" 1
    grep -Fq 'Сервер не отвечает' observer.log
    grep -Fq 'Сервер не отвечает' train.log
}

local_only() {
    start observer observer
    check_exit "$pid" 1
    grep -Fq 'Наблюдение отключено' observer.log
    start train train 1
    check_exit "$server" 0
    check_exit "$pid" 0
    grep -Fq event=PERMIT server.log
    grep -Fq event=EXIT train.log
    if grep -Fq SUMMARY server.log; then return 1; fi
    [[ ! -e railway.log ]]
}

packet_loss() {
    local relay packet
    ./udp_probe relay "$port" > relay.log &
    relay=$!
    pids+=("$relay")
    for ((attempt=0; attempt<250; attempt++)); do
        if [[ -s relay.log ]]; then break; fi
        sleep 0.02
    done
    read -r port < relay.log
    start train train 1
    check_exit "$server" 0
    check_exit "$pid" 0
    kill -TERM "$relay"
    check_exit "$relay" 0
    for packet in TRAIN REGISTERED GO ENTER STOP STOP_ACK; do
        grep -Eq "^Dropped $packet[[:space:]]*$" relay.log
    done
    [[ $(grep -Fc 'Сервер завершил работу' train.log) == 1 ]]
    check_events 1 2 2 3 5 1
    grep '^Dropped ' relay.log
}

run() {
    local name=$1 function=$2
    shift 2
    local args=()
    while [[ $1 != -- ]]; do args+=("$1"); shift; done
    shift
    local scenario
    scenario=$(mktemp -d "$work/$function.XXXXXX")
    cd "$scenario"
    for binary in railway_server railway_train railway_observer udp_probe; do
        ln -s "$binaries/$binary" "$binary"
    done
    port=$(./udp_probe port)
    start server server --log railway.log "$@"
    server=$pid
    wait_text server.log 'Сервер слушает'
    "$function" "${args[@]}"
    pids=()
    printf 'OK: %s\n' "$name"
}

binaries=$PWD
run 'simple, FIFO' simple -- --left 2 --right 2 --capacity 1 --max-group 1 --strategy fifo --delay-ms 20
run 'group, two observers, permit expiry, train crash and reconnect' reconnect -- \
    --left 2 --right 1 --arrival-max 0 --travel 60 --delay-ms 20 --strategy fifo
common=(--left 1 --right 0 --arrival-min 100 --arrival-max 100 --delay-ms 20)
run 'server interruption' stop_server interrupted 4 -- "${common[@]}"
run 'time limit' stop_server time_limit 2 -- "${common[@]}" --until 75
run 'server crash and client timeout' server_crash -- "${common[@]}"
run 'local output without observer or aggregate log' local_only -- \
    --left 1 --right 0 --arrival-max 10 --delay-ms 50 --local-only
run 'datagram loss and duplicate ENTER' packet_loss -- --left 1 --right 0 --arrival-max 0 --delay-ms 50
