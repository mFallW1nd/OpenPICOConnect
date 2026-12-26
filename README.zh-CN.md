<p align="center">
  <img src="packaging/icons/openpico-connect.svg" width="84" height="84" alt="OpenPICOConnect Logo" />
</p>

<h1 align="center">OpenPICOConnect</h1>

<p align="center">
  <strong>专为 PICO Space Pro 打造的原生 Linux 客户端、串流守护进程与 SteamVR 驱动</strong><br />
  4K@90fps HDR10/AV1 桌面与 SteamVR PCVR 串流、内置 VRCFT 面捕 OSC、DP-VR 直连、PipeWire 双向音频与 Wayland Smart Type/跨屏反控 —— 100% 协议兼容头显原装 PICO 互联（v20.6.7 与 v10.6，同时兼容 PICO 4 Ultra / PICO 4 / PICO Neo3）。
</p>

<p align="center">
  <a href="README.md">English</a> | <strong>简体中文</strong> | <a href="llms.txt">llms.txt</a>
</p>

<p align="center">
  <a href="https://github.com/mFallW1nd/OpenPICOConnect/actions/workflows/ci.yml"><img src="https://github.com/mFallW1nd/OpenPICOConnect/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-Apache--2.0-blue.svg" alt="License: Apache-2.0" /></a>
  <img src="https://img.shields.io/badge/Platform-Linux%20(Wayland%20%2F%20X11)-2ea44f.svg" alt="Platform: Linux (Wayland / X11)" />
  <img src="https://img.shields.io/badge/Stack-C%2B%2B23%20%2B%20React%2018-00599C.svg" alt="Stack: C++23 + React 18" />
  <img src="https://img.shields.io/badge/Protocol-PICO%20Connect%20v20.6.7%20%2F%20v10.6-529DFF.svg" alt="Protocol: PICO Connect v20.6.7 / v10.6" />
  <img src="https://img.shields.io/badge/Packages-.deb%20%2F%20.rpm%20%2F%20Arch%20%2F%20Nix-282828.svg" alt="Packages: .deb / .rpm / Arch / Nix" />
  <img src="https://img.shields.io/badge/Tests-476%20Passing-08CB6D.svg" alt="Tests: 476 Passing" />
</p>

---

## 界面预览

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/assets/screenshots/connected-light.png" alt="OpenPICOConnect 已连接界面（浅色模式）" /><br />
      <sub><strong>已连接仪表盘（浅色）</strong> — 原生无边框 990×600 GTK3 + WebKitGTK 窗口</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/assets/screenshots/connected-dark.png" alt="OpenPICOConnect 已连接界面（深色模式）" /><br />
      <sub><strong>已连接仪表盘（深色）</strong> — 实时性能面板、头显/手柄电量与虚拟屏控制</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/assets/screenshots/auto-optimize-modal-light.png" alt="一键最佳配置弹窗" /><br />
      <sub><strong>一键最佳配置</strong> — 基于实测 GPU、显存、编码器、网络与头显型号智能推荐</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/assets/screenshots/settings-dropdown-light.png" alt="串流设置与分辨率预设" /><br />
      <sub><strong>串流设置与预设</strong> — 零第三方组件库依赖，全站 CSS 仅 35 KB</sub>
    </td>
  </tr>
</table>

<details>
<summary>查看等待连接界面截图</summary>
<p align="center">
  <img src="docs/assets/screenshots/connect-idle-light.png" width="720" alt="OpenPICOConnect 等待连接界面" />
</p>
</details>

---

## 为什么选择 OpenPICOConnect？

官方 PICO 互联（PICO Connect）目前仅支持 Windows 与 macOS。**OpenPICOConnect** 是以 **PICO Space Pro**（`swan`，`PICO Connect v20.6.7.8`）为核心真机目标、并同时兼容 **PICO 4 Ultra / PICO 4 / PICO Neo3** 的净室开源原生 Linux 宿主栈 —— **头显端无需安装任何第三方 APK、无需 Root 或 ADB 转发**，直接与出厂自带的 PICO 互联应用无缝互通。

