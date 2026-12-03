#!/bin/bash
# verify-libusb.sh
#
# 验证 libusb 版采集后端（egis0570_daemon.c）能不能正常出图，
# 并且出的图跟之前 IOKit 版采集的样本是同一根手指。
#
# 用法：
#   ./verify-libusb.sh            # 采 2 次，每次最多等 20 秒手指
#   ./verify-libusb.sh 3 30       # 采 3 次，每次最多等 30 秒
#
# 做的事：
#   1. 编译 build/egis0570_test
#   2. 采 N 次按压，图写到 samples/libusb/egis_XX.pgm
#   3. 每张图跟 out/r00_i1.pgm、out/r00_i3.pgm 比对，打印 NCC 与内点
#   4. 给结论：libusb 采集与 IOKit 采集是否等价

set -u

BASE="$(cd "$(dirname "$0")" && pwd)"
cd "$BASE" || exit 1

ROUNDS="${1:-2}"
WAIT_S="${2:-20}"

LIBUSB_PREFIX="${LIBUSB_PREFIX:-$HOME/.local/libusb}"
INC="$LIBUSB_PREFIX/include/libusb-1.0"
LIB="$LIBUSB_PREFIX/lib"

if [ ! -f "$INC/libusb.h" ] || [ ! -f "$LIB/libusb-1.0.a" ]; then
    echo "找不到 libusb: $LIBUSB_PREFIX"
    echo "先编一份："
    echo "  curl -L -o /tmp/libusb.tar.bz2 https://github.com/libusb/libusb/releases/download/v1.0.27/libusb-1.0.27.tar.bz2"
    echo "  tar xjf /tmp/libusb.tar.bz2 -C /tmp && cd /tmp/libusb-1.0.27"
    echo "  ./configure --prefix=\"\$HOME/.local/libusb\" --disable-udev --disable-shared --enable-static && make -j4 && make install"
    exit 1
fi

mkdir -p build samples/libusb

echo "==> 编译 libusb 版采集后端"
clang -O2 -Wall -DEGIS0570_STANDALONE_TEST egis0570_daemon.c \
    -I"$INC" -L"$LIB" -lusb-1.0 \
    -framework IOKit -framework CoreFoundation -framework Security -lpthread \
    -o build/egis0570_test || { echo "编译失败"; exit 1; }

if [ ! -x build/enroll ]; then
    echo "==> 编译匹配工具"
    clang -O2 -framework IOKit -framework CoreFoundation enroll.c fpsift.c -lm -o build/enroll \
        || { echo "enroll 编译失败"; exit 1; }
fi

echo
echo "==> 开始采集（每次按压请保持约 1 秒）"
( cd samples/libusb && "../../build/egis0570_test" "$ROUNDS" "$WAIT_S" )
CAP_RC=$?

echo
echo "==> 与已有的 IOKit 版本样本比对"
REF1="out/r00_i1.pgm"
REF2="out/r00_i3.pgm"
SHOWN=0
for f in samples/libusb/egis_*.pgm; do
    [ -f "$f" ] || continue
    SHOWN=1
    echo "-- $(basename "$f") --"
    for ref in "$REF1" "$REF2"; do
        [ -f "$ref" ] || continue
        out=$(./build/enroll compare "$f" "$ref" 2>&1)
        ncc=$(echo "$out" | sed -n 's/.*NCC 平移互相关 = \([0-9.]*\).*/\1/p')
        inl=$(echo "$out" | sed -n 's/.*内点 = *\([0-9]*\).*/\1/p')
        printf "   vs %-16s 内点=%-3s NCC=%s\n" "$(basename "$ref")" "${inl:-?}" "${ncc:-?}"
    done
done

echo
if [ "$SHOWN" = "0" ]; then
    echo "结论：没采到图。检查手指是否真的按在传感器上（要盖住整个感应区）。"
    exit 1
fi

echo "判读标准："
echo "  同上手指的 NCC 应在 0.70 以上、内点 5 以上（与 IOKit 版实测同量级）"
echo "  NCC 只有 0.3 左右 = 采到的是别的手指或坏帧"
echo "  NCC 接近 1.0  = 几乎同一张图，说明两条通路完全等价"
exit $CAP_RC
