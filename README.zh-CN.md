# DepthXR

**零拷贝 GPU 立体 3D 渲染与 OpenXR 串流桥接方案：将普通 2D PC 游戏转为真双目 3D 串流至 PICO Space Pro（并支持扩展其他 VR/XR 头显）**

[English](README.md) | [简体中文](README.zh-CN.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D6.svg)](#系统要求)
[![Graphics: DX11 / DX12](https://img.shields.io/badge/Graphics-DirectX%2011%20%7C%20DirectX%2012-107C10.svg)](#架构概览)
[![OpenXR: 1.0 / 1.1](https://img.shields.io/badge/OpenXR-1.0%20%2F%201.1-purple.svg)](docs/ARCHITECTURE.md)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-ffdd00?logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/articuno144)

DepthXR 能够把普通的 2D DirectX 11 / DirectX 12 PC 游戏实时转化为清晰、低延迟的**双目立体 3D 画面**，并将全分辨率独立的左眼/右眼纹理直接送入 **PICO Space Pro**（单眼 3840x3552 Micro-OLED、36.5 PPD、90 Hz）的虚拟悬浮/曲面 IMAX 级巨幕中——**无需让游戏引擎渲染两遍几何体，也无需经过内存拷贝或桌面采集二次压缩**。

---

## 实机双目 3D 效果展示

> 提示：直接在普通 2D 屏幕上，可对上方 **左眼 | 右眼** 双图用平行眼/斗鸡眼裸眼看立体，或戴红蓝 3D 眼镜看左下角 **红蓝立体图**，右下角为**双目视差热力图**。

### 1. 原生 4K 开放世界实景（单眼 `3840x2160` — Unity SRP DX11，4K 视差跨度 `96.0 px`）
![4K 开放世界双目 3D 效果](docs/validation_assets/Endfield_OpenWorld_4K_Stereo.jpg)

### 2. 原生 4K 近景特写 — 细碎发丝与毛绒抗残影验证（单眼 `3840x2160`，4K 视差跨度 `112.0 px`）
![4K 角色特写双目 3D 效果](docs/validation_assets/Endfield_Cutscene_4K_Stereo.jpg)

### 3. 《双人成行 (It Takes Two)》— 强景深前景/背景分离（Unreal Engine 4 DX11，视差跨度 `58.0 px`）
![双人成行双目 3D 效果](docs/validation_assets/It_Takes_Two_UE4_DX11.jpg)

### 4. 《风之旅人 (Journey)》— 动态后处理镜头畸变实时自动对齐（自研 DX11，Standard-Z，视差跨度 `83.5 px`）
![风之旅人双目 3D 效果](docs/validation_assets/Journey_DX11_Stereo.jpg)

---

## 核心特性

- **单通道 GPU 立体 3D 合成插件（`DepthXR.addon64`）**：
  - 原生 C++ ReShade 6.x Add-on，同时支持 64 位 **DirectX 11** 与 **DirectX 12** 游戏。
  - 自动发现硬件深度缓冲（Depth Buffer）：支持**三层 Reversed-Z / Standard-Z 自动判定**、**活跃子视口 UV 自动追踪**（兼容 DRS/FSR）、**视差空间自适应深度-画面持续对齐**（自动追踪随相机视场角变化的桶形/枕形镜头畸变与过扫描裁剪，对常规 1:1 游戏零误触发）、帧中 **Copy-Before-Clear 清除前深度快照**、**2D 菜单/片头自动保持平面**，以及**近裁剪面 HUD/UI 保护**。
  - 四阶段 HLSL Compute Shader（`cs_5_0`）管线：采用 **LDS 片上共享内存双眼融合解析视差映射**（`[64, 1, 1]` 扫描线瓦片缓存）、**2D 各向同性 + Alpha-Matting 毛发/镜片前景吸附**、**空洞外缘去污染（消除脱落毛发/散景/Bloom 鬼影）**，以及**多层感知 2D 零梳齿空洞修补**。
  - 极低 GPU 开销：在 NVIDIA GeForce RTX 5090 上即使跑满**单眼原生 4K（`3840x2160`）**，三阶段立体合成总耗时也仅需 **`~1.78 ms`**。
- **跨进程零拷贝三缓冲 GPU IPC（`Local\DepthXR_IPC_v1`）**：
  - 左/右眼纹理全程留在显存（VRAM）内，通过 **3 槽三缓冲环** + **DXGI NT 共享句柄** + **共享 GPU 围栏（`ID3D11Fence` / `ID3D12Fence`）** 完成跨进程、跨 API（含 D3D12 -> D3D11.4）零拷贝同步。
  - **非阻塞完工帧抓取** + **`HIGH_PRIORITY_CLASS`** + **`SetGPUThreadPriority(7)`** 最高 WDDM GPU 抢占优先级，彻底防止高帧率游戏阻塞 OpenXR / PICO 编码器，稳锁头显满刷新率（72 / 90 Hz）。
  - 自动按物理显卡 **Adapter LUID** 精确匹配（完美兼容独显 + 核显 + 虚拟显示器多卡主机），**无需管理员权限**。
- **原生 OpenXR 曲面影院合成主机（`DepthXRHost.exe`）**：
  - 基于官方 Khronos OpenXR SDK（`XR_KHR_D3D11_enable`），直接以原生 **`XR_KHR_composition_layer_cylinder`** 曲面层提交独立左/右眼 Swapchain（自动支持 `XrCompositionLayerQuad` 平面巨幕回退），避免二次重采样导致的清晰度损失，充分发挥 PICO Space Pro 36.5 PPD 微距屏优势。
  - 通过 `xrLocateViews` 将头显实时位姿偏移与真实瞳距（IPD）回传给游戏内着色器，实现自然的**微视差（Micro-Parallax）窗口立体感**。
- **可扩展的 VR 头显后端接口**：
  - 内置针对 **PICO Space Pro** 优化的 **`PicoSpaceProOpenXRBackend`**（`pico_space_pro`）作为主头显实现。
  - 提供解耦的 **`IHeadsetBackend`** 抽象接口、**`HeadsetBackendRegistry`** 注册表、JSON 硬件配置文件（`HeadsetProfile`）以及 **C-ABI 外部插件 DLL 加载机制**（`--plugin <dll>`），开发者无需改动游戏插件或 IPC 即可轻松扩展 Apple Vision Pro、Meta Quest 3、Bigscreen Beyond 等其他头显（详见 [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md)）。
- **一键管理器与反作弊安全保护（`tools/DepthXR.bat`）**：
  - 自动扫描 Steam 64 位游戏库，校验 x64 PE 可执行文件，**默认拦截内核级反作弊游戏**（`AntiCheatExpert`、`EasyAntiCheat`、`BattlEye`、`Vanguard`、`FACEIT` 等）保护账号安全；安装记录写入 `.depthxr_manifest.json`，一键卸载时自动恢复原有备份文件，不留垃圾文件。

---

## 架构概览

```mermaid
flowchart LR
    A["2D PC 游戏\n(DX11 / DX12)"] --> B["DepthXR.addon64\n(ReShade 6.x Add-on)\n深度捕获 + 4 阶段 HLSL DIBR"]
    B -->|"显存零拷贝\nDXGI NT 句柄 + GPU 共享围栏"| C["DepthXRHost.exe\n(GPU LUID 精确匹配)"]
    C --> D["IHeadsetBackend\n(PicoSpaceProOpenXRBackend)"]
    D -->|"XR_KHR_composition_layer_cylinder\n独立左/右眼 Swapchain"| E["PICO Space Pro\n(PICO 互联 DP Beta / Wi-Fi 7\n或 Virtual Desktop)"]
    D -.->|"实时头部微视差与 IPD 回传"| B
```

完整技术架构、着色器视差公式与跨 API 同步机制请参阅 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。

---

## 快速上手（普通用户）— 官方双模式

你可以按需求自由选择以下两种观看模式（两者共用完全相同的 `DepthXR.addon64` 游戏内 GPU 立体着色器）：

| 模式 | 最适合谁 | 优势 | 权衡 |
| :--- | :--- | :--- | :--- |
| **模式 A：纯插件 SBS 悬浮窗（Virtual Desktop / 3D 眼镜 / Vision Pro）** | **Virtual Desktop**（自带桌面工具栏 Half-SBS / Full-SBS 开关）、Bigscreen、XREAL / Rokid 3D 眼镜、Vision Pro | **无需开 Host、无需管 OpenXR 与 UAC 权限**；在 Virtual Desktop 中自带真透视悬浮窗且支持手柄拖拽缩放 | Half-SBS 水平分辨率减半；**官方 PICO Connect 桌面串流本身不带 3D SBS 开关**（用 PICO Connect 请走模式 B） |
| **模式 B：原生满血 4K OpenXR 零拷贝（`DepthXRHost.exe`）** | 追求极致清晰度的 **PICO Space Pro** 玩家与开发者 | **零步骤自动拉起**（像平常一样直接开游戏，`DepthXR.addon64` 自动在后台最小化拉起并继承同级权限，无需手点脚本/UAC，关游戏自动退出）、**按需接管头显**（无游戏时绝不黑屏）、**单眼满血独立 4K 显存零拷贝直通**、实时 `xrLocateViews` 头部微视差与 IPD 回传 | 在不支持 `XR_EXTX_overlay` 的运行时上四周为暗色影院背景 |

### 1. 系统要求
- **操作系统**：Windows 10 / 11（64 位）
- **显卡**：支持 DirectX 11.4 / DirectX 12 的独立显卡（NVIDIA RTX / AMD RX / Intel Arc）
- **头显**：**PICO Space Pro**（通过 PICO 互联 DisplayPort Beta / Wi-Fi 7、SteamVR 或 Virtual Desktop），或任意支持左右 3D（SBS）的头显/眼镜（模式 A）
- **游戏**：任意 64 位 DirectX 11 或 DirectX 12 单机 / 本地联机 / 无反作弊游戏

### 2. 一键安装与启动（无需编译，开箱即用！）
1. 从 **GitHub Releases** 下载最新的 **`DepthXR-v*-win64.zip`** 并解压到任意文件夹（开发者也可按下方步骤从源码编译）。
2. 双击 **`DepthXR.bat`**（若从源码目录运行则为 `tools\DepthXR.bat`）。
3. 在列表中选择自动扫描到的 Steam 游戏（或点击 **Browse...** 手动选择任意 64 位游戏 `.exe`），点击 **Install DepthXR**。
   - 管理器会自动提取官方 ReShade 6.8.0 Add-on 运行库（`dxgi.dll`）、部署 `DepthXR.addon64`、注册伴侣主机路径，并自动匹配 `presets/` 中的预设参数。
4. 选择观看模式：
   - **模式 A（SBS 悬浮窗 — 适用于 Virtual Desktop / 3D 眼镜）**：直接启动游戏，按 **`F10`** 切到 `Full-SBS` 或 `Half-SBS`，然后在 **Virtual Desktop** 桌面下方工具栏开启 3D 左右模式即可（注：**PICO Connect 自带的桌面串流目前没有 3D SBS 切换开关**，使用 PICO Connect 请直接用下面的模式 B）。
   - **模式 B（原生满血 4K OpenXR 零拷贝 — 零额外步骤自动拉起！）**：**像平常一样直接启动游戏即可！**
     - `DepthXR.addon64` 会在游戏渲染出首帧时自动静默拉起最小化的 `DepthXRHost.exe`（`--floating-window --auto-exit --minimized`），**自动继承游戏自身权限（无需多点脚本和 UAC）**；退出游戏后秒级释放头显并自动关闭 Host。
     - **告别等待黑屏**：`DepthXRHost.exe` 采用**按需（On-Demand）OpenXR 会话**——没开游戏前绝不抢占头显画面（保持正常 PICO 桌面/透视），游戏出帧瞬间切入 3D，关游戏瞬间自动退回 PICO 桌面。
     - **切出回 PICO 互联后一键秒回 3D**：在 PICO 互联桌面任意界面直接按全局快捷键 **`Ctrl + Alt + V`**（或在游戏内按 **`F12`** / Host 窗口按 **`C`**），头显会立刻重建 OpenXR 会话跳回 DepthXR 3D 巨幕。
     - 默认采用**平面 `XrCompositionLayerQuad` 悬浮巨幕（宽 `2.80 m`、距 `2.0 m`，自动对齐真实眼高与视线朝向）**，原生支持 PICO Connect `Lab -> Runtime -> OpenXR`（零额外翻转拷贝），SteamVR 下自动校正上下/左右翻转。*(如需手动待机可运行 `tools\Start_Host_Admin.bat`；若 SteamVR 偶发卡死，可运行 `tools\Reset_VR_Runtime.bat` 一键重置。)*

### 3. 游戏内与 Host 实时快捷键
**游戏内快捷键（`DepthXR.addon64`）**：
- **`Home` 键**：呼出 ReShade 悬浮面板并切换到 **`DepthXR`** 标签页，实时调节立体分离度（Separation）、汇聚平面（Convergence）、空洞修补强度、HUD 保护阈值、虚拟巨幕宽度（`0.8 – 6.0 m`）/距离/高度偏移、左右翻转/上下翻转/交换左右眼以及深度缓冲选择，调好后点击 **Save Game Preset** 永久保存当前游戏预设。
- **`PageUp` / `PageDown`**：实时放大或缩小 VR 画面尺寸（每次 `±0.20 m`，范围 `0.8 – 6.0 m`）。
- **`Ctrl + ↑` / `Ctrl + ↓`**：实时升高或降低 VR 画面高度（每次 `±0.08 m`）。
- **`F9` 键**：一键开关立体 3D 合成。
- **`F10` 键**：切换本地桌面显示器预览模式（默认 `Off` 保持桌面干净 2D -> `Full-SBS` -> `Half-SBS` -> `红蓝 Anaglyph` -> `线性深度图` -> `空洞遮罩`）。
- **`F11` 键**：以当前真实眼睛高度与视线朝向为中心立即重新居中（Recenter）。
- **`F12` 键** *（或任意界面全局 **`Ctrl + Alt + V`**）*：重新连接 OpenXR，切出互联后一键秒回 DepthXR 3D 界面。

**Host 控制台实时按键（在 `DepthXRHost.exe` 黑框窗口内按，毫秒生效无需重启）**：
- **`+` / `-`**：实时调大/调小屏幕（`±0.20 m`） | **`W` / `S`**：上下微调高度（`±0.08 m`） | **`R`**：立即按当前视线居中 | **`C`**：重连 VR / 切回 3D
- **`X`**：一键切换左右镜像（`FlipX`） | **`Y`**：一键切换上下翻转（`FlipY`） | **`E`**：一键交换左右眼

### 4. 一键无痕卸载
在 `DepthXR.bat` 中选中游戏点击 **Uninstall Selected**，或执行：

```bat
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
```

卸载器会严格按清单清理所有文件，并自动还原游戏原有的代理 DLL 备份。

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

> **避坑提示（后装 SteamVR 提示“请插入头显”）**：如果你是在装好 PICO Connect 之后才下载的 SteamVR，只需执行一次命令把 PICO 驱动注册进 SteamVR 后重启即可：
> ```bat
> "C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe" adddriver "C:\Program Files\PICO Connect TMP\openvr_driver"
> ```
> 另外，即使不装 SteamVR，`DepthXRHost.exe` 也会自动识别 PICO 互联自带的原生 OpenXR 运行时（`PicoStreamingXRRuntime`）。

---

## 本机实测验证报告（RTX 5090）

DepthXR 已在本机 **3 款不同引擎、不同图形 API、不同分辨率的真实商业游戏** 上完成全链路实测（真实运行 `ReShade 6.8.0` -> `DepthXR.addon64` -> 零拷贝 DXGI IPC -> `DepthXRHost.exe` -> 官方 Khronos OpenXR Loader -> `PicoSpaceProOpenXRBackend` 曲面层），并全部通过定量视差分析与视觉核验：

| 游戏 | 引擎与图形 API | 单眼输出分辨率 | 深度缓冲捕获状态 | Add-on GPU 耗时 | 实测立体视差跨度 | 双目匹配度 (NCC) | OpenXR 合成层 | 状态 |
| :--- | :--- | :---: | :--- | :---: | :---: | :---: | :--- | :---: |
| **双人成行 (It Takes Two)** | Unreal Engine 4 (DX11) | `1920x1080` | `2400x1352` Reversed-Z（31 draws） | `0.18 – 0.54 ms` @ 160 FPS | **`58.0 px`**（`-48` 至 `+10 px`） | `0.8061` | `XR_KHR_composition_layer_cylinder` | **通过** |
| **历历在目 (Before Your Eyes)** | Unity 3D (DX11) | **`3840x2160` (真 4K)** | `3840x2160` Reversed-Z（61 draws，`Aligned 1:1`） | `0.21 – 0.35 ms` @ 156 FPS | **`84.0 px`**（`-48` 至 `+36 px`） | `0.9123` | `XR_KHR_composition_layer_cylinder` | **通过** |
| **伊始之地 (Terra Nil)** | Unity 3D (**DX12**) | `1920x1080` | `1920x1080` Reversed-Z（**清屏前快照**, 120 draws） | `0.09 – 0.13 ms` @ 163 FPS | **`68.0 px`**（`-48` 至 `+20 px`） | `0.9287` | `XR_KHR_composition_layer_cylinder` | **通过** |
| **风之旅人 (Journey)** | 自研引擎 (DX11) | `1920x1080` | `1920x1080` **Standard-Z**（**自适应动态镜头对齐 `0.894/+0.078 -> 0.943/+0.054`**） | `< 0.50 ms` @ 60 FPS | **`83.5 px`**（`-37` 至 `+47 px`） | 200% 实机核验 | `XrCompositionLayerQuad` | **通过** |

详细测试指标与 2x2 双目核验图（左眼 | 右眼 / 红蓝立体图 | 视差热力图）请查看 [docs/VALIDATION_REPORT.md](docs/VALIDATION_REPORT.md)。

---

## 从源码编译

### 编译环境
- Windows 10 / 11（x64）
- MSVC C++20（Visual Studio 2022 Build Tools 或 MSVC 14.44+ 与 Windows 11 SDK 10.0.26100+）
- CMake 3.20+ 与 Ninja

所有 C++ 依赖（ReShade 6.8.0 头文件、Khronos OpenXR SDK、Dear ImGui 1.92.5-docking、`nlohmann/json`、`stb_image_write`）均已内嵌于 `third_party/` 目录。

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

编译产物统一输出至 `build/bin/`：
- `DepthXR.addon64` — ReShade 6.x 立体 3D 插件（D3D11 + D3D12）
- `DepthXRHost.exe` — 独立 OpenXR 零拷贝伴侣主机（静态链接官方 Khronos OpenXR Loader）
- `depthxr_tests.exe` — 32 项单元测试 + 真实显卡 D3D11/D3D12 跨 API 零拷贝、HLSL 着色器与自适应深度对齐测试套件
- `depthxr_mock_openxr.dll` + `depthxr_mock_openxr.json` — 无头 Khronos OpenXR 1.0 回环测试运行时

---

## 扩展支持其他 VR / XR 头显与路线图

DepthXR 在实现层专注做好 **PICO Space Pro**（`pico_space_pro`）体验，同时将头显传输层完全解耦。如需适配 Apple Vision Pro、Meta Quest 3、Bigscreen Beyond、玩出梦想（Play For Dream）等其他头显：
- 若设备支持标准 Windows OpenXR 运行时，可直接传入自定义 JSON 硬件配置（`--profile my_hmd.json`）；
- 若需专属 SDK、眼动注视点渲染或自定义推流协议，只需实现 `depthxr::IHeadsetBackend` 或编译导出 `depthxr_register_backends_v1` 的独立插件 DLL（`--plugin my_hmd.dll`）。

详细开发指南请参阅 [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md)。

**v1.1+ 开源路线图**：
- **OpenVR `IVROverlay` 后端**：在 SteamVR / PICO 透视空间上直接叠加原生满血独立双目 4K 透明悬浮窗，兼顾满血画质与四周透视 + 手柄自由拖拽缩放。
- **Vulkan 插件引擎**：将 `IStereoDibrEngine` 扩展至原生 Vulkan 游戏。

---

## 反作弊与账号安全声明

DepthXR 基于 ReShade Add-on API（`dxgi.dll` 代理 + `DepthXR.addon64`）读取本地硬件深度缓冲。**请勿将其注入到联网竞技游戏或带有内核级反作弊保护的游戏中**（例如 `AntiCheatExpert` / ACE、`EasyAntiCheat`、`BattlEye`、`Riot Vanguard`、`FACEIT` 等——例如《明日方舟：终末地》自带 ACE 反作弊，严禁注入）。

`depthxr_manager.py` 默认内置反作弊目录扫描，检测到已知反作弊组件时将**自动拒绝安装**，以保护你的游戏账号安全。DepthXR 仅面向离线单机与本地合作游戏。

---

## 支持本项目

如果 DepthXR 帮你在 PICO Space Pro 上把喜欢的 PC 游戏玩出了震撼的 3D 立体感（或对你的 XR 开发有所启发），欢迎请我喝杯咖啡！

<a href="https://buymeacoffee.com/articuno144" target="_blank"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy Me A Coffee" height="45"></a>

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。第三方依赖版权声明请参见 [LICENSE](LICENSE)。