| 能力维度 | 官方 PICO 互联（macOS / Windows） | OpenPICOConnect（Linux） |
|---|---|---|
| **头显端兼容性** | 头显原装 PICO 互联 | **100% 兼容头显原装 PICO 互联**（零侧载、零 Root、开箱即连） |
| **Linux 平台支持** | 无官方支持 | **原生 Linux**（Wayland 优先 + X11 回退、`systemd --user`、`udev`） |
| **体积与运行开销** | `>525 MB` Electron + 闭源框架 | **`~11 MB` 原生 `.deb` / `.rpm` / Arch `.pkg.tar.zst` / NixOS Flake**（GTK3 + WebKitGTK-4.1 + 纯 React 18，**CSS 仅 `32.73 KiB`**，零 Electron） |
| **SteamVR PCVR 与全套追踪** | 仅 Windows SteamVR 驱动 | **原生 Linux OpenVR 2.x Direct-Mode 驱动**（`driver_openpico_linux.so`）+ One Euro 31 骨手势追踪 + **内置 VRCFaceTracking OSC/OSCQuery** + **DP-VR 直连模式**（`wp_drm_lease_v1` / `VK_KHR_display` / AADT） |
| **4K HDR10 与 AV1 硬件编码** | VideoToolbox / NVENC / AMF | **CUDA `ARGB` NVENC**（RTX 3060 实测 4K HEVC **`7.69 ms` / 130 FPS**、HDR10 HEVC Main10 与 NVENC AV1）+ **AMD/Intel VA-API**（H.264 / HEVC Main10）+ AVX2 10-bit PQ BT.2020（4K `3.51 ms`） |
| **Wayland 采屏、虚拟屏与反控** | 不适用 | **免重复弹窗 ScreenCast v5**（`Registry.Register`）+ 10-bit HDR PipeWire + **多合成器 Wayland 虚拟屏**（`SourceType=4` / Hyprland / Sway）+ **双 `/dev/uinput` Smart Type** + **原生 Wayland 跨屏反控 PCH**（`InputCapture` + `libei`） |
| **虚拟音频** | CoreAudio HAL / Windows 驱动 | **纯用户态 PipeWire** 48 kHz 虚拟扬声器与麦克风（完整支持 `头显`/`电脑`/`同时输出`）+ 崩溃自动恢复默认设备 |
| **硬件一键调优** | 手动摸索参数 | **一键最佳配置**（`openpico-cli optimize` 与 GUI 弹窗），实测 GPU/显存/编码器/网络/头显自动给出最佳档位 |
| **Clash / 代理 / TUN 兼容** | 开启 TUN 后常导致局域网搜不到电脑 | **定向子网广播**（如 `192.168.1.255:61537`）自动绕过 Clash / FlClash / Mihomo / WireGuard 策略路由黑洞 |
| **隐私与无线重连体验** | 依赖云端登录与遥测（`TeaSDK`、`Parfait`） | **离线访客优先**、首次无线确认后自动信任重连（`trustedDevices`）、**零遥测**、导出日志自动脱敏 |

---

## Linux 全平台兼容性矩阵

