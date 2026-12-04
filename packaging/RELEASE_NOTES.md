这是 Ciallang 的第三个预览版，重点是把运行时性能拉到可用区间：GC 空闲链与节点池、
类方法绑定闭包缓存。上一版（preview.2）之后的 preview.3 / preview.4 标签因 CI 未通过
没有产出发行包，请以本版为准。

## 本版提供

- **GC 性能**：空闲链改为 O(1)（"下一个空闲节点"存在对象载荷首字节），分配不再从头
  扫描整块池；节点池改为整块 arena 分配并支持按需扩容（`CIAL_GC_MAX_NODES` 设上限），
  存活对象接近容量时不再退化成"每次分配都整池回收"。真实游戏同一段剧情 6000 帧
  45.6 s → 0.73 s，20 万帧从"45 分钟没跑完" → 102 s（TJS2 后端同场景 99 s）。
- **回收停顿**：需要终结的对象改由注册表登记，回收时不再整池扫描找"不可达且需终结"
  的对象；单次停顿上限 77.7 ms → 22.3 ms。
- **类方法绑定闭包缓存**：`DataObject::getProp` 读取类方法时按实例缓存绑定到 `this`
  的闭包，类对象被写入时按 `Runtime::classRevision` 整体失效；4 万帧 41.7 s → 26.3 s。
- **诊断开关**：`CIAL_GC_STATS` / `CIAL_GC_STATS_FILE`（存活对象类型分布、回收次数与
  停顿分项）、`CIAL_GC_DUMP`（关停前按脚本类名统计存活实例）。
- 上一版的语言服务器、VSCode 扩展、系统接口声明与标准库文档能力全部保留。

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

- 语言服务器的绑定级重命名、声明/实现一致性检查与完整静态类型检查尚未实现；范围见[LSP 文档](https://github.com/2468785842/Ciallang/blob/v0.1.0-preview.5/doc/lsp.md)。
- 尚不能直接替换 krkr2 的 TJS2 核心：双向对象桥、TVP/XP3 接入及真实游戏验收仍未完成，见[接入计划](https://github.com/2468785842/Ciallang/blob/v0.1.0-preview.5/doc/krkr2-integration.md)。
- 字节码 proxy、缺失成员 typeof、动态类及部分 Unicode 边界仍有缺口；模块系统和 DAP 调试器尚未实现。

普通 CI 覆盖三平台 Debug/Release、Windows JIT、LSP 协议回归与 Release SDK 安装消费测试。
发布流程另在各平台执行构建、全部 CTest、打包、独立目录解压运行及校验和核验，全部通过后才生成 Release 草稿。
