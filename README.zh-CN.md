# DepthXR

面向 Windows PC 游戏的显存零拷贝双目 3D 转换与 OpenXR 串流桥接工具，主目标头显为 **PICO Space Pro**，并提供可扩展的头显后端接口。

[English](README.md) | [简体中文](README.zh-CN.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D6.svg)](#系统要求)
[![Graphics: DX11 / DX12](https://img.shields.io/badge/Graphics-DirectX%2011%20%7C%20DirectX%2012-107C10.svg)](#工作原理)
[![OpenXR: 1.0 / 1.1](https://img.shields.io/badge/OpenXR-1.0%20%2F%201.1-purple.svg)](docs/ARCHITECTURE.md)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-ffdd00?logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/articuno144)

DepthXR 读取普通 2D DirectX 11 / DirectX 12 PC 游戏的硬件深度缓冲，实时合成独立的全分辨率左/右眼立体画面，并在显存内零拷贝送入 **PICO Space Pro**（单眼 3840x3552 Micro-OLED、36.5 PPD、90 Hz）的虚拟悬浮屏或曲面屏。游戏无需渲染两遍几何体，图像也不经过系统内存回读或桌面视频采集二次压缩。

---

## 实机双目 3D 截图

在普通 2D 显示器上，可对上方左右眼双图用平行眼或斗鸡眼裸眼观立体，或佩戴红蓝 3D 眼镜查看左下角红蓝图。右下角为实测水平视差热力图。

### 1. 原生 4K 开放世界实景（单眼 `3840x2160`，Unity SRP DX11，视差跨度 `96.0 px`）
![4K 开放世界双目 3D 效果](docs/validation_assets/Endfield_OpenWorld_4K_Stereo.jpg)

### 2. 原生 4K 角色近景（细发丝与毛绒抗残影，单眼 `3840x2160`，视差跨度 `112.0 px`）
![4K 角色特写双目 3D 效果](docs/validation_assets/Endfield_Cutscene_4K_Stereo.jpg)

### 3. 《双人成行 (It Takes Two)》前景/背景景深分离（Unreal Engine 4 DX11，视差跨度 `58.0 px`）
![双人成行双目 3D 效果](docs/validation_assets/It_Takes_Two_UE4_DX11.jpg)

### 4. 《风之旅人 (Journey)》动态后处理镜头实时自动对齐（自研 DX11，Standard-Z，视差跨度 `83.5 px`）
![风之旅人双目 3D 效果](docs/validation_assets/Journey_DX11_Stereo.jpg)

---

## 工作原理

```mermaid
flowchart LR
    A["2D PC 游戏\n(DX11 / DX12)"] --> B["DepthXR.addon64\n(ReShade 6.x Add-on)\n深度捕获 + HLSL DIBR"]
    B -->|"显存零拷贝\nDXGI NT 句柄 + GPU 共享围栏"| C["DepthXRHost.exe\n(GPU LUID 精确匹配)"]
    C --> D["IHeadsetBackend\n(PicoSpaceProOpenXRBackend)"]
    D -->|"OpenXR Quad / Cylinder\n独立左/右眼 Swapchain"| E["PICO Space Pro\n(PICO 互联 / SteamVR\n或 Virtual Desktop)"]
    D -.->|"实时头部微视差与 IPD 回传"| B
```

- **游戏内立体合成插件（`DepthXR.addon64`）**。原生 C++ ReShade 6.x Add-on，支持 64 位 DirectX 11 与 DirectX 12。自动发现硬件深度缓冲，包含三层 Reversed-Z / Standard-Z 判定、活跃子视口 UV 追踪（DRS/FSR）、视差空间自适应深度-画面镜头对齐、清除前深度快照（Copy-Before-Clear）、2D 菜单自动保持平面以及近裁剪面 HUD 保护。立体合成在 `cs_5_0` 计算着色器中完成，采用 LDS 片上共享内存双眼融合映射、2D 各向同性 + Alpha-Matting 毛发前景膨胀、空洞外缘去污染与多层感知 2D 空洞修补（RTX 5090 单眼原生 `3840x2160` 下三阶段总耗时约 `1.78 ms`）。
- **跨进程显存零拷贝 IPC（`Local\DepthXR_IPC_v1`）**。3 槽三缓冲环通过 DXGI NT 共享句柄和共享 GPU 围栏（`ID3D11Fence` / `ID3D12Fence`，启用 `D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS`）全程留在显存内传输。非阻塞完工帧抓取配合 `HIGH_PRIORITY_CLASS` 与 `SetGPUThreadPriority(7)`，防止高帧率游戏阻塞 OpenXR 提交。按物理显卡 Adapter LUID 自动匹配，无需管理员权限。
- **OpenXR 伴侣主机（`DepthXRHost.exe`）**。静态链接官方 Khronos OpenXR SDK（`XR_KHR_D3D11_enable`），以独立左/右眼 Swapchain 提交至 `XrCompositionLayerQuad`（默认悬浮平面窗）或 `XR_KHR_composition_layer_cylinder`（`--curved-screen`）。每帧通过 `xrLocateViews` 回传头部偏移与瞳距（IPD）实现微视差。
- **可扩展头显后端**。内置 `PicoSpaceProOpenXRBackend`（`pico_space_pro`），通过 `IHeadsetBackend`、JSON `HeadsetProfile` 及 C-ABI 外部插件 DLL（`--plugin <dll>`）支持扩展其他头显。详见 [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md)。
- **一键管理器与反作弊拦截（`tools/DepthXR.bat`）**。自动扫描 Steam 64 位游戏库，校验 x64 PE，默认拒绝安装到内核反作弊目录，所有文件记入 `.depthxr_manifest.json`，卸载时还原原有备份。

完整技术架构与着色器公式见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。

---

## 快速上手

以下两种观看模式共用同一个 `DepthXR.addon64` 游戏内立体着色器。

| 模式 | 适用场景 | 优势 | 权衡 |
| :--- | :--- | :--- | :--- |
| **模式 A（SBS 悬浮窗）** | Virtual Desktop（自带 Half-SBS / Full-SBS 开关）、Bigscreen、XREAL / Rokid 3D 眼镜、Vision Pro | 无需运行 Host，无需配置 OpenXR。Virtual Desktop 下保留透视悬浮窗。 | Half-SBS 水平分辨率减半。PICO Connect 自带桌面串流没有 3D SBS 开关（请用模式 B）。 |
| **模式 B（原生 4K OpenXR）** | 通过 PICO Connect 或 SteamVR 连接的 PICO Space Pro | 启动游戏即自动最小化拉起 `DepthXRHost.exe`（继承游戏同级权限，退游戏自动退出）。按需创建 OpenXR 会话，未开游戏时不占屏不黑屏。单眼独立原生 4K 显存直通，带实时头部微视差与 IPD 回传。 | 在不支持 `XR_EXTX_overlay` 的运行时上四周为暗色影院背景。 |

### 系统要求

- Windows 10 或 11（64 位）
- 支持 DirectX 11.4 / DirectX 12 的显卡（NVIDIA RTX、AMD RX 或 Intel Arc）
- 通过 PICO 互联（DisplayPort Beta / Wi-Fi 7）、SteamVR 或 Virtual Desktop 连接的 PICO Space Pro，或模式 A 下的任意 3D-SBS 显示设备
- 任意无内核反作弊的 64 位 DirectX 11 / DirectX 12 单机或本地联机游戏

### 安装与启动

1. 从 GitHub Releases 下载 **`DepthXR-v*-win64.zip`** 并解压，或按下方步骤从源码编译。
2. 双击 **`DepthXR.bat`**（源码目录为 `tools\DepthXR.bat`）。
3. 选中扫描出的 Steam 游戏（或点击 **Browse...** 选择任意 64 位 `.exe`），点击 **Install DepthXR**。
   管理器会自动提取官方 ReShade 6.8.0 Add-on 运行库（`dxgi.dll`）、部署 `DepthXR.addon64`、注册 `DepthXRHost.exe` 路径，并复制 `presets/` 中的对应预设。
4. 启动游戏。
   - **模式 A（SBS）**。进游戏后按 **`F10`** 切到 `Full-SBS` 或 `Half-SBS`，再在 Virtual Desktop、Bigscreen 或 3D 眼镜中打开左右 3D 模式。
   - **模式 B（原生 OpenXR）**。像平常一样从 Steam 或启动器启动游戏即可。`DepthXR.addon64` 会在首帧渲染时自动后台拉起 `DepthXRHost.exe`（`--floating-window --auto-exit --minimized`），退出游戏后自动释放头显并退出。
   - 切出回到 PICO 互联桌面后，按全局快捷键 **`Ctrl + Alt + V`**（或游戏内按 **`F12`**、Host 窗口按 **`C`**）即可重建会话回到 3D 巨幕。
   - 默认输出为平面悬浮 `XrCompositionLayerQuad` 窗口（宽 `2.80 m`、距 `2.0 m`，自动对齐真实眼高与视线朝向），在 PICO XR 运行时（`PICO Connect -> Lab -> Runtime -> OpenXR`）下原生零翻转，SteamVR 下自动校正翻转。如需手动待机可运行 `tools\Start_Host_Admin.bat`；SteamVR 卡死时可运行 `tools\Reset_VR_Runtime.bat`。

### 快捷键

游戏内快捷键（`DepthXR.addon64`）：

- **`Home`**。打开 ReShade 面板并切换到 **`DepthXR`** 标签页，调节立体分离度、汇聚平面、空洞修补、HUD 保护、虚拟屏幕尺寸（`0.8 - 6.0 m`）、翻转/交换左右眼和深度缓冲选择，最后点击 **Save Game Preset** 保存。
- **`PageUp` / `PageDown`**。实时放大或缩小 VR 屏幕（`±0.20 m`，范围 `0.8 - 6.0 m`）。
- **`Ctrl + ↑` / `Ctrl + ↓`**。实时升高或降低 VR 屏幕高度（`±0.08 m`）。
- **`F9`**。开关立体 3D 合成。
- **`F10`**。切换本地显示器预览（默认 `Off` 保持 2D -> `Full-SBS` -> `Half-SBS` -> `Anaglyph` -> `Depth Map` -> `Disocclusion Mask`）。
- **`F11`**。按当前眼高与视线朝向重新居中。
- **`F12`**（或全局 **`Ctrl + Alt + V`**）。重连 OpenXR 并回到 3D 界面。

Host 控制台按键（`DepthXRHost.exe` 窗口内）：

- **`+` / `-`** 调尺寸（`±0.20 m`），**`W` / `S`** 调高度（`±0.08 m`），**`R`** 居中，**`C`** 重连 VR。
- **`X`** 左右翻转（`FlipX`），**`Y`** 上下翻转（`FlipY`），**`E`** 交换左右眼。

### 卸载

在 `DepthXR.bat` 中选中游戏点击 **Uninstall Selected**，或运行：

```bat
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
```

卸载器会删除全部安装文件，并还原原有代理 DLL 备份。

---

## 命令行参考

### 管理器 `tools/depthxr_manager.py`

```bat
python tools\depthxr_manager.py scan
python tools\depthxr_manager.py install "C:\Path\To\Game.exe" [--proxy dxgi.dll]
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
python tools\depthxr_manager.py host [--backend pico_space_pro] [--flat-screen]
python tools\depthxr_manager.py gui
```

### 伴侣主机 `DepthXRHost.exe`

```bat
DepthXRHost.exe --list-backends
DepthXRHost.exe --probe
DepthXRHost.exe --backend pico_space_pro [--floating-window] [--curved-screen] [--auto-exit] [--minimized] [--eager-session] [--width 2.8] [--height-offset 0.0] [--flip-x | --no-flip-x] [--flip-y | --no-flip-y] [--swap-eyes] [--profile profiles\pico_space_pro.json] [--no-pose-feedback]
DepthXRHost.exe --plugin path\to\custom_headset.dll --backend custom_hmd
```

> **SteamVR 注册 PICO 驱动提示**。如果在安装 PICO Connect 之后才安装 SteamVR，导致 SteamVR 提示“请插入头显”，执行一次以下命令并重启 SteamVR：
> ```bat
> "C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe" adddriver "C:\Program Files\PICO Connect TMP\openvr_driver"
> ```
> 不安装 SteamVR 时，`DepthXRHost.exe` 也会自动发现 PICO 互联自带的原生 OpenXR 运行时（`PicoStreamingXRRuntime`）。

---

## 本机实测验证（RTX 5090）

DepthXR 已在 **4 款不同引擎与图形 API 的商业 PC 游戏**上完成全链路实测，覆盖 Unreal Engine 4、Unity 与自研 DX11 引擎，以及 1080p 与单眼原生 4K（`3840x2160`）。

| 游戏 | 引擎与图形 API | 单眼输出分辨率 | 深度缓冲捕获状态 | Add-on GPU 耗时 | 实测立体视差跨度 | 双目匹配度 (NCC) | OpenXR 合成层 | 结果 |
| :--- | :--- | :---: | :--- | :---: | :---: | :---: | :--- | :---: |
| **双人成行 (It Takes Two)** | Unreal Engine 4 (DX11) | `1920x1080` | `2400x1352` Reversed-Z（31 draws） | `0.18 - 0.54 ms` @ 160 FPS | `58.0 px`（`-48` 至 `+10 px`） | `0.8061` | `XR_KHR_composition_layer_cylinder` | 通过 |
| **历历在目 (Before Your Eyes)** | Unity 3D (DX11) | `3840x2160` (4K) | `3840x2160` Reversed-Z（61 draws，`Aligned 1:1`） | `0.21 - 0.35 ms` @ 156 FPS | `84.0 px`（`-48` 至 `+36 px`） | `0.9123` | `XR_KHR_composition_layer_cylinder` | 通过 |
| **伊始之地 (Terra Nil)** | Unity 3D (DX12) | `1920x1080` | `1920x1080` Reversed-Z（清屏前快照，120 draws） | `0.09 - 0.13 ms` @ 163 FPS | `68.0 px`（`-48` 至 `+20 px`） | `0.9287` | `XR_KHR_composition_layer_cylinder` | 通过 |
| **风之旅人 (Journey)** | 自研引擎 (DX11) | `1920x1080` | `1920x1080` Standard-Z（自适应动态镜头对齐 `0.894/+0.078 -> 0.943/+0.054`） | `< 0.50 ms` @ 60 FPS | `83.5 px`（`-37` 至 `+47 px`） | 200% 实机核验 | `XrCompositionLayerQuad` | 通过 |

测试方法、硬件配置与 2x2 双目核验图见 [docs/VALIDATION_REPORT.md](docs/VALIDATION_REPORT.md)。

---

## 从源码编译

编译环境：

- Windows 10 / 11（x64）
- MSVC C++20（Visual Studio 2022 Build Tools 或 MSVC 14.44+ 与 Windows 11 SDK 10.0.26100+）
- CMake 3.20+ 与 Ninja

所有 C++ 依赖（ReShade 6.8.0 头文件、Khronos OpenXR SDK、Dear ImGui 1.92.5-docking 头文件、`nlohmann/json`、`stb_image_write`）均已内嵌于 `third_party/`。

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

编译产物输出至 `build/bin/`：

- `DepthXR.addon64`。ReShade 6.x 立体 3D 插件（D3D11 + D3D12）。
- `DepthXRHost.exe`。独立 OpenXR 零拷贝伴侣主机（静态链接 Khronos OpenXR Loader）。
- `depthxr_tests.exe`。32 项单元测试 + 真实显卡 D3D11/D3D12 跨 API 零拷贝、HLSL 着色器与自适应深度对齐测试套件。
- `depthxr_mock_openxr.dll` + `depthxr_mock_openxr.json`。无头 Khronos OpenXR 1.0 回环测试运行时。

---

## 扩展其他头显与路线图

当前内置实现了 **PICO Space Pro**（`pico_space_pro`）后端。扩展 Apple Vision Pro、Meta Quest 3、Bigscreen Beyond 或玩出梦想等头显有两种方式：

- 设备已有标准 Windows OpenXR 运行时，可直接传入自定义 JSON 配置（`--profile my_hmd.json`）。
- 需要专属 SDK、眼动注视点渲染或自定义推流协议时，实现 `depthxr::IHeadsetBackend` 或导出 `depthxr_register_backends_v1` 插件 DLL（`--plugin my_hmd.dll`）。

开发指南见 [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md)。

v1.1+ 路线图：

- **OpenVR `IVROverlay` 后端**。在 SteamVR / PICO 透视空间上叠加独立双目 4K 透明可拖拽悬浮窗。
- **Vulkan 插件引擎**。将 `IStereoDibrEngine` 扩展至原生 Vulkan 游戏。

---

## 反作弊与账号安全说明

DepthXR 基于 ReShade Add-on API（`dxgi.dll` 代理 + `DepthXR.addon64`）读取本地硬件深度缓冲。请勿将其注入联网竞技游戏或带有内核级反作弊保护的游戏（如 `AntiCheatExpert`、`EasyAntiCheat`、`BattlEye`、`Riot Vanguard`、`FACEIT`）。

`depthxr_manager.py` 默认扫描游戏目录，检测到已知反作弊组件时会拒绝安装。DepthXR 面向离线单机与本地合作游戏。

---

## 支持本项目

如果 DepthXR 对你有帮助，欢迎支持后续维护与开发。

<a href="https://buymeacoffee.com/articuno144" target="_blank"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy Me A Coffee" height="45"></a>

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。第三方依赖版权声明见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
