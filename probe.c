/*
 * egis0570 probe - 只读探测
 * 目标: 确认 macOS 用户态能否打开 EgisTec 1c7a:0570 的接口、拿到端点
 * 不做任何写操作，不向设备发取图命令
 * 编译: clang -framework IOKit -framework CoreFoundation probe.c -o probe
 */
#include <stdio.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>

#define VID 0x1c7a
#define PID 0x0570

static void print_err(const char *what, IOReturn r) {
    printf("  [FAIL] %s -> IOReturn 0x%08x\n", what, r);
}

int main(void) {
    printf("EgisTec 0570 只读探测 (VID=%04x PID=%04x)\n\n", VID, PID);

    CFMutableDictionaryRef matching = IOServiceMatching(kIOUSBDeviceClassName);
    io_iterator_t iter;
    IOReturn r = IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter);
    if (r != kIOReturnSuccess) { print_err("IOServiceGetMatchingServices", r); return 1; }

    io_service_t dev = IO_OBJECT_NULL;
    io_service_t obj;
    while ((obj = IOIteratorNext(iter))) {
        CFNumberRef v = IORegistryEntryCreateCFProperty(obj, CFSTR("idVendor"), kCFAllocatorDefault, 0);
        CFNumberRef p = IORegistryEntryCreateCFProperty(obj, CFSTR("idProduct"), kCFAllocatorDefault, 0);
        int vv = 0, pp = 0;
        if (v) { CFNumberGetValue(v, kCFNumberIntType, &vv); CFRelease(v); }
        if (p) { CFNumberGetValue(p, kCFNumberIntType, &pp); CFRelease(p); }
        if (vv == VID && pp == PID) { dev = obj; break; }
        IOObjectRelease(obj);
    }
    IOObjectRelease(iter);

    if (!dev) { printf("  [FAIL] 未找到 VID/PID 匹配的设备\n"); return 1; }
    printf("  [OK] 找到设备对象\n");

    IOCFPlugInInterface **plug = NULL;
    SInt32 score;
    r = IOCreatePlugInInterfaceForService(dev, kIOUSBDeviceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &plug, &score);
    IOObjectRelease(dev);
    if (r != kIOReturnSuccess) { print_err("IOCreatePlugInInterfaceForService(device)", r); return 1; }

    IOUSBDeviceInterface245 **di = NULL;
    r = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID245), (void **)&di);
    (*plug)->Release(plug);
    if (r != kIOReturnSuccess) { print_err("QueryInterface(device245)", r); return 1; }
    printf("  [OK] 拿到 device interface\n");

    UInt8 devClass = 0;
    (*di)->GetDeviceClass(di, &devClass);
    printf("        设备类: class=%02x\n", devClass);

    IOUSBFindInterfaceRequest req;
    req.bInterfaceClass = kIOUSBFindInterfaceDontCare;
    req.bInterfaceSubClass = kIOUSBFindInterfaceDontCare;
    req.bInterfaceProtocol = kIOUSBFindInterfaceDontCare;
    req.bAlternateSetting = kIOUSBFindInterfaceDontCare;
    io_iterator_t intfIter;
    r = (*di)->CreateInterfaceIterator(di, &req, &intfIter);
    if (r != kIOReturnSuccess) { print_err("CreateInterfaceIterator", r); return 1; }

    io_service_t intfService = IOIteratorNext(intfIter);
    IOObjectRelease(intfIter);
    if (!intfService) { printf("  [FAIL] 无接口对象\n"); return 1; }
    printf("  [OK] 找到接口对象\n");

    IOCFPlugInInterface **iplug = NULL;
    r = IOCreatePlugInInterfaceForService(intfService, kIOUSBInterfaceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &iplug, &score);
    IOObjectRelease(intfService);
    if (r != kIOReturnSuccess) { print_err("IOCreatePlugInInterfaceForService(interface)", r); return 1; }

    IOUSBInterfaceInterface245 **ii = NULL;
    r = (*iplug)->QueryInterface(iplug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID245), (void **)&ii);
    (*iplug)->Release(iplug);
    if (r != kIOReturnSuccess) { print_err("QueryInterface(interface245)", r); return 1; }
    printf("  [OK] 拿到 interface interface\n");

    r = (*ii)->USBInterfaceOpen(ii);
    if (r != kIOReturnSuccess) { print_err("Open(interface) —— 可能被系统占用", r); return 1; }
    printf("  [OK] 接口打开成功 (用户态可独占)\n");

    UInt8 intfClass = 0, intfSub = 0, intfProto = 0;
    (*ii)->GetInterfaceClass(ii, &intfClass);
    (*ii)->GetInterfaceSubClass(ii, &intfSub);
    (*ii)->GetInterfaceProtocol(ii, &intfProto);
    printf("        接口类: class=%02x sub=%02x proto=%02x\n", intfClass, intfSub, intfProto);

    UInt8 n = 0;
    (*ii)->GetNumEndpoints(ii, &n);
    printf("  [OK] 端点数: %d\n", n);
    for (UInt8 i = 1; i <= n; i++) {
        UInt8 dir = 0, num = 0, xfer = 0, interval = 0;
        UInt16 maxp = 0;
        r = (*ii)->GetPipeProperties(ii, i, &dir, &num, &xfer, &maxp, &interval);
        if (r == kIOReturnSuccess) {
            // xfer: 0=control 1=isoch 2=bulk 3=interrupt
            const char *xs = xfer==0?"control":xfer==1?"isoch":xfer==2?"bulk":"interrupt";
            printf("        pipe[%d] addr=%02x (%s) type=%s(%d) maxPkt=%u\n",
                   i, num | (dir?0x80:0), dir?"IN":"OUT", xs, xfer, maxp);
        } else {
            print_err("GetPipeProperties", r);
        }
    }

    // pipeRef 与端点序号对应，逐个打印状态
    printf("\n  Pipe 状态:\n");
    for (UInt8 i = 1; i <= n; i++) {
        printf("        pipe[%d] status=0x%08x\n", i, (*ii)->GetPipeStatus(ii, i));
    }

    (*ii)->USBInterfaceClose(ii);
    (*ii)->Release(ii);
    (*di)->Release(di);
    printf("\n探测完成：用户态访问链路通，可以进入下一步取图验证。\n");
    return 0;
}
