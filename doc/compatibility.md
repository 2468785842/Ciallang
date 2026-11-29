# 兼容性与已知差异

> Ciallang 对原版 TJS2（TJSCompiler）的三维兼容状态总览。
> 语法细节见 [syntax.md](syntax.md)；字节码规范与转译设计见 [bytecode/](bytecode/) 目录。
> 状态：✅ 已有实现及对应验证 / ◐ 部分 / ❌ 未实现；不代表所有输入都与参考引擎一致。

---

## 1. 源码兼容（.tjs 脚本直接运行）

| 领域 | 项 | 状态 |
|---|---|---|
| 预处理 | @set / @if / @endif | ✅ |
| 语句 | var/if/while/do-while/for/switch/try-catch/return/break/continue/function/property/class/debugger | ✅ |
| 语句 | with | ✅（withStack 上下文栈，异常随帧截断）|
| 语句 | for(const …)、var 类型注解 | ✅ for(const)；const 声明（只读性不强制）；类型注解 `: symbol/void/int/real/string/octet`（var/函数参数/返回值/getter/setter 全位解析并丢弃——tjs.y "Ignore types"，2026-10-29 对齐） |
| 表达式 | 赋值全家（含 `<->`、`\|\|=`、`&&=`、`>>>=`）、?:、逻辑/位/比较/严格相等/移位/乘除整除 | ✅ |
| 一元前缀 | `!` `new` `invalidate` `-` `~` `++` `--` `delete` `typeof` `#` `$` `+` `&` `*`（及前后缀 `isvalid`） | ◐ 基本值操作已实现；typeof 对缺失成员返回 undefined 尚待补齐 |
| 一元后缀 | `()` `.` `++` `--` | ✅ |
| 一元后缀 | `[]`（下标读写：数组/字典/字符串） | ✅ |
| 一元后缀 | `!`（eval 即时求值，EvalStr 指令；嵌套 eval 可用） | ✅ |
| 容器成员 | Array/Dictionary 方法面（sort/split/save/load/pack 系含） | ✅（逐方法状态见 §3 标准库兼容） |
| 中缀 | instanceof / incontextof / `in` | instanceof ✅（基础类型按类型名匹配）/ incontextof ✅；`in` ✅ 保留字行为对齐（原版 codegen 无 T_IN 分支——节点与操作数均不求值、结果 void；官方リファレンス亦无此运算符，2026-10-29 实测定论，见 `tests/compat_reserved_test.cpp`） |
| 字面量 | 全部标量（含 i64 大整数字面量精确解析）+ 函数表达式 + @"…" 模板串 | ✅ |
| 闭包捕获 | 函数字面量体内引用外层局部：**两引擎一致不支持捕获**——自由名经 this-proxy 降级（Ciallang `GThis`→全局槽回退；TJS2 编译期改写 `this.<名>`，tjsInterCodeGen.cpp:2027-2047），裸调用下即全局，缺失报 member-not-found | ✅ 语义一致（`tests/tjs/scope/parent-function.tjs` 锁定；2026-11-09 复核确认为对齐特性而非缺口，真闭包属超集扩展、不做） |
| 字面量 | `[...]` Array、`%[...]` Dictionary、`<%%>` Octet、`(const)` 常量形 | ✅ 普通字面量与 `(const)` 编译期容器、常量元素限制及跨调用共享，见 [语法 §8](syntax.md#8-内联字面量array--dictionary--常量折叠形) |
| 后缀条件 | `expr if cond`（假条件整体不赋值，tjs.y expr 层级绑定） | ✅ |
| 函数 | 默认参数（TestVoid 守卫，实参优先） | ✅ |
| 函数 | 收拢 `args*`、省略调用 `...`、展开调用 `expr*` | ✅（2026-10-27 源码路径补齐，与字节码路径能力对齐） |
| 类 | 多继承/slot 链/super/构造函数/property（29 个语义测试） | ✅ |
| 类 | static / finalize 触发语义 | finalize ✅（GC 保活队列 + 所属 VM 安全点 drain，显式 invalidate 保持同步，`src/runtime/gc.hpp`、`src/types/Class.cpp`、`src/vm/VMState.cpp`；Runtime 销毁不执行脚本）。static ✅ 定论（2026-10-30）：原版 tjs.y 保留 static/private/public/protected 但产生式零使用，类内 `static var` 在原版即语法错误；本项目同为编译错误（tjsLex.cpp:926 仅注册保留字），行为锁定 tests/compat_reserved_test.cpp |
| 成员 | `delete obj.member`（实例自有成员） | ✅ |
| 成员 | `str.length` 只读属性 | ✅ |
| 异常 | Exception 类（message 成员）+ 原生错误转脚本可捕获异常 | ✅ |

## 2. 字节码兼容（TJSCompiler 编译产物 `"TJS2" "100\0"` 文件）

执行路径：加载 → **转译为 Ciallang TAC** → 现有 VM 执行，见
[bytecode/mapping.md](bytecode/mapping.md)。
Reader 与转译执行已接入；当前有 7 个带源码的入库 fixture。已有解码分支不等于所有语义都已对齐，已知问题见 [转译边界](bytecode/mapping.md#8-已知差异与待修复项)。

| 项 | 状态 |
|---|---|
| 容器/常量池/context 解析（Reader） | ✅ 有截断、索引及布局回归；不代表所有元数据组合均已验证 |
| 顶层/函数 context 转译（算术/比较/跳转/调用/flag 物化） | ◐ 已实现；`CHKINS` 按 target/name 原地写回，其他边界见转译文档 |
| 属性访问（GPD/GPI/SPD/…/S 变体 + P 变体/GETP/SETP/DELD/TYPEOFD） | ◐ 缺失成员的 typeof、proxy 回落、Operation 原子语义等尚有差异 |
| 类 / NEW / try-catch / property / extends | ◐ fixture 覆盖常见模式；类体与父类表达式只支持加载期可识别模式 |
| collapse/展开/省略调用、EVAL/EEXP、比较与转换 | ✅ 已有指令及 fixture；具体映射与边界见转译文档 |
| test_variant（octet 语料） | ✅ 已有 fixture 和对应源码 |
| test_string | ❌ 尚无入库字节码 fixture；旧记录中参考导出曾崩溃，未据此推定新版本仍不可用 |
| 对拍工具链 | ✅ `bench/bytecode_conformance.py` + `cial --tjsbc`；参考 `d8044c3` 已提供 `--dump`。当前 7 个 fixture 均有源码，源码/字节码 stdout 严格比较已全部匹配（2026-10-31）；仍不覆盖全部语义边界 |

## 3. 标准库兼容

| 库 | 原版能力（概要） | 状态 |
|---|---|---|
| （宿主）print | 控制台输出 | ✅ print/println |
| String 内建成员 | length/charAt/indexOf/toUpperCase/…/sprintf/replace/split/escape/trim | ✅；replace 委托 regexpReplaceIn（g 全局替换、非 g 仅首处，2026-10-30 实测复核）；length/charAt/下标/indexOf/substring/substr/reverse/字符码与比较按 UTF-16 码元；sprintf 等其他 Unicode 边界仍待复核 |
| Array | 数字下标数组；load/save(BinarySerializer)/sort/join/split/pack… | ✅ 字面量/下标/push/pop/unshift/shift/insert/remove/erase/reverse/join/split/sort/count/assign ✅；save（文本行）/load（文本行）/saveStruct（文本+二进制）/loadStruct（仅二进制，原版同）/pack/assignStruct ✅（2026-10-26）；文件文本 UTF-8 写出、读取自动识别 UTF-8/UTF-16LE/BE BOM |
| Dictionary | 哈希字典；load/save/assign/clear | ✅ 字面量/下标/assign/clear/erase/count/assignStruct/saveStruct（文本+二进制）/loadStruct（二进制入自身；非二进制回落文本解析且解析值作返回值不写入自身——原版同款怪癖）✅（2026-10-26）；load/save 原版即 TODO 空实现，按特性同步 |
| Exception | 异常类（message 成员），脚本异常载体 | ✅（TJS 源自举，main.cpp 注入；原生错误自动包装为 Exception 实例） |
| Math / Math.RandomGenerator | abs/floor/…；Xorshift / MT19937 | ✅ 18 方法与原版逐一对应（abs/acos/asin/atan/atan2/ceil/exp/floor/log/pow/max/min/random/round/sin/cos/sqrt/tan，tjsMath.cpp:116-407 核对，2026-10-30）+ 常量 + RandomGenerator（MT19937 序列与原版逐位一致、serialize 格式互认） |
| Date | get/set 系列 + 字符串 parse（tjsdate.y 文法） | ✅ 全部方法+构造+parse 完整文法（tjsdate.y 全 11 形态/月名/星期/AMPM/时区名与 ±hhmm/括号忽略段/两位年/小数秒，2026-10-26 对拍逐位一致）；注意：进程首个字符串构造因 CRT `_timezone` 惰性初始化偏移 +2×\|tz\|（原版同款怪癖，已同步保留，见 DateParser.cpp build() 注释） |
| RegExp | compile/test/match/exec/replace/split（oniguruma）；属性 matches/start/index/lastIndex/input/lastMatch/lastParen/leftContext/rightContext | ✅ /pattern/flags 字面量（g/i）+ 全部方法 + 全部实例属性 + 静态属性 `RegExp.last`（仅 test/exec 更新且失败也更新）；`new RegExp(pattern, flags?)` ✅；replace 回调保留已有 this 绑定（含全局函数声明）；未绑定函数表达式/原生回调以 regexp 作 objthis（原版 `replace_regex` 同语义；实现 `src/stdlib/RegExpLib.cpp`、`src/vm/VM.hpp`，回归 `tests/native_function_test.cpp`）。位置按 UTF-16 码元计数，使用 Oniguruma Perl 方言与 UTF-16 编码；保留孤立代理码元。`index` 与 `lastIndex` 单位一致，不追仿参考实现 index 的字节混算缺陷（见 §4） |
| Octet | 字节流 + pack 系 | ◐ 类型+字面量+unpack ✅（2026-10-26，tjsOctPack 全类型；Octet 仅有的方法即 unpack）；偏差：原版 BinToHex 负 len 钳位 bug 使 unpack h\*/H\* 恒返回空串，本项目返回正确 hex（同 tjsOctPack.cpp HexToBin 大写仅收 A-E 的漏写按特性同步） |
| Scripts | execStorage/evalStorage/compileStorage/exec/eval/dump/getTraceString 等宿主接口 | ◐ execStorage/evalStorage 支持语句/表达式、第三参 context、逻辑源码身份与嵌套异常隔离；宿主 `TextStorageReader` 接收存储名/mode/from，可接 XP3/TVP 文本流。默认文件回落支持 UTF-8/UTF-16 BOM，相对基目录解析；非空 mode 要求宿主读取器。compileStorage、其他成员及二进制流未实现，见 `src/stdlib/ScriptsLib.*`、`tests/scripts_test.cpp` |

Dictionary 的 `typeof dict[key]` / `typeof dict.key` 按实例键槽判断存在性：
缺失键（包括与静态方法同名的 `save`）返回 `undefined`，已有 void 槽返回 `void`；
`typeof Dictionary.save` 仍返回 `Object`。实例直接调用标准库方法是当前保留的扩展，
不用于判定字典键存在。实现见 `src/types/Dictionary.hpp`、`src/stdlib/DictLib.cpp` 与
`src/vm/VMState.cpp` 的 `TypeOfMember`，回归见 `tests/sdk_test.cpp`。

字符串一元 `+` 的数值规范化接受 `true` / `false`、数值前缀、前导小数点及符号后空白；
空串和无效数值文本按 TJS2 返回整数 0，保留有效整数/实数类型。
实现为 `src/types/TypeConverter.cpp::stringToNumber`，回归为
`tests/tjs/expression/unary/03.tjs`；此处不代表其他隐式整数/实数转换已全部对齐。

字符串条件判断也经数值解析后取整数真值，接受 KAG 裸属性的 `"true"` / `"false"`；
`".5"` 转整数为零，不能直接按非空字符串或浮点非零判断。
`tests/tjs/expression/conversion/string-condition.tjs` 同时覆盖 Dictionary.assign 后的
标签条件分支；该脚本的 13 个断言已与 KrKr2 TJS2 桌面运行时对照。

`Array.erase(index)` 只删除指定位置，支持末尾起算的负下标；越界或缺失下标抛错。
`Array.clear()` 单独清空元素。`tests/tjs/native-function/containers/array-erase.tjs`
覆盖转场/等待/同步命令队列的剩余元素、对象别名及错误边界，11 个断言已与宿主 TJS2 对照。

### 标准库边界处理（2026-10-31）

- 字符串下标拒绝负数，与目标 krkr2 的 GetStringProperty 一致；`String.indexOf` 对负数起点返回 `-1`；`substring/substr` 的超大正长度裁剪到剩余串长，避免有符号加法溢出。参考实现 `tjsInterCodeExec.cpp` 的 `indexOf` 分支未检查负数起点，本项目显式拒绝此越界输入（`src/stdlib/StringLib.cpp`）。
- `Math.RandomGenerator` 恢复只接受初始化状态 `{left=1,next=0}`，或 `1 <= next <= 624` 且 `left + next = 625` 的取数状态；拒绝整数窄化、非法游标及损坏的状态串，失败时保留原有序列。正常 `serialize()` 检查点及跨块序列不变（`src/stdlib/RandomLib.cpp`）。
- 浮点 `unpack` 的 `d/f` 字段仅按实际读取字节推进一次游标；显式长度超过输入时按既有规则补零形成最后一个字段，后续字段不越界读取（`src/stdlib/SerializeLib.cpp`）。
- 上述行为回归见 `tests/native_function_test.cpp` 的 `[stdlib][regression]` 用例。

### 字符串转义与格式化（2026-11-28）

- `String.escape()` 对齐 TJS2 `tTJSCString::EscapeC`：按 UTF-16 码元遍历，仅转义
  控制字符、反斜线、单双引号，非 ASCII 字符原样保留。此前按 UTF-8 字节把日文转成
  `\xHH` 序列，KAG 用 `storage.escape()` 拼接 SE 表达式再 `eval` 时会还原成拉丁码字，
  导致日文 SE 找不到并中断按钮动作（`src/types/String.cpp`）。
- `\xHH` 后的十六进制字符继续转义（`\x01abc` → `\x01\x61\x62\x63`），防止词法器把
  `\x` 后最多 4 个十六进制字符并入同一转义。
- `sprintf` 的 `%s` 对齐 TJS2 `AsString` 语义：整数/实数/void 也转换为字符串；此前只接受
  String，KAG 的 `"%s:%s: %s".sprintf(filename, curLine, msg)` 在 curLine 为整数时抛
  `Invalid type get as String`，使任何图像/音效告警都升级为致命错误并中断场景
  （`src/types/String.cpp` `formatString`）。
- 回归：`tests/tjs/native-function/string/escape.tjs`、`sprintf-conversion.tjs`（含 eval/后缀 `!`
  往返）；宿主侧由 krkr2 KAG 标题/选项菜单实际点击复核。

### Scripts 双引擎对拍（2026-10-30）

`tests/test_files/tjs2/test.tjs`（execStorage 加载 6 个兄弟语料 + 解析器/实数语料断言）
已在本仓库 `cial.exe` 与参考适配版 `TJSCompiler.exe` 双侧通过（均退出码 0）。语义消息
序列 17/17 对齐；差异仅为输出协议/诊断格式类：

1. 参考引擎 Debug.message 带时间戳前缀、被捕获异常打印 VM 转储、退出前转储脚本块
   （其 main 的 Dump 流程）——输出协议差异，非行为差异（§4"原生错误报告"同类）。
2. test_misc.tjs:149 octet 除法异常的 `e.message`：参考引擎为空串，本项目为
   "unsupported operand types for \`/\`"（原生错误包装）。历史上的 " (line N)" 行号
   装饰已按 2026-10-31 分层约定移除：VM 只传播异常值，行号作为诊断元数据由顶层
   展示层渲染（`src/vm/VMState.cpp` 的 FaultInfo）——剩余差异仅为消息文案本身，
   控制流（catch 触发、后续消息序）一致。
3. `success: class ClassA::finalize` 双方均不打印（SubClass 实例未 invalidate，GC 时机
   不触发 finalize）——双方一致。

参考引擎 `d8044c3` 已提交 `src/syntax/library/ScriptsInterface.{h,cpp}` 及 `src/main.cpp` 的 Scripts 注册；上面的测量是历史记录，不是本轮重新对拍。

## 4. 运行时行为差异（已知，须保持记录）

| 项 | TJSCompiler | Ciallang | 处理 |
|---|---|---|---|
| 内存管理 | 纯引用计数（tTJSVariant CopyRef） | 标记清除 GC + 引用计数混合 | 对象存活依赖显式根；见 [FAQ](faq.md#宿主持有-value-或-shared_ptr-就能保住脚本对象吗) |
| 性能 | fib(25) 基准 | 2026-10-28 同机对照：fib 约 1.5×、原生方法约 1.9×；整数循环/字符串拼接已与旧版持平或反超（详见 doc/performance.md） | [性能提案](../.agents/notes/proposed/performance/) |
| 字符串内部编码 | UTF-16（目标 krkr2 为 char16_t） | UTF-8/WTF-8 | 基础脚本操作与正则位置按 UTF-16 码元，内部允许保存孤立代理码元；源码仍严格校验 UTF-8 |
| 调用栈深度 | 无同值上限 | 1024 | 记录差异 |
| 局部变量名（字节码态） | 序列化不含 Namespace | 同样无 | 一致 |
| 原生错误报告 | 未捕获异常打印 VM 转储（含 ip） | 顶层打印 `源:行:列: message` 并按编译时快照渲染摘录及结构化调用栈（含逻辑名输入；最多 64 帧；无源码位置、宿主边界与尾调用省略显式降级） | 语料对拍报告的 DIFF 部分由此产生，语义等价 |
| `const` 只读性 | 仅编译期要求初始化；赋值/自增/for 递增放行——tjs.y 原作者注释明确"current version does not actually disallow re-assigning"（非 UB，官方设计现状） | 一致（2026-10-25 对齐，tjs.y 佐证） | 无差异 |
| `#`/`$` 操作数 | 严格类型（字符串/整数） | `#` 对非字符串先字符串化（`#65 == 54`，对齐 kirikiri 语料期望） | 记录差异 |
| 后缀 `i++` 表达式值 | 返回自增前旧值 | 同（旧值，2026-10-24 修正） | 一致 |
| `isvalid` 非对象值 | 恒 true（VM_CHKINV：`Type() != tvtObject` 即 true，tjsInterCodeExec.cpp:1177） | 一致（2026-10-30 修正——曾对非对象抛"Invalid type get as Object"）；对象按 IsValid 判定，invalidate 后 false | 无差异 |
| 无效化对象的覆盖 | 通过 iTJSDispatch2 的 Invalidate/IsValid 及原生实例协议处理 | 当前主要跟踪 DataObject 的失效状态；Array/Dictionary 等其他内建对象与宿主对象未有统一协议 | null 访问已抛异常；完整对象生命周期仍属于接入待办 |
| `instanceof` 内置对象 | `TJSDefaultIsInstanceOf` 沿原生类链按名匹配：Array/Dictionary/RegExp 实例与函数对象对各自类名恒真 | Object 对除 void 外的值均为真（包括 null）；数值匹配 Number，Integer/Real 不是数值类名；其他对象保留 Atom + 各类型覆写（`src/runtime/Runtime.hpp`、`src/types/*.hpp`） | 无差异 |
| 无 return 函数返回值 | void（编译器补 ret 读 void 常量） | 一致（2026-10-30 修正潜伏缺陷——补丁 ret 的 void Load 曾发射到 parseAst 后的暂存 chunk，返回寄存器池陈旧值；`src/gen/IRGenerator.cpp` patchVoidRet） | 无差异 |
| 回调异常值传播 | 宿主回调（sort 比较器/replace 回调/即时求值）抛出的脚本异常，外层 catch(e) 收到抛出值本身（try handler 的 exValueReg 回写） | 一致（2026-10-30 修正——ThrowHandler 以 0 表示"无槽位"与寄存器 0 冲突，异常值曾丢失、catch 读到池内陈旧值；现以 0xFFFF 为无槽位哨兵，寄存器 0 合法；`src/vm/VMState.cpp` unwind、`src/vm/Bytecode.hpp`、回归 tests/try_catch_test.cpp） | 无差异 |
| `+` 的 void 幺元 / `(string)void` | `operator+=`：任一侧为 String 时两侧 `AsString()`（void→NULL 即空串，tjsVariant.cpp:1095-1128、683-686）；void±Integer/Real 恒等；void+void → AsReal 兜底得 Real 0；octet+String 抛错。`ToString()` 对 void 给空串（:411-415）、octet 抛错（:443-445） | 一致（2026-10-30 修正——`(string)void` 与 `"a"+void` 曾报 "Invalid type cast / unsupported operand"；`src/types/Value.cpp` toString Void 分支） | 无差异 |
| `&` 引用作用域 | 全局/局部/对象成员均可存属性引用；普通全局/成员读取触发 getter，局部读取仅复制引用 | 一致；`&name` / `&obj.member` 取引用本体，`*(&name)` 可显式解引用全局槽 | 无差异；回归见 `tests/tjs/property/` |
| RegExp `index` 属性单位 | 字节偏移：`tjsRegExp.cpp:669` `Index = Start + region->beg[0]` 漏除 `sizeof(tjs_char)`，同函数 `lastIndex`（:676）与 :677/:680/:682 均有除——同一对象两属性单位不自洽；字符位 1 的匹配实测 Windows 返回 2、macOS arm64 返回 4（= 字符位 × sizeof(tjs_char)） | 字符位（TJS2 语义），与 `lastIndex` 一致 | 参考侧缺陷，记录不追仿（2026-10-31 macOS 稳定构建裁决，数据见 [报告 §6](../.agents/reports/2026-10-31-semantic-diff-tasks.md)） |
| 后缀 `!` 编译失败可捕获性 | 不可捕获：`try { "1 +"!; } catch` 得 caught=0（macOS 稳定复现）；`VM_EVAL`→`Eval` 的编译错误以原生异常逃逸（tjsInterCodeExec.cpp:1222、:2713 `catch(...) { throw; }`） | 可捕获（caught=1），与 kirkr2 一致 | 记录差异，保持我方；参考侧疑似未实现可捕获 |
| 字典字面量 count / 下标赋值 | 最小复现（混合键字面量、字面量后下标赋值）SIGSEGV，两平台一致；套件形态不崩时亦稳定 assertion 1/4 failed（count 不符） | `count=2`/`count=3` 正确，符合 TJS2 字面量语义 | 参考侧缺陷，记录不追仿 |

属性引用作用域已于 2026-10-30 复核：原版 `TJSDefaultPropGet` 在未设 `TJS_IGNOREPROP`
时调用属性默认 getter，`VM_GPDS` / `VM_GPIS` 则以该标志取本体；局部变量走 `VM_CP`
纯复制（`../TJSCompiler/src/syntax/tjsObject.cpp`、`../TJSCompiler/src/syntax/tjsInterCodeExec.cpp`）。
因此“只有局部变量能持引用”不是两引擎差异。全局槽中的引用应通过 `&reference` 取出，
再用 `*` 或作为函数参数传递；普通读取仍按属性调用语义执行。
已用两份不同最小脚本确认本地参考 CLI 适配二进制接收脚本路径，再以含自校验的
全局/局部/对象成员脚本对拍，两引擎均成功。参考二进制报告 TJS2 2.4.28，SHA-256 为
`D404F11D5E173194E02AD92F5F2C13A0161F5A99CC49F6B23838076D2D5D5BCA`；
参考引擎旧入口曾硬编码路径；`d8044c3` 已提供路径参数和导出 CLI，见 [FAQ](faq.md#对拍前怎样确认参考引擎可用)。

## 5. 后续工作

未决问题与提案见 [.agents/notes](../.agents/notes/README.md)，性能测量见 [performance.md](performance.md)。

krkr2 替换验收以指定仓库为准，当前完成嵌入基础，不代表可直接替换其 TJS2 核心。见[接入说明](krkr2-integration.md)。

运行期诊断栈独立于脚本异常值和 `e.message`。宿主回调/存储执行的哨兵不消费首次故障位置，脚本 catch 消费诊断后，显式重抛按新的 throw 位置重新记录。getter 的同步重入通过哨兵转交异常，外层 catch 与后续语句仅恢复一次（`src/types/Property.hpp`、`src/vm/VMState.cpp`；`tests/cli/test_cli.py`）。

## 6. 运行期诊断（2026-11-29）

- **Debug 默认开启 Ret 调用点诊断**：CIAL_RET_DIAGNOSTICS 在非 Debug 仍可显式打开，
  Debug 构建默认 =1（CMakeLists.txt）；无效 Ret 访问的错误消息带调用点文件/行。
- **错误文案带实际类型/值**：Value::asString/asOctet/asInteger/asReal 输出
  expected <类型>, got <实际值>；二元运算符统一输出
  "unsupported operand types for <op>: <lhs> and <rhs>"，对象操作数带内部 TypeId
  （可区分 Property/Function/NativeFacet 等，见 src/types/Value.cpp）。
- **Exception 统一字段**：message / trace / cause / file / line
  （src/stdlib/ExceptionLib.hpp）。VM 把原生异常包装成 Exception 时写入
  cause（原始错误文本）、file、line（1 基）和 trace（调用链 + 出错行文本 +
  列号 caret）；宿主桥接只补齐脚本未显式赋值的字段，不覆盖脚本值。
- **可选 dispatch/回调追踪**：环境变量 CIAL_TRACE_DISPATCH=1 时，stderr 记录每次
  调用（kind/name/argc/receiver/前 4 个参数摘要）以及被原生边界或脚本 catch 捕获的
  异常消息和栈；默认关闭，不影响正常执行（src/vm/VMState.cpp）。
- **krkr2 事件分发层**：TVP_CATCH_AND_SHOW_SCRIPT_EXCEPTION 统一通过
  TVPLogScriptExceptionTrace 把事件名、message、TJS trace 写入 TVPAddLog，
  Debug 下同时直出 stderr；即使 System.exceptionHandler 消费异常也至少记录一次，
  不静默吞（cpp/core/base/ScriptMgnIntf.{h,cpp}）。
- 回归：tests/tjs/exceptions/exception-diagnostics.tjs（message/trace/cause/file/line
  与操作数文案）、tests/tjs/native-function/eval/05.tjs（! 即时求值的 this 继承）。

## 7. 赋值表达式与即时求值寄存器/语义修复（2026-11-29）

- **局部变量赋值表达式的值不能再返回局部槽寄存器**。原先 x += fw 等
  AssignExprNode 写回局部槽后把 variable->reg 当作“可释放的表达式值”返回，
  for 的 step（i++, x += fw）或调用实参位置随后 freeRegister 会释放局部槽，
  后续临时值复用该槽把变量覆盖成对象。真实游戏 MessageLayer.tjs 的
  GdiPlusFontApp.drawText 中 x-sx 因此报 Object(typeId=3) - 8。
  修复：表达式值使用被赋值的临时寄存器，语句上下文才释放；回归
  tests/tjs/statement/assign-expression-register.tjs。
- **即时求值 e! 的语句模式**：TJS2 VM_EVAL 在结果被丢弃时按语句编译
  （不注入 return），KAG window.func 的 eval,pre,exp,with (this) .clipleft=...;
  依赖该行为。Ciallang 原先只按表达式解析；现先尝试表达式，失败后按程序/语句
  编译执行（结果 void）。真正需要值的形式仍返回表达式结果。
  回归 tests/tjs/native-function/eval/06.tjs。
- 调试：CIAL_TRACE_DISPATCH=1 增加 member-get/this-get/sub-fail/局部变量快照，
  可直接看到出错操作数与脚本局部变量类型。
