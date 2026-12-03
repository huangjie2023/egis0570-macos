/*
 * egis0570_daemon.c
 *
 * EgisTec 1c7a:0570 采集后端（libusb 版）。
 *
 * 协议来源：tmullender/egis-eh570（GPL）逆向结果，端点 0x04 OUT / 0x83 IN
 * 已在 Acer SF514-54GT 上实测。本文件是把原先 IOKit 独占打开的实现
 * （egis_usb.c）改成 libusb 版本，好接进 hack-touch-id：
 * 那边 client / daemon 统一走 libusb，由 libusb_claim_interface(0) 持有接口，
 * 再调各传感器的 capture 后端。IOKit 独占打开与 libusb 抢同一接口会互相打架，
 * 所以这一层必须换成 libusb。
 *
 * 单独测试：
 *   clang -DEGIS0570_STANDALONE_TEST egis0570_daemon.c \
 *         -I$PREFIX/include -L$PREFIX/lib -lusb-1.0 -o egis0570_test
 *   ./egis0570_test 5        # 按 5 次，写出 egis_00.pgm ... egis_04.pgm
 *
 * 协议要点：
 *   - 每条命令 7 字节：ASCII "EGIS" + 3 字节命令体，写到 OUT 0x04；
 *     随后从 IN 0x83 读回 32512 字节（= 5 帧 114x57 再带 22 字节尾巴）。
 *   - 布防序列 30 条，取图序列 4 条。取图序列可以反复发，每次读回一包。
 *   - 一包里第 0 帧（偏移 0）就是可用图像，这是实测结论；本文件另外把
 *     5 个候选偏移的对比度都算出来，verbose 时打印，方便日后确认包布局。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libusb.h>
#include "egis0570_daemon.h"

#define EGIS_OUT_EP           0x04    /* bulk OUT */
#define EGIS_IN_EP            0x83    /* bulk IN  */

#define EGIS_FRAME_SIZE       (EGIS0570_IMG_W * EGIS0570_IMG_H)   /* 6498 */
#define EGIS_PACKET_SIZE      32512
#define EGIS_FRAMES_PER_PKT   5

#define EGIS_CMD_TIMEOUT_MS   1000
#define EGIS_READ_TIMEOUT_MS  2000

static const unsigned char EGIS_MAGIC[4] = { 'E', 'G', 'I', 'S' };

/* 布防序列：30 条，每次开始采集前发一遍。 */
static const unsigned char egis_init_cmds[][3] = {
    {0x01,0x0d,0x00},{0x01,0x0e,0x00},{0x01,0x02,0x1f},{0x01,0x05,0x08},{0x01,0x03,0xff},
    {0x01,0x10,0x00},{0x01,0x11,0x38},{0x01,0x12,0x00},{0x01,0x13,0x71},
    {0x01,0x20,0x41},{0x01,0x58,0x41},{0x01,0x21,0x09},{0x01,0x57,0x09},
    {0x01,0x22,0x02},{0x01,0x56,0x02},{0x01,0x23,0x01},{0x01,0x55,0x01},
    {0x01,0x24,0x00},{0x01,0x54,0x00},{0x01,0x25,0x00},{0x01,0x53,0x00},
    {0x01,0x15,0x00},{0x01,0x16,0x41},{0x01,0x09,0x0a},{0x01,0x14,0x00},
    {0x01,0x02,0x0f},{0x01,0x03,0x80},{0x00,0x02,0x80},
    {0x01,0x02,0x2f},{0x06,0x00,0xfe}
};

/* 取图序列：4 条。init 之后可以反复发，每次读回一包。 */
static const unsigned char egis_repeat_cmds[][3] = {
    {0x01,0x02,0x0f},{0x00,0x02,0x0f},{0x01,0x02,0x2f},{0x06,0x00,0xfe}
};

#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* 单调时钟毫秒，跟本项目其它后端同形。 */
static long long egis_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* bulk 传输：遇到 PIPE（上一次运行残留的 stall）就清 halt 重试一次，
 * 与 vfs5011_daemon.c 的 bulk_transfer_with_pipe_retry 同一策略。 */
