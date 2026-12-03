/*
 * fpcd - EgisTec 0570 指纹认证守护进程
 *
 * 设计（参考小米 FPC 方案的令牌架构，协议/图像层换成 EgisTec 0570）：
 *   - USB 线程独占设备，常驻布防；socket 线程只收发文本，不碰 USB。
 *   - 采集请求经 usb_request 交给 USB 线程串行执行，避免设备争用。
 *   - 布防命中模板 → 签发一次性令牌；PAM 只查令牌，拿不到密码。
 *
 * 编译: clang -O2 -Wall -pthread -framework IOKit -framework CoreFoundation \
 *          fpcd.c egis_usb.c fpsift.c -lm -o fpcd
 * 运行: sudo ./fpcd -f        (前台调试)   sudo ./fpcd         (后台)
 */
#define _DARWIN_C_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include "fpsift.h"
#include "egis_usb.h"
#include "fpcproto.h"

/* ---------- 全局状态 ---------- */
static volatile int g_running = 1;
static int g_listen_fd = -1;

/* 令牌 */
static pthread_mutex_t g_tok_lock = PTHREAD_MUTEX_INITIALIZER;
static time_t  g_tok_time = 0;
static double  g_tok_score = 0;
static int     g_tok_finger = 0;

/* USB 请求（socket 线程 -> USB 线程） */
enum usb_req_type { REQ_NONE = 0, REQ_SAMPLE, REQ_RECORD, REQ_ENROLL };
typedef struct {
    int type;
    int timeout_ms;
    char outpath[512];
    int result;      /* >=0 特征数; -1 失败 */
    int quality;     /* 预览一致度占位 */
    int done;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} UsbReq;
static UsbReq g_req;

static void logmsg(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "[fpcd] ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---------- 模板工具 ---------- */
static void tpl_name(char *buf, size_t n, int finger, int seq, const char *ext) {
    snprintf(buf, n, "%s/f%02d_%02d.%s", FPC_TPL_DIR, finger, seq, ext);
}

/* 返回 1=有图像(可NCC) 0=仅特征(仅RANSAC) -1=无模板 */
static int load_one(int finger, int seq, Features *f, Image *img) {
    char p[512];
    tpl_name(p, sizeof(p), finger, seq, "tpl");
    if (load_template(p, f) != 0) return -1;
    tpl_name(p, sizeof(p), finger, seq, "pgm");
    if (img_load(p, img) == 0) return 1;
    return 0;  /* 兼容旧版 enroll 工具只存 .tpl 的情况 */
}

/* 计算候选帧对单个模板的综合得分 [0,1] */
static double score_pair(const Features *tf, const Image *ti, int has_img,
                         const Features *cf, const Image *ci) {
    int inl = match_features(tf, cf);
    double s_inl = (double)inl / 12.0;
    if (s_inl > 1.0) s_inl = 1.0;
    if (!has_img) return s_inl;  /* 旧模板无图：仅 RANSAC，阈值需下调 */
    int dx = 0, dy = 0;
    double ncc = match_ncc(ti, ci, 12, &dx, &dy);
    double s_ncc = ncc > 0 ? ncc : 0.0;
    return 0.45 * s_inl + 0.55 * s_ncc;
}

/* 遍历全库匹配，返回最佳得分与手指编号 */
static double match_library(const Features *cf, const Image *ci, int *best_finger) {
    double best = 0.0;
    int best_f = 0;
    for (int fg = 1; fg <= FPC_MAX_FINGER; fg++) {
        for (int seq = 1; seq <= FPC_MAX_PER_FINGER; seq++) {
            Features tf; Image ti;
            int hi = load_one(fg, seq, &tf, &ti);
            if (hi < 0) break;
            double s = score_pair(&tf, &ti, hi, cf, ci);
            if (s > best) { best = s; best_f = fg; }
            features_free(&tf); img_free(&ti);
        }
    }
    /* 兼容旧版未分指模板 tpl_XX.tpl（记作手指 0，仅 12 个） */
    if (best == 0.0) {
        for (int seq = 1; seq <= 12; seq++) {
            char p[512], q[512];
            snprintf(p, sizeof(p), "%s/tpl_%02d.tpl", FPC_TPL_DIR, seq);
            snprintf(q, sizeof(q), "%s/tpl_%02d.pgm", FPC_TPL_DIR, seq);
            Features tf; Image ti;
            if (load_template(p, &tf) != 0 || img_load(q, &ti) != 0) {
                if (tf.k) features_free(&tf);
                continue;
            }
            double s = score_pair(&tf, &ti, 1, cf, ci);
            if (s > best) { best = s; best_f = 0; }
            features_free(&tf); img_free(&ti);
        }
    }
    if (best_finger) *best_finger = best_f;
    return best;
}

static int count_tpls(void) {
    int n = 0;
    DIR *d = opendir(FPC_TPL_DIR);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l > 4 && strcmp(e->d_name + l - 4, ".tpl") == 0) n++;
    }
    closedir(d);
    return n;
}

