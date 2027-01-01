# 游戏外放杜比 (`GameSpeakerDolby`)

在 DSP 侧挂入杜比并实时镜像系统或第三方 DAX3 调音，保留游戏 `FAST` / `RAW` 原生低延迟不卡顿，仅作用于外放。

> 当前版本：**v1.3.1** ｜ 作者：**月见里幽瞳 / Gemini** ｜ 适用范围：**高通 AudioReach + 澎湃OS（HyperOS）内置杜比 DAX3 机型，按能力自动检测**（已实机验证：REDMI K90 Pro Max `myron`）

---

## 核心特性

- **保留原生低延迟不卡顿**：不剥离 `AUDIO_OUTPUT_FLAG_FAST` / `RAW`，直接在高通 AudioReach DSP 拓扑侧插入 `MiDolbyFast`（`TAG 0x0C00FA53`）。
- **同时覆盖两条游戏快轨**：
  - `FAST | PRIMARY`（`PAL_STREAM_LOW_LATENCY`，4 键 GKV `0xA100000E` → `0x7f11` / `0x7f12`）
  - `FAST | RAW`（`PAL_STREAM_ULTRA_LOW_LATENCY`，3 键 GKV `0xA1000011` → `0x7f11` / `0x7f12`）
  - 覆盖普通 `AudioTrack` 以及 AAudio / Oboe / OpenSL ES 等原生低延迟游戏音频。
- **零内置调音，动态实时镜像**：不修改 `dax-default.xml`、`audio_effects_config.xml`、`audio_module_config_primary.xml`、`MiSound.apk` 或任何系统 `.so`。
  - **独立使用**：无第三方音效模块时，直接镜像系统自带杜比全景声的当前参数。
  - **兼容第三方 DAX3 调音模块**：如 `k90pm_audio_plus` 等修改 `dax-default.xml` 的模块，会自动镜像其生效参数。
- **仅作用于外放**：耳机 / 蓝牙 / USB 等非外放路由自动退避，不干预原生通路。
- **非媒体流自动直通防破音（v1.2.3+）**：仅对活跃媒体/游戏流（`STREAM_MUSIC` / `USAGE_MEDIA` / `USAGE_GAME`）启用杜比，铃声、闹钟、通知与系统提示音直通原厂通路，修复响铃瞬间破音问题。
- **刷入即检（全中文，按能力不按机型）**：安装阶段全流程中文输出（含详细失败原因）；在**小米/Redmi/POCO 骁龙机型**上若兼容性条件不满足，会自动在安装界面打印不含隐私数据的诊断摘要（HAL 位数、AudioReach 库、VINTF/AIDL 服务、ACDB 扫描与 `IDms`/`IPAL` 探测结果），方便截图或保存日志反馈适配。
- **独立挂载，不依赖元模块（v1.2+）**：补丁后的 ACDB 存放在模块私有路径 `acdb/patched.acdb` 并启用 `skip_mount`，通过 `mount_acdb.sh` 在 `post-fs-data` 与 `post-mount` 双阶段自行 `mount -o bind`，兼容 `hybrid_mount`、`meta-overlayfs`、`meta-magic_mount`、Magisk、APatch 及无元模块的 KernelSU。
- **轻量 WebUI 与安装后运行诊断（v1.3.0+）**：内置 KernelSU WebUI（单行 JSON 通信，兼容 KSU-Next），可查看 HAL Hook、命中计数、活跃流（`ll` / `ull` / `ll+ull`）、调音指纹、**异步检测的调音来源**与音量，支持开关与强制重同步；新增「运行诊断」卡片（9 项状态清单、一键复制与可折叠纯文本报告）。
- **动态模块状态前缀（v1.3.0+）**：守护进程实时更新 `module.prop` 的 `description` 前缀（如 `[运行中 · 4声道]` / `[运行中 · 4声道 · RT]` / `[待开启系统杜比]` / `[已停用]` / `[异常 · ...]`），在管理器列表一眼可见运行状态。
- **可选音频线程实时调度 RT（v1.3.0+，默认关闭）**：WebUI 与 CLI（`rt-enable` / `rt-disable`）可按需开启 `SCHED_FIFO` 优先级提升，仅在 `synced` 状态对 HAL / `audioserver` / 活跃媒体应用音频线程生效；不降低已有更高优先级线程，停止、切出外放或异常时自动恢复原调度策略。
- **按特征检测冲突模块（v1.3.1+ 精确解析）**：安装脚本与运行诊断会扫描已启用模块中的 `libaaudio_internal*.so`（解锁 `MMAP_NOIRQ` 绕过杜比）、同名 ACDB 与旧版 `speaker_fast_dolby`，并**精确解析 `audio_module_config_primary.xml`（及当前生效挂载文件）中 `<mixPort>` 的 `FAST`/`RAW` 标志**，仅在实际剥离时报警，避免对完整保留快轨的调音模块误报。
- **通话挂断/路由切换恢复修复（v1.3.1+）**：HAL Hook 每次 `acdb_ioctl` 与每秒兜底同步共享内存 `vendor.audio.fastdolby.request`（防止 `resetprop -n` 跳过 futex 唤醒导致状态卡死）；守护进程在通话与耳机切换期间保持 `request=dolby`（非外放仍直通原厂），并在 `hal_hits` 变化时自动清除缓存强制重同步，避免游戏中接挂电话后音效丢失。