static int egis_bulk_with_pipe_retry(libusb_device_handle *handle, unsigned char endpoint,
                                     unsigned char *data, int size, int *transferred,
                                     unsigned int timeout) {
    int r = libusb_bulk_transfer(handle, endpoint, data, size, transferred, timeout);
    if (r == LIBUSB_ERROR_PIPE) {
        fprintf(stderr, "  (stall on endpoint 0x%02x, clearing halt and retrying)\n", endpoint);
        libusb_clear_halt(handle, endpoint);
        r = libusb_bulk_transfer(handle, endpoint, data, size, transferred, timeout);
    }
    return r;
}

/* 发一条 7 字节命令，读回一包。返回读到的字节数，失败 -1。 */
static int egis_send_cmd(libusb_device_handle *handle, const unsigned char cmd[3],
                         unsigned char *buf, int *out_len) {
    unsigned char msg[7];
    int transferred = 0;

    memcpy(msg, EGIS_MAGIC, 4);
    memcpy(msg + 4, cmd, 3);

    int r = egis_bulk_with_pipe_retry(handle, EGIS_OUT_EP, msg, (int)sizeof(msg),
                                      &transferred, EGIS_CMD_TIMEOUT_MS);
    if (r != 0) {
        fprintf(stderr, "  OUT 0x%02x failed: %s\n", EGIS_OUT_EP, libusb_error_name(r));
        return -1;
    }

    transferred = 0;
    r = egis_bulk_with_pipe_retry(handle, EGIS_IN_EP, buf, EGIS_PACKET_SIZE,
                                  &transferred, EGIS_READ_TIMEOUT_MS);
    if (r != 0) {
        fprintf(stderr, "  IN 0x%02x failed: %s\n", EGIS_IN_EP, libusb_error_name(r));
        return -1;
    }
    if (out_len) *out_len = transferred;
    return transferred;
}

/* 按顺序发一整组命令，返回最后一条读到的字节数。 */
static int egis_run_sequence(libusb_device_handle *handle,
                             const unsigned char seq[][3], int count,
                             unsigned char *buf) {
    int n = -1;
    for (int i = 0; i < count; i++) {
        n = egis_send_cmd(handle, seq[i], buf, NULL);
        if (n < 0) return -1;
    }
    return n;
}

/* 单帧标准差，用作"这一帧有多少脊线细节"的廉价判据。 */
static double frame_stddev(const unsigned char *p, int len) {
    if (!p || len <= 0) return 0.0;
    double sum = 0.0, sum2 = 0.0;
    for (int i = 0; i < len; i++) {
        double v = p[i];
        sum += v;
        sum2 += v * v;
    }
    double mean = sum / len;
    double var = sum2 / len - mean * mean;
    return var > 0 ? var : 0.0;
}

/* 平均梯度能量：脊线越清楚这个值越大，空帧（手指不在）只有 4 左右，
 * 有效按压实测在 10 以上。用来判断"手指到底在不在"，比方差可靠，
 * 因为空帧上那个固定的竖条纹会把方差抬高。 */
static double frame_grad_energy(const unsigned char *p, int w, int h) {
    long long tot = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w - 1; x++)
            tot += abs((int)p[y * w + x + 1] - (int)p[y * w + x]);
    for (int y = 0; y < h - 1; y++)
        for (int x = 0; x < w; x++)
            tot += abs((int)p[(y + 1) * w + x] - (int)p[y * w + x]);
    int n = h * (w - 1) + (h - 1) * w;
    return n > 0 ? (double)tot / n : 0.0;
}

#define EGIS_FINGER_GRAD_MIN  7.0   /* 低于此值视为空帧 */

/* 一帧能不能用：梯度够高（有脊线）+ 没有大面积削顶/死黑（过曝或没按实）。
 * 削顶判据很必要——实测有几张 max=254/min=0、mean 冲到 180 的过曝帧，
 * 梯度很高但脊线已经糊成一片，跟任何手指都只能比出 0.3 左右。 */
static int frame_is_good(const unsigned char *p, int w, int h, double *grad_out) {
    int total = w * h;
    long long sum = 0;
    int clip = 0;
    for (int i = 0; i < total; i++) {
        sum += p[i];
        if (p[i] >= 250 || p[i] <= 5) clip++;
    }
    double mean = (double)sum / total;
    double g = frame_grad_energy(p, w, h);
    if (grad_out) *grad_out = g;

    if (g < EGIS_FINGER_GRAD_MIN) return 0;            /* 空帧 */
    if ((long long)clip * 100 > (long long)total * 10) return 0;  /* 削顶超过 10% */
    if (mean < 30 || mean > 215) return 0;             /* 整体过曝或过暗 */
    return 1;
}

