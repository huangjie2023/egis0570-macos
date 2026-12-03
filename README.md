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

## 已知边界

- 这颗传感器是小图按压式（约覆盖 15% 指纹面积），NBIS 细节点匹配无效；后续匹配要用 SIFT/OpenCV（参考 [keno2003/libfprint-egis0570](https://github.com/keno2003/libfprint-egis0570)）
- 本仓库只做**取图验证**，不含指纹注册/匹配/解锁集成
- 协议来自公开逆向资料，仅用于个人设备研究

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
