<div align="center">

# Soc智能限频

**按百分比给 CPU / GPU 封顶，进游戏自动交还系统**

[![License](https://img.shields.io/badge/License-GPL--3.0-blue.svg)](LICENSE)
[![Version](https://img.shields.io/badge/Version-V2.6%20Beta4-2f6bff.svg)](CHANGELOG.md)
[![Platform](https://img.shields.io/badge/Platform-Android%20%C2%B7%20arm64--v8a-3ddc84.svg)](#安装)
[![Root](https://img.shields.io/badge/Root-SukiSU%20%7C%20KernelSU%20%7C%20Magisk%20%7C%20APatch-orange.svg)](#安装)

适用于 SukiSU Ultra / KernelSU / Magisk / APatch 的调频模块，附带深度睡眠与独立 Android 控制端。

版本：V2.6 Beta4（26004 · 实机深调 + 仓库精简版）

原作：梦笙Mess1on & Ktwo ｜ Fork 维护：hyhylance　·　[本分支优化](#v26-beta4-优化内容)　·　[安装](#安装)　·　[文档](#文档)　·　[许可](#许可)

</div>

> 本仓库基于上游 `Mess1on/Soc-Freqcap`（已同步至 commit `202ef96`）进行深度调优与问题修复，清理了历史预编译 `.apk`/旧 `.zip` 冗余文件，并通过 GitHub Actions 自动测试、交叉编译与一键打包发布。在 SukiSU / KernelSU / Magisk 中**直接刷入 Release 中的 `Soc-Freqcap_V2.6_Beta4.zip` 压缩包即可**（压缩包内已自动打入核心守护 `socfreqd`、`ktufps` 与配套控制端 `soc_freqcap.apk`；Release 页面另附同版本 `.apk` 供单独覆盖备用）。

---

## V2.6 Beta4 优化内容

在完整保留上游 `202ef96` 游戏全量交还、硬件频点表校准与无 `chmod 0666` 节点账本的基础上，结合 SM8850 实机日志重点完成以下调优（详细条目见 [CHANGELOG.md](CHANGELOG.md)）：

- **智能调度增强与实机防抖**：
  - `KERNEL_TUNE`（`WALT hispeed_load`、升/降频限速与 `cpuset`）在 `STRATEGY=smart` 智能模式下同步生效，页面同步展示实时生效节点数 `kt_active`。
  - 新增内核夹持底线学习 `kfloor`（`30s → 120s → 300s → 600s` 阶梯退避），消除 SM8850 `policy6` 等簇在 `1497600 kHz` 内核底线处的反复无效硬写与刷屏。
  - 修复 `cpu_floor_allows()` 边界（允许 `scaling_min_freq == want` 收紧上限），并为智能模式超大核状态引入连续 `2` 拍降档确认防抖。
  - 限制未知 CLI 子命令误启动守护、开机探测日志去重、充电遥测区分正负功率并补充页面 W 数展示。
- **既有社区优化延续**：

- **智能调度与高频 SoC（SM8850 等）适配**：
  - 限制 `fsm_scale_khz()` 在非满血状态（`w < 1.0`）相对 `2.03GHz` 参考核的向上放大倍率至 `1.35x`，避免 `3.6GHz+` 超大核/大核轻中载档位被过度拉高。
  - 新增 `smart_gpu_busy_pct()`，结合 KGSL 实时频点与当前允许帽归一化 GPU 占用率，避免低频滑屏时触发虚高负载误升重载档。
  - 修复智能学习会话向 `lrn_sess_tick()` 传递实时放电电流 `batt_current_ma_now()`；熄屏微调 `adapt_screen_off_tick()` 改为读取真实电量与充电状态；熄屏深度空闲检测同步使用自适应电流单位（mA / µA）。
- **内核调优与 `cpuset` 防抖**：
  - 确保省电档始终比均衡档压制更保守：省电预设 `hispeed_load=95%`（更高跳频门槛，`1000/1250/1500 µs` 升频间隔）、均衡预设 `hispeed_load=90%`（`500 µs`），与动态封顶（`85%` vs `90%`）、`uclamp.max`（`60/40/20` vs `70/50/30`）及芯片省电预设方向保持一致，并统一 `ktune_plan.h`、`socfreqd.c` 与 UI 文案。
  - 增加 `g_kt_cpuset_on` / `g_kt_cpuset_dyn` 状态追踪，消除切应用/重载配置时对 `/dev/cpuset` 的反复恢复与重写，并防止误清 `adapt.conf` 静态掩码；全交还时同步释放 `kt_extra`。
- **静态 Bionic 对齐修复**：
  - 在 `socfreqd` 与 `ktufps` 的 `.tdata` 注入 64 字节对齐锚点，并在 `fix_tls_align.js`、`check_loadable.ps1`、`package_release.py` 增加 `p_vaddr % align == 0`（`skew == 0`）校验，彻底修复 NDK r27 静态产物在 Android 15~17 Bionic loader 下报 `alignment is 64 (skew 24)`（退出码 134）无法启动的问题。
- **节点记账、后端与前台识别**：
  - 移除 `sys_tune_tick()` 对 `wlan_pm` 的无账本裸写，避免与 `wifi_ps_apply()` 冲突；无 GPU Boost 硬件节点交权时准确标记为 `unsupported`。
  - 删除 `cap_with_cat()` 冗余早退以保留 AI 下限保护；`caps_patrol_v20()` 补充 `CAP_BACKEND` 次级后端同步与外部限频日志区分。
  - 前台排除清单补充 OPPO/一加小艺/ColorOS 键盘、微信输入法、百度、搜狗、SwiftKey、三星输入法等；`publish_status()` 刷新实时 GPU 读回并对 4 秒内无变化状态去重落盘；修正 `limiter_tick()` 1 秒采样节拍。
- **深度睡眠与看门狗耗电优化**：
  - `scripts/deep_sleep.sh` 的 `ds_alarm_soon()` 剥离 `Intent` 的 `act=`/`action ` 字段并收紧正则，避免 ColorOS `NORMAL_SCHEDULE_TASK` 等系统调度误拦深睡；闹钟等待期轮询由 `10s` 退避至 `60s`。
  - `service.sh` 的 `stale()` 在 `90s` 默认宽限期内跳过拉起 `awk`，看门狗主循环前统一导出设备时区 `TZ`。
- **分类词库与 CI 自动化发布**：
  - `app_categories.conf` 新增 `com.bilibili.app.in`、`org.telegram.group`、`com.hupu.games`、`com.baidu.tieba`。
  - 新增 [.github/workflows/release.yml](.github/workflows/release.yml) 与 [tools/package_release.py](tools/package_release.py)，自动运行主机测试、ARM64 16KB 页对齐静态编译及 Release ZIP/APK 构建。

## 它做什么

- **平时限频**：按百分比封顶 CPU 各簇与 GPU，封顶值向下吸附到真实频点，绝不超过设定比例。
- **游戏放开**：识别到游戏、满血应用或请求开机满血时撤掉模块自己的上限，把节点交还系统调度。
- **什么 SoC 都能用**：按 `policy*` 频率表自动分档，不写死核心编号；内置主流骁龙 / 天玑平台的省电、均衡落档参数。
- **两种策略**：固定百分比封顶，或按六态负载自动给目标的智能调度。

## 核心特性

| 特性 | 说明 |
|---|---|
| 按簇自动分档 | 读每个 `policy*` 的频率表自动分档，不写死 CPU 编号；封顶值向下吸附到频点，绝不超过设定百分比 |
| 芯片预设 | 全新安装按对应 SoC 套用省电预设；可选省电 / 均衡；升级保留用户设置 |
| 禁止 GPU Boost | 默认关闭；只取消支持的 GPU 抬频请求，不改变频率上限、下限或调速器 |
| 超大核离线 | 常态关掉最高频簇；游戏、满血应用、开机满血窗口先拉回在线（最多 2.5 秒）再交还，熄屏保持离线；开机完成前不执行，退出 / 停用按账本还原 |
| 应用分类 | 视频 / 社交 / 阅读自动归类，可手动调整；每类可按 BIG / MID2 / MID / LITTLE 分别设 CPU 上限，GPU 0 = 跟随当前封顶。分类只收紧，不会抬高当前上限 |
| 智能调度 | 按六态负载、热样本和学习结果实时调整上限；可查看实际状态与采样 |
| 游戏与分应用放开 | `games.txt` 识别游戏，归还模块持有的上限与调优参数，保留厂商限制；`app_modes.conf` 支持 `full` / `keep` / 单独数值 |
| 日用内核调优 | 可选关闭、均衡、省电和自定义；只写当前系统支持的参数 |
| 辅助调速器 | 亮屏日用固定封顶可选整簇平均、最忙单核或 perf 事件。默认关闭，低载稳定后才浅收一个频点 |
| GPU 多后端 | 高通 KGSL、MTK Mali devfreq、天玑 `gpufreqv2 limit_table`，以及老 MTK 的 `gpufreq_opp_dump` + GED `custom_upbound_gpu_freq` |
| 深度睡眠 | 使用 Beta5 深睡实现，保留 Doze、白名单、唤醒统计与恢复路径 |
| 参数导入 / 导出 | 一键导出 `socfreq.conf`，粘贴导入；逐项校验、原子替换，失败不留半份配置 |

## 模块与 App

模块 ZIP 负责全部判频与限频逻辑；Android App 只是它的**控制端**，不内置第二份守护。

| | 模块版 | App |
|---|---|---|
| 限频、游戏识别、深睡 | `socfreqd` + `scripts/` | 调用已安装模块的同一份后端 |
| 界面 | 无管理器 WebUI | 独立 App 控制台 |
| 安装 / 卸载 | 模块管理器 | 由管理器负责，App 不代劳 |
| 数据 | `/data/adb/soc_freqcap` | 调用模块 API 读取、修改同一份配置 |

- **刷模块时自动安装配套 App**，不再等待音量键。包管理器未就绪会在开机后重试；没装模块时 App 只展示演示界面。
- 装全新的 APK **不会**更新模块核心；核心只随模块 ZIP 发布。
- 模块与 APK 建议使用同一版本，避免新页面调用旧后端不存在的接口。
- App 可选用 Android 无障碍入口，将前台包名提交给守护。

## 安装

需要 root（KernelSU / Magisk / APatch）。禁止 GPU Boost 和 perf 采样是否可用，以内核实际提供的节点或计数器为准。

| 管理器 | 安装 |
|---|---|
| KernelSU / SukiSU Ultra | 模块页「从本地安装」选 zip；SukiSU ≥ v4.2.1-r2 可热安装。KernelSU 稳定版 3.3.1 尚未包含热安装，需重启或等后续正式版 |
| Magisk | 模块页「从本地安装」选 zip，重启生效 |
| APatch | 模块页安装到 `/data/adb/ap/modules`，重启生效 |

升级保留 `/data/adb/soc_freqcap` 内的用户封顶与调优选择；从 Beta8 / Beta8 Fix 升级请重启一次，清除旧版未保存原值的调优节点状态。

> **装不上、提示 `Installation Blocked / A metamodule with custom installer is active`？**
> 这不是本模块的问题：你装过声明 `metamodule=1` 的模块（常见是 Hybrid Mount）又把它停用了，
> 管理器会拒绝安装任何新模块。重新启用或卸载它、重启后再装即可。
> 详细步骤见 [docs/troubleshooting.md](docs/troubleshooting.md)（「装不上：Installation Blocked」一节），
> 模块内也带了修复脚本 `tools/fix_metamodule.sh`。

## 更新

**V2.6 Beta4（26004）为实机深调 + 仓库精简版。** 本版同样不写入在线 `updateJson`，不在管理器内自动覆盖更新。[update.json](update.json) 仅记录版本元信息。要更新或安装时，只需从本仓库 [Releases](https://github.com/hyhylance/Soc-Freqcap/releases) 下载最新 `Soc-Freqcap_V2.6_Beta4.zip`，直接在 **SukiSU Ultra / KernelSU / Magisk / APatch** 中「从本地安装」刷入该 `.zip` 即可（包内已包含配套控制端 APK，升级时自动保留 `/data/adb/soc_freqcap` 已有配置；Release 页面亦保留同版本 `.apk` 供单独覆盖）。

发版流程见 [docs/cli.md](docs/cli.md) 的「版本检查」一节。

## 快速开始

```sh
D=/data/adb/modules/soc_freqcap       # APatch: /data/adb/ap/modules/soc_freqcap
$D/socfreqd status                    # 守护在不在、当前档位
$D/socfreqd probe                     # 会封到多少（只读，不改任何东西）
$D/socfreqd cores                     # 各簇当前频点与封顶
```

- **App**：打开独立控制台，查看「常态限频中」「游戏中 · 已解锁」等状态。
- **日志**：`/data/adb/soc_freqcap/socfreqd.log`；深睡日志在同目录 `dsleep.log`。
- **暂停**：App 内暂停会让守护停止并还原节点；打开 App 不会自动解除暂停、安全模式或停用状态。

## 配置

配置在 `/data/adb/soc_freqcap/socfreq.conf`，每项带注释。常用项：

| 键 | 默认 | 说明 |
|---|---|---|
| `CPU_PCT_BIG` / `CPU_PCT_MID2` / `CPU_PCT_MID` / `CPU_PCT_LITTLE` | 65 / 64 / 66 / 65 | 四簇封顶百分比；没有的簇忽略 |
| `CPU_MIN_PCT_*` | 0 | 进阶最低频百分比，0 = 跟随系统 |
| `CPU_FLOOR_M` | 0 | M 簇封顶下限（Hz，0 = 不设）；智能 / 温控 / 电量偏移都不会压到该值以下 |
| `GPU_PCT` | 45 | GPU 封顶百分比 |
| `STRATEGY` | cap | `cap` 固定百分比封顶；`smart` 六态智能调度，百分比只当天花板 |
| `APP_SWITCH_TIER` | 0 | 智能模式切前台首拍预热档：0 = 关、1 = 轻载、2 = 中载、3 = 重载 |
| `SCREEN_POLICY` | cap | 熄屏保持封顶；`uncap` 熄屏交还系统；高级用户可手工写 `keep` |
| `CAP_BACKEND` | auto | CPU 封顶第二道锁：自动叠加 MTK PPM；`sysfs` 退回只写 sysfs。隐藏项，无页面开关 |
| `INTERVAL` | 5 | 巡检间隔（秒） |

数值会被夹回合法区间，调速器名只认白名单。完整键表、分应用档位、实时偏移（PSI / 温控 / 电量阶梯）见 [配置文档](docs/configuration.md)。

## 智能调度

首页「调度策略」可在「限频 / 智能」间切换，对应 `STRATEGY=cap|smart`。

| 负载状态 | 目标（通用比例） |
|---|---|
| 空闲 | 天花板 ×45% |
| 轻载 | 天花板 ×65% |
| 中载 | 天花板 ×85% |
| 重载 | 天花板 ×100% |

每个簇按自己的 `CPU_PCT_*` 算，重载就是天花板；部分机型对超大核与主簇另有细分比例。
切换带驻留与回差，参数可在页面调整。
智能模式由 FSM 独占：PSI 借额度和实时温控都不生效；电量阶梯仍保留。
插电时充电地板仍会把目标抬高，省电对比请拔电。游戏、满血、熄屏交还三条路径两种策略完全一样。

## 模块目录

```text
/data/adb/modules/soc_freqcap/     # 模块本体（升级会重建）
├── socfreqd                       # 守护（静态 aarch64）
├── api.sh                         # App 调用的模块后端
├── scripts/deep_sleep.sh          # 深睡脚本
├── adapt/                         # 芯片适配表
└── module.prop

/data/adb/soc_freqcap/             # 可变数据（升级保留）
├── socfreq.conf                   # 运行配置
├── games.txt / app_modes.conf / app_categories.conf
├── dsleep.conf                    # 深睡与白名单
├── run/                           # 状态、账本、pid
└── socfreqd.log / dsleep.log
```

卸载会先停止守护、按账本还原被改过的节点，再删除模块目录和整个 `/data/adb/soc_freqcap`
（配置、名单、日志一并删除）。需要保留配置请先导出或自行备份。

## 文档

| 文档 | 内容 |
|---|---|
| [设计与行为](docs/design.md) | 按簇分档、封顶吸附、与系统调度相处 |
| [视觉语言](docs/design-language.md) | G2 连续圆角、材质分层、控件与验收 |
| [安装、升级与卸载](docs/install.md) | 兼容性、KernelSU 热安装、卸载 |
| [配置](docs/configuration.md) | 全部配置键、分应用档位、实时偏移、SoC 频率表 |
| [日用内核调优](docs/kernel-tune.md) | 均衡、省电和调优边界 |
| [深度睡眠](docs/deep-sleep.md) | Doze 时序、豁免、唤醒榜、待机耗电排查 |
| [芯片适配包](docs/adaptation.md) | 自动探测扑空时怎么导出、修改、验证 |
| [界面](docs/webui.md) | 页面资源、主题、发行商词典与图标 |
| [命令行与音量键](docs/cli.md) | `socfreqd` 子命令、`action.sh` 按键菜单、版本检查与发版流程 |
| [排查与恢复](docs/troubleshooting.md) | 卸载残留、管理器输出、已知边界 |
| [开发与自检](docs/development.md) | 文件清单、测试命令、从源码编译 |

## 反馈

- 本分支问题反馈：[GitHub Issues](https://github.com/hyhylance/Soc-Freqcap/issues)
- 上游原项目：[Mess1on/Soc-Freqcap](https://github.com/Mess1on/Soc-Freqcap)
- 提交问题请附：机型 / 系统 / 管理器版本、`socfreqd status` 输出、`socfreqd.log` 末尾若干行，以及复现步骤。
- 涉及具体的应用名单或账号信息，请先自行删减。

## 许可

本项目以 **GNU General Public License v3.0（GPL-3.0）** 发布。完整条款见 [LICENSE](LICENSE)，版权与许可声明见 [NOTICE.md](NOTICE.md)。

再分发时请保留版权与许可证声明、提供完整对应源码，并让修改版继续以 GPL-3.0 授权。本软件不提供任何担保。