---

## 适用范围与前置条件

### 能力检测（v1.1 起不再硬校验机型）
刷入时 `acdb_fast_patcher inspect` 会扫描 `/odm/etc/acdbdata` 与 `/vendor/etc/acdbdata` 下的 ACDB，满足以下全部条件才允许安装：

| 检测项 | 来源 | 说明 |
|---|---|---|
| 扬声器杜比模板 | 外放 4 键图（优先 `DEEP_BUFFER` → `PCM_OFFLOAD` → `COMPRESSED`）中的 Dolby DAP `0x100108DB` | 参数数量动态读取，不再固定 95 项 |
| **扬声器声道数** | 杜比后级 MFC `0x07001015` 的 `0x08001024`（输出声道 / 采样率 / 位深）与 `0x0800101F`（输入声道） | 支持 **1 / 2 / 3 / 4 声道**；仅当 MFC 输入为 4 声道时才应用杜比 2→4 矩阵，单/双扬声器保持原厂矩阵 |
| 外放 LL 图 | `0xA100000E` + 扬声器 + 实例 1（实例 2 可选） | `0xAC000000` 键值自动识别并写入 `vendor.audio.fastdolby.ll_devpp` |
| 外放 ULL 图 | `0xA1000011` + 扬声器 | 可选；缺失时只挂 LL，守护进程跳过 ULL 同步 |
| 声道交叉校验 | `resourcemanager*.xml` 中 `PAL_DEVICE_OUT_SPEAKER` 的 `<channels>` | 仅提示，以 DSP 侧 ACDB 为准 |

检测结果保存在 `/data/adb/GameSpeakerDolby/device.conf`，WebUI 会显示识别到的外放声道数。

