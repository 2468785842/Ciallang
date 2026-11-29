# 2026-11-29 真实游戏暴露的三处 TJS2 语义差异
Status: implemented

在 KrKr2 的 Ciallang 后端跑真实 KAG 游戏（解包目录热补丁 + 双后端日志差分）时，按首错顺序修复：

## 隐式 void 返回必须无条件补齐
`patchVoidRet` 原判断“最后一条指令是 Ret 就已有返回”。函数体最后一个 if/else 分支里的
`return x` 会让判断误判，条件不成立落到 chunk 末尾时没有 Ret 回写，调用者目标寄存器保留
寄存器池陈旧值（真实语料：`getPropInfo` 缺名返回 void，调用者读到 Integer 1）。
修复：`src/gen/IRGenerator.cpp` 两个函数体结尾无条件补 void Ret。
回归：`tests/tjs/statement/implicit-void-return.tjs`。

## 类静态成员沿脚本基类链解析
TJS2 中 `Base.CONST = n` 添加的类静态成员，在派生类方法的裸名解析中可见。
Ciallang 的 getThis 只查实例所属类对象本身，派生类方法读到 void。
修复：`src/vm/VMState.cpp` 的 classStaticInBases 沿 meta->extends 解析类对象，
用于 getThis 裸名回退与 propGetMember 的 Class 分支。
回归：`tests/tjs/class-extends/static-members-inherited.tjs`。

## delete 动态成员名先转字符串
`delete dict[expr]` 原 DelProp 直接 asString；对象/整数键抛 “Invalid type get as String”。
修复：与 GetIndex/SetIndex 一致先 toString 再 intern。
回归：`tests/tjs/statement/delete-dynamic-member.tjs`。

## 诊断开关（默认关闭）
- `CIAL_TRACE_MEMBER=name1,name2`：打印指定成员 this/member/global 读写值。
- `CIAL_TRACE_CALL=name1,name2`：打印指定脚本函数调用参数；对方法（FuncMeta 无名字）无效。
- `CIAL_DUMP_FUNC_SOURCE=xxx.tjs`：首次执行匹配源码的函数时打印字节码与局部变量寄存器映射。
- 上述任一开启时，原生异常会打印调用栈各帧局部变量，便于对照真实语料定位
  “哪个变量是 void / 哪个成员读空”。

验证：TJS 语料 251/251 文件、13594 断言；SDK CiallangTests `[sdk]` 73 用例/300 断言通过。