/* 布防等待：反复发 repeat 序列，把第一张"连续两帧都合格"的图直接交出去。
 *
 * 注意这里不再走 capture_fingerprint_image 重新 init。原因是实测出来的：
 * 这颗传感器按压式、边沿触发——init 之后必须来一次**新的**按压才会出图。
 * 如果手指已经按着不动，init 完再取就是一张空帧（本轮实测第 2 次就这样
 * 丢了：141ms 检测到手指，重采后拿到 grad=4.33 的空图）。
 * 所以谁检测到就谁交付，一次成功。 */
int egis0570_wait_for_finger_frame(libusb_device_handle *handle, int timeout_ms,
                                   unsigned char **out_frame) {
    if (!handle || !out_frame) return -1;
    *out_frame = NULL;

    unsigned char *pkt = malloc(EGIS_PACKET_SIZE);
    if (!pkt) return -1;

    long long deadline = egis_now_ms() + timeout_ms;
    int hits = 0, rc = -1;
    unsigned char *prev = malloc(EGIS_FRAME_SIZE);   /* 上一张合格的帧 */
    int prev_valid = 0;

    if (!prev) { free(pkt); return -1; }

    while (egis_now_ms() < deadline) {
        long long t_poll = egis_now_ms();
        int n = egis_run_sequence(handle, egis_repeat_cmds, ARRAY_LEN(egis_repeat_cmds), pkt);
        if (n >= EGIS_FRAME_SIZE) {
            double g = 0.0;
            int good = frame_is_good(pkt, EGIS0570_IMG_W, EGIS0570_IMG_H, &g);
            if (getenv("EGIS0570_DEBUG"))
                fprintf(stderr, "  [poll] grad=%.2f good=%d  %lldms\n",
                        g, good, egis_now_ms() - t_poll);
            if (good) {
                /* 记住这张：连续两帧都合格时，交出去的是前一张，
                 * 它的曝光已经稳定，比刚好触发的那张更可靠。 */
                unsigned char *cur = malloc(EGIS_FRAME_SIZE);
                if (cur) {
                    memcpy(cur, pkt, EGIS_FRAME_SIZE);
                    free(prev);
                    prev = cur;
                    prev_valid = 1;
                }
                if (++hits >= 2) { rc = 0; break; }
            } else {
                hits = 0;
                prev_valid = 0;
            }
        }
    }

    free(pkt);
    if (rc == 0 && prev_valid) {
        *out_frame = prev;
    } else {
        free(prev);
        *out_frame = NULL;
    }
    return rc;
}

/* 兼容旧接口：只要成败，不要图。 */
int egis0570_wait_for_finger(libusb_device_handle *handle, int timeout_ms) {
    unsigned char *p = NULL;
    int r = egis0570_wait_for_finger_frame(handle, timeout_ms, &p);
    free(p);
    return r;
}

/* ------------------------------------------------------------------ *
 * 公开入口：布防 / 等待手指 / 一次按压取图
 * ------------------------------------------------------------------ */

/* 传感器卡住时的复位恢复：清 halt -> reset -> 重新 claim。
 * 实测会卡住的场景是上一轮轮询没有收尾就退出，设备停在半条协议中间，
 * 之后 write 还能发、read 全部超时。复位一次即可完全恢复。 */
static int egis_recover(libusb_device_handle *handle) {
    fprintf(stderr, "  传感器无响应，复位设备重试...\n");
    libusb_clear_halt(handle, EGIS_IN_EP);
    libusb_clear_halt(handle, EGIS_OUT_EP);
    int r = libusb_reset_device(handle);
    if (r != 0 && r != LIBUSB_ERROR_NOT_FOUND) {
        fprintf(stderr, "  reset failed: %s\n", libusb_error_name(r));
        return -1;
    }
    usleep(500000);
    libusb_release_interface(handle, 0);
    for (int i = 0; i < 5; i++) {
        if (libusb_claim_interface(handle, 0) == 0) return 0;
        usleep(200000);
    }
    return -1;
}

/* 布防：把 30 条 init 命令发一遍，让传感器进入可反复取图的状态。
 * 之后 wait_for_finger 的轮询只需要发 4 条 repeat。 */
