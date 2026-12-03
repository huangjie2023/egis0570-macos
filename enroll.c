/*
 * enroll - EgisTec 0570 指纹注册/匹配验证工具 (macOS 原生 IOKit, 零第三方依赖)
 *
 * 模式:
 *   ./enroll live-enroll <name> [touches]   现场注册: 多次按压采图, 取特征最多的帧, 存模板
 *   ./enroll live-verify <name> [touches]   现场验证: 采图与模板比对, 输出 RANSAC 内点数/分数
 *   ./enroll img-enroll <name> <pgm...>     离线注册: 从现有 PGM 图建模板(自测用)
 *   ./enroll img-verify <name> <pgm...>     离线验证: 从 PGM 比对模板(自测用)
 *   ./enroll compare <a.pgm> <b.pgm>        离线比对两张图, 输出内点数(自测用)
 *   ./enroll info <img.pgm | tpl.tpl>       打印特征数/关键点信息
 *
 * 判读: RANSAC 内点数 = 几何一致的匹配特征数。参考 libfprint-egis0570 用
 *       MATCH_THRESHOLD=12 作为双向最小内点数阈值。同指应明显高于异指。
 *
 * 编译: clang -O2 -framework IOKit -framework CoreFoundation enroll.c fpsift.c -lm -o enroll
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include "fpsift.h"

#define VID 0x1c7a
#define PID 0x0570
#define PIPE_IN  1   /* 0x83 */
#define PIPE_OUT 2   /* 0x04 */
#define IMG_W 114
#define IMG_H 57
#define OUT_LEN 32512

static const unsigned char EGIS[4] = {0x45,0x47,0x49,0x53};
static const unsigned char init_cmds[][3] = {
    {0x01,0x0d,0x00},{0x01,0x0e,0x00},{0x01,0x02,0x1f},{0x01,0x05,0x08},{0x01,0x03,0xff},
    {0x01,0x10,0x00},{0x01,0x11,0x38},{0x01,0x12,0x00},{0x01,0x13,0x71},
    {0x01,0x20,0x41},{0x01,0x58,0x41},{0x01,0x21,0x09},{0x01,0x57,0x09},
    {0x01,0x22,0x02},{0x01,0x56,0x02},{0x01,0x23,0x01},{0x01,0x55,0x01},
    {0x01,0x24,0x00},{0x01,0x54,0x00},{0x01,0x25,0x00},{0x01,0x53,0x00},
    {0x01,0x15,0x00},{0x01,0x16,0x41},{0x01,0x09,0x0a},{0x01,0x14,0x00},
    {0x01,0x02,0x0f},{0x01,0x03,0x80},{0x00,0x02,0x80},
    {0x01,0x02,0x2f},{0x06,0x00,0xfe}
};
static const unsigned char repeat_cmds[][3] = {
    {0x01,0x02,0x0f},{0x00,0x02,0x0f},{0x01,0x02,0x2f},{0x06,0x00,0xfe}
};

static IOUSBInterfaceInterface245 **g_intf = NULL;

/* ---------- USB ---------- */
static int open_device(void) {
    CFMutableDictionaryRef matching = IOServiceMatching(kIOUSBDeviceClassName);
    io_iterator_t iter;
    IOReturn r = IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter);
    if (r) { printf("枚举失败 0x%08x\n", r); return -1; }
    io_service_t dev = IO_OBJECT_NULL, obj;
    while ((obj = IOIteratorNext(iter))) {
        CFNumberRef v = IORegistryEntryCreateCFProperty(obj, CFSTR("idVendor"), kCFAllocatorDefault, 0);
        CFNumberRef p = IORegistryEntryCreateCFProperty(obj, CFSTR("idProduct"), kCFAllocatorDefault, 0);
        int vv=0, pp=0;
        if (v) { CFNumberGetValue(v, kCFNumberIntType, &vv); CFRelease(v); }
        if (p) { CFNumberGetValue(p, kCFNumberIntType, &pp); CFRelease(p); }
        if (vv==VID && pp==PID) { dev=obj; break; }
        IOObjectRelease(obj);
    }
    IOObjectRelease(iter);
    if (!dev) { printf("未找到指纹设备 (VID=%04x PID=%04x)\n", VID, PID); return -1; }

    IOCFPlugInInterface **plug=NULL; SInt32 score;
    r = IOCreatePlugInInterfaceForService(dev, kIOUSBDeviceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &plug, &score);
    IOObjectRelease(dev);
    if (r) { printf("device plug 失败 0x%08x\n", r); return -1; }
    IOUSBDeviceInterface245 **di=NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID245), (void**)&di);
    (*plug)->Release(plug);

    IOUSBFindInterfaceRequest req = {kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
                                     kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare};
    io_iterator_t ii; r = (*di)->CreateInterfaceIterator(di, &req, &ii);
    io_service_t is = IOIteratorNext(ii); IOObjectRelease(ii);
    IOCFPlugInInterface **iplug=NULL;
    r = IOCreatePlugInInterfaceForService(is, kIOUSBInterfaceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &iplug, &score);
    IOObjectRelease(is);
    IOUSBInterfaceInterface245 **iface=NULL;
    (*iplug)->QueryInterface(iplug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID245), (void**)&iface);
    (*iplug)->Release(iplug);
    r = (*iface)->USBInterfaceOpen(iface);
    if (r) { printf("接口打开失败 0x%08x\n", r); return -1; }
    g_intf = iface;
    return 0;
}