### 前置条件
- **平台**：高通 AudioReach（`audiohalservice.qti` + `libar-gsl.so` / `libar-acdb.so` / `libar-pal.so`），arm64
- **系统**：澎湃OS（HyperOS），带原厂杜比 DAX3（`vendor.dolby.dms.IDms/default`）与 `vendor.qti.hardware.pal.IPAL/default`
- **环境**：KernelSU / Magisk / APatch + **Zygisk 实现**（推荐支持 `zn_modules.txt` / Native API 4 的 **Zygisk Next（>= 864）** / **KriZygisk**，或普通 Zygisk 搭配 **ZNNext**；实测 NyaZygisk v2.7.2 目前无法注入高通 vendor 音频 HAL，已向[上游反馈 #113](https://github.com/HSSkyBoy/NyaZygisk/issues/113)；其他 Zygisk 实现会给出警告但允许安装测试）（无需特定元模块）
- **系统设置**：声音设置中需开启**杜比全景声**（关闭时模块会自动退避至 `dolby_inactive`）

### 暂不支持
- 非高通 AudioReach 平台（联发科 / 麒麟 / Exynos / 老 QDSP6）
- 外放链路中没有杜比 DAP（`0x100108DB`）或杜比后级 MFC 的 ACDB，以及无 `IDms` 服务的 ROM（刷入时会直接拒绝）
- 除 `myron` 外的机型目前只做了离线合成 ACDB（1/2/4 声道）验证，欢迎反馈实机结果

### 共存与注意事项
- 若此前刷过旧模块 ID `speaker_fast_dolby`，请在安装 `GameSpeakerDolby` 前先在管理器中**卸载旧模块**，避免 ACDB 与守护进程冲突。
- 若同时安装了 **HyperAudio**：请不要将外放游戏加入 HyperAudio 的「音效 / 剥离 FAST」名单或「AAudio MMAP 解锁」名单；如需降低音频线程抖动，可仅保留 HyperAudioRouter 的白名单线程实时优先级调度（`chrt`）。
- 本模块只处理**杜比 DAX3** 链路，不接管软件层 `EffectChain` 音效（如 ViPER4Android / JamesDSP / Wavelet）。

---

## 工作原理

| 组件 | 产物 | 职责 |
|---|---|---|
| `native/acdb_fast_patcher.c` | `module/bin/acdb_fast_patcher` | 安装时按能力从原厂 ACDB 动态发现扬声器 Dolby DAP（`0x100108DB`）模板与杜比后级 MFC（`0x07001015`）的声道 / 采样率 / 位深，为外放 LL（4 键 `0xA100000E`）与 ULL（3 键 `0xA1000011`，可选）追加 `0x7f11` / `0x7f12` 快轨杜比图；保留全部原厂图与 HPCM/`MiGameDAP`，支持 `inspect` / `patch` / `check`、幂等重跑与自检。 |
| `native/fastdolby_hal_zn.cpp` | `module/zn/lib64/libfastdolby_hal_zn.so` | Zygisk Next Native API 4 模块，仅注入 `/vendor/bin/hw/audiohalservice.qti`。通过 `/proc/self/maps` + ZN Symbol Resolver 定位 `acdb_ioctl` 并对 `libar-gsl.so` 安装 PLT Hook，将外放 LL/ULL GKV 的 `0xAB000000` 由 `1\|2` 重映射为 `0x7f11\|0x7f12`，通过属性 `vendor.audio.fastdolby.hal_state` 输出遥测状态。 |
| `native/fastdolbyd.cpp` | `module/bin/fastdolbyd` | 独立 C++ 守护进程与 CLI（零 Java/APK 依赖）。通过 `IDms/default`（`'GSDP'`，84 项 FourCC → DSP PID 映射）读取实时杜比参数，经 `IPAL/default`（`PAL_CUSTOM_PARAM_AR_UI_EFFECT`）差量同步到活跃的 LL（`1`）/ ULL（`19`）快轨流，并同步扬声器 Q12.4 音量（`0x00010728`）。 |
| `module/webroot/` | KernelSU WebUI | 展示运行阶段、HAL Hook 状态/PID、ACDB 状态、当前路由、FAST 命中数、DMS 参数与指纹、外放音量，支持开关切换与强制重同步。 |

---

## 安装与使用

1. 前往 [Releases](../../releases) 下载 `GameSpeakerDolby-v1.3.1-ksu.zip`。
2. 在 KernelSU / Magisk 中刷入（或通过 `adb` 安装）：
   ```sh
   adb push GameSpeakerDolby-v1.3.1-ksu.zip /sdcard/Download/
   adb shell su -c "/data/adb/ksu/bin/ksud module install /sdcard/Download/GameSpeakerDolby-v1.3.1-ksu.zip"
   ```
3. 确认刷入日志末尾显示 `[完成] 全部能力检测通过（N 声道外放），请重启设备生效！` 后**重启设备**。
4. 重启后可在 KernelSU 模块列表中点击 **WebUI** 查看实时状态，或点击 **Action** 按钮快捷切换启停。

### 常用诊断命令

```sh
# 一键运行安装后诊断（默认纯文本；可加 --json / --oneline 输出结构化 JSON）
su -c "/data/adb/modules/GameSpeakerDolby/bin/fastdolbyd diagnose"
su -c "/data/adb/modules/GameSpeakerDolby/bin/fastdolbyd diagnose --json --oneline"

# 启停可选的音频线程 RT 调度（默认关闭）
su -c "/data/adb/modules/GameSpeakerDolby/bin/fastdolbyd rt-enable"
su -c "/data/adb/modules/GameSpeakerDolby/bin/fastdolbyd rt-disable"

# 只读探测 DMS / IPAL / 音量 / 杜比开关
su -c "/data/adb/modules/GameSpeakerDolby/bin/fastdolbyd probe-dms"

# 查看守护进程与同步状态（加 --oneline 输出单行 JSON）
su -c "/data/adb/modules/GameSpeakerDolby/bin/fastdolbyd status"

# 查看 HAL Hook 遥测属性
getprop vendor.audio.fastdolby.hal_state

# 查看独立挂载日志（排查 acdb_mismatch_or_missing）
su -c "cat /dev/.GameSpeakerDolby/mount.log"

# 查看能力检测结果（ACDB 路径 / 外放声道数 / devpp / 是否有 ULL）
su -c "cat /data/adb/GameSpeakerDolby/device.conf"

# 校验已挂载的 ACDB 补丁状态（路径以 device.conf 中 acdb_rel 为准）
su -c "/data/adb/modules/GameSpeakerDolby/bin/acdb_fast_patcher check /odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb"
```

### 卸载

直接在 KernelSU / Magisk 中卸载本模块并重启即可；`uninstall.sh` 会自动停止守护进程、复位属性并清理 `/data/adb/GameSpeakerDolby` 与 `/dev/.GameSpeakerDolby`，系统分区全程零永久修改。

---

## 从源码构建

需要 Windows PowerShell 与 Android NDK r27c（可在 [build.ps1](build.ps1) 中修改 `$NdkBin` 路径）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

构建产物：`dist/GameSpeakerDolby-v1.3.1-ksu.zip`

构建过程中会自动执行 `node --check module/webroot/app.js` 与 `node tests/test_webui_dom.js` 做 WebUI 语法和 DOM ID 静态校验。

离线校验 ACDB 补丁（需自行从设备提取 `refs/Mi_acdb_cal.acdb.stock` 与参考 `refs/Mi_acdb_cal.acdb.myron_ref`；`patcher_host.exe` 可用 zig 以 `-target x86_64-windows-gnu` 编译同一份源码）：

```powershell
.\build\patcher_host.exe patch .\refs\Mi_acdb_cal.acdb.stock .\build\out.acdb
python .\tests\verify_acdb.py .\build\out.acdb
# 1/2/4 声道合成 ACDB 能力检测回归
python .\tests\synthetic_channels.py .\build\patcher_host.exe .\refs\Mi_acdb_cal.acdb.stock .\build\syn
```

---

## 作者与致谢

- 作者：**月见里幽瞳 / Gemini**
- 参考：感谢 Myron Audio Overhaul 在高通 AudioReach ACDB / GSL / PAL 链路上的技术启发；本项目在此基础上独立实现零自带调音的动态补丁、LL+ULL 双快轨覆盖及实时镜像守护进程。
- 说明：仓库仅包含源代码与模块脚本，不包含任何原厂专有 `.acdb` 文件或系统镜像提取物。
