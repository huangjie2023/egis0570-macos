/*
 * fpcenroll.c - 通过 socket 与 fpcd 通信的录入/验证客户端
 *
 * 为什么需要它：fpcd 常驻并独占 USB 接口，独立的 enroll 二进制打不开设备。
 * 所以录入必须走守护进程协议（ENROLL_BEGIN / RECORD / ENROLL_COMMIT）。
 *
 * 用法:
 *   sudo fpcenroll enroll <1-10> [次数=5]   现场录入，每次提示换位置
 *   sudo fpcenroll verify [1-10]            按一次做验证，打印得分
 *   sudo fpcenroll fingers                  列出各手指模板数
 *   sudo fpcenroll status                   守护进程状态
 *   sudo fpcenroll delete <1-10>            删除某个手指
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "fpcproto.h"

/* 每次录入建议的落点，专治 114x57 小面积的位置敏感性 */
static const char *POS_HINT[] = {
    "正对中心，轻压实一点",
    "整体往上移一点点",
    "整体往下移一点点",
    "整体往左移一点点",
    "整体往右移一点点",
    "略微偏左上，自然按下去",
    "略微偏右下，自然按下去",
    "比刚才稍轻一点，别压死",
};
#define POS_HINT_N ((int)(sizeof(POS_HINT)/sizeof(POS_HINT[0])))

static int g_fd = -1;

static int read_line(int fd, char *buf, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        char c;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0) return -1;
        if (c == '\n') break;
        if (c != '\r') buf[n++] = c;
    }
    buf[n] = '\0';
    return (int)n;
}

static int connect_daemon(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return -1; }
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, FPC_SOCK, sizeof(a.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        fprintf(stderr, "连不上 %s: %s\n", FPC_SOCK, strerror(errno));
        fprintf(stderr, "确认 fpcd 在跑：sudo launchctl list | grep fpcd\n");
        close(fd);
        return -1;
    }
    char line[2048];
    if (read_line(fd, line, sizeof(line)) < 0) { close(fd); return -1; }
    return fd;
}

/* 发一条命令并读一行应答。返回 0 成功（应答已写入 out）。 */
static int rpc(const char *cmd, char *out, size_t cap) {
    if (g_fd < 0) return -1;
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s\n", cmd);
    if (write(g_fd, buf, strlen(buf)) < 0) return -1;
    return read_line(g_fd, out, cap) >= 0 ? 0 : -1;
}

static void press_prompt(const char *hint, int i, int total) {
    printf("\n[%d/%d] %s\n", i, total, hint);
    printf("      按在传感器上，保持约 1 秒后抬起...\n");
    fflush(stdout);
}

/* ---------- enroll ---------- */
static int cmd_enroll(int finger, int touches) {
    char resp[2048];
    char cmd[128];

    snprintf(cmd, sizeof(cmd), "ENROLL_BEGIN %d", finger);
    if (rpc(cmd, resp, sizeof(resp)) < 0) return 1;
    if (strncmp(resp, "OK", 2) != 0) {
        fprintf(stderr, "ENROLL_BEGIN 失败: %s\n", resp);
        return 1;
    }

    int got = 0, tries = 0;
    while (got < touches && tries < touches * 3) {
        press_prompt(POS_HINT[got % POS_HINT_N], got + 1, touches);
        tries++;

        /* RECORD 内部会等手指，最长约 15 秒 */
        if (rpc("RECORD", resp, sizeof(resp)) < 0) { fprintf(stderr, "与 daemon 失联\n"); return 1; }
        if (strncmp(resp, "OK", 2) == 0) {
            got++;
            printf("      ✓ 已采样 %d/%d\n", got, touches);
        } else {
            printf("      × 没拿到合格帧（%s），重来\n", resp + 5);
            sleep(1);
        }
    }

    if (got == 0) {
        printf("\n一张都没采到，放弃。确认手指盖住了整个感应区。\n");
        rpc("ENROLL_ABORT", resp, sizeof(resp));
        return 1;
    }

    snprintf(cmd, sizeof(cmd), "ENROLL_COMMIT %d", finger);
    if (rpc(cmd, resp, sizeof(resp)) < 0) return 1;
    /* 应答格式: OK <本次新增> <模板总数> */
    if (strncmp(resp, "OK", 2) == 0) {
        int added = 0, total = 0;
        sscanf(resp + 2, "%d %d", &added, &total);
        printf("\n录入完成：手指 %d 新增 %d 个模板，库中共 %d 个\n", finger, added, total);
        if (added < got)
            printf("注意：有 %d 张与已采位置太像被跳过（这是好事，模板要覆盖不同落点）\n", got - added);
        return 0;
    }
    fprintf(stderr, "ENROLL_COMMIT 失败: %s\n", resp);
    return 1;
}

