/*
 * egis0570 capture - 取图验证 (macOS 原生 IOKit, 零第三方依赖)
 * 协议来源: tmullender/egis-eh570 demo.c (GPL), 端点地址已在本机实测一致
 *   IN ep=0x83 (pipe 1), OUT ep=0x04 (pipe 2)
 * 输出: out/ 目录下 PGM 灰度图 (114x57)
 * 编译: clang -framework IOKit -framework CoreFoundation capture.c -o capture
 * 用法: ./capture            (采集一轮: 1 次 init + 5 次 repeat)
 *       ./capture N          (采集 N 轮)
 * 注意: 需手指按压传感器才有指纹图；空按会得到背景帧。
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

#define VID 0x1c7a
#define PID 0x0570
#define PIPE_IN  1   /* addr 0x83 */
#define PIPE_OUT 2   /* addr 0x04 */

#define IMG_W 114
#define IMG_H 57
#define OUT_LEN 32512

static const unsigned char EGIS[4] = {0x45,0x47,0x49,0x53}; /* "EGIS" */

/* 7 字节命令: "EGIS" + 3 bytes */
static const unsigned char init_cmds[][3] = {
    {0x01,0x0d,0x00},{0x01,0x0e,0x00},{0x01,0x02,0x1f},{0x01,0x05,0x08},{0x01,0x03,0xff},
    {0x01,0x10,0x00},{0x01,0x11,0x38},{0x01,0x12,0x00},{0x01,0x13,0x71},
    {0x01,0x20,0x41},{0x01,0x58,0x41},{0x01,0x21,0x09},{0x01,0x57,0x09},
    {0x01,0x22,0x02},{0x01,0x56,0x02},{0x01,0x23,0x01},{0x01,0x55,0x01},
    {0x01,0x24,0x00},{0x01,0x54,0x00},{0x01,0x25,0x00},{0x01,0x53,0x00},
    {0x01,0x15,0x00},{0x01,0x16,0x41},{0x01,0x09,0x0a},{0x01,0x14,0x00},
    {0x01,0x02,0x0f},{0x01,0x03,0x80},
    {0x00,0x02,0x80},
    {0x01,0x02,0x2f},{0x06,0x00,0xfe}
};
static const unsigned char repeat_cmds[][3] = {
    {0x01,0x02,0x0f},{0x00,0x02,0x0f},{0x01,0x02,0x2f},{0x06,0x00,0xfe}
};

static IOUSBInterfaceInterface245 **g_intf = NULL;

static int send_one(const unsigned char cmd[3], unsigned char *buf) {
    unsigned char msg[7];
    memcpy(msg, EGIS, 4);
    memcpy(msg+4, cmd, 3);
    IOReturn r = (*g_intf)->WritePipeTO(g_intf, PIPE_OUT, msg, 7, 500, 1000);
    if (r != kIOReturnSuccess) { printf("  [ERR] OUT 0x%02x%02x%02x -> 0x%08x\n",cmd[0],cmd[1],cmd[2],r); return -1; }
    UInt32 n = OUT_LEN;
    r = (*g_intf)->ReadPipeTO(g_intf, PIPE_IN, buf, &n, 500, 2000);
    if (r != kIOReturnSuccess) { printf("  [ERR] IN -> 0x%08x (n=%u)\n",r,n); return -1; }
    return (int)n;
}

static void write_pgm(const char *path, const unsigned char *data) {
    FILE *fp = fopen(path, "w");
    if (!fp) { perror(path); return; }
    fprintf(fp, "P2\n%d %d\n255\n", IMG_W, IMG_H);
    int j = 0;
    for (int y = 0; y < IMG_H; y++) {
        for (int x = 0; x < IMG_W; x++, j++) fprintf(fp, "%d ", data[j]);
        fputc('\n', fp);
    }
    fclose(fp);
}

/* 打印图像的简单统计，判断是否真的采到指纹 */
static void stats(const unsigned char *data, int n) {
    if (n < IMG_W*IMG_H) { printf("    (数据不足 %d < %d)\n", n, IMG_W*IMG_H); return; }
    unsigned int sum=0, mn=255, mx=0;
    for (int i=0;i<IMG_W*IMG_H;i++){ unsigned char v=data[i]; sum+=v; if(v<mn)mn=v; if(v>mx)mx=v; }
    printf("    mean=%u min=%u max=%u range=%u %s\n", sum/(IMG_W*IMG_H), mn, mx, mx-mn,
           (mx-mn)>40 ? "<- 有指纹特征" : "<- 疑似空/背景帧");
}

