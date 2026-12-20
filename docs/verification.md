# 参考构建与验收

基线取自 C2.01 已实测的双卡版本。此版本以挂卡事件 25 为入口。后续增加 APP_READY 双事件条件的实验分支未并入。

## 不含原厂文件的测试

在仓库根目录、已安装依赖的环境中执行。第一组包含真实 C 读取器测试，需要 Clang 或 GCC。第二组使用合成固件数据。

```sh
python -m unittest discover -s tests
python -m unittest discover -s tools/fm-tools/tests
python tools/check_public_export.py
```

测试覆盖 FNB3 头部校验、文件读取、补丁记录合并和回放、目标版本错误、原件不匹配、二进制清单不匹配、控制页和入口越界、CRC16、NG 解包及重封包。公开文件检查针对源码树。应将本地构建、原厂输入和密钥留在仓库外。

## 原厂包端到端验收

按 [README](../README.md) 运行 tools/verify_release.py。以下数值来自 macOS、Python 3.13.18、Homebrew LLVM 22.1.8 的一次离线实测。工具链升级可能改变编译字节，届时应重做行为验证。下列数据用于比对，不构成签名。

| 产物 | 字节 | SHA-256 |
|---|---:|---|
| bootstrap.bin | 7,228 | `b4f07d931b84d1ee68c94abd3cbd9ca2a1b68e7c1dff3b9fb8afaf7568267538` |
| z63-ultra-c201-loader.zplugin | 27,923 | `6328b6801d06ac4ef7a7abc90bc85e9dc81654d011f930bf861c1f9837a4de7c` |
| 两条路径生成的 EG 成员 | 88,830,367 | `ed583caaf40258509eba807bb3f611a0b8785105b8c1f74f0f33c1f1df4450de` |
| 重封包更新文件 | 117,641,453 | `0ec9a34a0ea6609321d486399349ea158af4724f37827a3cc57fa3a60f110420` |

Loader 容量 8,192 字节，余量 964 字节。v6 补丁包含 663 条变化记录。新 EG 尾部 CRC16 为 0x1cca。原包无修改往返逐字节一致，EX、TPJ、VR、LI 均保持不变。

v0.1.1 使用 16 KiB 读取缓冲区。QEMU 虚拟 A 槽使用 64 GiB exFAT 镜像，Z63RT v0.1.1 成功加载五个插件并进入 shutdown。未验证真机启动速度。

## 真机验证边界

v0.1.0 Loader 的历史测试已观察到 B 槽 SD 卡上的最小 BOOT 入口日志，以及兼容 BOOT 交接给另一套运行时的成功记录。兼容层和插件独立提供。部分 Fenestra Port 组合曾出现软关机后无法重新开机，尚未定位具体原因。本仓库的离线测试不覆盖机身更新、充电、休眠或唤醒。建议分别记录无卡、单 A、单 B、双卡、损坏 BOOT、冷启动和软关机唤醒的结果，避免用单一 READY 标志判断整机正常。
