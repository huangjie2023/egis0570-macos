#!/bin/bash
# uninstall-stack.sh - 卸载指纹认证栈（默认保留模板卷与密码）
set -e
[ "$(id -u)" -eq 0 ] || { echo "请用 sudo 运行"; exit 1; }

echo "[uninstall] 停止 daemon"
launchctl bootout system /Library/LaunchDaemons/com.egis.fpcd.plist 2>/dev/null || true

echo "[uninstall] 移除文件"
rm -f /Library/LaunchDaemons/com.egis.fpcd.plist
rm -f /usr/local/sbin/fpcd
rm -f /usr/local/lib/pam/pam_fpc.so
rm -f /usr/local/bin/egis-enroll /usr/local/bin/egis-capture /usr/local/bin/egis-probe
rm -f /usr/local/bin/fpcenroll
rm -f /usr/local/libexec/fpc/FpcUnlock
rmdir /usr/local/libexec/fpc 2>/dev/null || true

echo "[uninstall] 移除 PAM 配置行（若存在）"
if [ -f /etc/pam.d/sudo_local ]; then
    grep -v 'pam_fpc.so' /etc/pam.d/sudo_local > /tmp/.sudo_local.new || true
    mv /tmp/.sudo_local.new /etc/pam.d/sudo_local
    chmod 444 /etc/pam.d/sudo_local
fi

echo "[uninstall] 完成。模板卷与登录密码保留在 /private/var/db/egis0570/"
echo "如需彻底删除数据：sudo bash fpcvault.sh unmount && sudo rm -rf /private/var/db/egis0570"