static int send_one(const unsigned char cmd[3], unsigned char *buf) {
    unsigned char msg[7];
    memcpy(msg, EGIS, 4); memcpy(msg+4, cmd, 3);
    IOReturn r = (*g_intf)->WritePipeTO(g_intf, PIPE_OUT, msg, 7, 500, 1000);
    if (r != kIOReturnSuccess) return -1;
    UInt32 n = OUT_LEN;
    r = (*g_intf)->ReadPipeTO(g_intf, PIPE_IN, buf, &n, 500, 2000);
    if (r != kIOReturnSuccess) return -1;
    return (int)n;
}

static void close_device(void) {
    if (g_intf) { (*g_intf)->USBInterfaceClose(g_intf); (*g_intf)->Release(g_intf); g_intf=NULL; }
}

/* 采集一次按压: 返回特征最多的那帧图像(13 帧 = init 末帧 + 5x2 repeat), 存到 out 返回特征数 */
static int capture_touch(Image *best_img, int verbose, const char *save_path) {
    unsigned char buf[OUT_LEN];
    int last = 0;
    for (size_t i=0; i<sizeof(init_cmds)/sizeof(init_cmds[0]); i++) last = send_one(init_cmds[i], buf);
    if (last < IMG_W*IMG_H) return -1;

    /* 用 5 个采集帧, 各自预处理+提特征, 取特征最多的帧 */
    Image raw = {IMG_W, IMG_H, NULL}; raw.p = (uint8_t *)buf;
    int best_n = -1;
    Image best_pp = {0,0,NULL};
    for (int k=1; k<=5; k++) {
        int n = 0;
        for (size_t i=0; i<sizeof(repeat_cmds)/sizeof(repeat_cmds[0]); i++) n = send_one(repeat_cmds[i], buf);
        if (n < IMG_W*IMG_H) continue;
        Image pp;
        if (preprocess(&raw, &pp) != 0) continue;
        Features f;
        if (extract_features(&pp, &f) < 0) { img_free(&pp); continue; }
        if (verbose) printf("    帧%d: 特征=%d\n", k, f.n);
        if (f.n > best_n) {
            best_n = f.n;
            img_free(&best_pp);
            best_pp = pp;
            /* 注意: 这里 pp.p 转给 best_pp, 避免重复 free */
        } else {
            img_free(&pp);
        }
        features_free(&f);
        usleep(150000);
    }
    if (best_n < 0) { img_free(&best_pp); return -1; }
    if (save_path) { Image rawview = best_pp; img_save(save_path, &rawview); }
    *best_img = best_pp;
    return best_n;
}

/* ---------- 辅助: 从 PGM 提取特征 ---------- */
static int feat_from_pgm(const char *path, Image *pp_out, Features *f) {
    Image raw;
    if (img_load(path, &raw) != 0) { printf("无法读取 %s\n", path); return -1; }
    if (raw.w != IMG_W || raw.h != IMG_H) {
        printf("%s: 尺寸 %dx%d, 期望 %dx%d\n", path, raw.w, raw.h, IMG_W, IMG_H);
        img_free(&raw); return -1;
    }
    if (preprocess(&raw, pp_out) != 0) { img_free(&raw); return -1; }
    img_free(&raw);
    if (extract_features(pp_out, f) < 0) { printf("%s: 特征不足\n", path); return -1; }
    return 0;
}

