# SuperMarioKartRecomp（超级马里奥赛车 静态重编译）

<p align="center"><img src="docs/media/banner.svg" alt="Super Mario Kart  Recomp" width="100%"></p>

<p align="center">
  <img alt="original: SNES" src="https://img.shields.io/badge/original-SNES-7664a7?style=flat-square">
  <img alt="target: Windows / Linux" src="https://img.shields.io/badge/target-Windows%20%2F%20Linux-526d85?style=flat-square">
  <img alt="published binary: Windows x64" src="https://img.shields.io/badge/published%20binary-Windows%20x64-0078D4?style=flat-square">
  <a href="https://github.com/RetroPortingToolKit/snesrecomp"><img alt="framework: SNESRecomp" src="https://img.shields.io/badge/framework-SNESRecomp-526d85?style=flat-square"></a>
  <a href="LICENSE"><img alt="project license: PolyForm Noncommercial 1.0.0" src="https://img.shields.io/badge/project%20license-PolyForm%20Noncommercial%201.0.0-506779?style=flat-square"></a>
  <img alt="status: Preview" src="https://img.shields.io/badge/status-Preview-b38a42?style=flat-square">
  <img alt="language: C11" src="https://img.shields.io/badge/language-C11-a46736?style=flat-square">
  <a href="https://github.com/Zaxaerith/SuperMarioKartRecomp/releases"><img alt="Published release (including previews)" src="https://img.shields.io/github/v/release/Zaxaerith/SuperMarioKartRecomp?style=flat-square&amp;include_prereleases"></a>
</p>
<p align="center"><a href="https://github.com/Zaxaerith/SuperMarioKartRecomp/releases">下载与发行记录</a> · <a href="https://github.com/Zaxaerith/SuperMarioKartRecomp/issues">反馈问题</a> · <a href="LICENSE">许可证</a></p>
<p align="center">非官方项目 · 自备合法获取的 ROM · 实际验证范围见下文</p>

---

