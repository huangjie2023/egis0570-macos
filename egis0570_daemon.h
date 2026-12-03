/*
 * egis0570_daemon.h
 *
 * EgisTec 1c7a:0570 采集后端，供 hack-touch-id 的 client / daemon 调用。
 * 形状照 upek_daemon.h：只有一个真正的公开入口，
 * egis0570_daemon.c 自己的 main() 用 EGIS0570_STANDALONE_TEST 关掉，
 * 链接进 client 时不会撞 main()。
 *
 * 跟其它传感器一致的分工：调用者负责 libusb_init / open / claim interface 0，
 * 这里只做本传感器特有的 init 握手和取图。
 */
#ifndef __EGIS0570_DAEMON_H
#define __EGIS0570_DAEMON_H

#include <libusb.h>
#include <stdbool.h>

/* 传感器原生尺寸。按压式小面积传感器，不是滑动式，
 * 所以没有高度自适应那一套——每次就是固定 114x57。 */
#define EGIS0570_VID     0x1c7a
#define EGIS0570_PID     0x0570

#define EGIS0570_IMG_W   114
#define EGIS0570_IMG_H   57

/* 一次按压采集：init 序列 -> 两轮 repeat 取图 -> 挑对比度最好的一帧。
 * 返回 malloc 的 8bit 灰度缓冲（调用者 free），
 * EGIS0570_IMG_W 宽，*out_height 行高，失败返回 NULL。 */
unsigned char *egis0570_capture_fingerprint_image(libusb_device_handle *handle,
                                                  int *out_height);

/* 布防：发一遍 init 序列，让传感器进入可反复取图的状态。
 * 守护进程启动时调一次，之后用 wait_for_finger 轮询即可。返回 0 成功。 */
int egis0570_arm(libusb_device_handle *handle);

/* 布防等待：反复发取图序列，把第一张"连续两帧都合格"的图直接交出去。
 * 前提是已经 arm 过（只发 repeat，不重发 init），开销小（实测 68ms/次）。
 *
 * 为什么由它交图、而不是再调 capture：这颗传感器按压式、边沿触发，
 * init 之后必须来一次新的按压才出图；手指已经按着不动时重新 init
 * 只会拿到空帧。所以检测到就交付，不要二次采集。
 * 返回 0 = 拿到可用图（*out_frame 由调用者 free），-1 = 超时。 */
int egis0570_wait_for_finger_frame(libusb_device_handle *handle, int timeout_ms,
                                   unsigned char **out_frame);

/* 只要成败的兼容接口。 */
int egis0570_wait_for_finger(libusb_device_handle *handle, int timeout_ms);

/* 设备开关与在位检测，形状与 upek_daemon.h 一致。 */
int  egis0570_open_device(void);
void egis0570_close_device(void);
bool egis0570_sensor_is_present(void);

/* 上一帧的宽度（固定 114，保留这个函数是为了跟其它后端同形）。 */
int  egis0570_image_width(void);

#endif /* __EGIS0570_DAEMON_H */
