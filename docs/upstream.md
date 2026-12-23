# Z6III C2.01 与 WonderLantern 的兼容性

参照 [Fenestra release/v1.0 的 00c83d8](https://github.com/WonderLantern/Fenestra/tree/00c83d8ad6c945468fa0c7f3d3d7bc4a3ea5d747)。v0.1.4 恢复 P_236BBD，不直接兼容仅支持完整组件身份的上游 Port。以下表格及测试描述 v0.1.3。v0.1.2 起交接完整身份，v0.1.1 只交接旧身份。

| 项目 | WonderLantern | M6GA |
|---|---|---|
| 交接 | FNB3、PIE、Loader ABI 3 | 相同，控制页还使用额外启动状态位 |
| 启动 | 多个早期事件，等待加载进度 | 先交还原厂处理，五个应用阶段与挂载事件可触发异步任务，读卡前检查电源、UI 和挂载状态，确认时间约 100 ms 或 500 ms |
| 卡槽 | Z6III 固定 A | 每轮先 A 再 B，打开 BOOT 后锁定盘符 |
| EG 身份 | 完整组件 | 完整组件 P_D78E4D |
| 文件读取 | 直接使用上游配置的原厂文件接口 | 保留 C2.01 现有接口、长度检查和 16 KiB 对齐缓冲 |
| 工作任务 | 栈 32 KiB，优先级参数 20 | 栈 128 KiB，优先级参数 30 |
| DDR 上界（不含） | 0xa40000000 | 0xa40000000 |
| 关机 | 提交过程中可短暂等待 | 关闭启动窗口并设置取消位，提交中的回滚由 Port 负责 |
| 补丁 | 完整 EG 范围的 v6 | 生成正文范围 v6，离线导入两种范围 |

## 复测方法与边界

分别构建上游 card-core、z63-c201 card-port 和本仓库双卡 Loader。每次只在模拟卡根目录放一套运行时。读取控制页 +20 和 +24，不能只根据 phase=4 判断成功。

以下为 v0.1.2 的记录。v0.1.3 的结果见 [verification.md](verification.md)。

| 测试组合 | QEMU 虚拟 A 槽结果 |
|---|---|
| 原 M6GA v0.1.1 与上游 BOOT、Port | 阶段 3，结果 12，未找到预期 Port |
| 上游 Loader 和上游 BOOT、Port | 阶段 8，结果 0 |
| 本地双卡 Loader 和同一份原版上游 BOOT、Port | 阶段 8，结果 0，已挂接，未测试上游 WLM |
| 新双卡 Loader 和双身份 Z63RT BOOT | 5 个插件成功，0 个失败 |
| 已发布 v0.1.1 Loader 和同一份双身份 BOOT | 5 个插件成功，0 个失败 |
| 损坏上游 Port 并同时保留旧 Port | 阶段 4，结果 10，完整性检查拒绝 |
| 延迟插入上游模拟卡 | 阶段 8，结果 0 |

旧 P_236BBD 版 M6GA Port 不在当前兼容范围。仅 B 卡的 QEMU 测试未观察到启动，主机 A/B 路由测试不能代替真机。上游依赖早期安装的功能、真机关机和双卡并存仍待验证。

## 本地回归

以下命令使用本地上游源码、两边构建目录和 qemu-z63 的 .local 模拟输入。准备两份干净的虚拟 CFexpress raw 文件。Z63RT 镜像须无旧 BOOT.LOG，读取该日志需 FATtools。测试只修改临时副本。控制页离线解码接受从 0x401ff000 开始的至少 56 个字节。

    python3 tools/check_upstream.py --upstream "$UPSTREAM" --reference "$UPSTREAM_BUILD" --build "$BUILD"
    python3 tools/qemu_boot.py --eg "$INJECTED" --qemu "$QEMU_ROOT" --wl "$FENESTRA_RAW" --rt "$Z63RT_RAW"
    python3 tools/qemu_boot.py --control control.dump

对照工具比较公共头、结果码、控制页字段、原厂 MMU 入口、DDR 上下界和交接身份。主机单元测试另行覆盖页表回滚、异常挂载及超时。模拟关机成功仅代表该次 QEMU 到达 shutdown。

v0.1.2 发布时，使用同一上游 Fenestra 卡镜像，约第 5 秒发出 OFF 后，本仓库和上游的 Loader 均在 45 秒内未进入 shutdown。v0.1.3 测试换用 Windows 上的另一份 QEMU 构建，v0.1.2 和 v0.1.3 都能在约 6 秒内关机，没有复现，原因仍未确定。可用 --dwell 5 复测。