static const char *tpl_path(const char *name) {
    static char buf[512];
    snprintf(buf, sizeof(buf), "tpl_%s.tpl", name);
    return buf;
}

/* ---------- 主程序 ---------- */
int main(int argc, char **argv) {
    if (argc < 2) {
        printf("用法:\n"
               "  enroll live-enroll <name> [touches]   现场注册(默认3次按压)\n"
               "  enroll live-verify <name> [touches]   现场验证(默认1次按压)\n"
               "  enroll img-enroll <name> <pgm...>     从PGM建模板\n"
               "  enroll img-verify <name> <pgm...>     从PGM比对模板\n"
               "  enroll compare <a.pgm> <b.pgm>       比对两图\n"
               "  enroll info <pgm|tpl>                查看特征信息\n");
        return 1;
    }
    const char *mode = argv[1];

    /* compare: 两图比对 */
    if (strcmp(mode, "debug") == 0 && argc >= 4) {
        /* 打印 ratio test 通过数 + 各种 RANSAC 阈值下的内点数 */
        extern int debug_match(const Features*, const Features*, double px);
        Image pp1,pp2; Features f1,f2;
        feat_from_pgm(argv[2],&pp1,&f1); feat_from_pgm(argv[3],&pp2,&f2);
        printf("特征: A=%d B=%d\n", f1.n, f2.n);
        double px[] = {3,5,8,12,20};
        for(int i=0;i<5;i++) printf("  RANSAC阈值 %.0fpx: 内点=%d\n", px[i], debug_match(&f1,&f2,px[i]));
        return 0;
    }
    if (strcmp(mode, "compare") == 0 && argc >= 4) {
        Image pp1, pp2; Features f1, f2;
        if (feat_from_pgm(argv[2], &pp1, &f1) != 0) return 1;
        if (feat_from_pgm(argv[3], &pp2, &f2) != 0) { features_free(&f1); img_free(&pp1); return 1; }
        int score = match_features(&f1, &f2);
        int bdx=0, bdy=0;
        double ncc = match_ncc(&pp1, &pp2, 12, &bdx, &bdy);
        printf("图像A: %s 特征=%d\n图像B: %s 特征=%d\n", argv[2], f1.n, argv[3], f2.n);
        printf("特征匹配 RANSAC 内点 = %d  (实测阈值: 同按压帧约8-9, 同图115)\n", score);
        printf("NCC 平移互相关 = %.3f (最佳平移 dx=%d dy=%d)  (同指应>0.7, 异指应<0.4)\n", ncc, bdx, bdy);
        printf("综合判读: %s\n", (ncc>0.7 || score>=12) ? "同指可能性高" : (ncc>0.5 || score>=6) ? "临界,需更多样本" : "不同指/不匹配");
        features_free(&f1); features_free(&f2); img_free(&pp1); img_free(&pp2);
        return 0;
    }

    /* info */
    if (strcmp(mode, "info") == 0 && argc >= 3) {
        const char *p = argv[2];
        /* 尝试当模板读 */
        Features f;
        if (load_template(p, &f) == 0) {
            printf("%s: 模板, 特征数=%d\n", p, f.n);
            if (f.n > 0) printf("  首关键点 (%.1f,%.1f) sigma=%.2f angle=%.2f\n", f.k[0].x, f.k[0].y, f.k[0].sigma, f.k[0].angle);
            features_free(&f); return 0;
        }
        Image pp;
        if (feat_from_pgm(p, &pp, &f) != 0) return 1;
        printf("%s: 图像 %dx%d -> 预处理 %dx%d, 特征数=%d\n", p, IMG_W, IMG_H, pp.w, pp.h, f.n);
        features_free(&f); img_free(&pp); return 0;
    }

    /* img-enroll: 从多张PGM建模板, 取特征最多的帧 */
    if (strcmp(mode, "img-enroll") == 0 && argc >= 4) {
        Features best; best.n = 0; best.k = NULL;
        Image best_pp = {0,0,NULL};
        for (int i = 3; i < argc; i++) {
            Image pp; Features f;
            if (feat_from_pgm(argv[i], &pp, &f) != 0) continue;
            printf("  %s: 特征=%d\n", argv[i], f.n);
            if (f.n > best.n) {
                features_free(&best); img_free(&best_pp);
                best = f; best_pp = pp;
            } else { features_free(&f); img_free(&pp); }
        }
        if (best.n == 0) { printf("没有可用图像\n"); return 1; }
        const char *tp = tpl_path(argv[2]);
        if (save_template(tp, &best) != 0) { printf("保存模板失败\n"); return 1; }
        printf("注册完成: %s, 模板特征=%d\n", tp, best.n);
        features_free(&best); img_free(&best_pp); return 0;
    }

    /* img-verify */
    if (strcmp(mode, "img-verify") == 0 && argc >= 4) {
        Features tpl;
        if (load_template(tpl_path(argv[2]), &tpl) != 0) { printf("模板不存在: %s\n", tpl_path(argv[2])); return 1; }
        printf("模板: %s, 特征=%d\n", tpl_path(argv[2]), tpl.n);
        for (int i = 3; i < argc; i++) {
            Image pp; Features f;
            if (feat_from_pgm(argv[i], &pp, &f) != 0) continue;
            int s = match_features(&tpl, &f);
            printf("  %s: 特征=%d 匹配内点=%d  %s\n", argv[i], f.n, s,
                   s>=12?"同指":s>=6?"临界":"不同指");
            features_free(&f); img_free(&pp);
        }
        features_free(&tpl); return 0;
    }

    /* live-enroll / live-verify */
    if (strcmp(mode, "live-enroll") == 0 || strcmp(mode, "live-verify") == 0) {
        if (argc < 3) { printf("需要 name 参数\n"); return 1; }
        int touches = (argc >= 4) ? atoi(argv[3]) : (strcmp(mode,"live-enroll")==0 ? 3 : 1);
        if (touches < 1) touches = 1;
        if (open_device() != 0) return 1;
        printf("接口已打开\n");

        if (strcmp(mode, "live-enroll") == 0) {
            Features best; best.n=0; best.k=NULL;
            for (int t = 1; t <= touches; t++) {
                printf("=== 注册按压 %d/%d (请按住传感器) ===\n", t, touches);
                Image img;
                char sp[256]; snprintf(sp,sizeof(sp),"cap_%s_%02d.pgm", argv[2], t);
                int n = capture_touch(&img, 1, sp);
                if (n < 0) { printf("  采集失败/无特征, 跳过\n"); continue; }
                printf("  已保存 %s\n", sp);
                printf("  本次最佳帧特征=%d\n", n);
                Features f;
                if (extract_features(&img, &f) < 0) { img_free(&img); continue; }
                if (f.n > best.n) { features_free(&best); best = f; }
                else features_free(&f);
                img_free(&img);
                if (t < touches) { printf("  请抬起手指, 1.5秒后继续...\n"); sleep(2); }
            }
            close_device();
            if (best.n == 0) { printf("注册失败: 未采到有效特征\n"); return 1; }
            const char *tp = tpl_path(argv[2]);
            save_template(tp, &best);
            printf("注册完成: %s 特征=%d\n", tp, best.n);
            features_free(&best); return 0;
        } else {
            Features tpl;
            if (load_template(tpl_path(argv[2]), &tpl) != 0) { printf("模板不存在: %s\n", tpl_path(argv[2])); close_device(); return 1; }
            printf("模板: %s 特征=%d\n", tpl_path(argv[2]), tpl.n);
            for (int t = 1; t <= touches; t++) {
                printf("=== 验证按压 %d/%d (请按住传感器) ===\n", t, touches);
                Image img;
                char sp[256]; snprintf(sp,sizeof(sp),"cap_%s_v%02d.pgm", argv[2], t);
                int n = capture_touch(&img, 0, sp);
                if (n < 0) { printf("  采集失败/无特征\n"); continue; }
                Features f;
                if (extract_features(&img, &f) < 0) { img_free(&img); continue; }
                int s = match_features(&tpl, &f);
                printf("  验证结果: 特征=%d 匹配内点=%d  %s\n", f.n, s,
                       s>=12?"通过(同指)":s>=6?"临界":"拒绝(不同指)");
                features_free(&f); img_free(&img);
                if (t < touches) sleep(2);
            }
            close_device(); features_free(&tpl); return 0;
        }
    }

    printf("未知模式或参数不足: %s\n", mode);
    return 1;
}