| 类别 | 状态 | 说明 |
|---|---|---|
| **PICO Space Pro（`swan`）** | **核心目标 — 真机实测通过** | 已在 Ubuntu Wayland + RTX 3060 + PipeWire + 双 `/dev/uinput` Smart Type + 4K@90fps HEVC 10-bit 完整真机验证（原装 PICO 互联 `v20.6.7`） |
| **其他 PICO 头显** | 协议兼容 | **PICO 4 Ultra**、**PICO 4**、**PICO Neo3**（兼容原装 PICO 互联 `v20.6.x` 协议） |
| **Linux 发行版** | 原生安装包与 Flake | **Ubuntu 22.04–26.04**、**Debian 12/13**（`.deb`）、**Fedora 40–43**、**openSUSE Tumbleweed**（`.rpm`）、**Arch / CachyOS / SteamOS**（`.pkg.tar.zst` 与 [`PKGBUILD`](packaging/arch/PKGBUILD)）、**NixOS**（[`flake.nix`](flake.nix) 与 `nix/module.nix`） |
| **桌面合成器与显示栈** | 实测通过 / 支持 | **GNOME Wayland**（Ubuntu 26.04 / GNOME 49 真机实测通过）、**KDE Plasma 6**、**Hyprland**、**Sway / wlroots**、**COSMIC**、**X11**（`XShm` / `XRandR` / `XTest`） |
| **显卡与硬件编码** | 实测通过 | **NVIDIA**（NVENC H.264 / HEVC 8-bit &amp; 10-bit / Ada+ AV1，运行时 `dlopen` 加载，RTX 3060 实测通过）、**AMD**（VA-API H.264 / HEVC，RDNA/VCN 实测通过）、**Intel**（VA-API） |
| **音频与输入栈** | 实测通过 | **PipeWire + WirePlumber**（48 kHz 立体声 S16LE 虚拟扬声器与麦克风）· **双 `/dev/uinput`**（全发行版通用 `uaccess` + `modules-load.d`）/ **`libei`** / **`XTest`** |

---

## 30 秒快速上手

### 方式一：Ubuntu / Debian / Linux Mint / Pop!_OS（`.deb`）

