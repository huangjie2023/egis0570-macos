/*
 * egis_usb.c - EgisTec 0570 USB 采集层实现
 * 协议来源: tmullender/egis-eh570 (GPL), 端点 0x83 IN / 0x04 OUT 已在本机实测。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include "egis_usb.h"

static const unsigned char EGIS[4] = {0x45,0x47,0x49,0x53}; /* "EGIS" */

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

struct EgisPriv {
    IOUSBInterfaceInterface245 **iface;
    IOUSBDeviceInterface245 **dev;
    /* 管道号必须按端点地址查出来，不能写死。
     * 本机实测这颗传感器两次枚举的端点顺序会变：
     * 有一次 pipe1=IN(0x83)、pipe2=OUT(0x04)，与常见顺序相反。 */
    UInt8 pipe_in;    /* 0x83 */
    UInt8 pipe_out;   /* 0x04 */
};
#define PRIV(d) ((struct EgisPriv *)((d)->iface))

/* 毫秒时钟，只用于轮询超时判断。 */
static long long egis_now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* 平均梯度能量：脊线细节的廉价量化。空帧约 4.3，有效按压 10 以上。 */
double egis_grad_energy(const unsigned char *p, int w, int h) {
    if (!p || w < 2 || h < 2) return 0.0;
    double tot = 0.0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x + 1 < w; x++)
            tot += abs((int)p[y * w + x + 1] - (int)p[y * w + x]);
    for (int y = 0; y + 1 < h; y++)
        for (int x = 0; x < w; x++)
            tot += abs((int)p[(y + 1) * w + x] - (int)p[y * w + x]);
    long n = (long)h * (w - 1) + (long)(h - 1) * w;
    return n > 0 ? tot / (double)n : 0.0;
}

/* 削顶像素占比（%）。过曝帧梯度很高，但脊线已糊死，必须拒。 */
static double egis_clip_pct(const unsigned char *p, int len) {
    if (!p || len <= 0) return 0.0;
    int c = 0;
    for (int i = 0; i < len; i++) if (p[i] >= 250) c++;
    return (double)c * 100.0 / (double)len;
}

static int send_one(struct EgisPriv *p, const unsigned char cmd[3], unsigned char *buf) {
    unsigned char msg[7];
    memcpy(msg, EGIS, 4);
    memcpy(msg + 4, cmd, 3);
    IOReturn r = (*p->iface)->WritePipeTO(p->iface, p->pipe_out, msg, 7, 500, 1000);
    if (r != kIOReturnSuccess) {
        if (getenv("EGIS_DEBUG_USB"))
            fprintf(stderr, "[usb] write cmd %02x %02x pipe=%u err=0x%08x\n",
                    cmd[0], cmd[1], p->pipe_out, (unsigned)r);
        return -1;
    }
    UInt32 n = EGIS_PACKET_LEN;
    r = (*p->iface)->ReadPipeTO(p->iface, p->pipe_in, buf, &n, 500, 2000);
    if (r != kIOReturnSuccess) {
        if (getenv("EGIS_DEBUG_USB"))
            fprintf(stderr, "[usb] read cmd %02x %02x pipe=%u err=0x%08x n=%u\n",
                    cmd[0], cmd[1], p->pipe_in, (unsigned)r, (unsigned)n);
        return -1;
    }
    return (int)n;
}

