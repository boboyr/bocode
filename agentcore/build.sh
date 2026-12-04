#!/usr/bin/env bash
# 交叉编译 Go agent 内核到 app 的 jniLibs。
# 需要 Go 1.23+：BOCODE_GO=/path/to/go 或 PATH 里有 go。
set -e
cd "$(dirname "$0")"

GO_BIN="${BOCODE_GO:-go}"
command -v "$GO_BIN" >/dev/null 2>&1 || { echo "找不到 go（可设 BOCODE_GO 环境变量）"; exit 1; }

FLAGS=""
CGO_ENABLED=0 GOOS=android GOARCH=arm64 "$GO_BIN" build -trimpath -ldflags="-s -w" \
    -o ../app/src/main/jniLibs/arm64-v8a/libagentcore.so .
# android/amd64 需要 cgo 外链；模拟器 ABI 用静态 linux/amd64 代替
CGO_ENABLED=0 GOOS=linux GOARCH=amd64 "$GO_BIN" build -trimpath -ldflags="-s -w" \
    -o ../app/src/main/jniLibs/x86_64/libagentcore.so .
echo "agentcore 已更新："
ls -la ../app/src/main/jniLibs/*/libagentcore.so
