/*
 * Copyright (c) 2024/5/8 上午8:08
 *
 * /\  _` \   __          /\_ \  /\_ \
 * \ \ \/\_\ /\_\     __  \//\ \ \//\ \      __      ___      __
 *  \ \ \/_/_\/\ \  /'__`\  \ \ \  \ \ \   /'__`\  /' _ `\  /'_ `\
 *   \ \ \L\ \\ \ \/\ \L\.\_ \_\ \_ \_\ \_/\ \L\.\_/\ \/\ \/\ \L\ \
 *    \ \____/ \ \_\ \__/.\_\/\____\/\____\ \__/.\_\ \_\ \_\ \____ \
 *     \/___/   \/_/\/__/\/_/\/____/\/____/\/__/\/_/\/_/\/_/\/___L\ \
 *                                                            /\____/
 *                                                            \_/__/
 *
 */
#pragma once

#include <fmt/format.h>
#include <type_traits>

#include "CallFrame.hpp"
#include "Chunk.hpp"
#include "ExecutionTrace.hpp"
#include "FastRegisterPool.hpp"
#include "IntegerJit.hpp"
#include "runtime/Context.hpp"
#include "runtime/Runtime.hpp"

#include "types/Value.hpp"

#include "gen/Register.hpp"

namespace cial::vm {
    class DebugHook;

    enum class PendingCF { None, Throw };

    enum class DispatchRet {
        Continue,
        // setter、finalize、调用等若压入新帧，返回 Call 交由主循环切换；仅压帧不会执行。
        Call,
        Return,
    };

    // 脚本异常载体：VM::callValue 的回调异常（哨兵截获后）以此 C++ 异常解开
    // native 调用链（std::sort 等），主循环接住后转 _pending+unwind 恢复脚本
    // try/catch——不走 throwException+runtime_error 组合（那会被主循环
    // 「传播中不吞噬」分支直接重抛出 run，外层脚本 handler 永远接不到）
    struct ScriptExceptionCarrier {
        Value value{};
    };

    class VMState {
    public:
        Runtime &rt;
        Context &context;

        explicit VMState(Context &context);

        VMState(const VMState &) = delete;
        VMState &operator=(const VMState &) = delete;

        void run();
        // 借用记录器；调用方保证它覆盖所有 run（含原生回调）的执行期。
        void setExecutionTrace(ExecutionTrace *trace) noexcept { _executionTrace = trace; }
        // 借用调试钩子；同上覆盖所有 run 的执行期。onInstruction 在每条指令
        // 派发前同步调用，可阻塞交互，返回即恢复执行；抛 DebugAbort（非
        // std::exception）可整段放弃 run，由调用方收尾。会话须关闭 JIT。
        void setDebugHook(DebugHook *hook) noexcept { _debugHook = hook; }
        [[nodiscard]] u64 tailCallsEliminated() const noexcept { return _tailCallsEliminated; }
        void setTailRecursionEnabled(bool enabled) noexcept { _tailRecursionEnabled = enabled; }

        void setJitMode(JitMode mode, u32 threshold = 32) {
            _integerJit = mode == JitMode::Off ? nullptr : std::make_unique<IntegerJit>(mode, threshold);
        }

        [[nodiscard]] JitStats jitStats() const noexcept { return _integerJit ? _integerJit->stats() : JitStats{}; }
        void drainFinalizers();

        [[nodiscard]] const Value &reg(u16 reg) const;

        [[nodiscard]] Value &regRef(u16 reg) const;

        [[nodiscard]] bool globalHas(Atom atom) const;
        [[nodiscard]] bool globalHas(const std::string &name) const;
        [[nodiscard]] Value global(Atom atom) const;

        void global(Atom atom, const Value &value) const;

        [[nodiscard]] Value global(const std::string &name) const;

        void global(const std::string &name, const Value &value) const;

        // 取全局名并解引用 property getter，返回可直接用的值。
        // 基类解析（Super/findClassMethod/initClassFields）必须走这条路径：
        // KAG 用 `property X { getter() { KAGLoadScript(...); return global.X; } }`
        // 惰性注册系统类，裸 global() 只会拿到 Property 对象本身或 void，
        // 于是 `extends X` / `super.X(...)` 解析成不可调用值。
        // 只解引用一层，避免 getter 自我替换槽位时无限递归。
        [[nodiscard]] Value resolveGlobalBase(Atom atom, u64 resumePc);
        [[nodiscard]] bool hasThis(Atom atom) const;
        [[nodiscard]] Value getThis(Atom atom);
        void setThis(Atom atom, const Value &v) const;
        [[nodiscard]] Value getUpVal(Atom atom) const;