int egis_open(EgisDev *d) {
    d->iface = NULL; d->deviface = NULL; d->armed = 0;
    struct EgisPriv *p = (struct EgisPriv *)calloc(1, sizeof(struct EgisPriv));
    if (!p) return -1;

    CFMutableDictionaryRef matching = IOServiceMatching(kIOUSBDeviceClassName);
    io_iterator_t iter;
    IOReturn r = IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter);
    if (r) { free(p); return -1; }

    io_service_t dev = IO_OBJECT_NULL, obj;
    while ((obj = IOIteratorNext(iter))) {
        CFNumberRef v = IORegistryEntryCreateCFProperty(obj, CFSTR("idVendor"), kCFAllocatorDefault, 0);
        CFNumberRef q = IORegistryEntryCreateCFProperty(obj, CFSTR("idProduct"), kCFAllocatorDefault, 0);
        int vv = 0, pp = 0;
        if (v) { CFNumberGetValue(v, kCFNumberIntType, &vv); CFRelease(v); }
        if (q) { CFNumberGetValue(q, kCFNumberIntType, &pp); CFRelease(q); }
        if (vv == EGIS_VID && pp == EGIS_PID) { dev = obj; break; }
        IOObjectRelease(obj);
    }
    IOObjectRelease(iter);
    if (!dev) { free(p); return -1; }

    IOCFPlugInInterface **plug = NULL; SInt32 score;
    r = IOCreatePlugInInterfaceForService(dev, kIOUSBDeviceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &plug, &score);
    IOObjectRelease(dev);
    if (r) { free(p); return -1; }
    IOUSBDeviceInterface245 **di = NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID245), (void **)&di);
    (*plug)->Release(plug);

    IOUSBFindInterfaceRequest req = {kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
                                     kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare};
    io_iterator_t ii; r = (*di)->CreateInterfaceIterator(di, &req, &ii);
    io_service_t is = IOIteratorNext(ii); IOObjectRelease(ii);
    IOCFPlugInInterface **iplug = NULL;
    r = IOCreatePlugInInterfaceForService(is, kIOUSBInterfaceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &iplug, &score);
    IOObjectRelease(is);
    if (r) { (*di)->Release(di); free(p); return -1; }
    IOUSBInterfaceInterface245 **iface = NULL;
    (*iplug)->QueryInterface(iplug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID245), (void **)&iface);
    (*iplug)->Release(iplug);
    r = (*iface)->USBInterfaceOpen(iface);
    if (r) { (*iface)->Release(iface); (*di)->Release(di); free(p); return -1; }

    /* 按端点地址解析管道号，不依赖枚举顺序 */
    UInt8 ne = 0, inum = 0, alt = 0;
    (*iface)->GetInterfaceNumber(iface, &inum);
    (*iface)->GetAlternateSetting(iface, &alt);
    (*iface)->GetNumEndpoints(iface, &ne);
    p->pipe_in = 0; p->pipe_out = 0;
    for (UInt8 pi = 1; pi <= ne; pi++) {
        UInt8 dir = 0, num = 0, tt = 0, iv = 0; UInt16 mps = 0;
        if ((*iface)->GetPipeProperties(iface, pi, &dir, &num, &tt, &mps, &iv) != kIOReturnSuccess)
            continue;
        if (getenv("EGIS_DEBUG_USB"))
            fprintf(stderr, "[usb] pipe %u dir=%s ep=0x%02x type=%u maxpkt=%u\n",
                    pi, dir ? "IN" : "OUT", num, tt, mps);
        if (dir && num == EGIS_EP_IN)  p->pipe_in = pi;
        if (!dir && num == EGIS_EP_OUT) p->pipe_out = pi;
    }
    if (!p->pipe_in || !p->pipe_out) {
        if (getenv("EGIS_DEBUG_USB"))
            fprintf(stderr, "[usb] 找不到端点 0x%02x/0x%02x（iface=%u alt=%u 共%u管道）\n",
                    EGIS_EP_IN, EGIS_EP_OUT, inum, alt, ne);
        (*iface)->USBInterfaceClose(iface);
        (*iface)->Release(iface);
        (*di)->Release(di);
        free(p);
        return -1;
    }

    p->iface = iface; p->dev = di;
    d->iface = (void *)p;
    d->deviface = (void *)di;
    return 0;
}

void egis_close(EgisDev *d) {
    if (!d->iface) return;
    struct EgisPriv *p = PRIV(d);
    if (p->iface) {
        (*p->iface)->USBInterfaceClose(p->iface);
        (*p->iface)->Release(p->iface);
    }
    if (p->dev) (*p->dev)->Release(p->dev);
    free(p);
    d->iface = NULL; d->deviface = NULL; d->armed = 0;
}

int egis_is_open(const EgisDev *d) { return d->iface != NULL; }

int egis_init(EgisDev *d) {
    if (!egis_is_open(d)) return -1;
    struct EgisPriv *pr = PRIV(d);
    unsigned char buf[EGIS_PACKET_LEN];
    int last = -1;
    for (size_t i = 0; i < sizeof(init_cmds)/sizeof(init_cmds[0]); i++)
        last = send_one(pr, init_cmds[i], buf);
    if (last >= EGIS_IMG_W * EGIS_IMG_H) { d->armed = 1; return 0; }
    d->armed = 0;
    return -1;
}

/* 从原始包里取最佳帧：5 帧各自预处理+提特征，取特征最多者 */
static int best_frame(unsigned char *buf, Image *out, int verbose, const char *save_path) {
    Image raw = {EGIS_IMG_W, EGIS_IMG_H, buf};
    int best_n = -1;
    Image best = {0, 0, NULL};
    for (int k = 0; k < 5; k++) {
        Image pp;
        if (preprocess(&raw, &pp) != 0) continue;
        Features f;
        if (extract_features(&pp, &f) < 0) { img_free(&pp); continue; }
        if (verbose) fprintf(stderr, "[egis] frame%d features=%d\n", k + 1, f.n);
        if (f.n > best_n) {
            img_free(&best); best = pp; best_n = f.n;
        } else {
            img_free(&pp);
        }
        features_free(&f);
        usleep(120000);
    }
    if (best_n < 0) { img_free(&best); return -1; }
    if (save_path) img_save(save_path, &best);
    *out = best;
    return best_n;
}

