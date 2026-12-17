# Ciallang 0.1.0

Ciallang 0.1.0 是首个正式版，整合 preview.1 至 preview.5 的功能与修复，并包含
preview.5 之后的标准库结构体写出修正。

## 本版提供

- **TJS2 运行时**：函数、类与继承、属性、异常、预处理、变长参数、常用字面量，以及
  Array、Dictionary、String、Math、Date、RegExp、Exception、Octet 等标准库。
- **命令行与调试工具**：`cial` 执行器、REPL、只编译检查与 JSON 诊断、CFG/SSA 导出、
  执行路径记录、TJS2 字节码加载与反编译、`cial-dbg` 终端调试器、`cial-disasm` 反汇编器。
- **语言服务器**：`cial-lsp` 基于 stdio JSON-RPC 提供实时诊断、补全、悬停、跳转定义、
  文档符号与工作区符号搜索；系统接口来自构建期生成并随包分发的 `.d.tjs` 声明。
- **源码格式化**：`cial-fmt` 支持标准输入/输出、`--write` 与 `--check`，保留字符串、
  正则、注释、预处理区域和 BOM，写回时校验输入在读取后未被修改。
- **编辑器支持**：发布页提供 `ciallang-language-0.2.2.vsix`，包含语法高亮和语言客户端，
  首次使用时从官方 Release 校验并下载 SDK；IntelliJ IDEA 插件由独立仓库维护。
- **运行性能**：preview.3 起重构 GC 空闲链与节点池并缓存类方法绑定闭包，显著降低分配与
  回收开销；相关统计开关与发布说明保留在版本历史中。

## 下载与运行

按系统和架构选择附件，使用 `SHA256SUMS` 或对应 `.sha256` 校验后解压：

```sh
bin/cial --version
bin/cial examples/hello.tjs
bin/cial --repl
```

Windows 将程序名替换为 `bin/cial.exe`。程序运行不需要源码、vcpkg 或 Python。
包内 `bin/` 还包含 `cial-lsp`（语言服务器）、`cial-disasm`、`cial-dbg` 与 `cial-fmt`；
`build-info.json` 记录提交、系统/架构、编译器、运行库及功能开关，`licenses/` 包含第三方许可与依赖资料，`share/ciallang/declarations/` 为系统接口声明（`cial-lsp` 按自身相对路径读取）。
本版关闭可选 JIT。Linux 包使用 Ubuntu 24.04 构建；macOS 部署下限为 15.6，均只面向包名所列架构，系统基础运行库仍由操作系统提供。

## 已知限制

- 语言服务器的绑定级重命名、声明/实现一致性检查与完整静态类型检查尚未实现；范围见[LSP 文档](https://github.com/2468785842/Ciallang/blob/v0.1.0/doc/lsp.md)。
- 尚不能直接替换 krkr2 的 TJS2 核心：双向对象桥、TVP/XP3 接入及真实游戏验收仍未完成，见[接入计划](https://github.com/2468785842/Ciallang/blob/v0.1.0/doc/krkr2-integration.md)。
- 字节码 proxy、缺失成员 typeof、动态类及部分 Unicode 边界仍有缺口；模块系统和 DAP 调试器尚未实现。
- C++ SDK 不承诺稳定 ABI，也不随 CLI 工具包分发；需要从源码安装。

普通 CI 覆盖三平台 Debug/Release、Windows JIT、LSP 协议回归与 Release SDK 安装消费测试。
发布流程另在各平台执行构建、全部 CTest、打包、独立目录解压运行及校验和核验，全部通过后才生成 Release 草稿。
