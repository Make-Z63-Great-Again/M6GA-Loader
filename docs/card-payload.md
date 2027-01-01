# 从挂载到 BOOT.BIN

本页记录 C2.01 双卡版的实际行为。启动入口见 [card_boot_entry.c](../src/card_boot_entry.c)，卡服务及页表操作见 [card_boot_native.c](../src/card_boot_native.c)。本页对应 v0.1.7 开发版，构建使用 `FX_Z63_ASYNC_BOOT`。源码保留的其他平台分支和旧诊断策略不参与此构建。

## 启动顺序

1. 原厂先处理挂卡（25）、APP_READY（20）与热恢复（16）事件。挂卡先到时仅登记状态，收到 APP_READY 后才允许创建后台读卡任务。原子状态转换防止重复加载。关机（8）在转交原厂前通知任务取消。未断电且电源正常时，仅显式取消关机（16）可以沿用上次观察到的 APP_READY，新的启动周期需重新观察事件 20。
2. 任务优先级参数为 30，栈为 128 KiB。每 10 ms 复查 APP_READY、电源、原厂设定菜单、字体根与挂载状态。仅靠盘状态确认挂载时等待 500 ms。若收到挂卡事件 25，取现有截止时间与事件确认后 150 ms 中较早的一项。电源或界面不稳定时重新计时。
   - 显式启用 P1 时，后台任务的初始处理器参数从 1 改为 2（QEMU 中为 CPU1），让 Core 校验 Port 时能与 CPU0 的原厂启动任务并行。任务优先级、亲和性掩码和插件任务的处理器选择不变。
   - P1 下 A 槽事件 23 标记新挂载待完成，清除上次完成和重试标记，不启动任务。已有任务在原厂处理事件前撤销旧授权。等待期间其他槽的事件 25 和盘状态都不能放行。只有 A 槽事件 25 才解除等待。若该通知缺失，本轮即使 B 槽可用也不提前读卡。未收到事件 23 的纯盘状态路径仍保留 500 ms 确认。
   - P1 任务在 APP_READY 后首次观察到挂卡事件时，若仍有至少 150 ms 的确认预算，电源、原厂界面和 A 槽均就绪，且 A 槽 exFAT 卷、驱动和预读缓冲均通过检查，可在确认期内提前尝试打开一次 A 槽 BOOT。成功后直接使用同一描述符。条件不足或未找到文件时沿用原确认期限，按 A、B 顺序重试。拔卡、取消或预读失败会中止本轮。B 槽不会提前打开。
   - 仅在 P1 任务启动后的前 500 ms 内、A 槽挂载待完成时，每 2 ms 复查内存中的事件标记。其余情况仍为 10 ms。等待期间不探测卡目录。
   - 单轮等待上限 `10 s`（`MOUNT_MS = 10000u`）。尚未读取 BOOT 即超时则退回空闲，后续挂卡可以重试。剩余时间不足 150 ms 时到达的挂卡通知会保留到下轮。没有常驻轮询。
3. 确认期结束后，在 `10 s` 窗口内按阶梯退避（第 1–2 轮 `50 ms`、第 3–4 轮 `100 ms`、第 5 轮起 `250 ms`）依次尝试 A、B。收到挂卡事件 25 后即使盘状态滞后也允许探测 A/B；只有 `APP_READY` 时仍只访问已就绪盘。每次打开前复查电源和取消状态。首次打开成功后固定盘符，短读或校验失败不会切换到另一张卡。
4. 通过 SEEK 读取文件长度并确认回到起点。`read_boot()` 分配 512 字节对齐并向上取整到 64 字节尾部的缓冲区（`((length + 63) & ~63) + 512`），每次最多 64 KiB 直接零拷贝读取并在前后同步缓存（释放时仍归还原始分配指针）。短读后只中转到下一个 512 字节边界，最多 511 字节，再恢复直接读取。交接给 Core 的 `io.files.read`（`fx_card_boot_read_native`）使用 512 字节对齐的独立 32 KiB 栈上中转缓冲区，兼容任意未对齐的调用方缓冲区。关闭文件后解析容器。加载器验证长度、入口、CRC 和重定位边界。
5. 使用构建时固定的原厂 EG 身份。将选定盘符同时传入控制页和 BOOT 参数。P1 在交接前复查拔卡与取消状态，检查通过后才发布盘符和 APP_READY。若紧接着观察到取消，清除这两项再退出。BOOT 负责后续文件路径、运行时初始化及回调清理。旧版运行时若写死 A 盘，仍需单独适配。
6. 收到关机事件（8）时，对非空闲 Loader 先置控制页 `+64` 的 `seen_shutdown`。处于 `READY` 或 `SKIPPED` 时保留状态；处于未完成启动阶段时，再通过已验证的别名原子设置 ABORT 和 START_CLOSED，并保留 COMMITTING、COMMITTED 等状态。Loader 空闲时清除挂载和事件记录，不设置取消位。Loader 不在事件线程等待，不撤销 Port 所有的映射；Port 负责观察取消位并处理提交、回滚和已安装的回调。

