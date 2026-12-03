/*
 * FpcUnlock.m - 锁屏指纹解锁代理（用户态，Accessibility）
 *
 * 轮询锁屏状态 -> Shift 唤出密码框 -> AX 校验空 SecureTextField
 *   -> 向 fpcd 请求 AUTH -> PASSWORD -> CGEvent 逐字注入 + 回车
 *
 * 安全边界：
 *   - 只处理白名单 bundle（SecurityAgent / loginwindow / 系统设置 / Finder ...）
 *   - 浏览器与网页密码框永远不在白名单
 *   - 注入前复核焦点仍在密码框且框为空（用户手输了就放弃）
 *   - 一轮最多 4 次失败后停手，不会把人锁在外面
 *
 * 编译: clang -O2 -fobjc-arc -framework Cocoa -framework ApplicationServices \
 *          FpcUnlock.m -o FpcUnlock
 * 注意: 需要在 系统设置 > 隐私与安全 > 辅助功能 里勾选本程序（或宿主 App）。
 */
#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "fpcproto.h"

static const char *kWl[] = {
    "com.apple.loginwindow",
    "com.apple.SecurityAgent",
    "com.apple.systempreferences",
    "com.apple.finder",
    "com.apple.installer",
    "com.apple.DiskUtility",
    "com.apple.keychainaccess",
    NULL
};

static int in_whitelist(NSString *bid) {
    if (!bid) return 0;
    const char *s = [bid UTF8String];
    for (int i = 0; kWl[i]; i++) if (strcmp(s, kWl[i]) == 0) return 1;
    return 0;
}

static int fpcd_query(const char *cmd, char *buf, size_t cap, int timeout_sec) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", FPC_SOCK);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) { close(fd); return -1; }
    struct timeval tv = {timeout_sec, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (write(fd, cmd, strlen(cmd)) != (ssize_t)strlen(cmd)) { close(fd); return -1; }
    size_t n = 0;
    while (n < cap - 1) {
        char c;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0) break;
        if (c == '\n') break;
        if (c != '\r') buf[n++] = c;
    }
    buf[n] = 0;
    close(fd);
    return (int)n;
}

/* 取当前前台进程 bundle id 与 AX 焦点元素 */
static AXUIElementRef focused_element(void) {
    pid_t pid = 0;
    AXUIElementRef sys = AXUIElementCreateSystemWide();
    AXUIElementRef el = NULL;
    if (AXUIElementCopyAttributeValue(sys, kAXFocusedUIElementAttribute,
                                      (CFTypeRef *)&el) == kAXErrorSuccess) {
        CFRelease(sys);
        return el;
    }
    CFRelease(sys);
    return NULL;
}

static NSString *focused_bundle(void) {
    pid_t pid = 0;
    AXUIElementRef el = focused_element();
    if (!el) return nil;
    if (AXUIElementGetPid(el, &pid) != kAXErrorSuccess) { CFRelease(el); return nil; }
    CFRelease(el);
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    return app ? [app bundleIdentifier] : nil;
}

/* 焦点是否在空的 SecureTextField */
static int focus_is_empty_secure(void) {
    AXUIElementRef el = focused_element();
    if (!el) return 0;
    CFTypeRef role = NULL, val = NULL;
    int ok = 0;
    if (AXUIElementCopyAttributeValue(el, kAXRoleAttribute, (CFTypeRef *)&role) == kAXErrorSuccess &&
        role && CFGetTypeID(role) == CFStringGetTypeID()) {
        NSString *rs = (__bridge NSString *)role;
        if ([rs isEqualToString:@"AXSecureTextField"]) {
            if (AXUIElementCopyAttributeValue(el, kAXValueAttribute, (CFTypeRef *)&val) == kAXErrorSuccess) {
                if (!val || (CFGetTypeID(val) == CFStringGetTypeID() &&
                             ((__bridge NSString *)val).length == 0)) ok = 1;
            }
        }
    }
    if (role) CFRelease(role);
    if (val) CFRelease(val);
    CFRelease(el);
    return ok;
}

static void tap_shift(void) {
    CGEventRef down = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)56, true);
    CGEventRef up   = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)56, false);
    CGEventPost(kCGHIDEventTap, down);
    CGEventPost(kCGHIDEventTap, up);
    CFRelease(down); CFRelease(up);
}

static void type_string(const char *pw) {
    for (const unsigned char *p = (const unsigned char *)pw; *p; p++) {
        CGEventRef down = CGEventCreateKeyboardEvent(NULL, 0, true);
        UniChar ch = (UniChar)*p;
        CGEventKeyboardSetUnicodeString(down, 1, &ch);
        CGEventPost(kCGSessionEventTap, down);
        CFRelease(down);
        CGEventRef up = CGEventCreateKeyboardEvent(NULL, 0, false);
        CGEventPost(kCGSessionEventTap, up);
        CFRelease(up);
        usleep(15000);
    }
    CGEventRef ret = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)36, true);
    CGEventPost(kCGSessionEventTap, ret);
    CFRelease(ret);
    ret = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)36, false);
    CGEventPost(kCGSessionEventTap, ret);
    CFRelease(ret);
}

static int is_locked(void) {
    NSDictionary *s = (__bridge NSDictionary *)CGSessionCopyCurrentDictionary();
    if (!s) return 0;
    NSNumber *locked = s[@"CGSSessionScreenIsLocked"];
    return locked ? [locked boolValue] : 0;
}

int main(int argc, char **argv) {
    int loginwindow = 0;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--loginwindow") == 0) loginwindow = 1;

    @autoreleasepool {
        /* AX 权限自检 */
        if (!AXIsProcessTrusted()) {
            fprintf(stderr, "[fpc] 辅助功能未授权，需要在 系统设置>隐私与安全>辅助功能 勾选\n");
            return 2;
        }
        fprintf(stderr, "[fpc] FpcUnlock 启动 (mode=%s)\n", loginwindow ? "loginwindow" : "screen");

        int fails = 0;
        int was_locked = 0;
        for (;;) {
            @autoreleasepool {
                int locked = loginwindow ? 1 : is_locked();

                if (locked && !was_locked) {
                    fails = 0;
                    usleep(1200000);
                    tap_shift();
                    usleep(300000);
                }
                was_locked = locked;

                if (!locked) { usleep(500000); continue; }
                if (fails >= 4) { usleep(1000000); continue; }

                NSString *bid = focused_bundle();
                int target_ok = in_whitelist(bid) || loginwindow;
                int field_ok = focus_is_empty_secure();
                if (!target_ok || !field_ok) { usleep(500000); continue; }

                char resp[256];
                if (fpcd_query("AUTH 12 3\n", resp, sizeof(resp), 14) <= 0 ||
                    strncmp(resp, "OK", 2) != 0) {
                    fails++;
                    usleep(500000);
                    continue;
                }

                if (fpcd_query("PASSWORD\n", resp, sizeof(resp), 3) <= 0 ||
                    strncmp(resp, "OK ", 3) != 0) {
                    fails++;
                    usleep(500000);
                    continue;
                }

                /* 注入前复核：焦点仍在目标密码框且为空 */
                if (!in_whitelist(focused_bundle()) || !focus_is_empty_secure()) {
                    usleep(500000);
                    continue;
                }
                type_string(resp + 3);
                fprintf(stderr, "[fpc] 已注入密码并回车\n");
                fails = 0;
                usleep(1500000);
            }
        }
    }
    return 0;
}
