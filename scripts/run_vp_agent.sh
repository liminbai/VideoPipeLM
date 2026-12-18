#!/usr/bin/env bash
# vp_agent 守护脚本:agent 异常退出(GStreamer/OpenCV 竞态崩溃等)时自动拉起。
# 用法: ./scripts/run_vp_agent.sh [port] [host]
# 说明:
#   - 崩溃后约 1s 自动重启;vp_agent 的管线状态在内存中,重启后为空,
#     FastapiAdmin 后端会在下次操作时按 DB 配置自动重建(_reload_or_create)。
#   - 日志追加写入 logs/vp_agent.log(工作区根目录下)。
set -u

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PORT="${1:-9100}"
HOST="${2:-127.0.0.1}"
LOG_DIR="${ROOT_DIR}/logs"
mkdir -p "${LOG_DIR}"

# TensorRT 运行时库（trt_yolov8 节点需要；TensorRT 11 的 builder resource 通过
# dlopen 加载，只认 LD_LIBRARY_PATH 不认 RUNPATH；目录不存在时保持原样）
TRT_RUNTIME_LIB="${ROOT_DIR}/third_party/trt_yolov8/trt_sdk11/lib"
if [[ -d "${TRT_RUNTIME_LIB}" ]]; then
    export LD_LIBRARY_PATH="${TRT_RUNTIME_LIB}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
fi

echo "[run_vp_agent] supervising vp_agent on ${HOST}:${PORT}, log: ${LOG_DIR}/vp_agent.log"
while true; do
    "${ROOT_DIR}/build/vp_agent" "${PORT}" "${HOST}" >> "${LOG_DIR}/vp_agent.log" 2>&1
    code=$?
    echo "[run_vp_agent] vp_agent exited with code ${code} ($(date '+%F %T')), restarting in 1s..."
    sleep 1
done