#!/bin/bash
# Запуск всей системы на одной машине: ./run_demo.sh [config] [port]
# Логи каждого процесса - в logs/. Наблюдатель выводится в logs/observer1.log
CFG=${1:-config1.txt}; PORT=${2:-9000}; IP=127.0.0.1
cd "$(dirname "$0")"; mkdir -p logs; rm -f logs/*.log
NRES=$(grep -c '^reservoir' "$CFG"); NPUMP=$(grep -c '^pump' "$CFG")
PIDS=()
./server $IP $PORT "$CFG" > logs/server.log 2>&1 & SRV=$!
sleep 0.3
./dispatcher $IP $PORT "$CFG" > logs/dispatcher.log 2>&1 & PIDS+=($!)
for ((i=0;i<NRES;i++));  do ./sensor $IP $PORT "$CFG" $i 42 > logs/sensor$i.log 2>&1 & PIDS+=($!); done
for ((i=0;i<NPUMP;i++)); do ./pump   $IP $PORT "$CFG" $i    > logs/pump$i.log   2>&1 & PIDS+=($!); done
sleep 1
./observer $IP $PORT > logs/observer1.log 2>&1 & PIDS+=($!)
trap 'kill -INT $SRV 2>/dev/null' INT
wait $SRV
sleep 1
kill "${PIDS[@]}" 2>/dev/null
echo "finished; see logs/"