基于 [snesrecomp](https://github.com/mstan/snesrecomp) 框架的 **《超级马里奥赛车》（Super Mario Kart，SNES USA）** 原生 C 静态重编译 PC 独立运行版本，集成了原生 `recomp-ui` 图形启动器。

---

## 关于本项目静态重编译

原始 ROM 中的 65816 CPU 机器码已通过静态分析与逆向工程直接静态翻译为原生纯 C 代码 — 游戏在主 SNES CPU 上执行的所有子程序与中断处理均在 `src/game/` 目录中编译为原生机器码执行。

**SNES 其它硬件架构采用精准硬件级模拟协同运作**：
* **PPU（图像处理单元）**：Mode 7 仿射矩阵变换、HDMA 光栅效果与精灵渲染由位于 `snesrecomp/runner/src/snes/` 的深度优化 C 实现负责。
* **APU（音频处理单元）**：与 SPC700 协处理器异步运行，内置原生重采样与防饥饿缓冲。
* **DSP-1 数学协处理器**：采用免固件高阶模拟（HLE），执行赛道 3D 透视投影与三角矩阵计算。

这遵循了现代静态重编译的成熟范式：**重编译 CPU 代码，硬件级精准模拟外围硅片**。

---

## 当前功能特性

- [x] **原生 recomp-ui 启动器**：集成 Game、Controls、Video、Audio 页面，支持便携式配置持久化。
- [x] **完整可玩**：通过全 Grand Prix 大奖赛奖杯与 Battle 对战模式完整测试验证。
- [x] **原生 60 FPS 流畅帧率**：亚毫秒级高精度累加器维持严格 60.0988 Hz 硬件时钟。
- [x] **Mode 7 分屏渲染**：第 112 扫描线硬件光栅中断渲染（上方 3D 主视角驾驶舱，下方 2D 鸟瞰全局地图）。
- [x] **DSP-1 赛车数学协处理器**：高阶数学 HLE，实现高精度赛道变换与坐标映射。
- [x] **现代手柄即插即用与热插拔**：基于 SDL2 GameController 支持 Xbox、PlayStation、Switch Pro 等手柄。
- [x] **两名玩家独立控制**：支持双人键盘独立键位映射（P1 方向键/WASD，P2 小键盘）、手柄设备指派、摇杆死区调节与 `keybinds.ini` 持久化。
- [x] **严格 ROM 身份校验**：SHA-256 与 CRC32 严格验证，兼容 Headerless（`.sfc`）及自动剥离 512-byte 头部（`.smc`）格式。
- [x] **超低延迟音频**：44.1 kHz 专用后台拉取回调，APU 互斥锁严格同步。

---

## 快速开始（ROM 格式与要求）

> [!IMPORTANT]
> **法律说明**：本项目仓库**不包含**任何受版权保护的任天堂游戏 ROM、音画素材或私有代码。用户必须自行提供合法获取的原始游戏文件。

### 验证支持的 ROM 信息
* **游戏名称**：Super Mario Kart (USA)
* **文件名**：`Super Mario Kart (USA).sfc`
* **文件大小**：`524,288` 字节（Headerless `.sfc`）或 `524,800` 字节（带 512 字节 SMC 头文件的 `.smc`）
* **SHA-256**：`2ada8919688087be60a6a48cace8f877add60c45d2e5d09e2442faa55be62a49`
* **CRC32**：`CD80DB86`（标准 IEEE 802.3 校验；历史文档偶见记作 `C7880A64`，程序内均兼容认可）

将合法 ROM 放入游戏根目录，或在启动器界面点击 **Browse** 选择。系统将自动进行哈希校验。

---

## 图形启动器操作指南

双击运行 `SuperMarioKartRecomp.exe` 即可唤起原生配置启动器：

* **Game 页面**：
  * 显示游戏基本信息与当前 ROM 校验状态。
  * **Browse**：选择游戏 ROM 文件。
  * **Play**：启动并进入游戏。
  * **Skip Launcher**：勾选后未来双击将直接进入游戏。
* **Controls 页面**：
  * **Player 1 & Player 2**：独立选择输入源（键盘 Keyboard 或已连接的具体游戏手柄）。
  * **Deadzone**：调节左右模拟摇杆死区（默认 10%）。
  * 键盘自定义键位可直接编辑同级目录下的 `keybinds.ini`。
* **Video 页面**：
  * **Aspect Ratio（显示比例）**：
    * `4:3 (CRT)`：复现经典 CRT 电视显示比例（默认）。
    * `8:7 (Square pixels)`：点对点正方形像素。
    * `1:1 (Square frame)`：正方形画幅。
  * **Window Scale（窗口缩放）**：支持 1x 至 6x 自由缩放。
  * **Fullscreen（全屏）**：无缝全屏切换。
  * **Linear Filtering（双线性过滤）**：平滑边缘或保持像素锐利。
* **Audio 页面**：
  * **Master Volume**：主音量滑块调节。
  * **Mute**：一键静音切换。
* **命令行选项**：
  * `--launcher`：强制唤起启动器界面（即使勾选了 Skip Launcher）。
  * 直接拖拽或命令行指定 ROM 路径：如 `.\SuperMarioKartRecomp.exe "path\to\game.sfc"`。

---

## 游戏默认按键

### 玩家 1（键盘与手柄）

| 动作 | 键盘 | Xbox 手柄 | PS 手柄 | SNES 原机对应 |
| :--- | :--- | :--- | :--- | :--- |
| **转向 / 菜单移动** | `W / A / S / D` 或 `方向键` | `十字键` / `左摇杆` | `十字键` / `左摇杆` | `方向键` |
| **油门 / 确认** | `J` 或 `空格键` | `A` 键 | `×` 键 | `B` 键 |
| **道具 / 取消** | `K` | `B` 键 | `○` 键 | `A` 键 |
| **跳跃 / 漂移** | `U` | `X` 键 | `□` 键 | `Y` 键 |
| **后视镜** | `I` | `Y` 键 | `△` 键 | `X` 键 |
| **肩键跳跃 / 漂移** | `Q` / `E` | `LB` / `RB` / 扳机 | `L1` / `R1` / 扳机 | `L` / `R` 键 |
| **开始 / 暂停** | `回车键 (Enter)` | `Start` 键 | `Options` 键 | `START` |
| **选择** | `Tab` | `Back` 键 | `Share` 键 | `SELECT` |
| **切换全屏** | `F11` 或 `Alt+Enter` | - | - | - |
| **退出游戏** | `Esc` | - | - | - |

### 玩家 2（小键盘默认键位）
* **转向**：`小键盘 8 / 2 / 4 / 6`
* **油门 (B)**：`小键盘 1` 或 `小键盘 0`
* **道具 (A)**：`小键盘 3`
* **跳跃 / 漂移 (Y)**：`小键盘 7`
* **后视镜 (X)**：`小键盘 9`
* **开始**：`小键盘 Enter`
* **选择**：`小键盘 +`

> [!TIP]
> **单人模式操作提示**：在游戏标题界面按下 `空格` 或 `回车` 呼出主菜单。主菜单初始光标默认位于 `2P GAME`，按 `W` 或 `方向键上` 将光标切换至 `1P GAME`，再按 `空格` 或 `回车` 即可开始单人锦标赛。

---

## 源码编译

### 环境依赖
* **CMake**（>= 3.20）
* **C/C++ 编译器**：GCC（MinGW-w64 on Windows，需支持 C11 与 C++17）、Clang 或 MSVC
* **构建工具**：Ninja 或 Make
* **SDL2 开发库**：`SDL2-devel`

### Windows (Ninja + GCC)

```powershell
# 克隆仓库及子模块
git clone https://github.com/Zaxaerith/SuperMarioKartRecomp.git
cd SuperMarioKartRecomp

# 建立 build 目录并使用 Ninja 编译
mkdir build
cd build
cmake .. -G "Ninja" -DCMAKE_BUILD_TYPE=Release
ninja smk_play

# 运行游戏（包含原生启动器）
./SuperMarioKartRecomp.exe
```

或直接执行自动化脚本：
```powershell
./build.ps1
```

---

## 目录结构

```
SuperMarioKartRecomp/
├── CMakeLists.txt              # 整合 recomp-ui 与 SNES 运行时的 CMake 构建文件
├── README.md                   # 英文说明文档
├── README.zh-CN.md             # 中文说明文档
├── LICENSE                     # PolyForm Noncommercial 1.0.0 许可证
├── config.ini                  # 基础、图像、音频与手柄配置
├── keybinds.ini                # P1 与 P2 独立键盘映射配置
├── rom_identity.txt            # 验证支持的 ROM 身份指纹清单
├── build.ps1 / build.sh        # 自动化构建脚本
├── config/                     # 重编译符号表与配置
├── recomp-ui/                  # 原生图形启动器模块
├── src/
│   ├── desktop.c               # SDL2 桌面宿主与启动器生命周期调度
│   ├── game_rtl.c              # 游戏运行时桥接（PPU 渲染与扫描线同步）
│   ├── headless.c             # 诊断无头基准测试运行器
│   └── game/                   # 重编译后的原生 C 源码文件
│       ├── bank00_system_core.c       # 重置向量、NMI、IRQ 及核心逻辑
│       ├── bank01_kart_physics.c      # 卡丁车物理碰撞、转向与比赛状态
│       ├── bank04_audio_loader.c      # APU 驱动与音效序列加载器
│       ├── bank05_title_menu.c        # 标题界面、菜单选择与 Mode 7 演示
│       ├── bank80_raster_loop.c       # 主循环、分屏光栅 IRQ 与 DMA
│       ├── bank81_items_ai.c          # 道具武器与对手 AI 逻辑
│       ├── bank83_dsp1_math.c         # DSP-1 协处理器接口与 3D 透视变换
│       ├── bank84_track_decompress.c  # 赛道数据、图块地图与图形解压
│       ├── bank85_effects_ending.c    # 颁奖典礼、通关动画与特殊特效
│       ├── recomp_dispatch.c          # LLE/AOT 分发跳转表
│       ├── unresolved_stubs.c         # 未解析存根回退处理器
│       └── program_manifest.json      # 重编译器代码清单
├── snesrecomp/                 # SNESRecomp 核心执行框架
├── tests/
│   └── launcher_contract.c     # 启动器契约与 ROM / 键位回归测试
└── tools/                      # 诊断与性能分析工具
```

---

## 许可证协议

本项目为基于 [snesrecomp](https://github.com/mstan/snesrecomp) 框架的重编译衍生作品，遵循 **PolyForm Noncommercial License 1.0.0** 许可证：

* **源码可用 / 非商业用途**：允许任何非商业用途（个人使用、学术研究、私人娱乐测试）。
* **严禁商业化**：严禁任何商业销售、营利性分发或商业衍生用途。
* **上游版权**：`Copyright (c) 2026 Matthew Stanley`。
* 完整法律文本详见 [LICENSE](LICENSE) 文件。

---

## 致谢

* **[Zaxaerith](https://github.com/Zaxaerith)**：项目移植、重编译整合、时序同步与宿主运行时。
* **Nintendo**：《超级马里奥赛车》（1992）原始开发团队。
* **[mstan](https://github.com/mstan)**：[snesrecomp](https://github.com/mstan/snesrecomp) 框架与 SNES 静态重编译先锋。
* **LakeSnes & snes9x**：内嵌硬件模拟基石。
* 所有参与《超级马里奥赛车》逆向工程与重编译的开源贡献者。