int main(int argc, char **argv) {
    int rounds = (argc>1) ? atoi(argv[1]) : 1;
    if (rounds<1) rounds=1;
    printf("EgisTec 0570 取图验证, 轮数=%d (需手指按压传感器)\n\n", rounds);

    CFMutableDictionaryRef matching = IOServiceMatching(kIOUSBDeviceClassName);
    io_iterator_t iter;
    IOReturn r = IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter);
    if (r) { printf("枚举失败 0x%08x\n",r); return 1; }
    io_service_t dev=IO_OBJECT_NULL, obj;
    while ((obj=IOIteratorNext(iter))) {
        CFNumberRef v=IORegistryEntryCreateCFProperty(obj,CFSTR("idVendor"),kCFAllocatorDefault,0);
        CFNumberRef p=IORegistryEntryCreateCFProperty(obj,CFSTR("idProduct"),kCFAllocatorDefault,0);
        int vv=0,pp=0; if(v){CFNumberGetValue(v,kCFNumberIntType,&vv);CFRelease(v);} if(p){CFNumberGetValue(p,kCFNumberIntType,&pp);CFRelease(p);}
        if(vv==VID&&pp==PID){dev=obj;break;} IOObjectRelease(obj);
    }
    IOObjectRelease(iter);
    if(!dev){printf("未找到设备\n");return 1;}

    IOCFPlugInInterface **plug=NULL; SInt32 score;
    r=IOCreatePlugInInterfaceForService(dev,kIOUSBDeviceUserClientTypeID,kIOCFPlugInInterfaceID,&plug,&score);
    IOObjectRelease(dev);
    if(r){printf("device plug 失败 0x%08x\n",r);return 1;}
    IOUSBDeviceInterface245 **di=NULL;
    (*plug)->QueryInterface(plug,CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID245),(void**)&di);
    (*plug)->Release(plug);

    IOUSBFindInterfaceRequest req={kIOUSBFindInterfaceDontCare,kIOUSBFindInterfaceDontCare,kIOUSBFindInterfaceDontCare,kIOUSBFindInterfaceDontCare};
    io_iterator_t ii; r=(*di)->CreateInterfaceIterator(di,&req,&ii);
    io_service_t is=IOIteratorNext(ii); IOObjectRelease(ii);
    IOCFPlugInInterface **iplug=NULL;
    r=IOCreatePlugInInterfaceForService(is,kIOUSBInterfaceUserClientTypeID,kIOCFPlugInInterfaceID,&iplug,&score);
    IOObjectRelease(is);
    IOUSBInterfaceInterface245 **iface=NULL;
    (*iplug)->QueryInterface(iplug,CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID245),(void**)&iface);
    (*iplug)->Release(iplug);
    r=(*iface)->USBInterfaceOpen(iface);
    if(r){printf("接口打开失败 0x%08x (可能被占用)\n",r);return 1;}
    g_intf=iface;
    printf("接口已打开\n\n");

    mkdir("out", 0755);
    unsigned char buf[OUT_LEN];
    int total=0;
    for(int rd=0; rd<rounds; rd++) {
        printf("=== 轮 %d/%d ===\n", rd+1, rounds);
        printf("  init (%zu 条)...\n", sizeof(init_cmds)/sizeof(init_cmds[0]));
        int last=0;
        for(size_t i=0;i<sizeof(init_cmds)/sizeof(init_cmds[0]);i++) last=send_one(init_cmds[i],buf);
        printf("  init 末帧收到 %d 字节\n", last);

        for(int k=1;k<=5;k++) {
            printf("  采集 %d/5:\n", k);
            int n=0;
            for(size_t i=0;i<sizeof(repeat_cmds)/sizeof(repeat_cmds[0]);i++) n=send_one(repeat_cmds[i],buf);
            printf("    收到 %d 字节\n", n);
            if(n>=IMG_W*IMG_H) {
                char path[128];
                snprintf(path,sizeof(path),"out/r%02d_i%d.pgm",rd,k);
                write_pgm(path,buf);
                stats(buf,n);
                total++;
            }
            usleep(200000);
        }
    }
    (*iface)->USBInterfaceClose(iface);
    (*iface)->Release(iface);
    (*di)->Release(di);
    printf("\n完成：共写出 %d 张 PGM 到 ./out/\n", total);
    return 0;
}
