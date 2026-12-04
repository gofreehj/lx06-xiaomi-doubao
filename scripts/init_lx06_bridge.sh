#!/bin/sh
# LX06 lightweight audio/control bridge auto-boot & guardian script (/data/init.sh)
# 与原厂小爱无缝共存，不修改任何原厂配置；仅以 ~2 MB 内存运行 lx06_audio_bridge 连接 AX5。

BRIDGE_BIN="/data/xiaoai-plus/lx06_audio_bridge"
TOKEN_FILE="/data/xiaoai-plus/bridge.token"
SERVER_IP="192.168.31.1"
SERVER_PORT="5100"
LOG_FILE="/tmp/xiaoai-bridge.log"
LOCK_FILE="/tmp/xiaoai-bridge-init.pid"

log() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] [init_lx06] $1" >> "$LOG_FILE"
}

trim_log() {
    if [ -f "$LOG_FILE" ]; then
        SIZE="$(wc -c < "$LOG_FILE" 2>/dev/null || echo 0)"
        if [ "$SIZE" -gt 524288 ]; then
            tail -c 131072 "$LOG_FILE" > "${LOG_FILE}.tmp" 2>/dev/null && mv "${LOG_FILE}.tmp" "$LOG_FILE"
        fi
    fi
}

stop_bridge() {
    if [ -f "$LOCK_FILE" ]; then
        OLD_PID="$(cat "$LOCK_FILE" 2>/dev/null)"
        [ -n "$OLD_PID" ] && kill "$OLD_PID" 2>/dev/null || true
        rm -f "$LOCK_FILE"
    fi
    killall lx06_audio_bridge 2>/dev/null || true
    sleep 1
}

if [ "$1" = "stop" ]; then
    stop_bridge
    exit 0
fi

if [ "$1" = "restart" ]; then
    stop_bridge
fi

if [ -f "$LOCK_FILE" ]; then
    OLD_PID="$(cat "$LOCK_FILE" 2>/dev/null)"
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
        exit 0
    fi
fi
echo $$ > "$LOCK_FILE"

if [ ! -x "$BRIDGE_BIN" ]; then
    log "missing executable $BRIDGE_BIN, exiting"
    exit 1
fi

# Wait for native mipns-xiaomi & Wi-Fi audio subsystem to settle
i=0
while [ $i -lt 30 ]; do
    if pidof mipns-xiaomi >/dev/null 2>&1; then
        break
    fi
    sleep 2
    i=$((i + 1))
done
sleep 3

BRIDGE_TOKEN=""
if [ -f "$TOKEN_FILE" ]; then
    BRIDGE_TOKEN="$(tr -d '\r\n' < "$TOKEN_FILE")"
fi

CRASH_COUNT=0
WINDOW_START="$(date +%s)"

while true; do
    trim_log
    log "starting lx06_audio_bridge -> ${SERVER_IP}:${SERVER_PORT} (nice -10)"
    if [ -n "$BRIDGE_TOKEN" ]; then
        nice -n -10 "$BRIDGE_BIN" --server "$SERVER_IP" --port "$SERVER_PORT" --token "$BRIDGE_TOKEN" >> "$LOG_FILE" 2>&1
    else
        nice -n -10 "$BRIDGE_BIN" --server "$SERVER_IP" --port "$SERVER_PORT" >> "$LOG_FILE" 2>&1
    fi
    RC=$?
    NOW="$(date +%s)"
    log "lx06_audio_bridge exited with rc=$RC"

    if [ $((NOW - WINDOW_START)) -gt 600 ]; then
        WINDOW_START="$NOW"
        CRASH_COUNT=1
    else
        CRASH_COUNT=$((CRASH_COUNT + 1))
    fi

    if [ "$CRASH_COUNT" -ge 10 ]; then
        log "crashed $CRASH_COUNT times within 10 minutes; stopping guardian"
        exit 1
    fi
    sleep 3
done
