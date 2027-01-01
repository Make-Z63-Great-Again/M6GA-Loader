# M6GA-Loader

> [!NOTE]
> **v0.1.8 正式发布版。** 基于 A10（T13），保留 Loader ABI 3，版本号透传为 `v0.1.8`。发布构建使用 `--p1 --boot-timing`。
> A10 已有单次真机冷启动记录，v0.1.8 重新构建后的二进制尚未真机验证。P1 在该次真机记录中未命中缓存，双卡、拔插及热恢复仍需验证。

**可选实验 R4 · v0.1.9-rc.4**　面向 Z6III C2.01 的 A 槽 exFAT 冷启动。沿用 T19 的 150 ms 空闲确认，增加 R3 的原厂文件服务忙碌检查。已做离线对照，仍有持续慢读场景未通过。[R4 验证和回退](docs/r4.md) · [上一版 T19](docs/t19.md)

Loader 校验完整原厂 C2.01 EG 和 CRC16 后，用去掉末尾两个字节的原厂正文计算交接摘要，恢复 v0.1.1 的 `P_236BBD`。推荐搭配 [Z63RT v0.1.5](https://github.com/Make-Z63-Great-Again/z63-runtime/releases/tag/v0.1.5) 使用（其双身份 BOOT 可识别 `P_236BBD`，并支持冷启动加速与未断电热恢复）。仅接受 `P_D78E4D` 的旧 Port 需要重新构建，改文件名无效。

> [!important]
> 该 Loader 有两种加载方式。
> 1. 通过 ZFlashKit，使用 CFB 卡加载 SAPP 直接写入机内 NOR 芯片的 EG 固件区域。
> 2. 通过仓库内解包工具对官方固件解包、将 Loader 写入至固件的 EG 部分，重新封包后，使用机内的固件升级程序进行升级。该方法不要求 CFB 卡。
>
> 本仓库直接提供第一种加载方式的 zplugin 二进制文件，对于第二种方式，本仓库只提供对于原版固件的二进制差分文件，您可以 [从差分恢复完整固件](#从差分恢复完整固件)。
> 该 Loader 支持 CFB 卡和 SD 卡。

Z63-Ultra 的卡载引导器和离线固件工具，当前支持 Nikon Z6III C2.01。Loader 嵌入 EG，在后台确认电源、界面和存储卡就绪后打开卡根目录下的 `FENESTRA/BOOT.BIN`。每轮先尝试 A 槽 CFexpress，再尝试 B 槽 SD。

本仓库负责到 BOOT 入口交接为止。Core、Port、插件与卡上资源由运行时项目提供。所有命令只处理本地文件，不连接相机，不写机身 Flash。EG 中的卡载引导器和尼康独立的 NOR LOADER 分区是两个不同组件。

- [从原版固件到 Loader、zplugin 和更新包](docs/build.md)
- [WonderLantern 兼容性及差异](docs/upstream.md)
- [双卡启动、控制页与 BOOT ABI](docs/card-payload.md)
- [v0.1.3 历史改动与结论](docs/v0.1.3-notes.md)
- [C2.01 地址配置](profiles/z63-c201.toml) · [参考产物及验证范围](docs/verification.md)

## v0.1.7 USB 启动

充电期间若先收到 APP_READY，电源恢复后仅收到取消关机事件（16），空闲的 Loader 也能继续启动。关机清除空闲状态下的旧事件，重复通知不会创建第二个任务。启动仍需确认电源、界面与挂载状态。

USB 枚举和 PTP 就绪是两个时间点。Loader 不接管 USB，冷启动首条命令的等待由 USB/IP 主机客户端处理。见[离线验证记录](docs/verification.md#v017-usb-启动与-ptp)。

## v0.1.6 启动与读取

- 挂卡先到时只记录事件，等到原厂 APP_READY 才允许启动读卡任务。挂卡确认期为 150 ms，仅有 APP_READY 和盘状态时保留 500 ms。等待期间收到明确挂卡事件可提前结束确认，接近超时时保留来不及处理的通知。
- BOOT 每次最多直接读取 64 KiB。遇到短读，最多中转 511 字节即可恢复对齐。Core 接口继续使用独立的 32 KiB 中转缓冲区。
- 主机打包器按完整文件检查 16 MiB 上限，并拒绝重复或未递增的 PIE 重定位项。

## v0.1.4 改动

- **交接身份**：校验完整原厂 EG 与 CRC16 后，用去掉末尾 CRC16 的原厂正文计算摘要，恢复 `P_236BBD`。
- **稳定时序**：移除 `0x17a00000` EXS 槽位检测和 `100 ms` 激进快路径；收紧事件分发仅处理挂载完成（25）、应用就绪（20）、关机（8）与热恢复（16），避免早期 `CREATE_2ND`/`INIT_2ND` 引发的时序回退（见 [Issue #2](https://github.com/Make-Z63-Great-Again/M6GA-Loader/issues/2)）。
- **挂载轮询**：读卡前检查电源及原厂「设定菜单」/字体根（不要求「我的菜单」已初始化），稳定等待完整 `500 ms` 后，在 `10 s`（`MOUNT_MS = 10000u`）内按 `250 ms` 轮询 A/B 槽。仅收到挂卡事件 25 时，即使盘状态滞后也尝试打开 A/B；仅 `APP_READY` 时仍只访问已就绪盘。
- **未断电热恢复**：通过控制页 `+64`（`seen_shutdown`）在收到关机事件（8）时记录关机标志；若仍处于 `READY`/`SKIPPED` 且未断电，收到 `16`/`20`/`25` 且电源恢复时重置控制页并重新启动。
- **上游同步与测试**：保留 ABI 3、A 优先 B 回退与 `FX_BOOT_GATE_APP_READY` 同步；`tools/qemu_boot.py` 支持分别验证 M6GA-Fenestra 与 Z63RT。详见[验证记录](docs/verification.md)。

### 兼容性与验证

- 推荐搭配 [Z63RT v0.1.5](https://github.com/Make-Z63-Great-Again/z63-runtime/releases/tag/v0.1.5)。其双身份 BOOT 识别 `P_236BBD`，并支持冷启动加速与未断电热恢复。
- v0.1.4 与 Z63RT v0.1.5 的联合 QEMU 回归通过：`phase=4`、`result=0`、`loaded=5`、`failed=0`，三颗 EG 核的「我的菜单」均为 25 行并正常关机。
- 真机验证范围是 Z6III C2.01、拔掉 Type-C、单 SD B 槽：冷启动和关机后立刻开机的热恢复通过。其他双卡组合仍在持续观察。
- 仅接受 `P_D78E4D` 的 Port 需要按 `P_236BBD` 重新构建；修改 Port 文件名不能改变其内部身份。

## v0.1.3 历史记录

以下内容仅说明 v0.1.3 分支及其测试，不代表后续版本的行为。v0.1.4 已恢复 `P_236BBD`、移除 `100 ms` 快速路径并统一使用完整 `500 ms` 稳定期。

以 v0.1.2 为基础，保留或补回 v0.1.1 的优点。交接身份与 v0.1.2 相同。

### 改动

- **挂载时机**：收到挂卡完成事件后，A 卡已就绪，或 B 卡已就绪且 A 槽检测为空，均可在持续确认约 100 ms 后尝试读取 BOOT.BIN。其他情况保留约 500 ms 确认窗口。每轮仍先尝试 A。
- **文件访问** 收到挂卡事件 25 后，盘状态和槽位检测只用于加速。确认期结束后每轮依次尝试 A、B，最多四轮，间隔 200 ms。只有 APP_READY 时仍只访问就绪盘。每次打开前复查电源和取消状态。首次打开成功后固定盘符，短读或校验失败不会切换到另一张卡。
- **计时方式**：等待时间取自系统计数器，盘状态约每 20 ms 查询一次。
- **后插卡**：开机时没等到卡或没有打开 BOOT 时回到空闲，之后插卡仍可加载。空闲时关机不再留下取消标志。
- **慢加载**：运行时每次查询挂载状态都会重新开始 10 秒空闲计时，不再因加载较慢被误取消。30 秒总上限不变。

### 与旧版对比

| 项目 | v0.1.1 | v0.1.2 | v0.1.3 |
|---|---|---|---|
| 交接身份 | P_236BBD | P_D78E4D | P_D78E4D |
| 冷启动时实际触发加载的事件 | 挂卡完成 | 挂卡完成 | 挂卡完成 |
| A 卡就绪后的确认时间 | 约 500 ms | 约 500 ms | 约 100 ms |
| 仅 SD 就绪并确认 A 槽为空 | 约 500 ms | 约 500 ms | 约 100 ms（主机测试） |
| 16 KiB 读卡缓冲区，A 优先、B 回退 | 有 | 有 | 有 |
| 空闲时关机 | 不留取消标志 | 会留下 | 不留取消标志 |
| 写入 BOOT | 批量 | 逐页并逐步检查 | 逐页并逐步检查 |

v0.1.2 另外监听五个更早的应用阶段事件。模拟器冷启动记录显示，它们都早于电源就绪，会被跳过。

### 兼容性

| 组件 | 能否搭配 v0.1.3 |
|---|---|
| Z63RT v0.1.2 或更新版本 | 可以 |
| Z63RT v0.1.1 | 不可以 |
| 上游 Fenestra 00c83d8 | 可以，模拟器已测 |
| 只提供 P_236BBD.BIN 的 M6GA-Fenestra Port | 不可以，需按完整身份重新构建，改文件名无效 |

### 模拟器测试

下表为 SD 提速前的 1fcc32c 在 QEMU 虚拟 A 槽的结果。M6GA Port 是本地按完整身份重新构建、并带换页修复的版本，不是已发布的 Port。未带该修复的 Port 搭配 v0.1.1 和 v0.1.2 时，都曾在启动阶段偶发停住。

| 项目 | 结果 |
|---|---|
| 与 v0.1.2 交替冷启动各 30 次 | 两版均 30/30 成功 |
| 同一组测试，挂卡到交接 BOOT 的中位时间 | v0.1.2 为 1.73 秒，v0.1.3 为 0.36 秒 |
| 另外 14 次启动后关机，关机时间 1.2 至 12 秒 | 14 次均关机，13 次加载成功。另一次模拟器停顿数秒，Port 读取超时 |
| 上游 Fenestra 启动和关机 | 4/4 成功 |
| Z63RT 加载五个插件并关机 | 4/4 成功 |
| 无卡、缺少或损坏 BOOT.BIN | 不交接，正常关机 |
| 开机约 9 秒后插卡 | 2/2 加载 |

模拟器会放大 v0.1.2 的等待，上述时间不能当作真机时间。按代码中的时长计算，A 卡启动约提前 0.4 秒。

### 尚未确认

- 真机启动时间、机身更新、软关机唤醒和充电状态。
- B 槽和双卡同时使用，模拟器只有 A 槽。
- v0.1.2 发布说明中的约 5 秒关机超时没有复现，原因仍未确定。

更多细节见 [结论文档](docs/v0.1.3-notes.md) 和 [验收与历史记录](docs/verification.md)。

## 从差分恢复完整固件

适用于 **Nikon Z6III C2.01**。下表对应历史 v0.1.4 Release，只需要 Python 3.11 或更高版本的标准库，无需 RSA 密钥、LLVM 或解包工具。整个合成过程在电脑上完成。

1. 在 [v0.1.4 Release](https://github.com/Make-Z63-Great-Again/M6GA-Loader/releases/tag/v0.1.4) 下载 `z63-c201.z63diff` 和该标签对应的源码压缩包，解压源码。走差分路线只需要这两项。`.zplugin` 供 ZFlashKit 直接使用，无需再合成固件。
2. 从尼康获取原版 C2.01 更新文件 `Z6_3_0201.bin`。把它和 `z63-c201.z63diff` 放在解压后的 `loader.py` 同一目录。
3. 在该目录打开终端，按操作系统执行下面的一条命令。默认输出到新文件 `restored/Z6_3_0201.bin`，保留原版文件。若输出文件已存在，请更换输出路径。

**macOS / Linux**

```sh
python3 loader.py apply --profile profiles/z63-c201.toml \
  --original Z6_3_0201.bin --patch z63-c201.z63diff \
  --output restored/Z6_3_0201.bin
```

**Windows PowerShell**

```powershell
py -3 loader.py apply --profile profiles/z63-c201.toml --original Z6_3_0201.bin --patch z63-c201.z63diff --output restored/Z6_3_0201.bin
```

工具会核对原版文件、差分校验和、记录边界及合成结果。成功后，请将终端输出的 `modified_sha256` 与下表最后一行对照。任一校验失败或摘要不同，请停止使用该文件。

| v0.1.4 文件 | 字节 | SHA-256 |
|---|---:|---|
| 原厂 C2.01 更新包 | 117,641,453 | `2369c01dcc194c1b9517e91ad2ee8bab8ff03cf52635473404ce8553b59ce131` |
| bootstrap.bin | 8,160 | `77a65d3ce1c2172f4782901755e107524c3b18a73ef025f4efe9bcd57c2b401c` |
| z63-ultra-c201-loader.zplugin | 32,024 | `179420b84e9dfae338c7da4a1161cd00e455f1e2e84c1d67184f25431c74c7e5` |
| z63-c201.z63diff | 8,330 | `f3f0c5e77057a65427d1f4ba57158cf1e38ab2ae84ce9e6f32610aabe7c2b6c8` |
| restored/Z6_3_0201.bin（合成后的修改版固件） | 117,641,453 | `9b1c423e55e84b3fe711c6e8616dd688e4d50b97ff9f5b2e8c4ae9baf9de974f` |

[验证记录](docs/verification.md) 给出了用原厂包和发布密钥对 v0.1.4 的重新构建结果。两条注入路径、原厂往返、重封包和差分还原均通过；本地生成的 zplugin 与差分同 GitHub Release 资产逐字节一致。

> [!WARNING]
> 合成的文件是修改版固件，版本号仍为 C2.01。校验通过仅证明文件与本次发布的目标一致。机身可能拒绝同版本升级。请勿将差分文件直接交给机身升级程序。运行时和插件需另外准备；v0.1.4 的真机结果目前仅覆盖单 SD B 槽，详见[验证边界](docs/verification.md#真机验证边界)。

开发者可通过 [loader.py diff 生成差分](docs/build.md#完整固件二进制差分)。

## 快速验证

需要 Python 3.11+ 和 LLVM，命令行应可找到 `clang`、`ld.lld`、`llvm-objcopy`、`llvm-nm`。请自行准备原厂 C2.01 更新包和本地 RSA 密钥文件。已有原版 EG 时，[单独构建](docs/build.md#构建-loader)无需密钥。

以下为 macOS / Linux 示例。在仓库根目录运行。将环境变量 `STOCK`、`KEY`、`OUT` 分别设为原厂更新包路径、PEM 路径、尚不存在的输出目录。建议将输出放在仓库外。

```sh
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r tools/fm-tools/requirements.txt
python tools/verify_release.py --profile profiles/z63-c201.toml \
  --package "$STOCK" --rsa-key "$KEY" --output "$OUT"
```

脚本依次解包、编译、生成补丁、分别通过裸二进制和补丁生成 EG，再逐字节比对两个 EG。通过后会验证原厂无修改往返，换入新 EG，重封包并重新解包核对全部组件。最后自动生成 z63-c201.z63diff 并用原件还原 restored.bin，逐字节比对重封包结果。最终报告为 `$OUT/verify.json`。离线校验无法保证相机接受同版本更新，也不验证任意第三方 BOOT 的行为。

## 目录

| 路径 | 职责 |
|---|---|
| `loader.py` | 命令行入口，运行 `python loader.py --help` 查看子命令 |
| `profiles/` | 机型、版本、原厂文件摘要、地址与事件号 |
| `src/`、`include/` | AArch64 引导器、卡 I/O、容器解析及交接接口 |
| `host/` | LLVM 编译、补丁生成与回放、EG 校验和修改 |
| `tools/fm-tools/` | NG 固件包解包和重封包库 |
| `tests/` | 合成样本、C 读取器与错误输入测试 |

## 来源和许可

Loader 源码、相关头文件、工具和接口文档基于 [Z63-Ultra/fenestra-z6iii 的 21098a6](https://github.com/Z63-Ultra/fenestra-z6iii/tree/21098a6)，沿用 [CC BY-NC-SA 4.0](LICENSE)。本地改动包括双卡启动、异步调度、分块读取、关机取消、独立构建和 EG 文件处理。文档从原项目的 card-payload.md 与 C201-EG.md 整理而来，按当前实现更新。

`tools/fm-tools` 保留 Ying 的 [MIT 许可](tools/fm-tools/LICENSE)，本仓库的原版身份目录仅包含 C2.01。不要提交厂商固件、解包目录、密钥、机身备份或构建产物。
