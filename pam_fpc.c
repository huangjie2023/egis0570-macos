/*
 * pam_fpc.c - EgisTec 0570 指纹 PAM 模块（用于 sudo）
 *
 * 设计要点（借鉴小米 pam_fpc）：
 *   - 只处理 sudo 且有 tty、非 sudo -S 的场景，其余 PAM_IGNORE 不阻塞。
 *   - 先 AUTH 0 15 查回看令牌：15 秒内按过手指则不打印任何提示直接放行。
 *   - 等待期间写 /dev/tty 提示，关闭 ECHO，用 FIONREAD 检测用户敲键；
 *     一旦有键立刻 PAM_IGNORE，字符留在缓冲区交给 pam_opendirectory，一个不丢。
 *   - 模块只拿"通过/不通过"，绝不请求 PASSWORD，拿不到明文密码。
 *
 * 编译: clang -O2 -Wall -shared -o pam_fpc.so pam_fpc.c
 * 安装: sudo cp pam_fpc.so /usr/local/lib/pam/
 *      在 /etc/pam.d/sudo_local 顶部加: auth sufficient /usr/local/lib/pam/pam_fpc.so
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <termios.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/file.h>
#include <sys/syslog.h>
#include <security/pam_appl.h>
#include <security/pam_modules.h>
#include "fpcproto.h"

#define PAM_WAIT_TIMEOUT  10
#define LOOKBACK_SEC      15

static void pamlog(const char *msg) {
    syslog(LOG_AUTHPRIV | LOG_NOTICE, "pam_fpc: %s", msg);
}

static int sock_send(int fd, const char *line) {
    size_t n = strlen(line);
    return write(fd, line, n) == (ssize_t)n ? 0 : -1;
}

static int sock_recv(int fd, char *buf, size_t cap) {
    size_t n = 0;
    while (n < cap - 1) {
        char c;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0) break;
        if (c == '\n') break;
        if (c != '\r') buf[n++] = c;
    }
    buf[n] = '\0';
    return (int)n;
}

/* 向 fpcd 发一条命令，返回第一行应答。timeout 用 SO_RCVTIMEO 控制。 */
static int fpcd_query(const char *cmd, char *resp, size_t cap, int timeout_sec) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", FPC_SOCK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { close(fd); return -1; }
    struct timeval tv = {timeout_sec, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (sock_send(fd, cmd) != 0) { close(fd); return -1; }
    int n = sock_recv(fd, resp, cap);
    close(fd);
    return n;
}

static int tty_has_input(int ttyfd) {
    int n = 0;
    return ioctl(ttyfd, FIONREAD, &n) == 0 && n > 0;
}

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags,
                                  int argc, const char **argv) {
    (void)flags; (void)argc; (void)argv;

    /* 只处理 sudo；非 sudo / 无 tty 场景完全不插手 */
    const char *service = NULL;
    pam_get_item(pamh, PAM_SERVICE, (const void **)&service);
    if (!service || strcmp(service, "sudo") != 0) return PAM_IGNORE;

    /* sudo -S 从 stdin 读密码，此时没有 tty，交给系统 */
    int ttyfd = open("/dev/tty", O_RDWR | O_NOCTTY);
    if (ttyfd < 0) return PAM_IGNORE;
    if (!isatty(ttyfd)) { close(ttyfd); return PAM_IGNORE; }

    /* 1) 查回看令牌：15 秒内按过手指，静默放行 */
    char resp[256];
    if (fpcd_query("AUTH 0 " "15" "\n", resp, sizeof(resp), 2) > 0 &&
        strncmp(resp, "OK", 2) == 0) {
        close(ttyfd);
        pamlog("fast-path token hit");
        return PAM_SUCCESS;
    }

    /* 2) 打印提示，接管终端 */
    const char *hint = "\n[fpc] 轻触指纹，或直接输入密码\n";
    write(ttyfd, hint, strlen(hint));

    struct termios oldt, newt;
    if (tcgetattr(ttyfd, &oldt) == 0) {
        newt = oldt;
        newt.c_lflag &= ~ECHO;
        tcsetattr(ttyfd, TCSANOW, &newt);
    }

    /* 字符仍留在缓冲区：这里只用 FIONREAD 观察，不 read */
    time_t start = time(NULL);
    int result = PAM_IGNORE;
    while (time(NULL) - start < PAM_WAIT_TIMEOUT) {
        if (tty_has_input(ttyfd)) {
            pamlog("user typed password, yielding");
            result = PAM_IGNORE;
            break;
        }
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "AUTH 1 0\n");
        if (fpcd_query(cmd, resp, sizeof(resp), 2) > 0 &&
            strncmp(resp, "OK", 2) == 0) {
            pamlog("fingerprint accepted");
            result = PAM_SUCCESS;
            break;
        }
    }

    tcsetattr(ttyfd, TCSANOW, &oldt);
    write(ttyfd, "\n", 1);
    close(ttyfd);
    return result;
}

PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags,
                              int argc, const char **argv) {
    (void)pamh; (void)flags; (void)argc; (void)argv;
    return PAM_IGNORE;
}

PAM_EXTERN int pam_sm_acct_mgmt(pam_handle_t *pamh, int flags,
                                int argc, const char **argv) {
    (void)pamh; (void)flags; (void)argc; (void)argv;
    return PAM_IGNORE;
}
