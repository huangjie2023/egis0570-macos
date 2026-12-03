/*
 * egis_usb.c - EgisTec 0570 USB 采集层实现
 * 协议来源: tmullender/egis-eh570 (GPL), 端点 0x83 IN / 0x04 OUT 已在本机实测。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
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
};
#define PRIV(d) ((struct EgisPriv *)((d)->iface))

static int send_one(IOUSBInterfaceInterface245 **intf, const unsigned char cmd[3],
                    unsigned char *buf) {
    unsigned char msg[7];
    memcpy(msg, EGIS, 4);
    memcpy(msg + 4, cmd, 3);
    IOReturn r = (*intf)->WritePipeTO(intf, 1, msg, 7, 500, 1000); /* OUT ep 0x04 */
    if (r != kIOReturnSuccess) return -1;
    UInt32 n = EGIS_PACKET_LEN;
    r = (*intf)->ReadPipeTO(intf, 2, buf, &n, 500, 2000);           /* IN  ep 0x83 */
    if (r != kIOReturnSuccess) return -1;
    return (int)n;
}

int egis_open(EgisDev *d) {
    d->iface = NULL; d->deviface = NULL;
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
    d->iface = NULL; d->deviface = NULL;
}

int egis_is_open(const EgisDev *d) { return d->iface != NULL; }

int egis_init(EgisDev *d) {
    if (!egis_is_open(d)) return -1;
    IOUSBInterfaceInterface245 **intf = PRIV(d)->iface;
    unsigned char buf[EGIS_PACKET_LEN];
    int last = -1;
    for (size_t i = 0; i < sizeof(init_cmds)/sizeof(init_cmds[0]); i++)
        last = send_one(intf, init_cmds[i], buf);
    return last >= EGIS_IMG_W * EGIS_IMG_H ? 0 : -1;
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
    IOUSBInterfaceInterface245 **intf = PRIV(d)->iface;
    unsigned char buf[EGIS_PACKET_LEN];
    int last = 0;
    for (size_t i = 0; i < sizeof(init_cmds)/sizeof(init_cmds[0]); i++)
        last = send_one(intf, init_cmds[i], buf);
    if (last < EGIS_IMG_W * EGIS_IMG_H) return -1;

    int best_n = -1;
    for (int round = 0; round < 2; round++) {
        int n = 0;
        for (size_t i = 0; i < sizeof(repeat_cmds)/sizeof(repeat_cmds[0]); i++)
            n = send_one(intf, repeat_cmds[i], buf);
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
    IOUSBInterfaceInterface245 **intf = PRIV(d)->iface;
    unsigned char buf[EGIS_PACKET_LEN];
    int n = 0;
    for (size_t i = 0; i < sizeof(repeat_cmds)/sizeof(repeat_cmds[0]); i++) {
        n = send_one(intf, repeat_cmds[i], buf);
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
