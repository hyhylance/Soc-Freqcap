<div align="center">

# Soc智能限频

**按百分比给 CPU / GPU 封顶，进游戏自动交还系统**

[![License](https://img.shields.io/badge/License-GPL--3.0-blue.svg)](LICENSE)
[![Version](https://img.shields.io/badge/Version-V2.6%20Beta4-2f6bff.svg)](https://github.com/hyhylance/Soc-Freqcap/releases)
[![Platform](https://img.shields.io/badge/Platform-Android%20%C2%B7%20arm64--v8a-3ddc84.svg)](#安装与使用)
[![Root](https://img.shields.io/badge/Root-SukiSU%20%7C%20KernelSU%20%7C%20Magisk%20%7C%20APatch-orange.svg)](#安装与使用)

适用于 SukiSU Ultra / KernelSU / Magisk / APatch 的系统调频模块，集成深度睡眠与独立 Android 控制端。

版本：V2.6 Beta4

原作：梦笙Mess1on & Ktwo ｜ Fork 维护：hyhylance　·　[下载发布](https://github.com/hyhylance/Soc-Freqcap/releases)　·　[安装与使用](#安装与使用)　·　[文档导航](#文档导航)　·　[许可](#许可)

</div>

> 本仓库基于上游 [Mess1on/Soc-Freqcap](https://github.com/Mess1on/Soc-Freqcap)（已同步至 commit `202ef96`）维护，包含实机调优与 GitHub Actions 自动编译发布流程。各版本具体更新日志与刷入包请直接查看 [GitHub Releases](https://github.com/hyhylance/Soc-Freqcap/releases)（变更归档源文件见 [CHANGELOG.md](CHANGELOG.md)）。

---

## 工作原理与核心能力

| 能力 | 实际实现 |
|---|---|
| **按簇自动分档** | 扫描 `/sys/devices/system/cpu/cpufreq/policy*` 与真实可用频点表自动分档（不写死核心编号），封顶值向下吸附到合法频点；支持高通 `msm_performance` / 联发科 `PPM` 第二道锁（`CAP_BACKEND=auto\|sysfs\|ppm\|msm`）及内核夹持底线（`kfloor`）/ 平台帽（`vcap`）阶梯退避 |
| **双调度策略** | **固定封顶（`cap`）**：按簇与 GPU 百分比封顶，叠加温度 / PSI / 电量实时偏移，并可开启辅助调速器（`LIMITER`）浅收；**智能调度（`smart`）**：六态状态机（`DEEP_IDLE` / `LIGHT_IDLE` / `MODERATE` / `HEAVY` / `SUSTAINED` / `GAMING`）以设定百分比为天花板动态调节，带超大核降档防抖与分应用学习 |
| **游戏与满血交还** | 识别 [games.txt](games.txt)（内置 406 个包名）、`app_modes.conf`（`full` / `keep` / 专属档位）与开机满血窗口时，通过逐核/逐节点归属账本仅撤回模块自持上限与调优参数，保留厂商温控与系统限制；支持无障碍服务辅助前后台窗口识别 |
| **内核与调度调优** | `KERNEL_TUNE`（关闭 / 均衡 / 省电 / 自定义）在 `cap` 与 `smart` 模式下均可生效，调节 WALT `hispeed_load`、升/降频限速与 `cpuset`；另提供 `GPU_BOOST_OFF`、`BIG_OFFLINE`、`BIG_MIN` 与带账本的系统参数/Wi-Fi 省电调优（`sys_tune` / `WIFI_PS`） |
| **多平台适配预设** | [adapt/](adapt) 内置 16 份芯片配置（骁龙 `sm8350`~`sm8975`、天玑 `mt6983`~`mt6995`），首次安装匹配后自动应用对应省电预设；后续升级保留 `/data/adb/soc_freqcap` 现有配置 |
| **GPU 多后端** | 兼容高通 KGSL、MTK Mali `devfreq`、天玑 `gpufreqv2 limit_table` 及旧版 MTK `gpufreq_opp_dump` + GED |
| **深度睡眠** | [scripts/deep_sleep.sh](scripts/deep_sleep.sh) 接管熄屏 Doze 流程，支持充电跳过、媒体播放保护、白名单豁免、闹钟前 30 分钟避让及退出/崩溃按快照恢复 |
| **独立控制端与 AI** | [app/](app) 为 Kotlin + Compose 控制端（包装 [webroot/](webroot) 界面并直接调用模块 `api.sh`），支持可视化配置、导入/导出、应用分类与基于 [server/](server/README.md) 契约的 AI 参数建议 |

---

## 模块与 App 分工

模块 ZIP 包含核心守护与后端脚本；Android App 为控制台前端，不内含第二套调频守护。

| 组件 | 模块（ZIP） | 配套 App（APK） |
|---|---|---|
| 核心运行 | `socfreqd`（静态 ARM64）+ `ktufps` + `scripts/` | 通过 Root 调用已安装模块的 `api.sh` |
| 数据目录 | 读写 `/data/adb/soc_freqcap` | 与模块共享同一份配置、名单和日志 |
| 安装与升级 | 由 Root 管理器安装；刷包时自动安装/更新内置 `soc_freqcap.apk` | 仅更新前端页面与无障碍识别，不会单独升级底层守护 |

> 建议模块与控制端保持同一 Release 版本；安装模块时若包管理器尚未就绪，控制端 APK 会在开机后由 `service.sh` 补装。

---

## 安装与使用

### 1. 安装 / 升级

1. 前往 [GitHub Releases](https://github.com/hyhylance/Soc-Freqcap/releases) 下载最新版本的模块压缩包 **`Soc-Freqcap_<版本>.zip`**（包内已包含最新 `socfreqd`、`ktufps` 与配套 `soc_freqcap.apk`；Release 页面另附同版本 `.apk` 供单独覆盖备用）。
2. 在以下管理器中选择「从本地安装」刷入 `.zip`：
   - **SukiSU Ultra / KernelSU**：支持热安装的版本（如 SukiSU >= v4.2.1-r2）刷入即可生效；不支持热安装的版本需重启一次。
   - **Magisk / APatch**：从本地刷入 `.zip` 后重启手机生效（APatch 安装目录为 `/data/adb/ap/modules/soc_freqcap`）。
3. 卸载模块会停止守护、按账本还原修改过的系统节点，并清理 `/data/adb/soc_freqcap`。

> **若管理器提示 `Installation Blocked / A metamodule with custom installer is active`**：通常是之前安装并停用了声明 `metamodule=1` 的模块（如 Hybrid Mount），导致管理器拦截所有新模块。重新启用或彻底卸载该元模块并重启即可，也可查看 [docs/troubleshooting.md](docs/troubleshooting.md) 与 [tools/fix_metamodule.sh](tools/fix_metamodule.sh)。

### 2. 常用命令行

```sh
D=/data/adb/modules/soc_freqcap       # APatch 为 /data/adb/ap/modules/soc_freqcap
$D/socfreqd status                    # 查看运行状态与全部实时遥测键值
$D/socfreqd probe                     # 只读探测各簇基准、计算封顶、后端与 GPU 节点
$D/socfreqd cores                     # 查看核心在线状态与当前频点分布
$D/socfreqd ktune_info                # 查看内核调优支持节点与预设目标
$D/socfreqd version                   # 查看守护版本号
```

模块亦支持通过管理器点击「执行」打开 [action.sh](action.sh) 音量键菜单。

---

## 配置与目录结构

配置文件位于 `/data/adb/soc_freqcap/socfreq.conf`（以下为 [socfreq.conf](socfreq.conf) 基础默认值，新装机匹配 [adapt/](adapt) 时会写入对应芯片的 `preset_sav_*`）：

| 配置键 | 默认值 | 说明 |
|---|---|---|
| `CPU_PCT_BIG` / `MID2` / `MID` / `LITTLE` | `45 / 64 / 66 / 51` | 四簇上限百分比（按本机实际簇数生效） |
| `CPU_MIN_PCT_*` | `0` | 进阶最低频百分比，`0` = 不干预 |
| `CPU_FLOOR_M` | `0` | M 簇绝对最低封顶保护（Hz，`0` = 关闭） |
| `GPU_PCT` | `36` | GPU 封顶百分比 |
| `STRATEGY` | `cap` | `cap` 固定百分比封顶；`smart` 六态智能调度 |
| `KERNEL_TUNE` | `2` | `0` 关闭 / `1` 均衡 / `2` 省电 / `3` 自定义 |
| `SCREEN_POLICY` | `cap` | `cap` 熄屏保持封顶轻巡检 / `uncap` 熄屏交还 / `keep` 全保持 |
| `CAP_BACKEND` | `auto` | 第二道封顶后端：`auto \| sysfs \| ppm \| msm` |
| `INTERVAL` | `5` | 常规巡检间隔（秒；`smart` 模式按 `FSM_TICK_S=2` 秒调度） |

```text
/data/adb/modules/soc_freqcap/     # 模块本体（升级会重建）
├── socfreqd / ktufps              # 守护进程与帧率/跟踪探针（静态 aarch64）
├── api.sh / action.sh             # 控制端后端接口与音量键管理脚本
├── service.sh / post-fs-data.sh   # 开机自启与看门狗
├── customize.sh / uninstall.sh    # 安装预设合并与卸载按账本还原
├── scripts/                       # deep_sleep.sh、hotinstall.sh、install_app.sh 等
├── adapt/                         # 16 份 SoC 适配与预设表
└── module.prop

/data/adb/soc_freqcap/             # 持久化数据（升级保留，卸载清理）
├── socfreq.conf / adapt.conf      # 主配置与机型调优参数
├── games.txt / app_modes.conf / app_categories.conf
├── dsleep.conf                    # 深度睡眠设置与白名单
├── run/                           # 账本（*.saved）、状态缓存与 pid
└── socfreqd.log / dsleep.log      # 运行日志（超限自动裁剪）
```

---

## 仓库结构与自动构建

```text
├── src/                # socfreqd 核心守护源码、头文件及 C/JS/Python/Shell 单元测试
├── native/ktufps/      # ARM64 ktufps 帧率探针源码与主机测试
├── app/                # Android 控制端工程（Kotlin + Compose + GameWatchService）
├── webroot/            # 控制台前端页面、AI 上下文与提示词逻辑
├── scripts/            # 深睡脚本、热安装脚本与模块运行时辅助脚本
├── adapt/              # 各芯片频率与 cpuset 适配配置
├── server/             # AI 推荐后端参考实现与 API 契约测试
├── tools/              # 本地交叉编译（PS1/SH）、ELF 校验与 ZIP 打包工具
├── docs/               # 完整设计与使用文档
└── .github/workflows/  # GitHub Actions 自动化测试、编译与 Release 发布流程
```

推送代码至 `main` 或推送 `v*` 标签后，GitHub Actions（[.github/workflows/release.yml](.github/workflows/release.yml)）会自动执行主机全量测试、NDK ARM64 静态编译（含 16KB 页对齐与 Android Bionic `PT_TLS skew == 0` 校验）、Gradle Release APK 构建及 WebUI 资产一致性验证，并将成品模块 `.zip` 与备用 `.apk` 发布到 [GitHub Releases](https://github.com/hyhylance/Soc-Freqcap/releases)。

---

## 文档导航

| 文档 | 说明 |
|---|---|
| [设计与行为](docs/design.md) | 按簇分档、封顶吸附与系统调度共存设计 |
| [视觉语言](docs/design-language.md) | 控制台视觉规范与交互验收 |
| [UI 与核心对齐](docs/UI-CORE-ALIGNMENT.md) | 前端展示、控制端与守护端状态口径对齐 |
| [安装、升级与卸载](docs/install.md) | 管理器兼容性、热安装及卸载说明 |
| [配置参考](docs/configuration.md) | 全部配置项、分应用档位、实时偏移与 SoC 预设 |
| [日用内核调优](docs/kernel-tune.md) | WALT 调速器参数、预设档位与安全边界 |
| [深度睡眠](docs/deep-sleep.md) | Doze 时序、豁免逻辑、唤醒统计与排查 |
| [芯片适配包](docs/adaptation.md) | 导出拓扑、编写与验证自定义 `adapt/*.conf` |
| [界面与资源](docs/webui.md) | 前端页面资源、应用词典与图标机制 |
| [命令行与音量键](docs/cli.md) | `socfreqd` 子命令与 `action.sh` 菜单 |
| [AI 上下文说明](docs/ai-device-context.md) | 发送给 AI 调优接口的设备/负载上下文结构 |
| [AI 预设提示词](docs/ai-prompt-presets.md) | AI 偏好模板与提示词约束 |
| [KTU 云端预览](docs/ktu-cloud-preview.md) | KTU 预览版控制端与云端交互说明 |
| [排查与恢复](docs/troubleshooting.md) | 常见异常、日志诊断与手动恢复 |
| [开发与自检](docs/development.md) | 构建环境、测试套件与目录约定 |

---

## 反馈与许可

- 本分支反馈：[GitHub Issues](https://github.com/hyhylance/Soc-Freqcap/issues)（提交问题建议附上机型、Root 管理器版本、`socfreqd status` 与 `socfreqd.log` 末尾记录，注意隐去个人包名/隐私信息）。
- 上游原项目：[Mess1on/Soc-Freqcap](https://github.com/Mess1on/Soc-Freqcap)

本项目基于 **GNU General Public License v3.0（GPL-3.0）** 开源，完整条款见 [LICENSE](LICENSE)，版权与声明见 [NOTICE.md](NOTICE.md)。
