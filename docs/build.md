# C2.01 离线构建

以下命令在仓库根目录执行，使用 [README](../README.md) 中的 Python 环境。原厂更新包和密钥只在解包与重封包时使用。所有输出都使用新路径，重复运行请换一个工作目录。

## 准备环境

macOS 上可通过 Homebrew 安装 Python、LLVM 和 LLD。若系统优先使用 Apple Clang，可先设置搜索路径。

```sh
export PATH="$(brew --prefix llvm)/bin:$(brew --prefix lld)/bin:$PATH"
```

先将 STOCK 和 KEY 指向本地文件。分步命令与一键验收使用不同的输出目录。

```sh
CFG=profiles/z63-c201.toml
WORK="$(mktemp -d)"
RAW="$WORK/release/bootstrap.bin"
PATCH="$WORK/z63-ultra-c201-loader.zplugin"
```

## 解包

```sh
python loader.py unpack --profile "$CFG" --package "$STOCK" \
  --rsa-key "$KEY" --output "$WORK/unpacked"
EG="$WORK/unpacked/components/eg2010_0201i0.bi"
```

工具校验整个原包和 EG 成员的 SHA-256。解包后的 EG 长 88,830,367 字节，最后两字节是大端 CRC16。保留这一尾部。已有原版 EG 成员时，可直接设置 EG 变量并从下一步开始。

## 构建 Loader

```sh
python loader.py build --profile "$CFG" --eg "$EG" --output "$WORK/release"
```

`bootstrap.bin` 是链接到指定虚拟地址的裸 AArch64 代码。相邻的 `bootstrap.json` 记录二进制摘要、大小、配置摘要和分支。后续命令同时读取这两个文件，请一起保留。仅复制裸代码到 EG 会遗漏入口分支和 CRC16。不要把裸代码当作卡上的 BOOT 或完整 EG。

### 可选的 P1 根目录预读

默认构建保留 8 KiB 布局。要构建 P1，给 `build`、`zplugin`、`inject`（包括补丁回放）和 `repack` 都加上 `--p1`。一键验证入口 `tools/verify_release.py` 也接受该选项。

```sh
python loader.py build --p1 --profile "$CFG" --eg "$EG" --output "$WORK/p1"
```

P1 使用独立清单和 12 KiB 窗口。镜像从 `window_va` 起放置，在偏移 4096 处进入原入口 `loader_va`。按 `capacity` 补零后校验 `window_sha256`。旧版 Port 日志的 Loader CRC 只覆盖末两页。Flat 载荷与跳板共享的上限降为 368 KiB，PIE 上限不变。默认布局拒绝 P1 补丁。P1 也会拒绝缺失额外页标记或入口错位的镜像。

只在 APP_READY、挂载与电源确认后，尝试加速 A 槽 exFAT 的同步 BOOT 打开。Loader 暂时替换内存中的卷读取回调。仅匹配 C2.01 文件服务调用点、栈页、设备和本次路径指针的请求可使用缓存。每次预读最多 128 KiB，不跨簇，只复用全为已删除项的扇区。活动项和结束标记由原厂重新读取。B 槽、卷信息不匹配或缓冲分配失败时使用原厂路径。

预读期间由文件服务检查已映射的卡在位信号。拔卡、换卡、取消、读取失败或回调归属变化会中止本轮，禁止交接缓存结果。在途读取结束后才释放缓冲。该选项默认关闭，仍需真机验证文件服务栈布局、双卡和拔插时序。

### 仅供 QEMU 的额外读取页

```sh
python loader.py build --qemu-prefix --profile "$CFG" --eg "$EG" --output "$WORK/qemu"
```

此选项单独生成 `qemu-window.bin` 与 `qemu-window.json`。仅用于离线仿真，不生成发行清单。默认构建、注入和回放仍使用原有 8 KiB 限制。模拟器应按清单中的 `window_va` 载入镜像，补零至 `capacity`，按 `window_sha256` 比对整个 12 KiB，再从原 `entry_va` 进入。镜像首字节是读取函数，入口位于镜像内偏移 4096。旧版 Port 的日志 CRC 只覆盖最后两页。

实验将 `read_boot` 放入紧邻入口之前的一页，保留控制页、启动时序、原厂文件服务及校验。Flat 载荷和跳板共用的空间从 372 KiB 减至 368 KiB，验证旧 Flat 包时向宿主解析器传入清单的 `flat_capacity`。PIE 的独立内存上限保持不变。此选项仅验证空间布局，不启用目录预读。

## 生成和检查 zplugin

```sh
python loader.py zplugin --profile "$CFG" --eg "$EG" --loader "$RAW" --output "$PATCH"
python loader.py inspect "$PATCH"
```

生成器输出 AnyZCam SAPLUGIN v6 单成员补丁，目标为 Nikon Z6III C2.01 的 nor-eg 区域。文件包含 256 字节头、每条 32 字节的记录表和变化字节。记录偏移相对 EG 正文起点，正文不含组件末尾 CRC16。生成时自动用原版正文回放并比对。单独执行 inspect 仅检查补丁本身，不能代替基于原件的回放。检查器也能解析 v7 多成员容器，EG 写入入口只接受匹配的 v6 补丁。

导入 WonderLantern 的 C2.01 Loader v6 补丁时，`inject` 也接受以完整 EG 为原件的记录。工具按声明长度核对原件与补丁回放摘要，只允许 Loader 及事件入口两个窗口的记录，最后重新计算输出 EG 的 CRC16。上游补丁会安装上游单卡 Loader。要保留双卡能力，请使用本仓库构建的 Loader。

## 写入 EG 文件

两条路径都以同一份原厂 EG 为输入，按需选一条。下面同时运行以便交叉验证。

