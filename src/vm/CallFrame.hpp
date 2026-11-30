/*
 * Copyright (c) 2025/12/31 上午8:08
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

#include <utility>

#include "vm/Chunk.hpp"
#include "vm/FastRegisterPool.hpp"

#include "types/Value.hpp"

namespace cial {
    class DataObject;
    class Object;

    struct CallFrame {
        CallFrame *closure{};
        vm::Chunk *chunk{};
        FuncMeta *funcMeta{}; // funcMeta != nullptr is function call
        Value thisObj{};
        DataObject *thisData{}; // thisObj 为 DataObject 时的缓存，否则 nullptr（消除热路径 dynamic_cast）
        Opt<u16> ret{};
        u64 pc{};
        // 本帧实际收到的实参个数（arity 为补齐后的形参数）：省略透传（CallOmit）、
        // unnamed 展开（CallExpand）与 collapse 收拢（CollapseArgs）依赖。
        // 由各调用入口（Function::call / ClassObject::call 构造路径）在压帧后填写；
        // 非函数帧（eval/顶层/字段初始化）保持 0
        u32 actualArgc{};
        // 宿主哨兵只中转异常；脚本 handler 才消费诊断。其余标志用于明确栈降级。
        bool exceptionBoundary{};
        bool pcIsInstruction{}; // finalizer 重入时 pc 是当前指令，而非返回位置
        bool tailElided{};
        // 本帧执行 invalidate 且压入了 finalize 帧时，脚本 finalize 退出后
        // 由 freeCallFrame 调用该对象的 invalidateNative()（native 基类失效）。
        Object *pendingNativeInvalidation{};
        // CIAL_TRACE_EXEC 定向追踪用：进入帧时分配的事件序号（0 = 未追踪）
        u64 traceSeq{};
        // 进入帧时的 with 上下文栈深（VMState::allocCallFrame 填写）：
        // 帧释放时 withStack 截断到此深度（unwind/正常返回共用 freeCallFrame）
        size_t withDepth{};

        // 帧级字节码缓存（runLoop 首次取帧时填充）：chunk 一旦 toBytecode 后
        // code/constants 布局不可变，寄存器池只增块不迁移已分配块——
        // 调用/返回重取帧时直接复用，免 toBytecode 幂等检查与 Vec/池取址的
        // 依赖加载链（调用密集路径每次调用走两遍 FETCH_NEW_FRAME）
        const u8 *bcBase{};
        size_t bcSize{};
        const Constant *bcConstants{};
        Value *bcRegs{};

        // thisObj 的赋值入口：同步刷新 thisData 缓存（定义在 VMState.cpp，需要完整 DataObject 类型）。
        // 不要绕过它直接写 thisObj，否则缓存失效。
        void setThisObj(Value v);

        // thisObj 为空(全局函数调用)的快速通道:整体清零,无 dynamic_cast
        void setThisObjNull() {
            thisObj = Value{};
            thisData = nullptr;
        }

        // 调用点绑定继承（thisObj 取调用者的 thisObj）：thisData 是 thisObj 的
        // 纯函数缓存，同一对象直接沿用调用者已算好的缓存即可，免重复
        // dynamic_cast——全局函数递归每次调用对 GlobalObject 做的正是必败转换
        void inheritThisObj(const Value &v, DataObject *cached) {
            thisObj = v;
            thisData = cached;
        }

        explicit CallFrame() = default;

        explicit CallFrame(vm::Chunk *chunk, const Opt<u16> ret, vm::FastRegisterPool &pool,
                           const size_t extraSlots = 0) :
            chunk(chunk), ret(ret), _pool(&pool), _sp(pool.allocFrame(chunk->getRegCount() + extraSlots)) {}

        // extraSlots：实际实参超过 arity 的超额数。窗口按超额扩容后，%0.. 仍与
        // 实参重合而静态槽（prologue 的 this/void 写入位）整体上移——否则
        // prologue 会覆盖掉超额实参（省略透传/unnamed 展开/collapse 依赖它们）
        //
        // argWindowDirect：实参直写布局（CallV 直写路径专用）——窗口不回退 arity，
        // _sp 即分配基址，实参由调用点显式拷入 %0..%arity-1（不经过池顶 push 中转）。
        // 缺省布局的 _sp 回退 arity，使 %0.. 与调用前压入池顶的实参区重合
        // （Function::call / ClassObject::call 的压栈约定）
        explicit CallFrame(FuncMeta *funcMeta, const Opt<u16> ret, vm::FastRegisterPool &pool,
                           const size_t extraSlots = 0, const bool argWindowDirect = false) :
            chunk(funcMeta->chunk), funcMeta(funcMeta), ret(ret), _pool(&pool),
            _sp(argWindowDirect ? pool.allocFrame(funcMeta->chunk->getRegCount() + extraSlots)
                                : pool.allocFrame(funcMeta->chunk->getRegCount() + extraSlots) - funcMeta->arity) {}

        CallFrame(CallFrame &&callFrame) noexcept :
            closure(callFrame.closure), chunk(callFrame.chunk), funcMeta(callFrame.funcMeta),
            thisObj(std::move(callFrame.thisObj)), thisData(callFrame.thisData), ret(callFrame.ret), pc(callFrame.pc),
            actualArgc(callFrame.actualArgc), exceptionBoundary(callFrame.exceptionBoundary),
            pcIsInstruction(callFrame.pcIsInstruction), tailElided(callFrame.tailElided),
            pendingNativeInvalidation(callFrame.pendingNativeInvalidation), traceSeq(callFrame.traceSeq),
            withDepth(callFrame.withDepth), _pool(std::exchange(callFrame._pool, nullptr)), _sp(callFrame._sp) {}

        CallFrame &operator=(CallFrame &&callFrame) noexcept {
            if(this != &callFrame) {
                this->~CallFrame();
                new(this) CallFrame(std::move(callFrame));
            }

            return *this;
        }

        CallFrame(const CallFrame &) = delete;
        CallFrame &operator=(const CallFrame &) = delete;

        ~CallFrame() {
            if(_pool) {
                _pool->maybeShrink(_sp);
            }
        }

        [[nodiscard]] u64 getSP() const noexcept { return _sp; }

        [[nodiscard]] Value *getArgs(const size_t argCount) const { return _pool->ptrAt(_pool->used() - argCount); }

        [[nodiscard]] Value &getReg(const u16 reg) { return *_pool->ptrAt(_sp + reg); }

        [[nodiscard]] const Value &getReg(const u16 reg) const { return *_pool->ptrAt(_sp + reg); }

        [[nodiscard]] Value *regs() const { return _pool->ptrAt(_sp); }

    private:
        friend class vm::VMState;
        vm::FastRegisterPool *_pool{};
        u32 _sp{};
    };
} // namespace cial