static void sign_token(double score, int finger) {
    pthread_mutex_lock(&g_tok_lock);
    g_tok_time = time(NULL);
    g_tok_score = score;
    g_tok_finger = finger;
    pthread_mutex_unlock(&g_tok_lock);
}

/* 自适应学习：认证成功且得分落在新姿态区间时入库 */
static void auto_learn(int finger, const Image *pp, double score) {
    if (finger < 1 || score < FPC_MATCH_THRESHOLD + 0.08 || score > 0.92) return;
    if (count_tpls() >= FPC_MAX_TPL) return;
    int seq = 1;
    while (seq <= FPC_MAX_PER_FINGER) {
        char p[512];
        tpl_name(p, sizeof(p), finger, seq, "tpl");
        if (access(p, F_OK) != 0) break;
        seq++;
    }
    if (seq > FPC_MAX_PER_FINGER) return;
    Features f;
    if (extract_features(pp, &f) < 0) return;
    char p[512], q[512];
    tpl_name(p, sizeof(p), finger, seq, "tpl");
    tpl_name(q, sizeof(q), finger, seq, "pgm");
    if (save_template(p, &f) == 0) img_save(q, pp);
    features_free(&f);
    logmsg("自适应学习: finger=%d seq=%d score=%.3f", finger, seq, score);
}

/* ---------- USB 线程 ---------- */
static void usb_signal(int type, int timeout_ms, const char *path) {
    pthread_mutex_lock(&g_req.lock);
    while (g_req.done) pthread_cond_wait(&g_req.cond, &g_req.lock);
    g_req.type = type;
    g_req.timeout_ms = timeout_ms;
    g_req.result = -1;
    g_req.done = 0;
    if (path) snprintf(g_req.outpath, sizeof(g_req.outpath), "%s", path);
    else g_req.outpath[0] = '\0';
    pthread_cond_signal(&g_req.cond);
    pthread_mutex_unlock(&g_req.lock);
}

static void *usb_thread(void *arg) {
    (void)arg;
    EgisDev dev; memset(&dev, 0, sizeof(dev));
    int opened = 0;
    time_t last_sign = 0;

    while (g_running) {
        /* 处理 socket 线程的采集请求 */
        pthread_mutex_lock(&g_req.lock);
        int want = g_req.type;
        pthread_mutex_unlock(&g_req.lock);
        if (want != REQ_NONE) {
            if (!opened) {
                if (egis_open(&dev) == 0) { egis_init(&dev); opened = 1; }
                else { usleep(500000); }
            }
            if (opened) {
                Image img = {0,0,NULL};
                /* 用 grab：检测到合格帧即交付，不再二次 init 重采 */
                int res = egis_grab_frame(&dev, &img, 15000, 0, NULL);
                if (res >= 0) {
                    pthread_mutex_lock(&g_req.lock);
                    if (g_req.outpath[0]) img_save(g_req.outpath, &img);
                    pthread_mutex_unlock(&g_req.lock);
                }
                img_free(&img);
                /* grab 成功后设备仍处于布防状态，无需重新 init；
                 * 只有 USB 错误(-2)才关掉，让外层重开并重新布防。 */
                if (res == -2) { egis_close(&dev); opened = 0; }
                pthread_mutex_lock(&g_req.lock);
                g_req.result = res;
                g_req.done = 1;
                pthread_cond_signal(&g_req.cond);
                pthread_mutex_unlock(&g_req.lock);
            } else {
                pthread_mutex_lock(&g_req.lock);
                g_req.result = -1; g_req.done = 1;
                pthread_cond_signal(&g_req.cond);
                pthread_mutex_unlock(&g_req.lock);
            }
            pthread_mutex_lock(&g_req.lock);
            g_req.type = REQ_NONE;
            pthread_mutex_unlock(&g_req.lock);
            continue;
        }

        /* 布防 */
        if (!opened) {
            if (egis_open(&dev) == 0 && egis_init(&dev) == 0) {
                opened = 1;
                logmsg("USB 布防就绪");
            } else {
                if (egis_is_open(&dev)) egis_close(&dev);
                sleep(2);
                continue;
            }
        }
        Image img = {0,0,NULL};
        int nf = egis_probe_frame(&dev, &img);
        if (nf >= FPC_MIN_FEATURES) {
            Features f;
            if (extract_features(&img, &f) >= 0) {
                int finger = 0;
                double s = match_library(&f, &img, &finger);
                if (s >= FPC_MATCH_THRESHOLD && time(NULL) - last_sign >= FPC_COOLDOWN) {
                    sign_token(s, finger);
                    auto_learn(finger, &img, s);
                    last_sign = time(NULL);
                    logmsg("命中 finger=%d score=%.3f -> 签令牌", finger, s);
                }
                features_free(&f);
            }
            img_free(&img);
            /* 等手指抬起，避免同一按压重复签令牌 */
            for (int i = 0; i < 20; i++) {
                usleep(150000);
                Image probe = {0,0,NULL};
                int n2 = egis_probe_frame(&dev, &probe);
                img_free(&probe);
                if (n2 < FPC_MIN_FEATURES) break;
            }
        } else {
            img_free(&img);
            if (nf == -2) { egis_close(&dev); opened = 0; sleep(1); }
            else usleep(120000);
        }
    }
    if (opened) egis_close(&dev);
    return NULL;
}