        // CIAL_TRACE_EXEC 定向追踪（函数入口/返回、原生调用、条件分支）：
        // 默认关闭，输出 [cial-exec] 单行事件，供 Ciallang 与参考后端按执行序 diff。
        [[nodiscard]] bool execTraceEnabled() const;
        u64 execTraceCallEnter(const FuncMeta *meta, const Value &receiver, u64 argc, const u16 *argRegs,
                               const Value *regs, const Chunk *callerChunk, u64 callsitePc);
        u64 execTraceFunctionEnter(const FuncMeta *meta, const Value &receiver, size_t argc);
        void execTraceReturn(const Value &ret);
        u64 execTraceNativeEnter(u64 argc, const u16 *argRegs, const Value *regs, const Chunk *callerChunk,
                                 u64 callsitePc);
        void execTraceNativeReturn(u64 seq, const Value &ret);
        void execTraceBranch(bool taken);
        void execTraceCondition(const Value &value, const Chunk *chunk, u64 pc);
        // VM::callValue 的临时哨兵帧会顶替真实脚本调用者：进入被调函数前把
        // 真实调用点挂到这两个字段，execTraceFunctionEnter 优先使用它们。
        [[nodiscard]] const Chunk *execTraceCallerChunk() const { return _execTraceCallerChunk; }
        [[nodiscard]] u64 execTraceCallerPc() const { return _execTraceCallerPc; }
        void execTraceCallerContext(const Chunk *chunk, const u64 pc) {
            _execTraceCallerChunk = chunk;
            _execTraceCallerPc = pc;
        }

        void setZF(const bool zf) { _zf = zf; }

        [[nodiscard]] bool getZF() const { return _zf; }

        // pc 语义：下一条待执行指令的偏移（扁平字节码空间）。
        void setPC(const u64 pc) const { _curFrame->pc = pc; }

        [[nodiscard]] u64 getPC() const { return _curFrame->pc; }

        void pushVoid(const size_t n) const {
            const size_t base = _pool.allocFrame(n);
            for(size_t i = 0; i < n; i++) {
                *_pool.ptrAt(base + i) = Value{};
            }
        }

        void push(const Value &v) const { *_pool.ptrAt(_pool.allocFrame(1)) = v; }

        // 批量压入 n 个空槽并返回首槽指针：一次扩容检查替代 N 次 push 的逐次
        // allocFrame；调用方必须立刻逐槽写满（池顶约定与 push 系一致）
        Value *pushSlots(const size_t n) const { return _pool.ptrAt(_pool.allocFrame(n)); }

        void pop(const size_t count) const { _pool.freeFrame(count); }

        void makeClosure() { _curFrame->closure = _stackTop > 1 ? prevFrame() : nullptr; }

        template <typename T>
        void allocCallFrame(T *arg, const Opt<u16> ret = {}, const size_t extraSlots = 0,
                            const bool argWindowDirect = false) {
            if(_stackTop >= Context::maxCallDepth)
                throw std::runtime_error("Call stack overflow");
            if constexpr(std::is_same_v<T, Chunk>) {
                _curFrame = new(&_callStack[_stackTop++]) CallFrame{ arg, ret, _pool, extraSlots };
            } else {
                _curFrame = new(&_callStack[_stackTop++]) CallFrame{ arg, ret, _pool, extraSlots, argWindowDirect };
            }
            _curFrame->withDepth = withStack.size();
        }

        void freeCallFrame() {
            if(_stackTop == 0)
                throw std::runtime_error("Call stack underflow");
            --_stackTop;
            // with 上下文随帧截断（unwind / 正常返回共用此路径）
            while(withStack.size() > _callStack[_stackTop].withDepth) {
                // WithPush 对 void/null 表达式压 nullptr 占位，没有 handle 可摘。
                if(withStack.back())
                    rt.removeHandleVal(withStack.back());
                withStack.pop_back();
            }
            // 先出栈再取新栈顶；栈清空时 _curFrame 置空，
            // 不能写 &_callStack[-1]（会越界踩坏相邻成员）
            _curFrame = _stackTop > 0 ? &_callStack[_stackTop - 1] : nullptr;
            // 只析构不重建：GC 标记/recordFault/转储遍历均以 _stackTop 为界，
            // 释放槽在下一次 allocCallFrame placement-new 时全量覆写（含字节码
            // 缓存字段清零）；原 new CallFrame{} 每次返回要清写全部字段
            _callStack[_stackTop].~CallFrame();
            // 脚本 finalize 帧（以及其嵌套调用）已退出，此时才失效 native 基类；
            // unwind 期间不执行宿主失效，与 TJS2 finalize 抛异常时跳过原生
            // 实例失效的行为一致。
            if(_pending == PendingCF::None)
                processPendingNativeInvalidation();
        }

