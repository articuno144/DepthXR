# DepthXR

面向 Windows PC 游戏的显存零拷贝双目 3D 转换与 OpenXR 串流桥接工具，主目标头显为 **PICO Space Pro**，并提供可扩展的头显后端接口。

[English](README.md) | [简体中文](README.zh-CN.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D6.svg)](#系统要求)
[![Graphics: DX11 / DX12](https://img.shields.io/badge/Graphics-DirectX%2011%20%7C%20DirectX%2012-107C10.svg)](#工作原理)
[![OpenXR: 1.0 / 1.1](https://img.shields.io/badge/OpenXR-1.0%20%2F%201.1-purple.svg)](docs/ARCHITECTURE.md)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-ffdd00?logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/articuno144)

DepthXR 读取普通 2D DirectX 11 / DirectX 12 PC 游戏的硬件深度缓冲，实时合成全分辨率的左右眼立体画面，并在显存内零拷贝送入 **PICO Space Pro**（单眼 3840x3552 Micro-OLED、36.5 PPD、90 Hz）的虚拟悬浮屏或曲面屏。游戏不用把几何体渲染两遍，画面也不经过系统内存。

---

## 实机双目 3D 截图

在普通显示器上，可以用平行眼看上方的左右眼双图（左图对左眼，用交叉眼看远近会颠倒），也可以戴红蓝 3D 眼镜看左下角的红蓝图。右下角标出两眼画面不同的地方。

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
    D -->|"OpenXR Quad / Cylinder\n独立左/右眼 Swapchain"| E["PICO Space Pro\n(PICO Connect / SteamVR\n或 Virtual Desktop)"]
    D -.->|"实时头部微视差与 IPD 回传"| B
```

- **游戏内插件（`DepthXR.addon64`）**。原生 C++ 编写的 ReShade 6.x 插件，支持 64 位 DirectX 11 和 DirectX 12 游戏。它会自动找到游戏的深度缓冲，判断深度是否反向，在游戏使用动态分辨率时跟随视口，并在游戏清除深度之前先复制一份。如果镜头效果让画面变形而深度没有变形，深度对齐器会自动校正。随后计算着色器（`cs_5_0`）一次算出两只眼睛的画面，清理前景边缘的杂边，再用背景填补空洞。没有 3D 几何体的菜单保持平面，画在近裁剪面上的 HUD 固定在屏幕上。
- **显存零拷贝传输**。每只眼睛有一个由三张显存纹理组成的环，通过 NT 句柄和 GPU 围栏共享给主机程序。主机程序只取 GPU 已经完成的最新一帧，从不等待游戏，所以不限帧的游戏也不会拖慢头显。主机程序在游戏所用的那块显卡上工作，只有游戏以管理员身份运行时才需要管理员权限。
- **OpenXR 主机程序（`DepthXRHost.exe`）**。把左右眼画面显示在一块虚拟屏幕上，可以是平面（`XrCompositionLayerQuad`，默认），也可以是曲面（`XR_KHR_composition_layer_cylinder`）。头部位置会传回游戏里的着色器，画面随你的移动产生轻微视差。
- **头显后端**。内置 `PicoSpaceProOpenXRBackend`（`pico_space_pro`）。其他头显可以通过 `IHeadsetBackend` 接入，既可以写进源码，也可以做成插件 DLL（`--plugin <dll>`）。详见 [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md)。
- **带反作弊检查的管理器（`tools/DepthXR.bat`）**。扫描 Steam 游戏库，只接受 64 位程序，默认拒绝安装到带有已知内核反作弊的游戏，把安装的文件记入 `.depthxr_manifest.json`，卸载时还原备份。

完整流程与着色器公式见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。

---

## 快速上手

两种观看模式使用同一个游戏内插件 `DepthXR.addon64`。

| 模式 | 适用场景 | 优势 | 限制 |
| :--- | :--- | :--- | :--- |
| **模式 A（SBS 窗口）** | Virtual Desktop（自带左右 3D 开关）、Bigscreen、XREAL / Rokid 3D 眼镜、Vision Pro | 不需要 OpenXR。Virtual Desktop 下保留透视悬浮窗。 | 每只眼睛只有窗口一半的宽度。PICO Connect 自带的桌面串流没有 3D SBS 开关（请用模式 B）。 |
| **模式 B（OpenXR）** | 通过 PICO Connect 或 SteamVR 连接的 PICO Space Pro | 启动游戏时自动在后台最小化启动 `DepthXRHost.exe`，游戏退出后它也退出。游戏开始渲染之前不占用头显。每只眼睛都是游戏的完整分辨率，最高原生 4K，并带有头部微视差。 | 如果运行时既不支持 `XR_EXTX_overlay` 也不支持透明混合，屏幕四周是暗色背景。 |

### 系统要求

- Windows 10 或 11（64 位）
- 支持 DirectX 12，或支持 DirectX 11 功能级别 11_0 的显卡。目前所有测试都在 NVIDIA RTX 5090 上完成。
- 通过 PICO Connect（PICO 互联，DisplayPort Beta 或 Wi-Fi 7）、SteamVR 或 Virtual Desktop 连接的 PICO Space Pro，或者模式 A 下的任意 3D-SBS 显示设备
- 运行 `DepthXR.bat` 需要 Python 3.8 或更新版本，并带有 Tkinter（python.org 的安装包已包含）
- 64 位 DirectX 11 或 DirectX 12 的单机或离线游戏，不带内核反作弊

### 安装与启动

1. 从 GitHub Releases 下载 **`DepthXR-v*-win64.zip`** 并解压，或按下方步骤从源码编译。
2. 双击 **`DepthXR.bat`**（源码目录为 `tools\DepthXR.bat`）。
3. 选中扫描出的 Steam 游戏，点击 **Install DepthXR to Selected / Browse...**。没有选中游戏时，这个按钮会让你选择一个 64 位 `.exe`。
   管理器会把带插件支持的 ReShade 6.8.0 安装为 `dxgi.dll`。ReShade 安装包取自你的“下载”文件夹，没有时从 reshade.me 下载一次。它还会复制 `DepthXR.addon64`、注册 `DepthXRHost.exe` 的路径，并放入 `presets/` 中对应的预设。你为这个游戏保存过的设置会保留。
4. 启动游戏。
   - **模式 A（SBS）**。按 **`Home`** 打开 **`DepthXR`** 标签页，取消勾选 **Auto-Launch DepthXRHost When Game Starts**，再点击 **Save Game Preset**，否则主机程序会让头显进入 OpenXR 会话。然后按 **`F10`** 把显示器画面切到 `Side-by-Side`，并在 Virtual Desktop、Bigscreen 或 3D 眼镜中打开 Half-SBS。
   - **模式 B（OpenXR）**。像平常一样从 Steam 或启动器启动游戏。插件会启动主机程序，游戏开始渲染后头显进入 3D 画面，游戏关闭后主机程序自动退出。
   - 切回 PICO Connect 桌面，或在头显里退出 3D 之后，想回到 3D 画面，可以在任何地方按 **`Ctrl + Alt + V`**，在游戏内按 **`F12`**，或在主机窗口按 **`C`**。
   - 虚拟屏幕默认是平面，宽 `2.80 m`，距离 `2.0 m`，位于你的眼睛高度和视线方向。SteamVR 会把画面翻转，主机程序会自动校正。使用 PICO 自己的运行时（`PICO Connect -> Lab -> Runtime -> OpenXR`）时不需要校正。

`tools\` 中的辅助脚本：

- `Start_Host_Admin.bat` 以管理员权限启动一个等待游戏的主机程序。通常用不到，因为插件会以游戏的权限启动主机程序。
- `Switch_OpenXR_to_PICO.bat` 把 PICO 的运行时设为整个系统的 OpenXR 运行时。它需要管理员权限，并会结束 SteamVR。
- `Reset_VR_Runtime.bat` 结束卡死的 SteamVR 进程。

### 更新

游戏里的插件和主机程序必须配套。更新 DepthXR 后，请关闭游戏，用 `DepthXR.bat` 给每个游戏重新安装一次。1.0.3 更换了两者之间的通信协议，1.0.2 或更早的插件无法连接新的主机程序，主机窗口会给出提示。

### 快捷键

游戏内快捷键。ReShade 面板打开时不起作用。

- **`Home`**。打开 ReShade 面板。**`DepthXR`** 标签页可以调节立体分离度、汇聚平面、空洞修补、HUD 保护、虚拟屏幕、画面翻转和深度缓冲。**Save Game Preset** 把设置保存到这个游戏的 `DepthXR.json`。
- **`PageUp` / `PageDown`**。放大或缩小 VR 屏幕（`±0.20 m`，范围 `0.8 - 6.0 m`）。
- **`Ctrl + ↑` / `Ctrl + ↓`**。升高或降低 VR 屏幕（`±0.08 m`）。
- **`F9`**。开关立体 3D。
- **`F10`**。切换显示器上的画面：`Off`（原始游戏画面，默认）、`Side-by-Side`、`Anaglyph`、`Depth Map`、`Disocclusion Mask`。
- **`F11`**。按当前眼睛高度和视线方向重新居中。
- **`F12`**。重新连接并回到 3D 画面。主机程序没有运行时会启动它。

`DepthXRHost.exe` 窗口内的按键：

- **`+` / `-`** 调整大小（`±0.20 m`），**`W` / `S`** 调整高度（`±0.08 m`），**`R`** 居中，**`C`** 重新连接 VR。
- **`X`** 左右翻转，**`Y`** 上下翻转，**`E`** 交换左右眼。

### 卸载

先关闭游戏，在 `DepthXR.bat` 中选中它并点击 **Uninstall Selected**，或运行：

```bat
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
```

卸载会删除管理器添加的文件，包括为这个游戏保存的设置，并还原被替换的代理 DLL。第一次安装之前就存在的 `DepthXR.json` 会保留。

### 已知限制

- **MSAA**。插件无法读取多重采样的深度缓冲，画面会保持平面。请在游戏中关闭 MSAA，其他抗锯齿方式不受影响。
- **HDR**。请在游戏中关闭 HDR。比白色更亮的颜色只会被压低，不做色调映射。
- **没有深度的 HUD**。如果游戏绘制 HUD 时不写入深度，这些元素会跟随它背后的场景。
- **一次只能串流一个游戏**。两个装有 DepthXR 的游戏同时运行时，头显只显示先启动的那个。
- 不支持 32 位游戏、Vulkan 和 OpenGL。

---

## 命令行参考

### 管理器 `tools/depthxr_manager.py`

```bat
python tools\depthxr_manager.py scan
python tools\depthxr_manager.py install "C:\Path\To\Game.exe" [--proxy dxgi.dll] [--allow-anticheat]
python tools\depthxr_manager.py uninstall "C:\Path\To\Game.exe"
python tools\depthxr_manager.py host [--backend pico_space_pro]
python tools\depthxr_manager.py gui
```

`--allow-anticheat` 会在扫描到反作弊时仍然安装，可能导致账号被封。

### 主机程序 `DepthXRHost.exe`

```bat
DepthXRHost.exe --list-backends
DepthXRHost.exe --probe
DepthXRHost.exe [--backend pico_space_pro] [--flat-screen | --curved-screen] [--width 2.8] [--height-offset 0.0] [--flip-x | --no-flip-x] [--flip-y | --no-flip-y] [--swap-eyes] [--no-pose-feedback] [--auto-exit] [--minimized] [--eager-session] [--profile profiles\pico_space_pro.json]
DepthXRHost.exe --plugin path\to\custom_headset.dll --backend custom_hmd
```

`--help` 会说明每个选项，包括测试用的 `--dump-dir`、`--exit-after-frames`、`--exit-after-depth-frames`、`--timeout-sec`、`--no-register` 和 `--expect-runtime`。曲面屏也可以在游戏内的 `DepthXR` 标签页打开。

| 退出码 | 含义 |
| :-: | :--- |
| `0` | 成功 |
| `1` | `--probe` 没有找到可用的运行时 |
| `2` | 命令行有误，或 `--profile` 指定的文件无法读取 |
| `3` | 无法打开共享内存 |
| `4` | 到达 `--timeout-sec` 指定的时间 |
| `5` | 当前使用的 OpenXR 运行时与 `--expect-runtime` 不符 |

> **SteamVR 注册 PICO 驱动提示**。如果在安装 PICO Connect 之后才安装 SteamVR，导致 SteamVR 提示“请插入头显”，执行一次以下命令并重启 SteamVR：
> ```bat
> "C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe" adddriver "C:\Program Files\PICO Connect TMP\openvr_driver"
> ```
> 系统没有注册 OpenXR 运行时的时候，`DepthXRHost.exe` 会使用 PICO Connect 自带的运行时（`PicoStreamingXRRuntime`）。以管理员权限运行的主机程序做不到这一点，这时请运行一次 `tools\Switch_OpenXR_to_PICO.bat`。

---

## 真实游戏测试结果（RTX 5090）

1.0.0 到 1.0.2 在 **4 款商业 PC 游戏**上做过实测，覆盖 Unreal Engine 4、Unity 与自研 DX11 引擎，DirectX 11 与 DirectX 12，以及 1080p 与单眼原生 4K（`3840x2160`）。1.0.3 用合成的 DirectX 11 / DirectX 12 测试游戏和模拟的 OpenXR 运行时测试过，还没有在这些游戏或头显上测试。

| 游戏 | 引擎与图形 API | 单眼输出分辨率 | 深度缓冲捕获状态 | 插件 CPU 耗时 | 立体视差跨度 | 双目匹配度 (NCC) | OpenXR 合成层 | 结果 |
| :--- | :--- | :---: | :--- | :---: | :---: | :---: | :--- | :---: |
| **双人成行 (It Takes Two)** | Unreal Engine 4 (DX11) | `1920x1080` | `2400x1352` Reversed-Z（31 draws） | `0.18 - 0.54 ms` @ 160 FPS | `58.0 px`（`-48` 至 `+10 px`） | `0.8061` | `XR_KHR_composition_layer_cylinder` | 通过 |
| **历历在目 (Before Your Eyes)** | Unity 3D (DX11) | `3840x2160` (4K) | `3840x2160` Reversed-Z（61 draws，`Aligned 1:1`） | `0.21 - 0.35 ms` @ 156 FPS | `84.0 px`（`-48` 至 `+36 px`） | `0.9123` | `XR_KHR_composition_layer_cylinder` | 通过 |
| **伊始之地 (Terra Nil)** | Unity 3D (DX12) | `1920x1080` | `1920x1080` Reversed-Z（清屏前快照，120 draws） | `0.09 - 0.13 ms` @ 163 FPS | `68.0 px`（`-48` 至 `+20 px`） | `0.9287` | `XR_KHR_composition_layer_cylinder` | 通过 |
| **风之旅人 (Journey)** | 自研引擎 (DX11) | `1920x1080` | `1920x1080` Standard-Z（自适应动态镜头对齐 `0.894/+0.078 -> 0.943/+0.054`） | `< 0.50 ms` @ 60 FPS | `83.5 px`（`-37` 至 `+47 px`） | 放大到 200% 目视检查 | `XrCompositionLayerQuad` | 通过 |

插件 CPU 耗时是插件每帧占用游戏渲染线程的时间，不是着色器的 GPU 耗时。在 RTX 5090 上，着色器每帧的 GPU 耗时是 1.2 到 2.5 ms（单眼 `3840x2160`）或 0.5 到 0.9 ms（单眼 `2560x1440`），用默认设置在合成场景上测得。当时的视差搜索最多到 48 px，所以从 `-48 px` 开始的跨度只是下限。测试方法、硬件配置与全部核验图见 [docs/VALIDATION_REPORT.md](docs/VALIDATION_REPORT.md)。

---

## 从源码编译

编译环境：

- Windows 10 / 11（x64）
- 支持 C++20 的 MSVC（Visual Studio 2022 Build Tools，已用 MSVC 14.44 与 Windows 11 SDK 10.0.26100 测试）
- CMake 3.20+ 与 Ninja

所有 C++ 依赖（ReShade 6.8.0 头文件、Khronos OpenXR SDK、Dear ImGui 1.92.5-docking 头文件、`nlohmann/json`、`stb_image_write`）均已内嵌于 `third_party/`。

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure -j 8
```

测试使用模拟的 OpenXR 运行时，不会碰到已连接的头显。`ctest --test-dir build -LE gpu` 只运行既不需要显卡也不需要头显的测试。

编译产物输出至 `build/bin/`：

- `DepthXR.addon64`。ReShade 6.x 立体 3D 插件（D3D11 + D3D12）。
- `DepthXRHost.exe`。OpenXR 主机程序（静态链接 Khronos OpenXR Loader）。
- `depthxr_tests.exe`。测试配置读写、D3D11/D3D12 共享、着色器与深度对齐。加上 `--software-adapter` 可以在没有显卡的机器上运行。
- `depthxr_host_eye_image_test.exe`。向 `DepthXRHost.exe` 播放一个游戏，并检查到达头显运行时的画面。
- `depthxr_mock_openxr.dll` + `depthxr_mock_openxr.json`。供这些测试使用的无头 OpenXR 1.0 运行时。

---

## 扩展其他头显与路线图

DepthXR 针对 **PICO Space Pro**（`pico_space_pro`）开发。这个后端使用标准 OpenXR，所以其他带有 Windows OpenXR 运行时且支持 `XR_KHR_D3D11_enable` 的头显理论上也能使用，但都没有测试过。需要专属 SDK 或自定义传输方式的头显要有自己的后端，也就是实现 `depthxr::IHeadsetBackend`，可以写进源码，也可以做成导出 `depthxr_register_backends_v1` 的插件 DLL（`--plugin my_hmd.dll`）。

开发指南见 [docs/HEADSET_BACKENDS.md](docs/HEADSET_BACKENDS.md)。

v1.1+ 路线图：

- **OpenVR `IVROverlay` 后端**。在 SteamVR / PICO 透视空间上叠加独立双目 4K 透明可拖拽悬浮窗。
- **Vulkan 插件引擎**。将 `IStereoDibrEngine` 扩展至原生 Vulkan 游戏。

---

## 反作弊与账号安全说明

DepthXR 基于 ReShade Add-on API（`dxgi.dll` 代理 + `DepthXR.addon64`）读取本地硬件深度缓冲。请勿将其注入联网竞技游戏或带有内核级反作弊保护的游戏（如 `AntiCheatExpert`、`EasyAntiCheat`、`BattlEye`、`Riot Vanguard`、`FACEIT`）。

`depthxr_manager.py` 默认扫描游戏目录，检测到已知反作弊组件时会拒绝安装。请只在离线单机和本地合作游戏中使用 DepthXR。

---

## 目录结构

```text
DepthXR/
├── common/                 # 共享的 IPC 协议、立体参数、DepthAligner、HeadsetProfile、IHeadsetBackend
├── addon/                  # DepthXR.addon64（ReShade 6.x D3D11/D3D12 插件、HLSL 计算着色器、ImGui 界面）
├── host/                   # DepthXRHost.exe（显存零拷贝接收端与 PicoSpaceProOpenXRBackend）
├── tools/                  # 图形界面与命令行管理器（depthxr_manager.py、DepthXR.bat）、发布打包脚本
├── profiles/               # 头显 JSON 配置（pico_space_pro.json）
├── presets/                # 内置的各游戏立体预设
├── tests/                  # 单元测试、GPU 测试、模拟 OpenXR 运行时、立体画面检查脚本
├── docs/                   # ARCHITECTURE.md、HEADSET_BACKENDS.md、VALIDATION_REPORT.md 与图片
└── third_party/            # ReShade 6.8 头文件、Khronos OpenXR SDK、ImGui 头文件、nlohmann/json、stb
```

## 支持本项目

如果 DepthXR 对你有帮助，欢迎支持后续维护与开发。

<a href="https://buymeacoffee.com/articuno144" target="_blank"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy Me A Coffee" height="45"></a>

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。第三方依赖版权声明见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
