#!/bin/sh
# Redmi AX5 guardian & runtime script for xiaoai_cascade_server (ASR + LLM + TTS cascade)
# 持久化目录（仅存压缩包、配置与本脚本，严禁写日志）：/data/xiaoai-plus
# 运行与日志目录（tmpfs）：/tmp/xiaoai-cascade, /tmp/xiaoai-cascade.log

export TZ="CST-8"

DATA_DIR="/data/xiaoai-plus"
RUNTIME_DIR="/tmp/xiaoai-cascade"
CONFIG_FILE="${DATA_DIR}/cascade.ini"
LOG_FILE="/tmp/xiaoai-cascade.log"
GUARD_PID_FILE="/tmp/xiaoai-cascade-guard.pid"

log() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] [init_ax5_cascade] $1" >> "$LOG_FILE"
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
    killall xiaoai_cascade_server 2>/dev/null || true
    sleep 1
}

status_service() {
    GPID="$(cat "$GUARD_PID_FILE" 2>/dev/null)"
    XPID="$(pidof xiaoai_cascade_server 2>/dev/null)"
    echo "guardian_pid=${GPID:-none} cascade_pid=${XPID:-none}"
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

    if [ ! -x "${RUNTIME_DIR}/xiaoai_cascade_server" ] || [ ! -f "${RUNTIME_DIR}/assets/encoder.onnx" ]; then
        log "extracting cascade runtime packages to $RUNTIME_DIR..."
        rm -rf "${RUNTIME_DIR}.new"
        mkdir -p "${RUNTIME_DIR}.new"
        if extract_pkg "${DATA_DIR}/xiaoai-cascade-bin" "${RUNTIME_DIR}.new" 2>>"$LOG_FILE" && \
           extract_pkg "${DATA_DIR}/xiaoai-lx06-data" "${RUNTIME_DIR}.new" 2>>"$LOG_FILE"; then
            chmod +x "${RUNTIME_DIR}.new/xiaoai_cascade_server" 2>/dev/null || true
            rm -rf "$RUNTIME_DIR"
            mv "${RUNTIME_DIR}.new" "$RUNTIME_DIR"
        else
            log "extract failed, exiting"
            rm -rf "${RUNTIME_DIR}.new"
            exit 1
        fi
    fi

    cd "$RUNTIME_DIR" || exit 1
    mkdir -p "${RUNTIME_DIR}/usage"

    while true; do
        trim_log
        log "starting xiaoai_cascade_server (TZ=${TZ})..."
        "${RUNTIME_DIR}/xiaoai_cascade_server" --config "$CONFIG_FILE" >> "$LOG_FILE" 2>&1
        RC=$?
        log "xiaoai_cascade_server exited with code ${RC}, restarting in 3s..."
        sleep 3
    done
}

case "$1" in
    start)
        "$0" _guardian >/dev/null 2>&1 &
        ;;
    stop)
        stop_service
        ;;
    restart)
        stop_service
        "$0" _guardian >/dev/null 2>&1 &
        ;;
    status)
        status_service
        ;;
    _guardian)
        run_guardian
        ;;
    *)
        echo "Usage: $0 {start|stop|restart|status}"
        exit 1
        ;;
esac