```sh
python loader.py inject --profile "$CFG" --eg "$EG" \
  --loader "$RAW" --output "$WORK/from-raw.bi"
python loader.py inject --profile "$CFG" --eg "$EG" \
  --zplugin "$PATCH" --output "$WORK/from-patch.bi"
cmp "$WORK/from-raw.bi" "$WORK/from-patch.bi"
```

[配置文件](../profiles/z63-c201.toml) 使用虚拟地址。工具用目标地址减去 EG 基址得到文件偏移。

| 用途 | 虚拟地址 | EG 文件偏移 |
|---|---|---|
| EG 起点 | `0x40160000` | `0` |
| Loader 代码 | `[0x401fd000, 0x401ff000)` | `[0x9d000, 0x9f000)` |
| 控制页，禁止写入 | `0x401ff000` | `0x9f000` |
| 原厂事件分发入口 | `0x40d66ef0` | `0xc06ef0` |

工具检查原版成员长度、哈希、CRC16、空区、入口前 16 字节的摘要和首条指令。写入范围仅限 Loader 及入口的 4 字节分支，另重算成员尾部 CRC16。新分支的小端字节是 `44 58 d2 17`。转回原厂代码时，跳板先执行被替换的首条指令。

profile 是必填项。结构化内容的摘要固定在 host/pipeline.py 的 profile() 中，修改地址、身份或事件号需重新审核后同步更新。编译和注入都验证配置。清单与哈希用于发现文件混用和损坏，不能证明任意外来代码可信。

## 重封包

```sh
python loader.py repack --profile "$CFG" --package "$STOCK" --rsa-key "$KEY" \
  --eg "$WORK/from-raw.bi" --output "$WORK/Z6_3_0201.bin"
```

若只使用补丁路径，传入 from-patch.bi。重封包重新从原厂包读取各组件，先验证不修改时可逐字节复原，随后只替换 EG。工具核对新包中的 EG、其他四个组件、组件及包 CRC16 和加盐 SHA-1。原版包、输入 EG 和密钥均不会被改写。更新包仍标为 C2.01。

## 完整固件二进制差分

`diff` 和 `apply` 直接处理完整更新包，使用 Python 3.11+ 标准库。无需密钥、LLVM、解包目录或独立 EG。原版必须与配置中的 package_sha256 一致。下面的命令沿用本页的 CFG、STOCK 和 WORK 变量。

生成差分时，指定原版和已验证的修改版。

```sh
python3 loader.py diff --profile "$CFG" --original "$STOCK" \
  --modified "$WORK/Z6_3_0201.bin" --output "$WORK/z63-c201.z63diff"
```

在另一台电脑上，准备仓库、原厂更新包和差分文件即可。以下示例在当前目录读取文件，将还原结果写入新目录。

```sh
python3 loader.py apply --profile profiles/z63-c201.toml \
  --original Z6_3_0201.bin --patch z63-c201.z63diff \
  --output restored/Z6_3_0201.bin
```

输出路径不得已存在。生成时会先在内存中还原并逐字节比对。应用时会检查差分校验和、原件摘要、记录范围以及还原结果摘要。工具不解密目标文件，无法判断其内部修改是否仅限 Loader，也无法验证发布者身份。请通过可信渠道核对发布者给出的 modified_sha256。只有还原的完整 .bin 可供后续更新评估，差分文件不能直接交给相机或 AnyZCam。

### Z63D v1 格式

本项目自定义的 .z63diff 使用小端序。80 字节文件头包含 8 字节标记（十六进制 5a 36 33 44 01 00 00 00）、两个 uint32 长度和两份 32 字节 SHA-256，均按原件、目标的顺序排列。以 64 KiB 为块，每个变化块最多一条记录，按块号递增。每条记录包含 uint32 绝对偏移、uint32 长度及对应的 XOR 字节，去掉首尾零。原件按目标长度截断或补零。文件最后 32 字节是此前所有字节的 SHA-256。差分体积取决于变化范围。

## 固定版本头

所有新构建都必须在 Loader 入口携带固定版本头，不再提供省略它的构建路径。仓库根目录的 `VERSION` 是唯一版本来源；`build` 读取并校验该文件，同时把同一版本写入生成的 `card_boot_profile.h`（`FX_BOOT_LOADER_VERSION`）和入口跳板。`VERSION` 缺失或格式非法时构建失败；直接编译 `src/card_boot_entry.c` 而没有构建生成的版本宏也会编译失败。

Loader 入口地址处固定布局如下；每行均为 4 字节：

| 入口偏移 | 内容 |
|---|---|
| +0 | 跳转到 `fx_card_boot_dispatch` 的分支指令 |
| +4 | ASCII `M6GL` |
| +8 | 小端 packed Loader 版本 |
| +12 | flags，bit 0 表示 P1；其余位保留为 0 |
| +16 | 原厂首条指令及返回原有后续流程的分支 |

入口第一条分支会跳过 `M6GL` 头到 dispatch。`M6GL` 版本与运行时 `FxCardPayloadBoot.reserved` 使用相同的打包格式：bits `[31:24]=major`、`[23:16]=minor`、`[15:8]=patch`、`[7:0]=pre`；`pre` 为 `0` 表示正式版，`1..63` / `64..127` / `128..191` 分别表示 `alpha.N` / `beta.N` / `rc.N`。P1 构建在入口前还有 4 KiB 读取页，因此其版本头仍位于 Loader 入口 +4，也就是整个 12 KiB 窗口的 `+0x1004`。

`zplugin` 生成与回放会校验版本头中的魔数、版本和 flags；为兼容已发布且已安装的旧版本，仍可读取不带该头的旧镜像和旧插件。新构建不能再产生无头镜像。