int egis0570_arm(libusb_device_handle *handle) {
    if (!handle) return -1;
    unsigned char *pkt = malloc(EGIS_PACKET_SIZE);
    if (!pkt) return -1;

    int n = egis_run_sequence(handle, egis_init_cmds, ARRAY_LEN(egis_init_cmds), pkt);
    if (n < EGIS_FRAME_SIZE && egis_recover(handle) == 0) {
        /* 复位后命令序列必须从头重发一遍 */
        n = egis_run_sequence(handle, egis_init_cmds, ARRAY_LEN(egis_init_cmds), pkt);
    }
    free(pkt);
    return n >= EGIS_FRAME_SIZE ? 0 : -1;
}

unsigned char *egis0570_capture_fingerprint_image(libusb_device_handle *handle,
                                                  int *out_height) {
    if (!handle || !out_height) return NULL;

    /* 1. 布防 */
    unsigned char *pkt = malloc(EGIS_PACKET_SIZE);
    if (!pkt) return NULL;
    if (egis0570_arm(handle) != 0) {
        fprintf(stderr, "  init sequence failed, sensor not ready\n");
        free(pkt);
        return NULL;
    }
    int n = 0;

    /* 2. 两轮取图，留最好的那帧（跟原先 IOKit 实现的轮数一致） */
    unsigned char *best = NULL;
    double best_score = -1.0;

    for (int round = 0; round < 2; round++) {
        n = egis_run_sequence(handle, egis_repeat_cmds, ARRAY_LEN(egis_repeat_cmds), pkt);
        if (n < EGIS_FRAME_SIZE) continue;

        /* 包布局诊断：5 个候选偏移的方差都算出来，
         * 真正选帧只认第 0 帧——那是实测可用的那个。 */
        for (int k = 0; k < EGIS_FRAMES_PER_PKT; k++) {
            int off = k * EGIS_FRAME_SIZE;
            if (off + EGIS_FRAME_SIZE > n) break;
            double sd = frame_stddev(pkt + off, EGIS_FRAME_SIZE);
            if (getenv("EGIS0570_DEBUG"))
                fprintf(stderr, "  [pkt] frame%d offset=%d var=%.1f\n", k, off, sd);
        }

        double sd0 = frame_stddev(pkt, EGIS_FRAME_SIZE);
        if (sd0 > best_score) {
            unsigned char *copy = malloc(EGIS_FRAME_SIZE);
            if (!copy) break;
            memcpy(copy, pkt, EGIS_FRAME_SIZE);
            free(best);
            best = copy;
            best_score = sd0;
        }
        if (best) usleep(150000);   /* 给传感器一点稳定时间，同原实现 */
    }

    free(pkt);

    if (!best) {
        fprintf(stderr, "  no usable frame (finger not on sensor?)\n");
        return NULL;
    }
    *out_height = EGIS0570_IMG_H;
    return best;
}

/* ------------------------------------------------------------------ *
 * 设备开关 / 在位检测（形状照 upek_daemon.h 与 vfs5011_daemon.c）
 * ------------------------------------------------------------------ */
static libusb_context      *g_ctx = NULL;
static libusb_device_handle *g_handle = NULL;

int egis0570_open_device(void) {
    if (libusb_init(&g_ctx) < 0) return -1;
    libusb_set_option(g_ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_NONE);

    /* 跟 vfs5011_daemon.c 一样：刚 close 过时 macOS 可能还没把这个设备
     * 交回可打开状态，open 会瞬时空返回，重试几次再判断。 */
    for (int i = 0; i < 5; i++) {
        g_handle = libusb_open_device_with_vid_pid(g_ctx, EGIS0570_VID, EGIS0570_PID);
        if (g_handle) break;
        usleep(300000);
    }
    if (!g_handle) {
        fprintf(stderr, "EgisTec 0570 not found\n");
        return -1;
    }

    /* 这颗传感器在 macOS 上没有驱动认领，但保险起见还是让 libusb
     * 在 claim 之前主动 detach 任何内核驱动。 */
    libusb_set_auto_detach_kernel_driver(g_handle, 1);

    if (libusb_claim_interface(g_handle, 0) == 0) return 0;

    for (int i = 0; i < 3; i++) {
        usleep(150000);
        if (libusb_claim_interface(g_handle, 0) == 0) return 0;
    }

    fprintf(stderr, "Claim failed, resetting device and retrying...\n");
    libusb_reset_device(g_handle);
    usleep(500000);
    if (libusb_claim_interface(g_handle, 0) != 0) {
        fprintf(stderr, "Claim failed again after reset\n");
        return -1;
    }
    return 0;
}

