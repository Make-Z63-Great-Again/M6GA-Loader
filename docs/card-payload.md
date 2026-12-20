# 从挂载到 BOOT.BIN

本页记录 C2.01 双卡版的实际行为。启动入口见 [card_boot_entry.c](../src/card_boot_entry.c)，卡服务及页表操作见 [card_boot_native.c](../src/card_boot_native.c)。正式版编译定义为 `FX_Z63_MOUNT_ONLY`。源码保留的其他平台分支和旧诊断策略不参与此构建。

## 启动顺序

1. EG 在原厂系统事件分发入口转入 Loader。收到 CardMountComplete（25）时，先调用原厂处理函数，再检查设定菜单描述符、字体和属性根指针。未满足条件时返回，等待后续挂载事件。此检查无法区分所有充电唤醒和拨动开关的情况。
2. 控制页为空闲态时，创建一个优先级参数 30、栈 128 KiB 的后台任务。工作线程等待 500 ms，复查挂载状态和界面数据。没有挂载事件时不主动探卡。
3. 打开 `A:\FENESTRA\BOOT.BIN`。打开失败才尝试 `B:\FENESTRA\BOOT.BIN`。最多四轮，轮间等待 200 ms。优先级取决于当次能否打开文件。取得文件描述符后固定盘符，短读、校验失败或后续文件缺失都不会跨卡拼接。
4. 通过 SEEK 读取文件长度并确认回到起点。外层每次最多读取 64 KiB，底层使用 512 字节对齐的独立 16 KiB 缓冲区，读取前后同步缓存。关闭文件后解析容器。加载器验证长度、入口、CRC 和重定位边界。
5. 将选定盘符同时传入控制页和 BOOT 参数。BOOT 负责后续文件路径、运行时初始化及回调清理。旧版运行时若写死 A 盘，仍需单独适配。
6. 收到关机事件（8）时，Loader 对 STARTED 或 HANDED_OFF 阶段的任务通过已验证映射设置取消位，随后转交原厂处理。该路径不等待任务退出，也不新建映射。已安装的运行时负责自己的关机行为。

## 交接接口

入口采用 AAPCS64，签名为 `void entry(const FxCardPayloadBoot *boot)`。声明见 [fenestra_card_payload.h](../include/fenestra_card_payload.h)。区分容器接口 `abi = 1` 与 Loader 接口 `loader_abi = 3`。读取扩展字段前检查 `bytes`，v3 最小结构为 144 字节。

- `boot_drive` 为 ASCII A 或 B。使用选定盘符及只读 `io` 打开后续文件。
- `target` 按原版 EG 正文摘要生成，C2.01 对应 `P_236BBD`。Fenestra Core 通常读取同盘的 `FENESTRA/PORTS/P_236BBD.BIN`。
- `application` 指向原厂 EG 正文的 SHA-256。参数、扩展头和 I/O 表只在入口调用期间有效。后台任务不得保留指向临时上下文的指针。
- `image_base`、`image_rx_bytes`、`image_mem_bytes` 表示已加载镜像。入口任务串行使用 `copy` 和 `protect_rx`。Loader 保留页与控制页不属于载荷可用区。

## BOOT 文件格式

下表从上游 card-payload.md 的 FNB3 规范整理。字段按小端存储。

| 偏移 | 含义 |
|---|---|
| 0 | ASCII `FNB3` |
| 4 | 头长 24–256 字节，按 4 字节对齐。PIE 通常为 48 字节 |
| 8 | 头后载荷长度。平坦镜像上限 0x5d000，PIE 另受 16 MiB 文件读取上限约束 |
| 12 | 相对代码起点的入口偏移，4 字节对齐，须落在可执行段内 |
| 16 | 位 0 表示 PIE，低 16 位未知必选标志会被拒绝，高 16 位属于提示信息 |
| 20 | IEEE CRC-32，覆盖文件的 [0,20) 和 [24,末尾) |
| 24 | PIE 扩展头 FPI1，依次含魔数、RX 长度、RW 文件长度、RW 内存长度、重定位表偏移和条目数 |

PIE 载荷依次存放 RX、RW 文件数据和紧凑的 32 位相对重定位偏移表。平坦镜像使用 `[0x401a0000, 0x401fd000)`。检测到损坏、越界或不兼容的必选标志时停止交接。容器 CRC 仅提供完整性检查。只使用可信存储卡和载荷。

## 控制页

控制页位于 `0x401ff000`，结构以 [card_boot_native.h](../src/card_boot_native.h) 为准。检查时须结合当前运行时的协议。

| 偏移 | 含义 |
|---|---|
| +0 | phase，0 空闲、1 STARTED、2 SKIPPED、3 HANDED_OFF、4 READY |
| +4 | gate 位掩码，其中 4 为 ABORT |
| +8 | 运行时状态指针 |
| +16 | 启动盘标记，低字节为 A 或 B，尚未选定时为零 |
| +20 / +24 | 启动阶段和结果码 |
| +28 / +32 | Loader ABI 和能力位 |
| +36 / +40 | 进度计数及可写别名地址 |
| +48 | 挂载状态 |

READY 只说明入口已返回。判断菜单、插件和关机行为需要运行时自己的证据。独立 BOOT 可以不填写 Fenestra Core 的阶段字段。当前正式 Loader 不主动写 BOOT.LOG。
