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
#define EGIS_EP_IN      0x03    /* bulk IN  0x83 */
#define EGIS_EP_OUT     0x04    /* bulk OUT 0x04 */

/* 手指判据门限：平均梯度能量。空帧实测约 4.3，有效按压 10 以上。 */
#define EGIS_FINGER_GRAD_MIN   7.0
/* 削顶上限：>=250 的像素占比超过此值视为过曝，脊线已糊，拒绝。 */
#define EGIS_CLIP_MAX_PCT      5.0

typedef struct {
    void *iface;          /* IOUSBInterfaceInterface245 ** */
    void *deviface;       /* IOUSBDeviceInterface245 ** */
    int   armed;          /* 已发过 init，后续只需 repeat 即可出图 */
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

/*
 * 等待并抓取一张合格帧（守护进程与录入都该用这个，不要用 capture_touch）。
 *
 * 与 capture_touch 的区别：只在未布防时发一次 init，之后一直用 repeat 轮询，
 * 把「通过质量闸门的那一帧」直接交付为成品，不再二次 init 重采。
 * 原因：这颗传感器是按压式边沿触发，init 之后必须有一次新的按压才出图；
 * 手指已经按着不动时重发 init 只能拿到空帧（本机实测复现）。
 *
 * 质量闸门：平均梯度能量 >= EGIS_FINGER_GRAD_MIN 且削顶像素 < EGIS_CLIP_MAX_PCT。
 * 返回特征数(>=0)成功；-1 超时未检测到合格帧；-2 USB 错误（调用者需重新 open）。
 */
int  egis_grab_frame(EgisDev *d, Image *out, int timeout_ms, int verbose,
                     const char *save_path);

/* 平均梯度能量，用于判断画面里到底有没有脊线。 */
double egis_grad_energy(const unsigned char *p, int w, int h);

#endif
