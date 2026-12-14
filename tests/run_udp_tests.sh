#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT_DIR"

PORT=${PORT:-$((28000 + ($$ % 20000)))}
TMP_DIR=$(mktemp -d)
SERVER_PID=""
PROBE_PID=""
PUBLISHER_PID=""
CASHIER0_PID=""
CASHIER1_PID=""
GENERATOR_PID=""
CLIENT1_PID=""
CLIENT2_PID=""
CLIENT3_PID=""
LATE_PID=""

stop_all() {
    local pid
    for pid in "$PROBE_PID" "$CLIENT1_PID" "$CLIENT2_PID" "$CLIENT3_PID" \
               "$LATE_PID" "$GENERATOR_PID" "$CASHIER0_PID" \
               "$CASHIER1_PID" "$PUBLISHER_PID" "$SERVER_PID"; do
        if [[ -n "$pid" ]]; then kill -INT "$pid" 2>/dev/null || true; fi
    done
    for pid in "$PROBE_PID" "$CLIENT1_PID" "$CLIENT2_PID" "$CLIENT3_PID" \
               "$LATE_PID" "$GENERATOR_PID" "$CASHIER0_PID" \
               "$CASHIER1_PID" "$PUBLISHER_PID" "$SERVER_PID"; do
        if [[ -n "$pid" ]]; then wait "$pid" 2>/dev/null || true; fi
    done
    ./supermarket cleanup >/dev/null 2>&1 || true
    rm -rf "$TMP_DIR"
}
trap stop_all EXIT INT TERM

make -s all

./supermarket_udp_server 127.0.0.1 "$PORT" >"$TMP_DIR/server_probe.out" 2>"$TMP_DIR/server_probe.err" &
SERVER_PID=$!
sleep 0.2
./supermarket_udp_client 127.0.0.1 "$PORT" 127.0.0.1 0 shutdown-probe \
    >"$TMP_DIR/probe.out" 2>"$TMP_DIR/probe.err" &
PROBE_PID=$!
for _ in $(seq 1 30); do
    grep -q "Registered with UDP" "$TMP_DIR/probe.out" && break
    sleep 0.1
done
if ! grep -q "Registered with UDP" "$TMP_DIR/probe.out"; then
    echo "FAIL: observer did not register with UDP server"
    exit 1
fi
kill -INT "$SERVER_PID" 2>/dev/null || true
wait "$SERVER_PID" 2>/dev/null || true
SERVER_PID=""
wait "$PROBE_PID" 2>/dev/null || true
PROBE_PID=""
if ! grep -q "server is shutting down" "$TMP_DIR/probe.out"; then
    echo "FAIL: observer did not receive server shutdown notice"
    exit 1
fi

./supermarket_udp_server 127.0.0.1 "$PORT" >"$TMP_DIR/server.out" 2>"$TMP_DIR/server.err" &
SERVER_PID=$!
sleep 0.2
./supermarket init tests/test_network_dynamic.txt >/dev/null
./supermarket publisher-udp 127.0.0.1 "$PORT" \
    >"$TMP_DIR/publisher.out" 2>"$TMP_DIR/publisher.err" &
PUBLISHER_PID=$!
./supermarket cashier 0 >"$TMP_DIR/cashier0.out" 2>&1 &
CASHIER0_PID=$!
./supermarket cashier 1 >"$TMP_DIR/cashier1.out" 2>&1 &
CASHIER1_PID=$!
./supermarket generator >"$TMP_DIR/generator.out" 2>&1 &
GENERATOR_PID=$!

./supermarket_udp_client 127.0.0.1 "$PORT" 127.0.0.1 0 observer-one \
    >"$TMP_DIR/client1.out" 2>"$TMP_DIR/client1.err" &
CLIENT1_PID=$!
sleep 0.4
kill -INT "$CLIENT1_PID" 2>/dev/null || true
wait "$CLIENT1_PID" 2>/dev/null || true
CLIENT1_PID=""

./supermarket_udp_client 127.0.0.1 "$PORT" 127.0.0.1 0 observer-two \
    >"$TMP_DIR/client2.out" 2>"$TMP_DIR/client2.err" &
CLIENT2_PID=$!
./supermarket_udp_client 127.0.0.1 "$PORT" 127.0.0.1 0 observer-three \
    >"$TMP_DIR/client3.out" 2>"$TMP_DIR/client3.err" &
CLIENT3_PID=$!

wait "$GENERATOR_PID"
GENERATOR_PID=""
wait "$CASHIER0_PID"
CASHIER0_PID=""
wait "$CASHIER1_PID"
CASHIER1_PID=""
wait "$PUBLISHER_PID"
PUBLISHER_PID=""
wait "$CLIENT2_PID"
CLIENT2_PID=""
wait "$CLIENT3_PID"
CLIENT3_PID=""

./supermarket_udp_client 127.0.0.1 "$PORT" 127.0.0.1 0 observer-late \
    >"$TMP_DIR/late.out" 2>"$TMP_DIR/late.err" &
LATE_PID=$!
wait "$LATE_PID"
LATE_PID=""

./supermarket cleanup >"$TMP_DIR/cleanup.out"
if ! grep -q "Conservation law verified" "$TMP_DIR/cleanup.out"; then
    echo "FAIL: conservation law was not verified"
    cat "$TMP_DIR/cleanup.out"
    exit 1
fi
for output in "$TMP_DIR/client2.out" "$TMP_DIR/client3.out" "$TMP_DIR/late.out"; do
    if ! grep -q "Simulation complete" "$output"; then
        echo "FAIL: an observer did not receive the final UDP snapshot"
        cat "$output"
        exit 1
    fi
done
if ! grep -q "observer registered" "$TMP_DIR/server.err"; then
    echo "FAIL: UDP server did not register observers"
    cat "$TMP_DIR/server.err"
    exit 1
fi

kill -INT "$SERVER_PID" 2>/dev/null || true
wait "$SERVER_PID" 2>/dev/null || true
SERVER_PID=""

printf "PASS: UDP publisher, multiple observers, disconnect/reconnect, "
printf "late join, final snapshot, server shutdown notice and conservation law.\n"
