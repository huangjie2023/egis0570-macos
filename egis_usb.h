/*
 * egis_usb.h - EgisTec 0570 USB 采集层 (macOS IOKit, 零第三方依赖)
 * 供 fpcd 守护进程与工具共用；所有 USB 操作在持有者线程内串行。
 */
#ifndef EGIS_USB_H
#define EGIS_USB_H

#include "fpsift.h"

#define EGIS_VID        0x1c7a
#define EGIS_PID        0x0570
#define EGIS_IMG_W      114
#define EGIS_IMG_H      57
#define EGIS_PACKET_LEN 32512

typedef struct {
    void *iface;          /* IOUSBInterfaceInterface245 ** */
    void *deviface;       /* IOUSBDeviceInterface245 ** */
} EgisDev;

/* 打开/关闭设备。同一时刻只允许一个持有者打开接口。 */
int  egis_open(EgisDev *d);
void egis_close(EgisDev *d);
int  egis_is_open(const EgisDev *d);

/* 发送一次完整 init 命令组（布防前调用一次，之后 probe 只发 repeat）。 */
int  egis_init(EgisDev *d);

/*
 * 采集一次按压：发 init 命令组 + 5 轮 repeat，返回特征最多的预处理帧。
 * 成功后 out 为已预处理的图像（调用者负责 img_free），返回特征数(>=0)；
 * 无手指/无特征返回 -1。verbose>0 时打印每帧特征数。
 */
int  egis_capture_touch(EgisDev *d, Image *out, int verbose, const char *save_path);

/*
 * 布防轮询：只发 4 条 repeat 命令（不发 init），取最后一帧。
 * 返回特征数(>=0)表示检测到手指并可匹配；-1 表示空帧/无手指；-2 表示 USB 错误。
 */
int  egis_probe_frame(EgisDev *d, Image *out);

#endif