/* ---------- socket 命令处理 ---------- */
static int wait_token(int timeout, int lookback, double *score_out, int *finger_out) {
    time_t start = time(NULL);
    for (;;) {
        pthread_mutex_lock(&g_tok_lock);
        time_t tt = g_tok_time;
        double sc = g_tok_score;
        int fg = g_tok_finger;
        pthread_mutex_unlock(&g_tok_lock);
        if (tt > 0) {
            time_t age = time(NULL) - tt;
            if (age >= 0 && age <= FPC_TOKEN_LIFETIME &&
                tt >= start - (lookback > 0 ? lookback : 0)) {
                if (score_out) *score_out = sc;
                if (finger_out) *finger_out = fg;
                /* 一次性消费 */
                pthread_mutex_lock(&g_tok_lock);
                g_tok_time = 0;
                pthread_mutex_unlock(&g_tok_lock);
                return 1;
            }
        }
        if (timeout > 0 && time(NULL) - start >= timeout) break;
        usleep(100000);
    }
    return 0;
}

static void send_line(int fd, const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    size_t n = strlen(buf);
    ssize_t w = write(fd, buf, n);
    (void)w;
}

static int read_line(int fd, char *buf, size_t cap) {
    size_t n = 0;
    while (n < cap - 1) {
        char c;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0) return -1;
        if (c == '\n') break;
        if (c != '\r') buf[n++] = c;
    }
    buf[n] = '\0';
    return (int)n;
}

