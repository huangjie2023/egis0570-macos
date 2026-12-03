#!/bin/bash
# build-stack.sh - 编译指纹认证栈全部组件（debug 签名，仅供本机使用）
set -e
cd "$(dirname "$0")"
mkdir -p build

echo "[build] fpcd (daemon)..."
clang -O2 -Wall -pthread -framework IOKit -framework CoreFoundation \
    fpcd.c egis_usb.c fpsift.c -lm -o build/fpcd

echo "[build] pam_fpc.so..."
clang -O2 -Wall -bundle -o build/pam_fpc.so pam_fpc.c -lpam

echo "[build] FpcUnlock (锁屏 agent)..."
clang -O2 -fobjc-arc -framework Cocoa -framework ApplicationServices \
    FpcUnlock.m -o build/FpcUnlock

echo "[build] fpcenroll (录入/验证客户端)..."
clang -O2 -Wall fpcenroll.c -o build/fpcenroll

echo "[build] grabtest (抓帧链路验证，免 daemon)..."
clang -O2 -Wall -framework IOKit -framework CoreFoundation \
    grabtest.c egis_usb.c fpsift.c -lm -o build/grabtest

echo "[build] enroll / capture (已有工具)..."
clang -O2 -framework IOKit -framework CoreFoundation enroll.c fpsift.c -lm -o build/enroll
clang -O2 -framework IOKit -framework CoreFoundation capture.c -o build/capture
clang -O2 -framework IOKit -framework CoreFoundation probe.c -o build/probe

echo "[build] 签名 (adhoc)..."
codesign -s - --force build/fpcd build/enroll build/capture build/probe build/fpcenroll 2>/dev/null || true
codesign -s - --force build/FpcUnlock 2>/dev/null || true

echo "[build] 完成，产物在 ./build/"
ls -lh build/