        [[nodiscard]] size_t getRegPoolTop() const { return _pool.used(); }

        // 读池内任意槽（VM::callValue 取哨兵异常值等；槽须仍在已分配窗口内）
        [[nodiscard]] Value poolAt(const size_t globalIndex) const { return *_pool.ptrAt(globalIndex); }

        [[nodiscard]] CallFrame *curFrame() noexcept { return _curFrame; }
        [[nodiscard]] const CallFrame *curFrame() const noexcept { return _curFrame; }

        [[nodiscard]] CallFrame *prevFrame() noexcept { return _curFrame - 1; }
        [[nodiscard]] const CallFrame *prevFrame() const noexcept { return _curFrame - 1; }

        void unwind();

        // getter 的同步异常边界复用一份已编码的空 Chunk；可用于嵌套 getter。
        // 仅含 void 常量，不引用脚本对象，所有权独立于 GC。
        Chunk &getterBoundary() {
            if(!_getterBoundary)
                initializeGetterBoundary();
            return *_getterBoundary;
        }

        // 运行期故障位置（诊断元数据，随异常源记录，不写入脚本可见 message）：
        // source 为 Chunk 的源码身份（字节码转译产物为空），行列 0 基。
        // 顶层展示层据此渲染 file:line:col；生命周期见 recordFault/resetFault
        enum class StackFrameKind { Script, NativeBoundary };
        struct StackFrame {
            std::string function;
            std::string source;
            u32 line{};
            u32 column{};
            bool hasLocation{};
            StackFrameKind kind{ StackFrameKind::Script };
            std::shared_ptr<const Common::SourceFile> snapshot;
        };
        static constexpr size_t maxFaultFrames = 64;
        struct FaultInfo {
            std::string source;
            u32 line = 0;
            u32 column = 0;
            bool valid = false;
            // 展开后 Chunk 可被回收，故障本身仍持有当时正文；resetFault 释放。
            std::shared_ptr<const Common::SourceFile> snapshot;
            // 从故障帧到最外调用者的值快照，不借用 FuncMeta/Chunk/Atom，也不执行脚本。
            Vec<StackFrame> frames;
            bool truncated{};
            bool tailFramesOmitted{};
        };

        // 展开前记录故障指令位置和调用栈；无 Rlc 的帧明确保留未知位置。
        // 已有栈时不覆盖，跨宿主边界保留首次抛出；脚本 catch 后重抛会重新记录。
        // 冷路径显式标注：调用点位于派发循环异常臂，块布局对 runLoop 热区敏感，
        // 不标注时宿主内联/布局决策可使 loop_int 类微基准摆动数个点
        // （2026-10-31 实测见 doc/performance.md）
        CIAL_COLD_NOINLINE void recordFault(const Chunk *chunk, const u64 instructionPc);

        // 故障位置失效：脚本 handler 消费异常或新一轮执行开始时调用
        void resetFault() { _fault = FaultInfo{}; }

        // 最近一次抛出且未被脚本捕获路径消费的故障位置
        [[nodiscard]] const FaultInfo &fault() const noexcept { return _fault; }

        // 本次调用是否来自 super.<Name>(...)（MarkSuperCall 在调用入口消费）。
        [[nodiscard]] bool isSuperCtorCall() const noexcept { return _callIsSuperCtor; }

        void throwException(const Value &v) {
            _pending = PendingCF::Throw;
            _exValue = v;
            if(_exValue.isObject()) {
                rt.addHandleVal(_exValue.asObject().value());
            }
        }

        void clearException() {
            if(_exValue.isObject()) {
                rt.removeHandleVal(_exValue.asObject().value());
            }
            _pending = PendingCF::None;
            _exValue = Value{};
        }

        [[nodiscard]] std::string dumpCurConstants() const { return _curFrame->chunk->dumpConstants(&rt).toStdStr(); }

        [[nodiscard]] std::string dumpCurInstructions() const {
            return _curFrame->chunk->dumpInstructions(this).toStdStr();
        }

        [[nodiscard]] std::string dumpCurLocalVars() const {
            std::stringstream ss{};
            for(size_t i = 0; i < _stackTop; i++) {
                const auto &call = _callStack[i];
                if(!call.funcMeta)
                    continue;

                for(const auto &[identifier, reg, startPC, endPC] : call.funcMeta->localVars) {
                    if(startPC.address() <= getPC() && getPC() < endPC.address())
                        continue;
                    const auto *entry = rt.atomTable.get(identifier);
                    auto varName = "?unknow_var_name?"_str;
                    if(entry)
                        varName = *entry->str;
                    ss << fmt::format("{} = {}\n", varName, call.getReg(reg.index()));
                }
            }
            return ss.str();
        }

