#!/usr/bin/env bash
set -u

CONFIG=${1:-config.txt}
BIND_IP=${BIND_IP:-0.0.0.0}
SERVER_IP=${SERVER_IP:-127.0.0.1}
PORT=${PORT:-5556}

SERVER_PID=""
PUBLISHER_PID=""
CASHIER0_PID=""
CASHIER1_PID=""
GENERATOR_PID=""
CLIENT_PID=""
CLEANED=0
STOPPING=0

cleanup_shared_resources() {
    if [[ "$CLEANED" -eq 0 ]]; then
        ./supermarket cleanup || true
        CLEANED=1
    fi
}

stop_processes() {
    local pid
    for pid in "$CLIENT_PID" "$GENERATOR_PID" "$CASHIER0_PID" \
               "$CASHIER1_PID" "$PUBLISHER_PID"; do
        if [[ -n "$pid" ]]; then kill -INT "$pid" 2>/dev/null || true; fi
    done
    for pid in "$CLIENT_PID" "$GENERATOR_PID" "$CASHIER0_PID" \
               "$CASHIER1_PID" "$PUBLISHER_PID"; do
        if [[ -n "$pid" ]]; then wait "$pid" 2>/dev/null || true; fi
    done
    if [[ -n "$SERVER_PID" ]]; then
        kill -INT "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
}

on_exit() {
    if [[ "$STOPPING" -eq 1 ]]; then return; fi
    STOPPING=1
    trap - INT TERM EXIT
    echo -e "\n[run_udp.sh] Stopping UDP supermarket..."
    stop_processes
    cleanup_shared_resources
}
trap on_exit INT TERM EXIT

if [[ ! -x ./supermarket || ! -x ./supermarket_udp_server || \
      ! -x ./supermarket_udp_client ]]; then
    echo "Binaries are missing. Run 'make all' first."
    exit 1
fi

./supermarket init "$CONFIG" || {
    echo "Initialization failed. Check configuration: $CONFIG"
    exit 1
}

./supermarket_udp_server "$BIND_IP" "$PORT" &
SERVER_PID=$!
sleep 0.2

./supermarket publisher-udp "$SERVER_IP" "$PORT" &
PUBLISHER_PID=$!
./supermarket cashier 0 &
CASHIER0_PID=$!
./supermarket cashier 1 &
CASHIER1_PID=$!
./supermarket generator &
GENERATOR_PID=$!
./supermarket_udp_client "$SERVER_IP" "$PORT" 0.0.0.0 0 observer-main &
CLIENT_PID=$!

echo ""
echo "UDP supermarket started on server $BIND_IP:$PORT."
echo "Attach more observers from other terminals/computers:"
echo "  ./supermarket_udp_client $SERVER_IP $PORT 0.0.0.0 0 observer-2"
echo "  ./supermarket_udp_client $SERVER_IP $PORT 0.0.0.0 0 observer-3"
echo ""

wait "$GENERATOR_PID" || true
GENERATOR_PID=""
wait "$CASHIER0_PID" || true
CASHIER0_PID=""
wait "$CASHIER1_PID" || true
CASHIER1_PID=""
wait "$PUBLISHER_PID" || true
PUBLISHER_PID=""
wait "$CLIENT_PID" || true
CLIENT_PID=""

cleanup_shared_resources
echo "Simulation completed. UDP server remains active with its last snapshot."
echo "New observers may join; press Ctrl+C to stop the UDP server."
wait "$SERVER_PID" || true
SERVER_PID=""