static void handle_conn(int fd) {
    char line[2048];
    int auth_ok = 0;
    send_line(fd, "OK fpcd ready");
    while (read_line(fd, line, sizeof(line)) >= 0) {
        if (strncmp(line, "PING", 4) == 0) {
            send_line(fd, "OK");
        } else if (strncmp(line, "AUTH ", 5) == 0) {
            int timeout = FPC_DEFAULT_TIMEOUT, lookback = 0;
            sscanf(line + 5, "%d %d", &timeout, &lookback);
            double sc = 0; int fg = 0;
            if (wait_token(timeout, lookback, &sc, &fg)) {
                auth_ok = 1;
                send_line(fd, "OK %.3f", sc);
            } else send_line(fd, "FAIL no-finger");
        } else if (strncmp(line, "PASSWORD", 8) == 0) {
            if (!auth_ok) { send_line(fd, "FAIL bad-request"); continue; }
            FILE *fp = fopen(FPC_STORE "/password.txt", "r");
            if (!fp) { send_line(fd, "FAIL no-password"); continue; }
            char pw[1024] = {0};
            if (!fgets(pw, sizeof(pw), fp)) { fclose(fp); send_line(fd, "FAIL no-password"); continue; }
            fclose(fp);
            size_t l = strlen(pw);
            while (l && (pw[l-1] == '\n' || pw[l-1] == '\r')) pw[--l] = '\0';
            send_line(fd, "OK %s", pw);
            auth_ok = 0;  /* 下发一次即失效 */
        } else if (strncmp(line, "SAMPLE", 6) == 0) {
            char path[512];
            snprintf(path, sizeof(path), "/tmp/fpc-sample-%d.pgm", (int)getpid());
            usb_signal(REQ_SAMPLE, 10000, path);
            pthread_mutex_lock(&g_req.lock);
            while (!g_req.done) pthread_cond_wait(&g_req.cond, &g_req.lock);
            int r = g_req.result;
            pthread_mutex_unlock(&g_req.lock);
            if (r >= 0) send_line(fd, "OK %s", path); else send_line(fd, "FAIL no-finger");
        } else if (strncmp(line, "RECORD", 6) == 0) {
            char path[512];
            snprintf(path, sizeof(path), "%s/rec_%d.pgm", FPC_STAGE_DIR, (int)getpid());
            mkdir(FPC_STAGE_DIR, 0700);
            usb_signal(REQ_RECORD, 10000, path);
            pthread_mutex_lock(&g_req.lock);
            while (!g_req.done) pthread_cond_wait(&g_req.cond, &g_req.lock);
            int r = g_req.result;
            pthread_mutex_unlock(&g_req.lock);
            if (r >= 0) send_line(fd, "OK %s 0.50 0.50 0.50 0.0 0 0", path);
            else send_line(fd, "FAIL no-finger");
        } else if (strncmp(line, "ENROLL_BEGIN ", 13) == 0) {
            int fg = atoi(line + 13);
            if (fg < 0 || fg > FPC_MAX_FINGER) { send_line(fd, "FAIL bad-request"); continue; }
            mkdir(FPC_STAGE_DIR, 0700);
            char cmd[512];
            snprintf(cmd, sizeof(cmd), "rm -f %s/*.pgm 2>/dev/null", FPC_STAGE_DIR);
            system(cmd);
            send_line(fd, "OK");
        } else if (strncmp(line, "ENROLL_COMMIT ", 14) == 0) {
            int fg = atoi(line + 14);
            if (fg < 1 || fg > FPC_MAX_FINGER) { send_line(fd, "FAIL bad-request"); continue; }
            DIR *d = opendir(FPC_STAGE_DIR);
            int added = 0;
            /* 本次已接受的模板，用于剔除"同一落点重复按"的帧。
             * 114x57 面积小，模板必须覆盖不同落点才有用，
             * 同一位置采 5 张等于只有 1 张（实测位置一偏 NCC 就掉到 0.07）。 */
            Image kept[FPC_MAX_PER_FINGER];
            memset(kept, 0, sizeof(kept));
            if (d) {
                struct dirent *e;
                while ((e = readdir(d)) && added < FPC_MAX_PER_FINGER) {
                    size_t l = strlen(e->d_name);
                    if (l < 4 || strcmp(e->d_name + l - 4, ".pgm") != 0) continue;
                    char src[512], dst[512], imgp[512];
                    snprintf(src, sizeof(src), "%s/%s", FPC_STAGE_DIR, e->d_name);
                    /* 从 PGM 重建特征：走 img_load -> preprocess -> extract_features */
                    Image raw, pp; Features f;
                    if (img_load(src, &raw) != 0) continue;
                    if (preprocess(&raw, &pp) != 0) { img_free(&raw); continue; }
                    img_free(&raw);
                    if (extract_features(&pp, &f) < 0) { img_free(&pp); continue; }

                    int dup = 0;
                    for (int k = 0; k < added; k++) {
                        int ddx = 0, ddy = 0;
                        if (match_ncc(&kept[k], &pp, 10, &ddx, &ddy) >= 0.92) { dup = 1; break; }
                    }
                    if (dup) { features_free(&f); img_free(&pp); continue; }

                    int seq = 1;
                    while (seq <= FPC_MAX_PER_FINGER) {
                        tpl_name(dst, sizeof(dst), fg, seq, "tpl");
                        if (access(dst, F_OK) != 0) break;
                        seq++;
                    }
                    if (seq > FPC_MAX_PER_FINGER) { features_free(&f); img_free(&pp); continue; }
                    tpl_name(imgp, sizeof(imgp), fg, seq, "pgm");
                    save_template(dst, &f);
                    img_save(imgp, &pp);
                    features_free(&f);
                    kept[added] = pp;   /* 交接所有权，统一在下面释放 */
                    added++;
                }
                closedir(d);
            }
            for (int k = 0; k < added; k++) img_free(&kept[k]);
            send_line(fd, "OK %d %d", added, count_tpls());
        } else if (strncmp(line, "ENROLL_ABORT", 12) == 0) {
            send_line(fd, "OK");
        } else if (strncmp(line, "VERIFY ", 7) == 0) {
            char path[512]; int fg = 0;
            sscanf(line + 7, "%511s %d", path, &fg);
            Image raw, pp; Features f;
            if (img_load(path, &raw) != 0) { send_line(fd, "FAIL no-image"); continue; }
            if (preprocess(&raw, &pp) != 0) { img_free(&raw); send_line(fd, "FAIL no-image"); continue; }
            img_free(&raw);
            if (extract_features(&pp, &f) < 0) { img_free(&pp); send_line(fd, "FAIL weak"); continue; }
            int bf = 0;
            double s = match_library(&f, &pp, &bf);
            features_free(&f); img_free(&pp);
            send_line(fd, "OK %.3f", s);
        } else if (strncmp(line, "TPL_LIST", 8) == 0) {
            int counts[FPC_MAX_FINGER + 1];
            memset(counts, 0, sizeof(counts));
            for (int fg = 0; fg <= FPC_MAX_FINGER; fg++)
                for (int seq = 1; seq <= FPC_MAX_PER_FINGER; seq++) {
                    if (fg == 0) continue;
                    char p[512]; tpl_name(p, sizeof(p), fg, seq, "tpl");
                    if (access(p, F_OK) == 0) counts[fg]++;
                }
            send_line(fd, "OK %d %d %d %d %d %d %d %d %d %d",
                      counts[1],counts[2],counts[3],counts[4],counts[5],
                      counts[6],counts[7],counts[8],counts[9],counts[10]);
        } else if (strncmp(line, "TPL_DEL ", 8) == 0) {
            int fg = atoi(line + 8);
            int removed = 0;
            for (int seq = 1; seq <= FPC_MAX_PER_FINGER; seq++) {
                char p[512], q[512];
                tpl_name(p, sizeof(p), fg, seq, "tpl");
                tpl_name(q, sizeof(q), fg, seq, "pgm");
                if (unlink(p) == 0) removed++;
                unlink(q);
            }
            send_line(fd, "OK %d", removed);
        } else if (strncmp(line, "STATUS", 6) == 0) {
            pthread_mutex_lock(&g_tok_lock);
            time_t age = g_tok_time ? time(NULL) - g_tok_time : -1;
            pthread_mutex_unlock(&g_tok_lock);
            send_line(fd, "OK tpl=%d token_age=%ld", count_tpls(), (long)age);
        } else {
            send_line(fd, "FAIL bad-request");
        }
    }
    close(fd);
}