### 超时及回退

Loader 工作线程以 15 秒无进展和 30 秒总时长为限，在挂载检查、分块读取及调用方使用交接 I/O 检查时判断。交接后，BOOT 每次调用 `mount_state` 都会重新开始 15 秒计时，30 秒总时长不变。到期设置 ABORT 和 BARRIER_EXPIRED。超时是协作式的，不能强制打断尚未返回的原厂调用或第三方 BOOT。原厂的事件线程无需等待 BOOT。挂载等待或加载失败不会将坏文件替换为另一张卡的文件。

## 交接接口

入口采用 AAPCS64，签名为 `void entry(const FxCardPayloadBoot *boot)`。声明见 [fenestra_card_payload.h](../include/fenestra_card_payload.h)。区分容器接口 `abi = 1` 与 Loader 接口 `loader_abi = 3`。读取扩展字段前检查 `bytes`，v3 最小结构为 144 字节。

- `boot_drive` 为 ASCII A 或 B。使用选定盘符及只读 `io` 打开后续文件。
- `target` 和 `application` 是同一原厂 EG 身份的短标签和完整 SHA-256。参数、扩展头和 I/O 表只在入口调用期间有效。后台任务不得保留指向临时上下文的指针。
- `image_base`、`image_rx_bytes`、`image_mem_bytes` 表示已加载镜像。入口任务串行使用 `copy` 和 `protect_rx`。Loader 保留页与控制页不属于载荷可用区。

## C2.01 身份

v0.1.4 先验证原厂 EG 的完整 SHA-256 和 CRC16，再对注入前的 88,830,365 字节正文计算 SHA-256。两张卡均交接 P_236BBD 和对应的 32 字节摘要。v0.1.2 和 v0.1.3 使用包含末尾两字节的 P_D78E4D。仅重命名 Port 不能改变内部身份。

## 内存与回滚