int egis_capture_touch(EgisDev *d, Image *out, int verbose, const char *save_path) {
    if (!egis_is_open(d)) return -1;
    struct EgisPriv *pr = PRIV(d);
    unsigned char buf[EGIS_PACKET_LEN];
    int last = 0;
    for (size_t i = 0; i < sizeof(init_cmds)/sizeof(init_cmds[0]); i++)
        last = send_one(pr, init_cmds[i], buf);
    if (last < EGIS_IMG_W * EGIS_IMG_H) return -1;

    int best_n = -1;
    for (int round = 0; round < 2; round++) {
        int n = 0;
        for (size_t i = 0; i < sizeof(repeat_cmds)/sizeof(repeat_cmds[0]); i++)
            n = send_one(pr, repeat_cmds[i], buf);
        if (n < EGIS_IMG_W * EGIS_IMG_H) continue;
        Image cand;
        int c = best_frame(buf, &cand, verbose, NULL);
        if (c > best_n) {
            img_free(out); *out = cand; best_n = c;
        } else img_free(&cand);
        if (best_n > 0) usleep(150000);
    }
    if (best_n > 0 && save_path) img_save(save_path, out);
    return best_n > 0 ? best_n : -1;
}

int egis_probe_frame(EgisDev *d, Image *out) {
    if (!egis_is_open(d)) return -2;
    struct EgisPriv *pr = PRIV(d);
    unsigned char buf[EGIS_PACKET_LEN];
    int n = 0;
    for (size_t i = 0; i < sizeof(repeat_cmds)/sizeof(repeat_cmds[0]); i++) {
        n = send_one(pr, repeat_cmds[i], buf);
        if (n < 0) return -2;
    }
    if (n < EGIS_IMG_W * EGIS_IMG_H) return -1;
    Image raw = {EGIS_IMG_W, EGIS_IMG_H, buf};
    if (preprocess(&raw, out) != 0) return -1;
    Features f;
    if (extract_features(out, &f) < 0) { img_free(out); return -1; }
    int nf = f.n;
    features_free(&f);
    return nf;
}

/*
 * 复位恢复：传感器被打断会停在协议半途，之后写正常、读全超时（实测复现）。
 * ResetDevice + 重新 USBInterfaceOpen 能完全救回。
 */
static int egis_recover(EgisDev *d) {
    struct EgisPriv *p = PRIV(d);
    if (!p || !p->iface) return -1;
    (*p->iface)->USBInterfaceClose(p->iface);
    if (p->dev) {
        IOReturn rr = (*p->dev)->ResetDevice(p->dev);
        if (rr != kIOReturnSuccess) { /* 复位失败也让重开试一次 */ }
    }
    usleep(300000);
    IOReturn r = (*p->iface)->USBInterfaceOpen(p->iface);
    d->armed = 0;
    return r == kIOReturnSuccess ? 0 : -1;
}

/*
 * 合格帧抓取：只在未布防时发一次 init，之后纯 repeat 轮询，
 * 把第一个通过质量闸门的帧直接交付。详见头文件注释。
 */
int egis_grab_frame(EgisDev *d, Image *out, int timeout_ms, int verbose,
                    const char *save_path) {
    if (!egis_is_open(d)) return -2;
    struct EgisPriv *pr = PRIV(d);
    unsigned char buf[EGIS_PACKET_LEN];
    int recovered = 0;

    if (!d->armed) {
        if (egis_init(d) != 0) {
            if (verbose) fprintf(stderr, "[egis] init 失败，复位设备重试\n");
            if (egis_recover(d) != 0 || egis_init(d) != 0) return -2;
        }
    }

    long long deadline = egis_now_ms() + (timeout_ms > 0 ? timeout_ms : 8000);
    while (egis_now_ms() < deadline) {
        int n = 0;
        for (size_t i = 0; i < sizeof(repeat_cmds)/sizeof(repeat_cmds[0]); i++) {
            n = send_one(pr, repeat_cmds[i], buf);
            if (n < 0) break;
        }
        if (n < EGIS_IMG_W * EGIS_IMG_H) {
            /* 设备被打断，先自愈一次；仍失败才交回调用方重开 */
            if (!recovered) {
                recovered = 1;
                if (verbose) fprintf(stderr, "[egis] 读失败，复位设备重试\n");
                if (egis_recover(d) == 0 && egis_init(d) == 0) continue;
            }
            d->armed = 0;
            return -2;
        }

        double g = egis_grad_energy(buf, EGIS_IMG_W, EGIS_IMG_H);
        double clip = egis_clip_pct(buf, EGIS_IMG_W * EGIS_IMG_H);
        if (verbose) fprintf(stderr, "[egis] poll grad=%.2f clip=%.1f%%\n", g, clip);

        if (g >= EGIS_FINGER_GRAD_MIN && clip < EGIS_CLIP_MAX_PCT) {
            Image raw = {EGIS_IMG_W, EGIS_IMG_H, buf};
            Image pp;
            if (preprocess(&raw, &pp) != 0) continue;
            Features f;
            if (extract_features(&pp, &f) < 0) { img_free(&pp); usleep(20000); continue; }
            int nf = f.n;
            features_free(&f);
            if (nf <= 0) { img_free(&pp); usleep(20000); continue; }
            if (save_path) img_save(save_path, &pp);
            *out = pp;
            return nf;
        }
        usleep(20000);   /* 20ms 一轮 ≈ 14Hz，见 libusb 版实测 */
    }
    return -1;
}