        [[nodiscard]] std::string dumpCurRegisters() const {
            std::stringstream ss{};
            for(u32 j = 0; j < _curFrame->chunk->getRegCount(); j++) {
                ss << fmt::format("(%{}): {}\n", j, _curFrame->getReg(j));
            }
            return ss.str();
        }

    private:
        // Debug 为编译期门控：热循环内不做任何钩子检查（实测运行时分支代价 ~7%），
        // run() 按 _debugHook 是否为空选择实例。Debug=true 时 JIT 派发仍可绕过钩子
        // （tryRun 整段跳过），调试会话须关闭 JIT
        template <bool Record, bool Native, bool Tail, bool Debug = false>
        void runLoop();
        DispatchRet dispatchTailCallV(CallFrame *cur, Value *regs, const u8 *ip, u64 &pc);
        // 处理当前帧挂起的 native 基类失效（由 freeCallFrame 在帧退出后调用）
        void processPendingNativeInvalidation();
        bool trySelfTailCall(CallFrame *cur, Value *regs, Object *callee, u16 dst, const u16 *argRegs, u32 argc,
                             u64 pc);
        FastRegisterPool &_pool{ context.regPool() };
        CallFrame *_curFrame{ context.callStack() };
        CallFrame *_callStack{ context.callStack() };
        size_t &_stackTop{ context.stackTop() }; // callFrame count
        CIAL_INLINE DispatchRet invokeCallV(CallFrame *cur, Value *regs, u16 dst, u16 func, const u16 *argRegs,
                                            u64 argc, u64 pc, const Value *receiver = nullptr);

        struct NativeMemberCache {
            NativeTypeKey type{};
            Atom atom{};
            u64 revision{};
            NativeFunction *method{};
            NativePropGetter getter{};
            NativeAccessor accessor{};
        };

        NativeMemberCache _nativeCache[64]{};
        const NativeMemberCache &nativeMember(NativeTypeKey type, Atom atom, u64 site);

        struct GlobalSlotCache {
            Atom atom{};
            u64 revision{};
            const Value *slot{};
        };

        mutable GlobalSlotCache _globalCache[64]{};
        const Value *cachedGlobal(Atom atom) const;
        CIAL_INLINE void loadGlobal(Atom atom, Value &dst, u64 resumePc);
        // 全局对象指针缓存：GThis/DThis/尾递归守卫逐次比较 thisObj 时免去
        // Context::global() 的跨 TU 调用（b9ae0db 起守卫含此比较，GCC 无 LTO
        // 下每次全局访问一次真实调用，整数循环回归主因）
        Object *_globalObject{};
        bool _zf{ false };
        // MarkSuperCall 标记与“本次调用来自 super.<Name>()”的调用点快照。
        bool _superCtorMark{ false };
        bool _callIsSuperCtor{ false };
        PendingCF _pending{};
        Value _exValue{};
        FaultInfo _fault{};
        // with 语句上下文栈（裸词链 .member 的查找基座）；对象挂 Runtime handle 保 GC，
        // 帧释放时截断到 CallFrame::withDepth（unwind/正常返回共用 freeCallFrame）
        Vec<Object *> withStack{};

        // 可选模式状态置于末尾，保持已有解释器热字段的布局。
        ExecutionTrace *_executionTrace{};
        DebugHook *_debugHook{};
        // CIAL_TRACE_EXEC 状态（默认关闭；字段常驻但只在追踪时更新）
        u64 _execTraceSeq{};
        u64 _execTraceEvents{};
        bool _execTraceTestValid{};
        std::string _execTraceTestLoc{};
        const Chunk *_execTraceCallerChunk{};
        u64 _execTraceCallerPc{};
        Value _execTraceTest{};
        u64 _tailCallsEliminated{};
        bool _tailRecursionEnabled{};
        std::unique_ptr<IntegerJit> _integerJit;
        std::unique_ptr<Chunk> _getterBoundary;
        CIAL_COLD_NOINLINE void initializeGetterBoundary();

#define DISPATCH_OP_METHOD(op)                                                                                         \
    CIAL_INLINE DispatchRet dispatch##op(CallFrame *cur, const Constant *constants, Value *regs, const u8 *ip, u64 &pc);
        CIAL_BYTECODE_OPCODE_ENUMS(DISPATCH_OP_METHOD)
#undef DISPATCH_OP_METHOD
    };
} // namespace cial::vm
