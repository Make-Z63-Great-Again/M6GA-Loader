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
| bootstrap.bin | 7,208 | `5c7ea85e78538b4724353a87bcaa8e1e0aa50e8424e6737185022d75b79c0dce` |
| z63-ultra-c201-loader.zplugin | 27,934 | `9f27b911201f86cd31d5ff98bf35fadbe47f983c70702c56914949b3750db2e6` |
| 两条路径生成的 EG 成员 | 88,830,367 | `899094448264a23507f6da4491fcd9e5bade921616a555580e15f066bc7dc8b0` |
| 重封包更新文件 | 117,641,453 | `7d53e82e3e8467e4d71f34fbacc01c8fc3f75fbd44b4b98a31dee2adc994ba2b` |

Loader 容量 8,192 字节，余量 984 字节。v6 补丁包含 664 条变化记录。新 EG 尾部 CRC16 为 0x2c65。原包无修改往返逐字节一致，EX、TPJ、VR、LI 均保持不变。

## 真机验证边界

同字节 Loader 的历史测试已观察到 B 槽 SD 卡上的最小 BOOT 入口日志，以及兼容 BOOT 交接给另一套运行时的成功记录。兼容层和插件独立提供。部分 Fenestra Port 组合曾出现软关机后无法重新开机，尚未定位具体原因。本仓库的离线测试不覆盖机身更新、充电、休眠或唤醒。建议分别记录无卡、单 A、单 B、双卡、损坏 BOOT、冷启动和软关机唤醒的结果，避免用单一 READY 标志判断整机正常。
