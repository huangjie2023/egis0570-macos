# egis0570-macos

EgisTec `1c7a:0570` 指纹传感器取图验证工具，面向 macOS / 黑苹果。

**零第三方依赖**：只用系统自带的 IOKit (IOUSBLib)，不需要 Homebrew、libusb 或 pkg-config。

## 背景

在 Acer SF514-54GT（Ice Lake，macOS 26）上实测：恢复 USB 映射里的 HS05 端口后，指纹传感器正常枚举。macOS 没有这颗芯片的驱动，但用户态可以通过 IOKit 直接访问接口、发送厂商私有命令取图。

端点地址（本机实测，与 [tmullender/egis-eh570](https://github.com/tmullender/egis-eh570) 逆向结果一致）：

- IN：`0x83`（pipe 1）
- OUT：`0x04`（pipe 2）
- 单次取证返回 32512 字节 = 5 张 114×57 灰度图

## 工具

| 文件 | 作用 |
| --- | --- |
| `probe.c` | 只读探测：确认设备枚举、接口可打开、端点属性。不向设备发命令 |
| `capture.c` | 取图：发送初始化+采集命令，输出 PGM 灰度图到 `out/` |
| `enroll.c` + `fpsift.c` | 注册/匹配验证工具（已支持现场采集与离线比对） |
| `fpcd.c` + `egis_usb.c` | 认证守护进程：常驻布防、令牌签发、模板管理 |
| `fpcenroll.c` | 通过 socket 操作 fpcd 的录入/验证客户端（daemon 独占设备后必须用它） |
| `pam_fpc.c` | PAM 模块：sudo 指纹免密 |
| `FpcUnlock.m` | 锁屏代理：AX 检测 + CGEvent 代填密码 |

### 采集层的两个硬坑（已修）

1. **管道号不能写死**。这颗传感器两次枚举的端点顺序会变：本机遇到过
   `pipe1=IN(0x83) / pipe2=OUT(0x04)`，与常见的 `1=OUT / 2=IN` 相反。
   写死会导致 `WritePipeTO` 返回 `0xe00002c2`（kIOReturnBadArgument）。
   现在 `egis_open()` 按端点地址解析，存进 `EgisPriv.pipe_in/pipe_out`。
2. **不能二次 init 重采**。按压式边沿触发：`init` 之后要一次**新的按压**才出图，
   手指按着不动时重发 init 只能拿到空帧（实测复现）。
   `egis_grab_frame()` 只在未布防时 init 一次，之后纯 repeat 轮询，
   把通过质量闸门的那一帧直接交付。

质量闸门为**平均梯度能量 ≥ 7.0 且削顶像素 < 5%**。空帧梯度实测 4.3，
有效按压 10–14；过曝帧（`max=254` 大面积）梯度高但脊线糊，必须拒。

## 完整认证栈（用户态，不装 kext）

参考小米 `iicto/Xiaomi-Pro-15-2021-AMD-Hackintosh` 的 `enhancements_fingerprint` 架构，
为 EgisTec `1c7a:0570` 实现的用户态旁路方案。见下方「认证栈」章节。

## 本地编译

```bash
clang -O2 -framework IOKit -framework CoreFoundation probe.c -o probe
clang -O2 -framework IOKit -framework CoreFoundation capture.c -o capture
```

## 使用

```bash
# 1. 先探测，确认接口能独占打开
./probe

# 2. 取图——运行时把手指按在传感器上，否则只有背景帧
mkdir -p out
./capture 1

# 3. 结果在 out/*.pgm，可用任何 PGM/PGM 查看器打开，或转 PNG
```

`capture` 会打印每张图的 `mean/min/max/range`：`range > 40` 通常表示采到了指纹脊线；空按时约 `mean=116 / range≈100` 的均匀背景（本机实测值，仅供参考，以实际图像为准）。

## GitHub Actions 编译

workflow 固定用 `macos-15-intel` runner：

- GitHub 的 `macos-13` Intel 镜像已于 2025-12-04 退役
- `macos-15-intel` 是目前唯一可用的 x86_64 macOS 镜像（可用至 2027-08）
- 黑苹果是 x86_64，用 arm64 runner（macos-14/15/26 默认）编出的二进制**无法运行**

触发方式：push 到 `main` 或在 Actions 页面手动 `Run workflow`。产物 `egis0570-macos-x86_64.tar.gz` 在 Artifacts 里下载。

## 认证栈

**能力边界**：这是用户态旁路，不是真正的 Touch ID。能做到 sudo 免密、锁屏解锁、系统认证框代填；
做不到 Apple Pay / 钥匙串弹窗 / 第三方 App 的 Touch ID 验证（那些走 LocalAuthentication + Secure Enclave，
黑苹果无 SE，任何项目都过不去）。开机登录窗解锁在本实现里预留了 `--loginwindow` 参数，
前提是**未开启 FileVault**；开启 FileVault 后卡在预启动固件阶段，用户态代码没有机会运行。

**架构**（USB 线程独占设备常驻布防，socket 线程只收发文本，绝不碰 USB）：

```
传感器 1c7a:0570 ─► fpcd USB 线程(布防+匹配) ─► 令牌 ─┬─► pam_fpc.so (sudo)
                                                     └─► FpcUnlock (锁屏 AX+CGEvent)
模板库: /private/var/db/egis0570/store/tpl/  (AES-256 sparsebundle)
协议:   /var/run/fpcd.sock  (root:wheel 660, 逐行文本)
```

**编译**：

```bash
./build-stack.sh       # 产物在 build/，全部 x86_64，adhoc 签名
```

**部署**（默认只装文件与 LaunchDaemon，不改 `/etc/pam.d`）：

```bash
sudo ./install-stack.sh
# 按提示录入指纹、验证
# sudo 指纹需你确认后手动加一行到 /etc/pam.d/sudo_local（脚本会打印命令）
```

**卸载**：`sudo ./uninstall-stack.sh`（默认保留模板与密码）。

**关键设计**：
- 一次性令牌：布防命中后签发，PAM 只查令牌、`AUTH` 通过即返回，模块**拿不到明文密码**。
- `PASSWORD` 命令只在**同一条连接刚通过 AUTH** 后有效，防止未认证取密码。
- sudo 等待期间关 ECHO，用 `FIONREAD` 检测敲键；用户一开始输密码立刻 `PAM_IGNORE` 让位，字符留在缓冲区不丢。
- 综合得分 = 0.45×RANSAC 内点归一化 + 0.55×NCC；阈值 `0.60` 是**保守初值，必须用异指样本标定**。
- 兼容旧 `enroll` 工具只存 `.tpl` 的情况（降级为纯 RANSAC 评分）。

## 已知边界

- 这颗传感器是小图按压式（约覆盖 15% 指纹面积），NBIS 细节点匹配无效，所以走 Shi-Tomasi+RANSAC+NCC
- **匹配阈值 0.60 未经异指样本标定**，上线前必须采本人 3 次 + 未录入手指 1 次做门限测试
- TCC 辅助功能授权绑 cdhash：重新编译 FpcUnlock 后需在 系统设置 > 隐私与安全 > 辅助功能 重新勾选
- 协议来自公开逆向资料，仅用于个人设备研究
- 源码默认不修改任何 EFI / config.plist / 系统文件；PAM 那一行需用户确认后手动添加

## 许可

协议逆向参考 `tmullender/egis-eh570`（GPL）；本项目代码按 GPL-3.0 发布。

## Enrollment + matching verification tool (`enroll`)

Zero-dependency (pure C, libm only) Shi-Tomasi keypoint + 128-dim descriptor matcher
plus translation-search normalized cross correlation (NCC). Ported the decision
logic from `keno2003/libfprint-egis0570` (ratio test + RANSAC geometric consensus).

```
./enroll live-enroll <name> [touches]   # enroll from live touches (default 3), saves tpl_<name>.tpl
./enroll live-verify <name> [touches]   # verify against template
./enroll img-enroll  <name> <pgm...>    # enroll from existing PGM captures
./enroll img-verify  <name> <pgm...>    # verify existing captures
./enroll compare <a.pgm> <b.pgm>        # compare two captures
./enroll info <pgm|tpl>                 # feature info
```

Score interpretation (empirical on this sensor, small 114x57 press-type image):
- RANSAC inliers: same-touch frames ~8-9, identical image = feature count (115)
- NCC: same finger >0.7, different finger expected <0.4

**Note:** thresholds need real different-finger samples to finalize. This matcher
is for feasibility verification; it is NOT a system-level Touch ID replacement
(no Secure Enclave, no FileVault pre-boot unlock).
