#!/bin/sh
# Redmi AX5 guardian & runtime script for xiaoai_plus_speaker (bridge.mode=server)
# 持久化目录（仅存压缩包、配置与本脚本，严禁写日志）：/data/xiaoai-plus
# 运行与日志目录（tmpfs）：/tmp/xiaoai-plus, /tmp/xiaoai-ax5.log

DATA_DIR="/data/xiaoai-plus"
RUNTIME_DIR="/tmp/xiaoai-plus"
CONFIG_FILE="${DATA_DIR}/config.ini"
LOG_FILE="/tmp/xiaoai-ax5.log"
GUARD_PID_FILE="/tmp/xiaoai-ax5-guard.pid"

log() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] [init_ax5] $1" >> "$LOG_FILE"
}

trim_log() {
    if [ -f "$LOG_FILE" ]; then
        SIZE="$(wc -c < "$LOG_FILE" 2>/dev/null || echo 0)"
        if [ "$SIZE" -gt 524288 ]; then
            tail -c 131072 "$LOG_FILE" > "${LOG_FILE}.tmp" 2>/dev/null && mv "${LOG_FILE}.tmp" "$LOG_FILE"
        fi
    fi
}

extract_pkg() {
    PKG_BASE="$1"
    DST="$2"
    if [ -f "${PKG_BASE}.tar.bz2" ]; then
        bunzip2 -c "${PKG_BASE}.tar.bz2" | tar -xf - -C "$DST"
        return $?
    elif [ -f "${PKG_BASE}.tar.gz" ]; then
        tar -xzf "${PKG_BASE}.tar.gz" -C "$DST"
        return $?
    fi
    return 1
}

stop_service() {
    if [ -f "$GUARD_PID_FILE" ]; then
        GPID="$(cat "$GUARD_PID_FILE" 2>/dev/null)"
        [ -n "$GPID" ] && kill "$GPID" 2>/dev/null || true
        rm -f "$GUARD_PID_FILE"
    fi
    killall xiaoai_plus_speaker 2>/dev/null || true
    sleep 1
}

status_service() {
    GPID="$(cat "$GUARD_PID_FILE" 2>/dev/null)"
    XPID="$(pidof xiaoai_plus_speaker 2>/dev/null)"
    echo "guardian_pid=${GPID:-none} speaker_pid=${XPID:-none}"
    if [ -n "$XPID" ]; then
        grep -E "VmRSS|VmHWM|Threads" "/proc/${XPID}/status" 2>/dev/null || true
    fi
    df -h /data /tmp
    free -m
}

run_guardian() {
    if [ -f "$GUARD_PID_FILE" ]; then
        OLD_PID="$(cat "$GUARD_PID_FILE" 2>/dev/null)"
        if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
            exit 0
        fi
    fi
    echo $$ > "$GUARD_PID_FILE"

    if [ ! -f "$CONFIG_FILE" ]; then
        log "missing $CONFIG_FILE, exiting"
        exit 1
    fi
    chmod 700 "$DATA_DIR" 2>/dev/null || true
    chmod 600 "$CONFIG_FILE" 2>/dev/null || true

    # Wait for br-lan 192.168.31.1 to be up after router reboot
    i=0
    while [ $i -lt 30 ]; do
        if ifconfig br-lan 2>/dev/null | grep -q "inet addr:"; then
            break
        fi
        sleep 2
        i=$((i + 1))
    done

    if [ ! -x "${RUNTIME_DIR}/xiaoai_plus_speaker" ] || [ ! -f "${RUNTIME_DIR}/assets/encoder.onnx" ]; then
        log "extracting runtime packages to $RUNTIME_DIR..."
        rm -rf "${RUNTIME_DIR}.new"
        mkdir -p "${RUNTIME_DIR}.new"
        if extract_pkg "${DATA_DIR}/xiaoai-lx06-bin" "${RUNTIME_DIR}.new" 2>>"$LOG_FILE" && \
           extract_pkg "${DATA_DIR}/xiaoai-lx06-data" "${RUNTIME_DIR}.new" 2>>"$LOG_FILE" && \
           [ -x "${RUNTIME_DIR}.new/xiaoai_plus_speaker" ]; then
            rm -rf "$RUNTIME_DIR"
            mv "${RUNTIME_DIR}.new" "$RUNTIME_DIR"
            log "extracted runtime packages successfully"
        else
            log "failed to extract runtime packages, exiting"
            rm -rf "${RUNTIME_DIR}.new"
            exit 1
        fi
    fi

    mkdir -p "${RUNTIME_DIR}/usage" 2>/dev/null || true
    chmod 700 "${RUNTIME_DIR}/usage" 2>/dev/null || true

    CRASH_COUNT=0
    WINDOW_START="$(date +%s)"

    while true; do
        trim_log
        log "starting xiaoai_plus_speaker (AX5 bridge server)"
        cd "$RUNTIME_DIR" || exit 1
        ./xiaoai_plus_speaker -c "$CONFIG_FILE" >> "$LOG_FILE" 2>&1
        RC=$?
        NOW="$(date +%s)"
        log "xiaoai_plus_speaker exited with rc=$RC"

        if [ $((NOW - WINDOW_START)) -gt 600 ]; then
            WINDOW_START="$NOW"
            CRASH_COUNT=1
        else
            CRASH_COUNT=$((CRASH_COUNT + 1))
        fi

        if [ "$CRASH_COUNT" -ge 5 ]; then
            log "crashed $CRASH_COUNT times within 10 minutes; stopping guardian"
            exit 1
        fi
        sleep 3
    done
}

case "${1:-start}" in
    start)
        run_guardian &
        ;;
    daemon)
        run_guardian
        ;;
    stop)
        stop_service
        ;;
    restart)
        stop_service
        run_guardian &
        ;;
    status)
        status_service
        ;;
    *)
        echo "Usage: $0 {start|stop|restart|status}"
        exit 2
        ;;
esac
