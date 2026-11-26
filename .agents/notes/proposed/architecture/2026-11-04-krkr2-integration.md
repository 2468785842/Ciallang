# krkr2 接入任务分解

Status: proposed

## 问题

把 Ciallang 作为可切换 TJS2 后端接入 [2468785842/krkr2](https://github.com/2468785842/krkr2)。
接入位置与验收门槛见[接入说明](../../../../doc/krkr2-integration.md)，本 note 跟踪各阶段剩余工作。

## 已知事实与证据

- 接入说明定义了阶段划分与完成标准：目标宿主在相同资源与脚本下通过验收，
  且能切回原 TJS2 差分；单元测试、fixture 匹配与 SDK 链接各自证明各自范围，
  不单独构成"核心可替换"。
- 2026-11-26 宿主开始接入，原生基类成员面已实现并做 SDK 范围验证；整体替换尚未完成。

## 建议下一步

按接入说明阶段顺序：

1. 双向 `iTJSDispatch2` / VariantClosure 桥：对象身份、AddRef/Release 与 GC 根、flags、
   Operation、枚举、NativeInstanceSupport、ClassInstanceInfo、无效化和异常转换。
2. 字节码 proxy 的 direct/indirect 回落、缺失成员 typeof、一次 Operation 派发与
   动态类体/父类表达式。
3. 对接 TVP 文本/二进制读写流；接入 XP3、模式串、字节码探测与源码身份映射。
   Scripts 文本读取器已有入口；Array/Dictionary 保存与加载仍直接使用文件系统。
4. 目标仓库增加可切换后端并验证 startup/Initialize、KAG、Window/Layer/Timer 回调、
   插件、存档和退出回收；桌面通过后验证 Android ARM64/x86_64。
5. 补齐其余 Unicode 边界（sprintf 的字符/宽度/精度、大小写及文本存取），
   建立目标 TJS2 与真实游戏语料的持续差分验收。

## 完成条件

接入说明的完成标准：宿主验收通过且可切回原 TJS2 差分；
全部阶段完成后本 note 移入 `implemented/` 并同步接入说明的实施状态。

## 风险或备选方案

GC 与引用计数边界、一次 Operation 派发和异常转换是最易出兼容缺陷的位置；
阶段 4 之前不修改目标仓库的默认构建行为。


## 2026-11-26 原生基类成员面

宿主基线 `krkr2 69368ab`，Ciallang 起始提交 `1dfe555ef2ea81f066047b26e93e0aefad58b3eb`。
`DataObject::setNativeBase` 保存 GC 可见的成员面，脚本字段/方法优先，原生成员仍在原对象上读写；
`instanceOf` 接受已初始化基类和原生成员面的类身份。外部原生类可省略脚本字段初始化器。

通过宿主忽略目录中的独立 CMake 驱动编译本仓库库和已登记的 `tests/sdk_test.cpp`，
运行 `[sdk]`：6 用例、38 断言通过，CTest `CiallangSDK` 1/1 通过。
Windows MSVC 19.44、Debug、动态 Debug CRT、JIT 关闭；依赖来自宿主 vcpkg SDK。
命令：`cmake --build out/ciallang-native-probe/build --parallel 2`；
`ctest --test-dir out/ciallang-native-probe/build --output-on-failure --no-tests=error`。
宿主侧日志为 `out/ciallang-native-*.log`。未运行完整语言测试、Linux 或真实游戏；
该结果仅证明 SDK 原生基类入口，不代表 TJS 分派桥或 KAG 已完成。
