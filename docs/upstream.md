# Z6III C2.01 与 WonderLantern 的兼容性

参照 [Fenestra release/v1.0 的 00c83d8](https://github.com/WonderLantern/Fenestra/tree/00c83d8ad6c945468fa0c7f3d3d7bc4a3ea5d747)。本页的当前行为表对应 **v0.1.4**。

v0.1.4 在验证完整原厂 EG 和 CRC16 后，用去掉末尾 CRC16 的原厂正文摘要交接 `P_236BBD`。它与 `P_D78E4D` 是不同身份：只认后者的 Port 即使改文件名也不会匹配，需要按 `P_236BBD` 重新构建。WonderLantern 参考 Port 使用完整组件身份，不能未经适配直接作为 v0.1.4 的配套 Port 使用。

## 当前差异

| 项目 | WonderLantern 00c83d8 | M6GA v0.1.4 |
|---|---|---|
| 交接 | FNB3、PIE、Loader ABI 3 | 相同，控制页还使用额外启动状态位 |
| 启动事件 | 多个早期事件，等待加载进度 | 其他事件交还原厂；异步路径只处理挂载完成（25）、应用就绪（20）、关机（8）和热恢复（16） |
| 读卡前检查 | 上游配置的就绪条件 | 电源、原厂设定菜单、字体根和挂载状态就绪后统一等待完整 `500 ms`，不使用激进快路径 |
| 卡槽 | Z6III 固定 A | 在 `10 s` 窗口内每 `250 ms` 按 A、B 顺序探测；首次打开成功后固定盘符 |
| EG 身份 | 完整组件身份 | 去掉末尾 CRC16 的原厂正文摘要，标签 `P_236BBD` |
| 关机与热恢复 | 上游提交与清理流程 | 非空闲 Loader 记录 `seen_shutdown`，未完成阶段另设取消位；不断电的 `READY`/`SKIPPED` 状态可由 16、20、25 事件重新启动 |
| 文件读取 | 上游配置的原厂文件接口 | 保留 C2.01 接口、长度检查、16 KiB 对齐缓冲和 16 MiB 文件读取上限 |
| 工作任务 | 栈 32 KiB，优先级参数 20 | 栈 128 KiB，优先级参数 30 |
| DDR 上界（不含） | `0xa40000000` | 相同 |
| 补丁 | 完整 EG 范围的 v6 | 生成正文范围 v6；v0.1.4 zplugin 含 766 条记录 |

## 当前兼容性

- **Z63RT v0.1.5：推荐。** 它的双身份 BOOT 识别 `P_236BBD`，并支持冷启动加速与未断电热恢复。与 v0.1.4 Loader 的联合 QEMU 回归通过；Z6III C2.01 真机在单 SD B 槽完成冷启动与立即热恢复。
- **只接受 `P_D78E4D` 的 Port：不兼容。** 必须按 `P_236BBD` 重新构建，修改文件名无效。
- **WonderLantern 00c83d8 的原始 BOOT 与 Port：不能直接作为 v0.1.4 的即用组合。** 上游参考 Port 面向完整组件身份；需要另行适配和验证。
- v0.1.4 的真机结论目前只覆盖上述单 SD B 槽组合；其他槽位、双卡并存、不同 Port 或运行时组合仍需分别验证。

## v0.1.4 联合回归

v0.1.4 发布验证将 Loader 与 Z63RT v0.1.5 一起运行在 QEMU 中：到达 `phase=4`、`result=0 (OK)`，加载 5 个插件、失败 0 个，三颗 EG 核的「我的菜单」均为 25 行并正常关机。真机使用同一推荐运行时，在单 SD B 槽验证冷启动和关机后立刻开机的热恢复。发布验证摘要和范围见 [verification.md](verification.md)。

## 本地回归

以下命令使用本地上游源码、两边构建目录和 qemu-z63 的 `.local` 模拟输入。准备两份干净的虚拟 CFexpress raw 文件；Z63RT 镜像须无旧 `BOOT.LOG`，读取该日志需 FATtools。测试只修改临时副本。

```sh
python3 tools/check_upstream.py --upstream "$UPSTREAM" --reference "$UPSTREAM_BUILD" --build "$BUILD"
python3 tools/qemu_boot.py --eg "$INJECTED" --qemu "$QEMU_ROOT" --wl "$FENESTRA_RAW" --rt "$Z63RT_RAW"
python3 tools/qemu_boot.py --control control.dump
```

`--control` 当前读取从 `0x401ff000` 开始的 68 字节，即前 17 个小端 32 位字，因此会显示原 56 字节字段以及 `+56` 的挂卡通知、`+60` 的打开跟踪值和 `+64` 的 `seen_shutdown`。控制页布局以 [card_boot_native.h](../src/card_boot_native.h) 和 [card-payload.md](card-payload.md) 为准。

对照工具比较公共头、结果码、控制页字段、原厂 MMU 入口、DDR 上下界和交接身份。主机单元测试另行覆盖页表回滚、异常挂载及超时。模拟关机成功仅代表该次 QEMU 到达 shutdown。

## 历史记录

v0.1.2 与 v0.1.3 使用包含末尾 CRC16 的 `P_D78E4D`，其确认期和卡槽探测策略与当前版不同。当时的 v0.1.2 与上游 BOOT、Port 组合曾在 QEMU 到达阶段 8、结果 0；这不是 v0.1.4 交接身份的当前兼容结论。旧模拟器测试还曾记录约 5 秒关机超时，后续用另一份 QEMU 构建未复现，原因仍未确定。详细历史数据见 [verification.md](verification.md#历史验证记录) 和 [v0.1.3-notes.md](v0.1.3-notes.md)。
