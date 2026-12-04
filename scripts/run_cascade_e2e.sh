#!/usr/bin/env bash
# 在现有 Docker 镜像 (xiaoai-plus-toolchain:dev) 中编译并运行零硬件依赖黑盒集成压测 (cascade_e2e_bench)
# 用法：
#   bash scripts/run_cascade_e2e.sh -c .local/bench-volc.ini [--tag volc] [--cases S1,S2,...] [--pace realtime|fast]
#   bash scripts/run_cascade_e2e.sh --diff <reportA.json> <reportB.json>
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
XIAOAI_DIR="${REPO_ROOT}/xiaoai-plus"
IMAGE_NAME="${IMAGE_NAME:-xiaoai-plus-toolchain:dev}"

if [ "${1:-}" = "--diff" ]; then
  if [ $# -lt 3 ]; then
    echo "Usage: $0 --diff <reportA.json> <reportB.json>" >&2
    exit 2
  fi
  python3 - "$2" "$3" <<'PY'
import json, sys
a = json.load(open(sys.argv[1]))
b = json.load(open(sys.argv[2]))
print(f"=== Diff: A({a['asr_provider']}/{a['llm_model']}/{a['tts_provider']}) vs B({b['asr_provider']}/{b['llm_model']}/{b['tts_provider']}) ===")
print(f"{'Case':<22} {'A_E2E_1st':>10} {'B_E2E_1st':>10} {'Delta':>10} {'A_ASR':>8} {'B_ASR':>8} {'A_TTS1':>8} {'B_TTS1':>8}")
print("-" * 92)
map_a = {c['case_id']: c for c in a['cases']}
map_b = {c['case_id']: c for c in b['cases']}
for cid in map_a:
    ca, cb = map_a[cid], map_b.get(cid, {})
    ea, eb = ca.get('e2e_first_pcm_ms', 0), cb.get('e2e_first_pcm_ms', 0)
    delta = eb - ea
    print(f"{cid:<22} {ea:>8}ms {eb:>8}ms {delta:>+8}ms {ca.get('asr_final_ms',0):>6}ms {cb.get('asr_final_ms',0):>6}ms {ca.get('tts_synth_first_ms',0):>6}ms {cb.get('tts_synth_first_ms',0):>6}ms")
PY
  exit 0
fi

CONFIG_PATH=""
TAG="run"
EXTRA_ARGS=()
while [ $# -gt 0 ]; do
  case "$1" in
    -c|--config) CONFIG_PATH="$2"; shift 2 ;;
    --tag) TAG="$2"; shift 2 ;;
    *) EXTRA_ARGS+=("$1"); shift ;;
  esac
done

if [ -z "$CONFIG_PATH" ]; then
  echo "Usage: $0 -c <path/to/cascade.ini> [--tag name] [--cases S1,S2] [--pace realtime|fast]" >&2
  exit 2
fi

# Resolve config path relative to repo root if needed
if [ ! -f "$CONFIG_PATH" ] && [ -f "${REPO_ROOT}/${CONFIG_PATH}" ]; then
  CONFIG_PATH="${REPO_ROOT}/${CONFIG_PATH}"
fi
CONFIG_ABS="$(cd "$(dirname "$CONFIG_PATH")" && pwd)/$(basename "$CONFIG_PATH")"
CONFIG_REL="${CONFIG_ABS#${REPO_ROOT}/}"

mkdir -p "${REPO_ROOT}/.local/bench-reports" "${REPO_ROOT}/.local/e2e-audio-cache"
TS="$(date '+%Y%m%d-%H%M%S')"
REPORT_REL=".local/bench-reports/${TS}_${TAG}.json"

docker run --rm --platform linux/amd64 \
  -v "${REPO_ROOT}":/repo \
  -w /repo \
  "${IMAGE_NAME}" \
  bash -lc "
    set -e
    DEPS_ARGS=''
    [ -d /repo/xiaoai-plus/build-armv7/_deps/nlohmann_json-src ] && DEPS_ARGS=\"\$DEPS_ARGS -DFETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON=/repo/xiaoai-plus/build-armv7/_deps/nlohmann_json-src\"
    [ -d /repo/xiaoai-plus/build-armv7/_deps/spdlog-src ] && DEPS_ARGS=\"\$DEPS_ARGS -DFETCHCONTENT_SOURCE_DIR_SPDLOG=/repo/xiaoai-plus/build-armv7/_deps/spdlog-src\"
    [ -d /repo/xiaoai-plus/build-armv7/_deps/ixwebsocket-src ] && DEPS_ARGS=\"\$DEPS_ARGS -DFETCHCONTENT_SOURCE_DIR_IXWEBSOCKET=/repo/xiaoai-plus/build-armv7/_deps/ixwebsocket-src\"

    EXTRA_INC_FLAGS=''
    if [ ! -f /usr/include/x86_64-linux-gnu/openssl/opensslconf.h ] && [ -f /usr/include/arm-linux-gnueabihf/openssl/configuration.h ]; then
      mkdir -p /tmp/x86_64-ssl-inc/openssl
      cp /usr/include/arm-linux-gnueabihf/openssl/opensslconf.h /tmp/x86_64-ssl-inc/openssl/
      sed -e 's/#  define BN_LLONG/#  undef BN_LLONG/' \
          -e 's/#  undef SIXTY_FOUR_BIT_LONG/#  define SIXTY_FOUR_BIT_LONG/' \
          -e 's/#  define THIRTY_TWO_BIT/#  undef THIRTY_TWO_BIT/' \
          -e 's/# define RC4_INT unsigned char/# define RC4_INT unsigned int/' \
          /usr/include/arm-linux-gnueabihf/openssl/configuration.h > /tmp/x86_64-ssl-inc/openssl/configuration.h
      EXTRA_INC_FLAGS='-DCMAKE_CXX_FLAGS=-I/tmp/x86_64-ssl-inc -DCMAKE_C_FLAGS=-I/tmp/x86_64-ssl-inc'
    fi

    if [ ! -f /repo/xiaoai-plus/build-cascade-e2e/CMakeCache.txt ]; then
      cmake -S /repo/xiaoai-plus -B /repo/xiaoai-plus/build-cascade-e2e \
        -DXIAOAI_CASCADE_HOST_E2E=ON \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        \$EXTRA_INC_FLAGS \$DEPS_ARGS
    fi
    cmake --build /repo/xiaoai-plus/build-cascade-e2e --target cascade_e2e_bench -j2
    /repo/xiaoai-plus/build-cascade-e2e/cascade_e2e_bench \
      -c '/repo/${CONFIG_REL}' \
      --audio-cache /repo/.local/e2e-audio-cache \
      --report '/repo/${REPORT_REL}' \
      ${EXTRA_ARGS[*]:-}
  "