void egis0570_close_device(void) {
    if (g_handle) {
        /* 先把用到的端点清 halt，免得下一次运行继承这一次的 stall。 */
        libusb_clear_halt(g_handle, EGIS_IN_EP);
        libusb_clear_halt(g_handle, EGIS_OUT_EP);
        libusb_release_interface(g_handle, 0);
        libusb_close(g_handle);
        g_handle = NULL;
    }
    if (g_ctx) {
        libusb_exit(g_ctx);
        g_ctx = NULL;
    }
}

bool egis0570_sensor_is_present(void) {
    bool found = false;
    libusb_context *ctx = g_ctx;
    bool own_ctx = false;

    if (!ctx) {
        if (libusb_init(&ctx) < 0) return false;
        own_ctx = true;
    }

    libusb_device **list = NULL;
    ssize_t count = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < count && !found; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
        if (desc.idVendor == EGIS0570_VID && desc.idProduct == EGIS0570_PID) found = true;
    }
    if (count >= 0) libusb_free_device_list(list, 1);

    if (own_ctx) libusb_exit(ctx);
    return found;
}

int egis0570_image_width(void) { return EGIS0570_IMG_W; }

/* ------------------------------------------------------------------ *
 * 单独测试入口
 * ------------------------------------------------------------------ */
#ifdef EGIS0570_STANDALONE_TEST

static int write_pgm(const char *path, const unsigned char *px, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P5\n%d %d\n255\n", w, h);
    size_t wr = fwrite(px, 1, (size_t)w * h, f);
    fclose(f);
    return wr == (size_t)w * h ? 0 : -1;
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 1;
    int wait_ms = (argc > 2 ? atoi(argv[2]) : 15) * 1000;
    if (rounds <= 0) rounds = 1;
    if (wait_ms <= 0) wait_ms = 15000;

    printf("EgisTec 0570 libusb 取图验证, 轮数=%d, 每轮最多等 %ds\n", rounds, wait_ms / 1000);
    if (!egis0570_sensor_is_present()) {
        fprintf(stderr, "设备不在总线上（1c7a:0570）\n");
        return 1;
    }
    if (egis0570_open_device() != 0) return 1;
    printf("接口已打开（libusb claim interface 0），正在布防...\n");
    fflush(stdout);

    long long t_arm = egis_now_ms();
    if (egis0570_arm(g_handle) != 0) {
        fprintf(stderr, "布防失败\n");
        egis0570_close_device();
        return 1;
    }
    printf("布防完成 %lldms\n", egis_now_ms() - t_arm);

    int ok = 0;
    for (int i = 0; i < rounds; i++) {
        printf("=== 轮 %d/%d：请把手指按在传感器上 ===\n", i + 1, rounds);
        fflush(stdout);

        long long t0 = egis_now_ms();
        unsigned char *img = NULL;
        if (egis0570_wait_for_finger_frame(g_handle, wait_ms, &img) != 0 || !img) {
            printf("  超时：没有检测到可用的按压（画面太平或过曝）\n");
            continue;
        }
        long long dt = egis_now_ms() - t0;

        int height = EGIS0570_IMG_H;
        int mn = 255, mx = 0;
        long sum = 0;
        for (int p = 0; p < EGIS_FRAME_SIZE; p++) {
            if (img[p] < mn) mn = img[p];
            if (img[p] > mx) mx = img[p];
            sum += img[p];
        }
        printf("  取图成功: %dx%d, mean=%ld min=%d max=%d range=%d, grad=%.2f, %lldms\n",
               EGIS0570_IMG_W, height, sum / EGIS_FRAME_SIZE, mn, mx, mx - mn,
               frame_grad_energy(img, EGIS0570_IMG_W, height), dt);

        char path[64];
        snprintf(path, sizeof(path), "egis_%02d.pgm", i);
        if (write_pgm(path, img, EGIS0570_IMG_W, height) == 0) {
            printf("  已写出 %s\n", path);
            ok++;
        }
        free(img);
        usleep(300000);
    }

    egis0570_close_device();
    printf("完成: %d/%d 张\n", ok, rounds);
    return ok > 0 ? 0 : 1;
}

#endif /* EGIS0570_STANDALONE_TEST */
