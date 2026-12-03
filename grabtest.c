/*
 * grabtest.c - 不装 daemon、不要 sudo 的抓帧链路验证
 *
 * 用途：确认 egis_grab_frame() 的「布防一次 + 边沿触发 + 质量闸门」
 * 在真实按压下能稳定出图，并当场做两两比对（无需 enroll）。
 *
 * 用法:
 *   ./grabtest 3        # 按 3 次，存到 samples/grab/
 *   ./grabtest 3 15000  # 指定每次等待毫秒
 *
 * 判读：同一手指、落点相近的两次，NCC 应在 0.70 以上。
 * 落点偏了会掉到 0.1 左右——那是 114x57 面积太小的固有特性，不是采集坏了。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "egis_usb.h"

#define OUTDIR "samples/grab"

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 3;
    int wait_ms = argc > 2 ? atoi(argv[2]) : 15000;
    if (rounds <= 0) rounds = 1;

    mkdir("samples", 0755);
    mkdir(OUTDIR, 0755);
    system("rm -f " OUTDIR "/*.pgm 2>/dev/null");

    EgisDev d;
    memset(&d, 0, sizeof(d));
    if (egis_open(&d) != 0) {
        fprintf(stderr, "打不开设备 1c7a:0570（被占用或未插好）\n");
        return 1;
    }
    printf("设备已打开（管道按端点地址解析完成）\n");

    Image imgs[16];
    int saved = 0, tries = 0;
    memset(imgs, 0, sizeof(imgs));

    for (int i = 0; i < rounds && i < 16; i++) {
        printf("\n[%d/%d] 请按压传感器，保持约 1 秒后抬起\n", i + 1, rounds);
        fflush(stdout);

        Image img = {0, 0, NULL};
        int nf = egis_grab_frame(&d, &img, wait_ms, 0, NULL);
        if (nf < 0) {
            printf("      × %s\n", nf == -1 ? "超时，没检测到合格帧" : "USB 错误");
            if (nf == -2) { egis_close(&d); if (egis_open(&d) != 0) break; }
            if (++tries > rounds * 4) { printf("重试次数用尽，提前结束\n"); break; }
            i--;   /* 这一轮不算，再给一次机会 */
            continue;
        }

        /* 质量指标：在预处理图上看梯度，只作展示 */
        double g = egis_grad_energy(img.p, img.w, img.h);
        printf("      ✓ 特征=%d  尺寸=%dx%d  梯度=%.2f\n", nf, img.w, img.h, g);

        char path[128];
        snprintf(path, sizeof(path), OUTDIR "/grab_%02d.pgm", i);
        img_save(path, &img);
        imgs[saved++] = img;
    }

    egis_close(&d);

    if (saved < 2) {
        printf("\n样本不足（%d 张），没法做比对\n", saved);
        return saved > 0 ? 0 : 1;
    }

    printf("\n=== 两两自比对（同一手指应 >= 0.70）===\n");
    for (int a = 0; a < saved; a++) {
        for (int b = a + 1; b < saved; b++) {
            int dx = 0, dy = 0;
            double ncc = match_ncc(&imgs[a], &imgs[b], 12, &dx, &dy);
            Features fa, fb;
            int inl = -1;
            if (extract_features(&imgs[a], &fa) == 0) {
                if (extract_features(&imgs[b], &fb) == 0) {
                    inl = match_features(&fa, &fb);
                    features_free(&fb);
                }
                features_free(&fa);
            }
            printf("  grab_%02d vs grab_%02d  内点=%-3d NCC=%.3f  位移=%+d,%+d\n",
                   a, b, inl, ncc, dx, dy);
        }
    }

    for (int k = 0; k < saved; k++) img_free(&imgs[k]);
    printf("\n样本已存到 %s/\n", OUTDIR);
    return 0;
}