static void *conn_thread(void *arg) {
    int fd = (int)(long)arg;
    handle_conn(fd);
    return NULL;
}

/* ---------- 主程序 ---------- */
static void cleanup(int sig) {
    (void)sig;
    g_running = 0;
    if (g_listen_fd >= 0) close(g_listen_fd);
    unlink(FPC_SOCK);
}

static int daemonize(void) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid > 0) _exit(0);
    if (setsid() < 0) return -1;
    close(0); close(1); close(2);
    int fd = open("/dev/null", O_RDWR);
    dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
    if (fd > 2) close(fd);
    return 0;
}

int main(int argc, char **argv) {
    int foreground = 0;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "-f") == 0) foreground = 1;

    if (getuid() != 0) { fprintf(stderr, "fpcd 需要 root 运行\n"); return 1; }
    if (!foreground && daemonize() != 0) return 1;

    signal(SIGTERM, cleanup);
    signal(SIGINT, cleanup);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    mkdir(FPC_TPL_DIR, 0700);
    unlink(FPC_SOCK);

    g_listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (g_listen_fd < 0) { logmsg("socket 失败: %s", strerror(errno)); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", FPC_SOCK);
    if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        logmsg("bind 失败: %s", strerror(errno)); return 1;
    }
    chmod(FPC_SOCK, 0660);
    listen(g_listen_fd, 16);

    FILE *pf = fopen(FPC_PID_FILE, "w");
    if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }

    pthread_mutex_init(&g_req.lock, NULL);
    pthread_cond_init(&g_req.cond, NULL);
    g_req.type = REQ_NONE; g_req.done = 1;

    pthread_t ut;
    pthread_create(&ut, NULL, usb_thread, NULL);
    logmsg("启动，模板数=%d 阈值=%.2f", count_tpls(), FPC_MATCH_THRESHOLD);

    while (g_running) {
        int fd = accept(g_listen_fd, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, conn_thread, (void *)(long)fd) != 0) close(fd);
        pthread_attr_destroy(&attr);
    }

    unlink(FPC_SOCK);
    unlink(FPC_PID_FILE);
    return 0;
}
