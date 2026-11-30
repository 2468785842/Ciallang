# 2026-11-30 执行轨迹差分：函数调用/返回、内置调用与条件分支
Status: implemented

真实游戏“无异常但画面/参数不对”时，仅靠错误栈无法定位；本轮增加可对拍的执行轨迹。

## 实现

- `VMState` 新增 `CIAL_TRACE_EXEC`（`CIAL_TRACE_EXEC_LIMIT` 默认 20000、
  `CIAL_TRACE_EXEC_SOURCE` 源码名过滤）：
  - `C/R`：`invokeCallV` 的脚本函数直调用路径与 `Function::call` 通用路径；
    通过 `FuncMeta::ownerClass` 反查方法名，构造器记作 `<类名>.ctor`；
  - `N`：native 快路径（调用前参数、返回后结果）；
  - `B`：`Test`/`CompareTest`/`CompareTestImm`/比较指令记录判定值，`JmpE/JmpNE` 输出走向；
  - 调用帧增加 `traceSeq` 关联入口与返回（CallFrame 跨 move/copy 保留）。
- KrKr2 的 TJS2 执行器（`cpp/core/tjs2/tjsInterCodeExec.cpp`）增加对应
  `TJS_TRACE_EXEC`：`CallFunction*` 入口/返回、`VM_JF/VM_JNF` 分支，
  原生调用也走同一 `FuncCall` 因此记为 `C`。
- 对比工具 `tools/game-smoke/diff_exec_trace.py`（KrKr2 仓库）：归一化函数名/接收者，
  把 Ciallang 的 `N` 并成 `C/R`，按事件序输出前若干处分叉。

## 验证

- Ciallang：TJS 语料 251/251、13594 断言；SDK CiallangTests `[sdk]` 73 用例/300 断言；
  宿主 `ctest -R '^Ciallang'` 26/26；`tools/check-format.sh` 通过。
- TJS2：`out/macos/tjs2-current` 构建通过；`TJS_TRACE_EXEC=1` 运行真实游戏产出
  `C/R/B` 事件。
- 确定性子窗口（`AfterStartup.tjs` 内纯函数/类调用，SOURCE=afterstartup）对拍：
  两侧均输出 C/B/R；首处分叉为 Ciallang 少记录 `new TrBox(5)`（类对象回落路径）与
  `print`（宿主桥接 HostObject 调用），与已知覆盖缺口一致。

## 已知缺口 / 下一步

- 补 Ciallang 类对象/`new` 回落路径与宿主桥接 HostObject 调用的 C/N 事件；
- TJS2 侧补原生调用的独立 `N`（如需与 Ciallang 的 N 逐条对齐）；
- 游戏级轨迹受定时器/宿主回调时序影响，仍需 `*_TRACE_EXEC_SOURCE` 或全局开关限定窗口。

## 补充：VM::callValue 调用点归属（构造器/回调）

`ClassObject::call` 经 `invokeClassScript` → `VM::callValue` 用临时哨兵帧执行被调函数，
真实脚本调用者被临时帧顶替，导致构造器等调用既没有调用点行号也被 SOURCE 过滤丢掉。
`VMState` 增加 trace 调用者覆盖上下文（`execTraceCallerContext/CallerChunk/CallerPc`），
`VM::callValue` 在进入被调函数前登记真实调用点、退出恢复；`execTraceFunctionEnter`
优先使用覆盖上下文。验证：AfterStartup 确定性窗口里 `new TrBox(5)` 现在记录
`C … n=TrBox.ctor argc=1 args=[5]` 与对应 `R`。

## 补充：脚本窗口开关

`execTraceEnabled` 支持脚本设置 `global.__traceExecActive` 圈定窗口，`CIAL_TRACE_EXEC_ALWAYS=1`
跳过开关；用于只对比某段剧情内的调用序列。TJS2 侧对应实现经全局 PropGet 读取开关会破坏
执行状态（真实游戏 1.ks:117 “Cannot convert (int)1 to Object”），TJS2 默认全量轨迹，
窗口对拍请用 `TJS_TRACE_EXEC_SOURCE`/LIMIT。
