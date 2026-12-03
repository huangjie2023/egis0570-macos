#!/bin/bash
# fpcvault.sh - EgisTec 0570 指纹模板加密卷管理
# AES-256 sparsebundle，口令 32 字节随机数存 System keychain。
# 所有路径固定，root 运行；模板与登录密码只存在卷内，不落启动盘明文。
set -u

VAULT="/private/var/db/egis0570/FpStore.sparsebundle"
MNT="/private/var/db/egis0570/store"
SVC="com.egis0570.vault"
ACCT="egis0570-vault-key"
SIZE_MB=64

log() { printf '[vault] %s\n' "$*"; }
die() { printf '[vault] ERROR: %s\n' "$*" >&2; exit 1; }

need_root() { [ "$(id -u)" -eq 0 ] || die "请用 sudo 运行"; }

gen_key() {
    openssl rand -base64 32 2>/dev/null || LC_ALL=C dd if=/dev/urandom bs=32 count=1 2>/dev/null | base64
}

key_get() {
    security find-generic-password -s "$SVC" -a "$ACCT" -w 2>/dev/null
}

key_put() {
    local k="$1"
    security add-generic-password -a "$ACCT" -s "$SVC" -w "$k" \
        -T /usr/bin/security -U /Library/Keychains/System.keychain >/dev/null 2>&1
}

is_mounted() { mount | grep -q " on $MNT "; }

cmd_init() {
    need_root
    mkdir -p /private/var/db/egis0570 || die "无法建目录"
    if [ -e "$VAULT" ]; then log "卷已存在: $VAULT"; else
        local k; k=$(gen_key)
        [ -n "$k" ] || die "生成口令失败(需要 openssl 或 /dev/urandom)"
        hdiutil create -size "${SIZE_MB}m" -fs HFS+J -volname FpStore \
            -encryption AES-256 -stdinpass -type SPARSEBUNDLE \
            -attach -mountpoint "$MNT" "$VAULT" <<<"$k" >/dev/null \
            || die "创建加密卷失败"
        key_put "$k" || die "口令写入 System keychain 失败"
        mkdir -p "$MNT/tpl"
        chown -R root:wheel "$MNT"
        chmod 700 "$MNT"
        chmod 700 "$MNT/tpl"
        log "已创建加密卷并挂载到 $MNT"
        log "口令已存入 System keychain (service=$SVC)"
    fi
    is_mounted || cmd_mount
    cmd_status
}

cmd_mount() {
    need_root
    is_mounted && { log "已挂载"; return 0; }
    [ -e "$VAULT" ] || die "卷不存在，请先 init"
    local k; k=$(key_get)
    [ -n "$k" ] || die "System keychain 里没有卷口令"
    mkdir -p "$MNT"
    printf '%s\n' "$k" | hdiutil attach -owners on -stdinpass -mountpoint "$MNT" "$VAULT" >/dev/null \
        || die "挂载失败"
    chown root:wheel "$MNT"
    chmod 700 "$MNT"
    log "已挂载 $MNT"
}

cmd_unmount() {
    need_root
    is_mounted || { log "未挂载"; return 0; }
    hdiutil detach "$MNT" >/dev/null || die "卸载失败"
    log "已卸载"
}

cmd_status() {
    if is_mounted; then
        log "状态: 已挂载"
        log "模板数: $(find "$MNT/tpl" -name 'f*_*.tpl' 2>/dev/null | wc -l | tr -d ' ')"
        [ -f "$MNT/password.txt" ] && log "登录密码: 已存" || log "登录密码: 未存"
    else
        log "状态: 未挂载"
    fi
    [ -e "$VAULT" ] && log "卷文件: $VAULT" || log "卷文件: 不存在"
}

case "${1:-status}" in
    init)    cmd_init "$@" ;;
    mount)   cmd_mount "$@" ;;
    unmount) cmd_unmount "$@" ;;
    status)  cmd_status "$@" ;;
    *)       echo "用法: $0 {init|mount|unmount|status}" >&2; exit 2 ;;
esac
