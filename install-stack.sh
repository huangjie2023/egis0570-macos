#!/bin/bash
# install-stack.sh - 部署指纹认证栈
# 默认只装文件与 LaunchDaemon，不碰 /etc/pam.d。
# 写 PAM 需显式 --enable-pam（会先备份 sudo_local）。
set -e
cd "$(dirname "$0")"

need_root() { [ "$(id -u)" -eq 0 ] || { echo "请用 sudo 运行"; exit 1; }; }
need_root

BUILD="$(pwd)/build"
[ -x "$BUILD/fpcd" ] || { echo "请先运行 ./build-stack.sh"; exit 1; }

echo "[install] 检查前置：Xcode CLT / 辅助功能"
xcode-select -p >/dev/null 2>&1 || { echo "需要 xcode-select --install"; exit 1; }

echo "[install] 安装二进制到 /usr/local/{sbin,lib/pam,bin}"
mkdir -p /usr/local/sbin /usr/local/lib/pam /usr/local/bin /usr/local/libexec/fpc
install -m 755 "$BUILD/fpcd"       /usr/local/sbin/fpcd
install -m 644 "$BUILD/pam_fpc.so" /usr/local/lib/pam/pam_fpc.so
install -m 755 "$BUILD/fpcenroll"  /usr/local/bin/fpcenroll
install -m 755 "$BUILD/enroll"     /usr/local/bin/egis-enroll
install -m 755 "$BUILD/capture"    /usr/local/bin/egis-capture
install -m 755 "$BUILD/probe"      /usr/local/bin/egis-probe
install -m 755 "$BUILD/FpcUnlock"  /usr/local/libexec/fpc/FpcUnlock

echo "[install] 初始化加密模板卷"
bash ./fpcvault.sh init

echo "[install] 安装 LaunchDaemon com.egis.fpcd"
cat > /Library/LaunchDaemons/com.egis.fpcd.plist <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>com.egis.fpcd</string>
  <key>ProgramArguments</key><array><string>/usr/local/sbin/fpcd</string></array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>StandardErrorPath</key><string>/var/log/fpcd.log</string>
</dict></plist>
PLIST
chmod 644 /Library/LaunchDaemons/com.egis.fpcd.plist
launchctl bootout system /Library/LaunchDaemons/com.egis.fpcd.plist 2>/dev/null || true
launchctl bootstrap system /Library/LaunchDaemons/com.egis.fpcd.plist

echo "[install] 等待 daemon 就绪..."
for i in 1 2 3 4 5; do
    if printf 'PING\n' | nc -U /var/run/fpcd.sock -w 1 2>/dev/null | grep -q OK; then break; fi
    sleep 1
done

echo
echo "[install] ---------------- 下一步 ----------------"
echo "1) 录入指纹（daemon 已独占设备，必须走 socket 客户端）："
echo "   sudo /usr/local/bin/fpcenroll enroll 1 5"
echo "   按提示按 5 次，每次换一个落点（脚本会提示往哪偏）"
echo "   注意：同一位置重复按会被去重跳过，模板要覆盖不同落点才管用"
echo
echo "2) 验证："
echo "   sudo /usr/local/bin/fpcenroll verify 1"
echo "   打印综合得分与阈值；同指应 >= 0.50，异指约 0.37 以下"
echo
echo "3) 锁屏解锁 agent：把 FpcUnlock 作为登录项加入，并在"
echo "   系统设置 > 隐私与安全 > 辅助功能 中勾选 /usr/local/libexec/fpc/FpcUnlock"
echo
echo "4) 启用 sudo 指纹（需你确认后手动执行，脚本不自动改 /etc/pam.d）："
echo "   sudo cp /etc/pam.d/sudo_local /etc/pam.d/sudo_local.bak"
echo "   echo 'auth sufficient /usr/local/lib/pam/pam_fpc.so' | sudo tee -a /etc/pam.d/sudo_local"
echo "   验证：sudo -k; sudo -v"
echo "   注意：务必保留一个已 sudo -s 的终端作为救命通道。"