控制页仍在 0x401ff000，默认 Loader 上限 8192 字节，启用 [P1](build.md#可选的-p1-根目录预读) 时为 12288 字节。候选别名窗口从 0x70000000 开始，每隔 32 MiB 检查一次，共八处。新窗口逐页检查到偏移 1 MiB。DDR 物理区间为 [0xa00000000, 0xa40000000)。原厂主根和最多三个私有根去重后才修改。保护操作提前读取各根原属性。部分根操作失败时反向尝试恢复已完成的根，返回失败并停止交接。对可能仍被映射的内存不执行释放。原厂页表写入方仍需串行，不保证其他线程并发改表时的事务隔离。

能力位 0xfc 表示扩展头、版本控制页、PIE、多个页表根、进度租约和 Loader 版本号。未声明早期阻塞和线性提交。以上只覆盖 Loader，Port 自己的安装及回滚仍由运行时实现。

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

PIE 载荷依次存放 RX、RW 文件数据和紧凑的 32 位相对重定位偏移表。偏移须按 8 字节对齐、严格递增，并且指向文件数据内的完整 8 字节。头部、数据和表合计最多 16 MiB。平坦镜像使用 `[0x401a0000, 0x401fd000)`。检测到损坏、越界或不兼容的必选标志时停止交接。容器 CRC 仅提供完整性检查。只使用可信存储卡和载荷。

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
| +48 | 挂载状态，来源为事件 25 或后台查询 |
| +52 | 已接收的启动事件位图，事件号对应位序 |
| +56 | Loader 内部挂卡通知，开始尝试打开文件前清零。尝试期间收到新挂卡事件则置位，退回空闲后复查，避免漏掉换卡。 |
| +60 | 最近一次尝试打开 BOOT 的返回值（open_trace）。 |
| +64 | Loader 内部关机观察位（`seen_shutdown`）。非空闲时收到关机事件（8）才置位；在 `READY`/`SKIPPED` 且未断电重开时，结合 `powered()` 与事件 `16`/`20`/`25` 触发控制页重置与重新加载。 |
| +68 | Loader 内部电源状态快照（`power_word`），用于诊断 USB 连接或热恢复时 `powered()` 判定：`[7:0]`=`0xa035cef28`（Sysc 状态：0 初始化、1 运行、2 关机中、3 已关机）、`[15:8]`=`+13`（事件 15 `BSSendPowerDownDone` 锁存）、`[23:16]`=`+24`（待处理关机请求码）、`[24]`=AT 地址翻译失败、`[25]`=`powered()` 结果、`[26]`=`+20`（事件 16 `BSSendPowerDownCancelDone` 锁存）。 |
| +376 | 仅 P1 使用。指向当前任务栈分配末尾的常驻状态，供文件服务通过只读控制页定位。临时预读缓冲独立分配，回调必须先取得原子访问权。交接成功时清零此指针。 |

v0.1.7 透传 `0x00010700`。APP_READY 到达时若电源未就绪，仅登记事件。在控制页映射有效、任务空闲、门禁为零且保有本轮 APP_READY 时，事件 16 只在上次电源快照未就绪且当前电源恢复的情况下触发重试。空闲关机会清除启动事件和挂卡通知。事件 16 本身不能替代 APP_READY 或挂卡确认。

未找到 BOOT 而退回空闲时，刷新 +68 的电源快照，清除过期的挂卡位和挂载状态，再复查 +56 的迟到通知。这样持续供电时重复的事件 16 不会为同一张空卡反复分配任务栈。新的挂卡仍可触发读取。交接 BOOT 时才将已登记的 APP_READY 同步到 +4 的 FX_BOOT_GATE_APP_READY（0x2000）。

v0.1.5 在 `FxCardPayloadBoot.loader_flags` 新增 `FX_CARD_BOOT_FLAG_LOADER_VERSION`（bit 7），并通过现有 `reserved` 字段（偏移 100）向后兼容地透传打包后的 Loader 版本号（`0x00010500` 表示 `v0.1.5`：高到低依次为 `major / minor / patch / pre`）。结构体长度保持 144 B，旧版 Port 忽略该位即可。

v0.1.6 将版本号升至 `0x00010600`，并收敛冷启等待与 Core 读取开销：`CARD_MOUNT`（事件 25）采用 `150 ms` 自适应确认期（仅 `APP_READY` 时仍保持 `500 ms`），`MOUNT_POLL_MS` 由 `20 ms` 降至 `10 ms`，`open_boot()` 采用 `50 / 50 / 100 / 100 / 250... ms` 阶梯重试，`fx_card_boot_read_native()` 栈上中转缓冲区由 `16 KiB` 扩至 `32 KiB`。

P1 进入 HANDED_OFF 后仍接收 A 槽介质事件，直到盘符和 APP_READY 发布完成。交接与介质失效通过同一个 ACTIVE 状态竞争。若失效先发生，Loader 置 ABORT，撤销盘符和 APP_READY，跳过 Core 入口。同槽挂载完成通知本身无法证明介质未换，仍保守中止正在进行的 A 槽读取。

READY 只说明入口已返回。判断菜单、插件和关机行为需要运行时自己的证据。独立 BOOT 可以不填写 Fenestra Core 的阶段字段。当前正式 Loader 不主动写 BOOT.LOG。

## T13 boot timing

The opt-in C2.01 P1 build accepts the build flag --boot-timing. It records
clock ticks and P1 open-policy bits in the Loader control page. The Port
writes them via its existing cold LOADTIME report. No Loader card writes,
new RTC behavior or changes to the existing readiness rules.

Control page offsets 400 to 455 hold seven little-endian 64-bit CNTPCT
samples in this order: worker start, APP_READY, explicit CARD_MOUNT, open
attempt, successful open return, close return and Core handoff. A missing
explicit CARD_MOUNT is zero. Offsets 456, 460 and 464 hold 32-bit open policy,
successful batched reads and cache hits for that open. Policy bits 1, 2, 4
and 8 indicate early attempt, early success, explicit mount confirmation
route and status confirmation route. Offset 468 holds record tag 0x31543150
after publication on a successful handoff. These fields are cold diagnostics.

The EXPEED Loader does not observe the start or exit of the STM32 RTC
poll, so the Port emits rtc_wait_ms=unavailable for physical runs without a
separate RTC measurement. The ordinary P1 build stays at the T00 runtime
version. The historical T13 prototype reported v0.2.1-rc.2. T13 is a record
format. The released v0.1.8 and T19 v0.1.9-rc.3 both use it.

## R4 and T19 optional A status path

The build option `--stable-a` requires `--p1 --boot-timing`. The exact policy
word 11 means a successful early open based on status. Word 3 is an early
open on a mount event. Word 9 means an attempt preceded a normal status
open. Word 8 reports a normal status open. Read the final word as a whole.
The T13 Port expects a value from 1 through 15.

R4 (v0.1.9-rc.4) retains the T13 record through byte 471. R4 uses the
space saved by dropping the optional SAW1 counters for FILESRV checks.
The legacy SAW1 extension below applies to T19 recordings only.

After validating the T13 publication tag, a diagnostic reader can check for
tag 0x31574153 at offset 492. If present, five little-endian uint32 values at
472, 476, 480, 484 and 488 count milliseconds blocked by events (including
pending A insertion), power, stock UI, drive status and confirmation. Each
interval is attributed to the previous poll's first blocker. Early open
service time and later retry delays need not be included. The ordinary T13
Port does not print those five counters. Use `tools/boot_timing.py` on a
control-page snapshot or `tools/loadtime.py` on a Port cold report.