/* ---------- verify ---------- */
static int cmd_verify(int finger) {
    char resp[2048];
    press_prompt("请用要验证的手指按一下", 1, 1);

    if (rpc("SAMPLE", resp, sizeof(resp)) < 0) return 1;
    if (strncmp(resp, "OK", 2) != 0) {
        printf("没采到图（%s）\n", resp);
        return 1;
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s", resp + 3);

    char cmd[1100];
    snprintf(cmd, sizeof(cmd), "VERIFY %s %d", path, finger);
    if (rpc(cmd, resp, sizeof(resp)) < 0) return 1;
    if (strncmp(resp, "OK", 2) != 0) {
        printf("验证失败：%s\n", resp);
        return 1;
    }
    double score = atof(resp + 3);
    printf("\n综合得分 %.3f   阈值 %.2f   →  %s\n",
           score, (double)FPC_MATCH_THRESHOLD,
           score >= FPC_MATCH_THRESHOLD ? "通过" : "拒绝");
    return score >= FPC_MATCH_THRESHOLD ? 0 : 2;
}

/* ---------- fingers ---------- */
static int cmd_fingers(void) {
    char resp[2048];
    if (rpc("TPL_LIST", resp, sizeof(resp)) < 0) return 1;
    if (strncmp(resp, "OK", 2) != 0) { fprintf(stderr, "%s\n", resp); return 1; }
    int c[10] = {0};
    sscanf(resp + 2, "%d %d %d %d %d %d %d %d %d %d",
           &c[0],&c[1],&c[2],&c[3],&c[4],&c[5],&c[6],&c[7],&c[8],&c[9]);
    int total = 0;
    printf("手指   模板数\n");
    for (int i = 0; i < 10; i++) {
        if (c[i] > 0) printf("  %-5d %d\n", i + 1, c[i]);
        total += c[i];
    }
    if (total == 0) printf("  （库里还没有模板，先跑 enroll）\n");
    printf("合计 %d / %d\n", total, FPC_MAX_TPL);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("用法:\n"
               "  sudo fpcenroll enroll <1-10> [次数=5]\n"
               "  sudo fpcenroll verify [1-10]\n"
               "  sudo fpcenroll fingers\n"
               "  sudo fpcenroll status\n"
               "  sudo fpcenroll delete <1-10>\n");
        return 1;
    }

    const char *sub = argv[1];
    int rc = 1;

    if (strcmp(sub, "enroll") == 0) {
        int fg = argc > 2 ? atoi(argv[2]) : 1;
        int n  = argc > 3 ? atoi(argv[3]) : 5;
        if (fg < 1 || fg > FPC_MAX_FINGER) { fprintf(stderr, "手指编号 1-%d\n", FPC_MAX_FINGER); return 1; }
        if (n < 1) n = 1;
        if (n > FPC_MAX_PER_FINGER) n = FPC_MAX_PER_FINGER;
        if ((g_fd = connect_daemon()) < 0) return 1;
        rc = cmd_enroll(fg, n);
    } else if (strcmp(sub, "verify") == 0) {
        int fg = argc > 2 ? atoi(argv[2]) : 1;
        if ((g_fd = connect_daemon()) < 0) return 1;
        rc = cmd_verify(fg);
    } else if (strcmp(sub, "fingers") == 0) {
        if ((g_fd = connect_daemon()) < 0) return 1;
        rc = cmd_fingers();
    } else if (strcmp(sub, "status") == 0) {
        char resp[2048];
        if ((g_fd = connect_daemon()) < 0) return 1;
        if (rpc("STATUS", resp, sizeof(resp)) == 0) printf("%s\n", resp);
        rc = 0;
    } else if (strcmp(sub, "delete") == 0) {
        char resp[2048];
        int fg = argc > 2 ? atoi(argv[2]) : 0;
        if (fg < 1 || fg > FPC_MAX_FINGER) { fprintf(stderr, "手指编号 1-%d\n", FPC_MAX_FINGER); return 1; }
        if ((g_fd = connect_daemon()) < 0) return 1;
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "TPL_DEL %d", fg);
        if (rpc(cmd, resp, sizeof(resp)) == 0) printf("删除 %s\n", resp);
        rc = 0;
    } else {
        fprintf(stderr, "未知子命令: %s\n", sub);
    }

    if (g_fd >= 0) close(g_fd);
    return rc;
}