从 [GitHub Releases](https://github.com/mFallW1nd/OpenPICOConnect/releases) 下载最新 `openpicoconnect_*.deb`：

```bash
# 1. 安装守护进程、CLI、桌面端、SteamVR 驱动、通用 uaccess udev 规则、uinput 自动加载与 systemd 服务
sudo apt install ./openpicoconnect_2.0.0_amd64.deb

# 2. 运行硬件与编码管线深度自检（含实时 NVENC/VA-API 强制 IDR -> ffmpeg 解码校验与 VPN 路由检测）
openpico-cli doctor --deep

# 3. 预览并应用一键最佳配置（根据本机 GPU、显存、网络与头显型号自动匹配）
openpico-cli optimize --dry-run
openpico-cli optimize

# 4. 启动后台守护进程并打开桌面端
systemctl --user enable --now openpico-server.service
openpico-connect
```

### 方式二：Fedora / openSUSE（`.rpm`）

从 [GitHub Releases](https://github.com/mFallW1nd/OpenPICOConnect/releases) 下载最新 `openpicoconnect-*.rpm`：

```bash
# Fedora 40-43
sudo dnf install ./openpicoconnect-2.0.0-1.x86_64.rpm

# openSUSE Tumbleweed
sudo zypper install --allow-unsigned-rpm ./openpicoconnect-2.0.0-1.x86_64.rpm

# 自检并启动服务与客户端
openpico-cli doctor --deep
systemctl --user enable --now openpico-server.service
openpico-connect
```

### 方式三：Arch Linux / CachyOS / EndeavourOS / SteamOS（`PKGBUILD`）

```bash
# 使用仓库自带的 Apache-2.0 Arch PKGBUILD 原生构建并安装
cd packaging/arch
makepkg -si

# 启动服务与客户端
systemctl --user enable --now openpico-server.service
openpico-connect
```

随后在头显内打开原装 **PICO 互联** 应用，即可在局域网或 USB-C 连接下直接发现并连接你的 Linux 电脑。

<details>
<summary><strong>方式四：全发行版源码构建、一键安装依赖、生成 .deb / .rpm / .tar.gz 与完整测试</strong></summary>

#### 1. 一键安装构建/运行依赖（自动识别 `apt` / `dnf` / `pacman` / `zypper`）
```bash
# 先预览计划执行的包管理器命令，再一键安装（仅运行依赖可传 --mode runtime）
./packaging/scripts/install-deps.sh --dry-run
./packaging/scripts/install-deps.sh --mode build --yes
```

#### 2. 构建 C++23 核心守护进程、CLI 与桌面壳
```bash
cmake --preset release
cmake --build --preset release -j"$(nproc)"
```

#### 3. 构建前端界面（`ui/dist/`）
```bash
cd ui
pnpm install --frozen-lockfile
pnpm build
cd ..
```

#### 4. 本地免安装运行
```bash
# 硬件自检与一键最佳配置预览
./build/release/apps/cli/openpico-cli doctor --deep
./build/release/apps/cli/openpico-cli optimize --dry-run

# 终端 1：启动后台串流守护进程（/tmp/pico_connect_pipe）
./build/release/daemons/server/openpico-server

# 终端 2：启动原生无边框 990x600 桌面端
./build/release/apps/desktop_shell/openpico-connect --ui-dir ui/dist
```

#### 5. 系统集成与多格式打包（`.deb` / `.rpm` / `.tar.gz`）
```bash
# 安装 udev 规则、modules-load.d uinput 自动加载配置、systemd --user 服务与桌面快捷方式
./packaging/scripts/install-system-integration.sh --dry-run
./packaging/scripts/install-system-integration.sh

# 使用 CPack 生成 .deb / .tar.gz / .rpm
cmake --preset release -B build/pkg -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build/pkg -j"$(nproc)"
(cd build/pkg && cpack -G "TGZ;DEB")   # Debian / Ubuntu
(cd build/pkg && cpack -G "RPM")       # Fedora / openSUSE（需安装 rpm-build）
```

#### 6. 全套测试、Sanitizer 与静态检查（`407` 项自动化测试）
```bash
# 统一本地 CI 门禁（--quick: lint + debug + UI；--full: lint + 4 套 C++ 预设 + UI + 烟测 + CPack）
./scripts/ci.sh --quick
./scripts/ci.sh --full

# 静态检查（同时在 GitHub Actions 验证 GCC 14、Clang 18 与 Fedora 41）
./scripts/lint.sh
```
</details>

---

## 常见问题（FAQ）

### PICO Space Pro / PICO 互联（PICO Connect）有官方 Linux 版吗？
没有。PICO 官方目前仅发布 Windows 和 macOS 版客户端。**OpenPICOConnect** 是基于 Apache-2.0 协议的独立净室开源 Linux 实现，以 **PICO Space Pro**（`swan`）为首要真机目标并兼容 PICO 4 Ultra / PICO 4 / PICO Neo3，字节级兼容 `PICO Connect v20.6.7` 通信协议，让 Linux（Ubuntu / Debian / Fedora / Arch，Wayland 与 X11）用户原生连接头显。

### PICO Space Pro 怎么连接 Linux / Ubuntu（Wayland）？
安装 OpenPICOConnect 后，启动 `openpico-server.service` 与 `openpico-connect`，保持 Linux 电脑与 **PICO Space Pro**（或 PICO 4 Ultra / PICO 4）处于同一局域网（或通过 USB-C 直连），在头显端打开原装 PICO 互联点击本机即可。首次无线连接会弹窗确认并自动记入已信任设备（后续重连免确认）；首次 Wayland 投屏只需点击一次 GNOME 共享确认（持久化 `persist_mode=2`），即可实现 4K@90fps HEVC 10-bit 桌面串流、PipeWire 双向音频与 Smart Type 键鼠控制。

### 头显端需要侧载或安装第三方软件吗？
不需要。OpenPICOConnect 与头显系统自带的 **原装 PICO 互联**（`v20.6.x`）完全协议兼容，无需开启开发者模式、无需侧载 APK、无需 ADB 转发或 Root。

### PICO Smart Type（键鼠反控）支持 Wayland 吗？
支持。在 Wayland（已在 Ubuntu 26.04 / GNOME 49 真机验证）下，OpenPICOConnect 绕开了仅对 XWayland 生效的 `XTest` 陷阱，通过 `/dev/uinput` 创建两个独立的 `libinput` 标准虚拟设备 —— 纯键盘（`EV_KEY`）与纯绝对定位指针（`EV_ABS` + 滚轮，不含 `REL_X/Y`），并配套 `/dev/uinput` `uaccess` udev 规则、`ToggleVirtualKeyboardEvent` 以及 `SPA_META_Cursor` 动态光标合成。

### 开启 Clash / FlClash / 代理 / TUN 后头显搜不到 Linux 电脑怎么办？
开启 TUN 模式代理时，Linux 策略路由（如 `lookup 2022 -> dev FlClash`）会把发往 `255.255.255.255:61537` 的 UDP 发现广播吞入虚拟网卡，导致物理 Wi-Fi/有线网卡完全发不出发现包。OpenPICOConnect 会自动枚举活跃物理网卡并发送定向子网广播（例如 `192.168.1.255:61537`），同时 `openpico-cli doctor` 会自动检测当前是否存在 TUN 路由劫持并给出清晰提示。

### NVIDIA NVENC 与 AMD / Intel VA-API 如何选择与优化？
程序在运行时自动探测所有 `/dev/dri/renderD*` 渲染节点并通过 `dlopen` 动态加载 `libnvidia-encode.so.1`（无需编译期闭源 SDK）。在 NVIDIA 显卡（含双显卡主机）上，默认使用原生 CUDA `ARGB` 硬件色彩转换进入 NVENC，启用 BT.709 Full-Range VUI（消除骁龙 XR2 解码偏绿问题）、250 ms VBV 与 Spatial AQ（RTX 3060 4K HEVC 实测 `7.69 ms` / 130 FPS）；在 AMD / Intel 显卡上自动启用 `libva-drm` VA-API 硬件编码，且生产环境绝不静默回退到假软编。

---

## 系统架构

```mermaid
flowchart TB
    subgraph HMD["PICO VR 头显（原装 PICO 互联）"]
        HMD_NET["Wi-Fi 局域网（Avahi _picoxrss2._tcp + 定向 UDP 61537 + TCP3/PRC1 + UDP2）"]
        HMD_USB["USB-C 有线（libusb-1.0 USB2 Bulk，30 组 PICO VID/PID + udev）"]
    end

    subgraph DAEMON["openpico-server（Linux 串流守护进程，~8.5 MB）"]
        DISC["openpico::protocol_discovery（Avahi、UDP 61537、ManualServer、ClockSync、USB 5s 宽限）"]
        TRANS["openpico::base（TCP3/PRC1、UDP2、USB2 dlopen、LocalStream、Domain SCM_RIGHTS）"]
        RPC["openpico::protocol_rpc（ps_rpc 封装、裸 Switch 路由、EventStream 0x20C9）"]
        VENC["openpico::media_video（CUDA ARGB NVENC / VA-API + BT.709 VUI + 7 TLV + 52 键 ABR）"]
        AUD["openpico::media_audio（PipeWire 虚拟扬声器/麦克风 + 0 字节 PCM + 自适应 JB/PLC）"]
        TRANS --- DISC
        TRANS --- RPC
        TRANS --- VENC
        TRANS --- AUD
    end

    subgraph DESKTOP["openpico::capture_core（libopenpico_connect_core.so，44 个 C ABI）+ client_sdk"]
        CAP["桌面采集与虚拟屏（ScreenCast v5 + PipeWire / X11 + 密封 4 槽 memfd IPC）"]
        INP["输入与剪贴板（双 /dev/uinput / libei / XTest + 键位映射 + wl-clipboard）"]
        IPC_CLI["PICOConnectExternal（/tmp/pico_connect_pipe + frames.sock）"]
        CAP --> IPC_CLI
        INP --> IPC_CLI
    end

    subgraph APPS["原生桌面端与命令行工具"]
        GUI["openpico-connect（无边框 990x600 GTK3 + WebKitGTK-4.1）+ 纯 React 18 UI"]
        CLI["openpico-cli（doctor --deep、optimize、status、config、logs export）"]
    end

    HMD_NET <--> TRANS
    HMD_USB <--> TRANS
    IPC_CLI <--> TRANS
    GUI <--> IPC_CLI
    CLI <--> TRANS
```

---

## 工程文档与知识库索引

| 文档 | 内容说明 |
|---|---|
| [docs/ROADMAP.md](docs/ROADMAP.md) | 5 阶段工程路线图、风险台账、6 大永久质量门禁与新版 DMG（`v20.7.x+`）可复用升级手册 |
| [docs/PROGRESS.md](docs/PROGRESS.md) | 实时进度总览、14 模块测试矩阵与 macOS -> Linux 功能对齐表（`371` 项自动化测试） |
| [docs/CODING_STANDARDS_AND_LINT.md](docs/CODING_STANDARDS_AND_LINT.md) | 编码规范、Sanitizer、开源许可证门禁（§9）与 6 大永久结构质量门禁（`QG-1`..`QG-6`） |
| [docs/PITFALLS_AND_GOTCHAS.md](docs/PITFALLS_AND_GOTCHAS.md) | 实战踩坑与根因排障库（`PIT-RE-*`、`PIT-BUILD-01..10`、`PIT-WIRE-01..11`、`PIT-IMPL-01..26`） |
| [docs/RSI_LOG.md](docs/RSI_LOG.md) | 真机故障无指责复盘、RSI-1/2/3 优化前后基准 KPI 与持续自我改进记录 |
| [docs/design/0001-openpicoconnect-architecture.md](docs/design/0001-openpicoconnect-architecture.md) | C++23 模块化系统架构设计文档 |
| [docs/adr/0001-tech-stack-and-oss-reuse.md](docs/adr/0001-tech-stack-and-oss-reuse.md) · [0002](docs/adr/0002-process-ipc-and-wire-compatibility.md) · [0003](docs/adr/0003-linux-video-audio-capture-input-backends.md) · [0004](docs/adr/0004-desktop-ui-shell-and-ipc-contract.md) · [0005](docs/adr/0005-testing-conformance-lint-and-packaging.md) | 5 份核心架构决策记录（`ADR-0001` .. `ADR-0005`） |
| [docs/kb/README.md](docs/kb/README.md) | 11 篇经二进制/协议交叉验证的深度协议工程知识库（`docs/kb/00` .. `10`） |

---

## 参与贡献与支持项目

欢迎提交 Issue、不同发行版/合成器/显卡的兼容测试反馈与 Pull Request：

- 请阅读 [CONTRIBUTING.md](CONTRIBUTING.md) 了解构建、测试、`./scripts/lint.sh` 与净室开发规范。
- 安全漏洞请遵循 [SECURITY.md](SECURITY.md) 进行私密披露。
- 版本演进记录见 [CHANGELOG.md](CHANGELOG.md)。
- 如果 OpenPICOConnect 帮你在 Linux 上顺畅用上了 PICO 头显，欢迎前往 [GitHub](https://github.com/mFallW1nd/OpenPICOConnect) 点亮一颗 Star！

---

## 法律与净室声明

OpenPICOConnect 是基于 [Apache License 2.0](LICENSE) 发布的**独立社区净室开源项目**，与字节跳动（ByteDance）或 PICO 官方无任何隶属、背书或合作关系。本仓库**不包含**任何字节跳动/PICO 闭源二进制文件、固件、字体或受版权保护的 UI 素材；所有代码、SVG 图标与协议实现均为以互操作性为目的的原创净室作品。
