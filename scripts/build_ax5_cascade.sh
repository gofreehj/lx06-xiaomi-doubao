#!/usr/bin/env bash
# 一键在 Docker 中交叉编译 Redmi AX5 级联架构主控产物：
#   - xiaoai_cascade_server (AX5 路由器端，纯静态 ARMv7)
#   - dist/xiaoai-cascade-bin.tar.bz2 (用于替换 AX5 /data/xiaoai-plus/ 下的运行包，不与旧版并存以保 /data >= 10MB)
# 注：LX06 音箱端 100% 复用既有 lx06_audio_bridge，无需重新编译或刷机。
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
XIAOAI_DIR="${REPO_ROOT}/xiaoai-plus"
IMAGE_NAME="${IMAGE_NAME:-xiaoai-plus-toolchain:dev}"
BUILD_DIR="${XIAOAI_DIR}/build-armv7"
DIST_DIR="${XIAOAI_DIR}/dist"
JOBS="${BUILD_JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}"

if [ ! -d "${XIAOAI_DIR}/assets/sherpa_onnx_static/lib" ]; then
  echo "未检测到 sherpa-onnx 静态库，请先运行：" >&2
  echo "  bash ${XIAOAI_DIR}/toolchain/build-sherpa-static.sh" >&2
  exit 1
fi

mkdir -p "${DIST_DIR}"

echo "==> 使用 Docker 镜像 ${IMAGE_NAME} 交叉编译 xiaoai_cascade_server (jobs=${JOBS}) ..."
docker run --rm --platform linux/amd64 \
  -v "${XIAOAI_DIR}":/workspace \
  -w /workspace \
  "${IMAGE_NAME}" \
  bash -lc "
    set -e
    SYSROOT=/opt/sysroot cmake -S /workspace -B /workspace/build-armv7 \
      -DCMAKE_TOOLCHAIN_FILE=/workspace/armv7-linux-gnueabihf.cmake \
      -DCMAKE_BUILD_TYPE=Release
    cmake --build /workspace/build-armv7 --target xiaoai_cascade_server -j${JOBS}
    arm-linux-gnueabihf-strip --strip-unneeded /workspace/build-armv7/xiaoai_cascade_server
    tar -C /workspace/build-armv7 -cjf /workspace/dist/xiaoai-cascade-bin.tar.bz2 xiaoai_cascade_server
    ls -lh /workspace/build-armv7/xiaoai_cascade_server /workspace/dist/xiaoai-cascade-bin.tar.bz2
  "

echo "==> 构建完成："
echo "    二进制：${BUILD_DIR}/xiaoai_cascade_server"
echo "    压缩包：${DIST_DIR}/xiaoai-cascade-bin.tar.bz2"
echo "    提示：部署至 AX5 时请替换 /data/xiaoai-plus/xiaoai-lx06-bin.tar.bz2，确保 /data 剩余 >= 10 MB。"
