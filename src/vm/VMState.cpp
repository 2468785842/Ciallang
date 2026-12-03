/*
 * Copyright (c) 2024/5/8 上午8:08
 *   /\  _` \   __          /\_ \  /\_ \
 *   \ \ \/\_\ /\_\     __  \//\ \ \//\ \      __      ___      __
 *    \ \ \/_/_\/\ \  /'__`\  \ \ \  \ \ \   /'__`\  /' _ `\  /'_ `\
 *     \ \ \L\ \\ \ \/\ \L\.\_ \_\ \_ \_\ \_/\ \L\.\_/\ \/\ \/\ \L\ \
 *      \ \____/ \ \_\ \__/.\_\/\____\/\____\ \__/.\_\ \_\ \_\ \____ \
 *       \/___/   \/_/\/__/\/_/\/____/\/____/\/__/\/_/\/_/\/_/\/___L\ \
 *                                                               /\____/
 *                                                               \_/__/
 *
 */

#include "VMState.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>
#include "parser/ast/ExprNode.hpp"

#include "../gen/IRGenerator.hpp"
#include "../gen/Instruction.hpp"
#include "DebugHook.hpp"
#include "DebugTrace.hpp"
#include "VMDebug.hpp"
#include "common/Defer.hpp"
#include "common/UTF16.hpp"
#include "parser/Parser.hpp"
#include "stdlib/NativeRegister.hpp"
#include "types/Array.hpp"
#include "types/Class.hpp"
#include "types/Dictionary.hpp"
#include "types/Function.hpp"
#include "types/Property.hpp"
#include "types/RegExp.hpp"

namespace cial {
    void CallFrame::setThisObj(Value v) {
        thisObj = std::move(v);
        thisData = thisObj.isObject() ? dynamic_cast<DataObject *>(thisObj.asObject().value()) : nullptr;
    }
} // namespace cial

namespace cial::vm {
    VMState::VMState(Context &context) : rt(context.rt()), context(context), _globalObject(context.global()) {}

    namespace {
        // TJS2 Exception.trace：调用链快照的纯文本形式（不含 message）。
        String formatFaultTrace(const VMState::FaultInfo &fault) {
            std::string trace;
            for(const auto &frame : fault.frames) {
                trace += "\n  ";
                trace += frame.function.empty() ? "<anonymous>" : frame.function;
                if(!frame.source.empty()) {
                    trace += " @ " + frame.source;
                    if(frame.hasLocation && frame.line > 0)
                        trace += ":" + std::to_string(frame.line);
                }
            }
            // 故障行文本：只有 file:line 无法判断具体表达式，KAG 的致命错误
            // 日志会把 trace 一并打印出来。
            if(fault.snapshot) {
                const auto &bytes = fault.snapshot->buffer();
                const std::string_view text{ reinterpret_cast<const char *>(bytes.data()), bytes.size() };
                size_t lineStart = 0;
                bool found = true;
                for(u32 line = 0; line < fault.line; ++line) {
                    const auto nl = text.find('\n', lineStart);
                    if(nl == std::string_view::npos) {
                        found = false;
                        break;
                    }
                    lineStart = nl + 1;
                }
                if(found) {
                    auto lineEnd = text.find('\n', lineStart);
                    if(lineEnd == std::string_view::npos)
                        lineEnd = text.size();
                    while(lineEnd > lineStart && (text[lineEnd - 1] == '\r' || text[lineEnd - 1] == ' '))
                        --lineEnd;
                    const u32 column =
                        fault.column != 0 ? fault.column : (fault.frames.empty() ? 0 : fault.frames.front().column);
                    const std::string lineText{ text.substr(lineStart, lineEnd - lineStart) };
                    trace += "\n  source: " + fault.source + ":" + std::to_string(fault.line + 1) + ":" +
                        std::to_string(column + 1) + ": " + lineText;
                    trace += "\n          " + std::string(column, ' ') + "^";
                }
            }
            if(!trace.empty())
                trace.erase(0, 1);
            return String{ trace };
        }

        // 可选 dispatch/回调追踪（环境变量 CIAL_TRACE_DISPATCH=1）：
        // 默认关闭，开启后记录每次调用（kind/name/argc/receiver/参数摘要）
        // 与被 catch 的异常栈。用于真实游戏里定位“哪个回调、什么参数”触发问题。
        bool traceDispatchEnabled() {
            static const bool enabled = [] {
                const char *value = std::getenv("CIAL_TRACE_DISPATCH");
                return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
            }();
            return enabled;
        }

        std::string atomText(const Runtime &rt, const Atom atom) {
            if(const auto *entry = rt.atomTable.get(atom); entry && entry->str)
                return entry->str->toStdStr();
            return {};
        }

        std::string valueSummary(const Runtime &rt, const Value &value) {
            if(value.isObject() && !value.isNull()) {
                auto *object = value.asObject().unwrap();
                if(auto *data = dynamic_cast<DataObject *>(object)) {
                    const auto *klass = data->klass();
                    return fmt::format("DataObject(class={})",
                                       klass && klass->meta ? atomText(rt, klass->meta->className) : std::string("?"));
                }
                return fmt::format("Object(typeId={})", static_cast<int>(object->typeId()));
            }
            return fmt::format("{}", value);
        }

        std::string exceptionText(Runtime &rt, const Value &value) {
            if(value.isObject() && !value.isNull()) {
                auto *object = value.asObject().unwrap();
                const Atom messageAtom = rt.atomTable.intern("message"_str);
                if(object->hasProp(messageAtom))
                    return fmt::format("{}", object->getProp(messageAtom));
            }
            return valueSummary(rt, value);
        }
    } // namespace

    [[nodiscard]] bool VMState::globalHas(const Atom atom) const { return context.global()->hasProp(atom); }

    [[nodiscard]] bool VMState::globalHas(const std::string &name) const {
        const auto atom = rt.atomTable.intern(name.c_str(), name.length());
        return context.global()->hasProp(atom);
    }

    const Value *VMState::cachedGlobal(const Atom atom) const {
        auto *global = context.global();
        auto &entry = _globalCache[atom.v % 64];
        const u64 revision = global->slotRevision();
        if(entry.atom != atom || entry.revision != revision)
            entry = { atom, revision, global->findPropRef(atom) };
        return entry.slot;
    }

    [[nodiscard]] Value VMState::global(const Atom atom) const {
        if(const auto *slot = cachedGlobal(atom))
            return *slot;
        // 同 loadGlobal：未声明的全局名读取为 void。
        return Value{};
    }

    [[nodiscard]] Value VMState::resolveGlobalBase(const Atom atom, const u64 resumePc) {
        // 直接复用 loadGlobal：它已经正确处理「全局声明的 property 读要执行
        // getter」与「&o.x 捕获的成员本体引用透传」两种情况，并且先拷贝槽位
        // 再调用（getter 可能重入并替换 _props）。
        // KAG 把系统类注册成
        // `property KAGEnvCharacterEx { getter() { KAGLoadScript(...); return global.X; } }`，
        // 基类解析若只看槽位本身，会拿到 Property 对象或该名尚未定义时的 void，
        // `super.X(...)` 于是「不是可调用值」。
        Value value{};
        loadGlobal(atom, value, resumePc);
        return value;
    }

    void VMState::global(const Atom atom, const Value &value) const { context.global()->setProp(atom, value); }

    [[nodiscard]] Value VMState::global(const std::string &name) const {
        const auto atom = rt.atomTable.intern(name.c_str(), name.length());
        return context.global()->getProp(atom);
    }

    void VMState::global(const std::string &name, const Value &value) const {
        const auto atom = rt.atomTable.intern(name.c_str(), name.length());
        context.global()->setProp(atom, value);
    }

    namespace {
        // CIAL_TRACE_EXEC：真实游戏/语料的行为轨迹（默认关闭）。单行文本事件：
        // 函数入口/返回、内置（原生）调用、条件分支，供同一脚本在两个后端按执行序 diff。
        bool execTraceFlag() {
            static const bool enabled = [] {
                const char *value = std::getenv("CIAL_TRACE_EXEC");
                return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
            }();
            return enabled;
        }
        u64 execTraceEventLimit() {
            static const u64 limit = [] {
                const char *value = std::getenv("CIAL_TRACE_EXEC_LIMIT");
                return value != nullptr && *value != '\0' ? static_cast<u64>(std::strtoull(value, nullptr, 10))
                                                          : 20000ULL;
            }();
            return limit;
        }
        std::string execTraceValue(const Runtime &rt, const Value &value) {
            if(value.isString()) {
                std::string text = value.asString().unwrap()->toStdStr();
                if(text.size() > 48)
                    text = text.substr(0, 45) + "...";
                return "String(\"" + text + "\")";
            }
            return valueSummary(rt, value);
        }
        std::string execTraceName(const Runtime &rt, const FuncMeta *meta) {
            if(meta == nullptr)
                return "<script>";
            if(meta->ownerClass != nullptr) {
                const ClassMeta *klass = meta->ownerClass;
                for(size_t i = 0; i < klass->memberShapeMetas.size(); ++i) {
                    if(klass->memberShapeMetas[i].isMethod && klass->memberMetas[i].funcMeta == meta)
                        return atomText(rt, klass->memberShapeMetas[i].name);
                }
                if(klass->constructor == meta)
                    return atomText(rt, klass->className) + ".ctor";
            }
            const std::string name = atomText(rt, meta->name);
            return name.empty() ? "<anonymous>" : name;
        }
        bool execTraceSourceAllowed(const std::string &source) {
            static const std::string filter = [] {
                const char *value = std::getenv("CIAL_TRACE_EXEC_SOURCE");
                return value != nullptr ? std::string(value) : std::string();
            }();
            return filter.empty() || source.find(filter) != std::string::npos;
        }
        std::string execTraceLoc(const Chunk *chunk, const u64 pc) {
            if(chunk != nullptr) {
                if(const auto instPc = chunk->instructionBefore(pc)) {
                    if(const auto loc = chunk->lineAtBc(*instPc))
                        return fmt::format("{}:{}", chunk->sourceName(), loc->start().line + 1);
                }
            }
            return "?";
        }
    } // namespace

    bool VMState::execTraceEnabled() const {
        if(!execTraceFlag() || _execTraceEvents >= execTraceEventLimit())
            return false;
        static const bool always = std::getenv("CIAL_TRACE_EXEC_ALWAYS") != nullptr;
        if(always)
            return true;
        // 脚本可用 global.__traceExecActive 精确圈定窗口（真实游戏里由 [eval] 标签
        // 在目标场景前后开关）：只有该全局为真时才记录，便于两端对齐同一段剧情。
        static const Atom activeAtom = rt.atomTable.intern("__traceExecActive", sizeof("__traceExecActive") - 1);
        const Value *slot = cachedGlobal(activeAtom);
        const bool active = slot != nullptr && slot->isIntegerFast() && slot->asIntegerUnsafe() != 0;
        static const bool debug = std::getenv("CIAL_TRACE_EXEC_DEBUG") != nullptr;
        if(debug)
            std::fprintf(stderr, "[cial-exec-debug] gate slot=%s active=%d\n",
                         slot != nullptr ? valueSummary(rt, *slot).c_str() : "<none>", active ? 1 : 0);
        return active;
    }

    u64 VMState::execTraceCallEnter(const FuncMeta *meta, const Value &receiver, const u64 argc, const u16 *argRegs,
                                    const Value *regs, const Chunk *callerChunk, const u64 callsitePc) {
        if(!execTraceEnabled() || (callerChunk != nullptr && !execTraceSourceAllowed(callerChunk->sourceName())))
            return 0;
        const u64 seq = ++_execTraceSeq;
        ++_execTraceEvents;
        std::string args;
        for(u64 i = 0; i < argc; ++i) {
            if(i != 0)
                args += ", ";
            args += execTraceValue(rt, regs[argRegs[i]]);
        }
        std::fprintf(stderr, "[cial-exec] C %llu %s n=%s argc=%llu this=%s args=[%s]\n",
                     static_cast<unsigned long long>(seq), execTraceLoc(callerChunk, callsitePc).c_str(),
                     execTraceName(rt, meta).c_str(), static_cast<unsigned long long>(argc),
                     execTraceValue(rt, receiver).c_str(), args.c_str());
        return seq;
    }

    u64 VMState::execTraceFunctionEnter(const FuncMeta *meta, const Value &receiver, const size_t argc) {
        if(!execTraceEnabled())
            return 0;
        const CallFrame *caller = _curFrame;
        const Chunk *callerChunk =
            _execTraceCallerChunk != nullptr ? _execTraceCallerChunk : (caller != nullptr ? caller->chunk : nullptr);
        const u64 callerPc =
            _execTraceCallerChunk != nullptr ? _execTraceCallerPc : (caller != nullptr ? caller->pc : 0);
        if(callerChunk == nullptr || !execTraceSourceAllowed(callerChunk->sourceName()))
            return 0;
        const u64 seq = ++_execTraceSeq;
        ++_execTraceEvents;
        const Value *args = caller != nullptr ? caller->getArgs(argc) : nullptr;
        std::string text;
        for(size_t i = 0; args != nullptr && i < argc; ++i) {
            if(i != 0)
                text += ", ";
            text += execTraceValue(rt, args[i]);
        }
        std::fprintf(stderr, "[cial-exec] C %llu %s n=%s argc=%llu this=%s args=[%s]\n",
                     static_cast<unsigned long long>(seq), execTraceLoc(callerChunk, callerPc).c_str(),
                     execTraceName(rt, meta).c_str(), static_cast<unsigned long long>(argc),
                     execTraceValue(rt, receiver).c_str(), text.c_str());
        return seq;
    }

    void VMState::execTraceReturn(const Value &ret) {
        if(!execTraceEnabled() || _curFrame == nullptr || _curFrame->traceSeq == 0)
            return;
        std::fprintf(stderr, "[cial-exec] R %llu n=%s v=%s\n", static_cast<unsigned long long>(_curFrame->traceSeq),
                     execTraceName(rt, _curFrame->funcMeta).c_str(), execTraceValue(rt, ret).c_str());
        _curFrame->traceSeq = 0;
    }

    u64 VMState::execTraceNativeEnter(const u64 argc, const u16 *argRegs, const Value *regs, const Chunk *callerChunk,
                                      const u64 callsitePc) {
        if(!execTraceEnabled() || (callerChunk != nullptr && !execTraceSourceAllowed(callerChunk->sourceName())))
            return 0;
        const u64 seq = ++_execTraceSeq;
        ++_execTraceEvents;
        std::string args;
        for(u64 i = 0; i < argc; ++i) {
            if(i != 0)
                args += ", ";
            args += execTraceValue(rt, regs[argRegs[i]]);
        }
        std::fprintf(stderr, "[cial-exec] N %llu %s argc=%llu args=[%s]\n", static_cast<unsigned long long>(seq),
                     execTraceLoc(callerChunk, callsitePc).c_str(), static_cast<unsigned long long>(argc),
                     args.c_str());
        return seq;
    }

    void VMState::execTraceNativeReturn(const u64 seq, const Value &ret) {
        if(!execTraceEnabled() || seq == 0)
            return;
        std::fprintf(stderr, "[cial-exec] N %llu r=%s\n", static_cast<unsigned long long>(seq),
                     execTraceValue(rt, ret).c_str());
    }

    void VMState::execTraceCondition(const Value &value, const Chunk *chunk, const u64 pc) {
        if(!execTraceEnabled())
            return;
        _execTraceTest = value;
        _execTraceTestValid = true;
        _execTraceTestLoc = execTraceLoc(chunk, pc);
    }

    void VMState::execTraceBranch(const bool taken) {
        if(!execTraceEnabled() || !execTraceSourceAllowed(_execTraceTestLoc))
            return;
        const u64 seq = ++_execTraceSeq;
        ++_execTraceEvents;
        std::fprintf(stderr, "[cial-exec] B %llu %s taken=%d cond=%s\n", static_cast<unsigned long long>(seq),
                     _execTraceTestLoc.c_str(), taken ? 1 : 0,
                     _execTraceTestValid ? execTraceValue(rt, _execTraceTest).c_str() : "-");
        _execTraceTestValid = false;
    }

    const Value &VMState::reg(const u16 reg) const { return _curFrame->getReg(reg); }

    Value &VMState::regRef(const u16 reg) const { return _curFrame->getReg(reg); }

    bool VMState::hasThis(const Atom atom) const {
        // current thisObj（thisData 为帧创建时缓存的 DataObject*）
        if(_curFrame->thisObj.isObject() && !_curFrame->thisObj.isNull()) {
            auto *receiver = _curFrame->thisObj.asObject().unwrap();
            if(receiver->hasProp(atom)) {
                return true;
            }
        }

        if(auto *callFrame = _curFrame->closure; callFrame) {
            if(callFrame->funcMeta) {
                for(const auto &localVar : callFrame->funcMeta->localVars) {
                    if(localVar.endPC.address() > callFrame->pc)
                        continue;
                    if(localVar.identifier == atom)
                        return true;
                }
            }
        }

        // global
        return globalHas(atom);
    }

    namespace {
        // 沿脚本类 extends 链查类对象上的静态成员（TJS2 的类作用域语义）。
        // KAG 把 SHOW/CLEAR/BOTH 这些常量挂在 KAGEnvImage 类对象上，派生
        // 类方法里的裸名要按基类静态成员解析，否则读到 void（真实语料
        // disp = SHOW 会以 void 传给属性 setter）。
        bool classStaticInBases(VMState &state, ClassObject *klass, const Atom atom, Value &out) {
            std::unordered_set<const ClassMeta *> visited;
            auto find = [&](auto &self, ClassObject *current) -> bool {
                if(current == nullptr || current->meta == nullptr || !visited.insert(current->meta).second)
                    return false;
                if(current->hasProp(atom)) {
                    out = current->getProp(atom);
                    return true;
                }
                const auto &extends = current->meta->extends;
                for(size_t i = extends.size(); i-- > 0;) {
                    const Atom parent = extends[i];
                    if(!state.globalHas(parent))
                        continue;
                    const Value base = state.resolveGlobalBase(parent, state.curFrame() ? state.getPC() : 0);
                    if(!base.isObject() || base.isNull())
                        continue;
                    if(auto *parentClass = dynamic_cast<ClassObject *>(base.requireObject())) {
                        if(self(self, parentClass))
                            return true;
                    }
                }
                return false;
            };
            return find(find, klass);
        }
    } // namespace

    Value VMState::getThis(const Atom atom) {
        // current thisObj（thisData 为帧创建时缓存的 DataObject*）
        if(_curFrame->thisObj.isObject() && !_curFrame->thisObj.isNull()) {
            auto *receiver = _curFrame->thisObj.asObject().unwrap();
            if(receiver->hasProp(atom)) {
                return receiver->getProp(atom);
            }
            // 实例槽未命中时继续查所属类对象：KAG 用
            // `with (MessageLayer) { .redrawFrame = function(){...} }`
            // 把覆写挂到类上，实例方法内的裸名调用（`redrawFrame(true)`）
            // 必须能读到它。TJS2 的实例成员查找同样沿类链进行。
            if(auto *data = _curFrame->thisData; data && data->klass()) {
                auto *klass = data->klass();
                if(klass->hasProp(atom))
                    return klass->getProp(atom);
                // 类静态成员沿脚本基类链解析：KAG 在 KAGEnvImage 类对象上挂
                // SHOW/CLEAR/BOTH 等常量（KAGEnvImage.SHOW = 4），派生类方法里
                // 的裸名（disp = SHOW）在 TJS2 按基类静态成员解析。
                Value inherited;
                if(classStaticInBases(*this, klass, atom, inherited))
                    return inherited;
            }
        }

        if(auto *callFrame = _curFrame->closure; callFrame) {
            if(callFrame->funcMeta) {
                for(const auto &[identifier, reg, startPC, endPC] : callFrame->funcMeta->localVars) {
                    if(startPC.address() <= callFrame->pc && callFrame->pc < endPC.address())
                        continue;
                    if(identifier == atom)
                        return callFrame->getReg(reg.index());
                }
            }
        }

        // global
        return global(atom);
    }

    void VMState::setThis(const Atom atom, const Value &v) const {
        // current thisObj（thisData 为帧创建时缓存的 DataObject*）
        if(_curFrame->thisObj.isObject() && !_curFrame->thisObj.isNull()) {
            auto *receiver = _curFrame->thisObj.asObject().unwrap();
            if(receiver->hasProp(atom)) {
                receiver->setProp(atom, v);
                return;
            }
        }

        if(auto *callFrame = _curFrame->closure; callFrame) {
            if(callFrame->funcMeta) {
                for(const auto &localVar : callFrame->funcMeta->localVars) {
                    if(localVar.endPC.address() > callFrame->pc)
                        continue;
                    if(localVar.identifier == atom)
                        callFrame->getReg(localVar.reg.index()) = v;
                }
            }
        }

        // global
        return global(atom, v);
    }

    Value VMState::getUpVal(const Atom atom) const {
        // current context
        if(_curFrame->thisData) {
            return _curFrame->thisData->getProp(atom);
        }

        for(u16 i = _stackTop - 1; i > 0; --i) {
            const auto &callFrame = _callStack[i - 1];
            // prev local scope
            if(callFrame.funcMeta) {
                for(const auto &localVar : callFrame.funcMeta->localVars) {
                    if(localVar.endPC.address() > callFrame.pc)
                        continue;
                    if(localVar.identifier == atom)
                        return callFrame.getReg(localVar.reg.index());
                }
            }

            // prev context
            if(callFrame.thisObj.isObject()) {
                if(auto *instanceObject = dynamic_cast<DataObject *>(_curFrame->thisObj.asObject().value())) {
                    return instanceObject->getProp(atom);
                }
            }
        }

        // global
        return global(atom);
    }

    void VMState::initializeGetterBoundary() {
        auto chunk = std::make_unique<Chunk>();
        chunk->setRegCount(2);
        chunk->emit<inter::NOP>();
        chunk->addThrowHandler({ 0, 1, 1 });
        chunk->toBytecode();
        _getterBoundary = std::move(chunk);
    }

    void VMState::recordFault(const Chunk *chunk, const u64 instructionPc) {
        if(!_fault.frames.empty() || chunk == nullptr)
            return;
        const auto append = [&](const CallFrame &frame, const Chunk *code, const Opt<u64> pc) {
            if(_fault.frames.size() == maxFaultFrames) {
                _fault.truncated = true;
                return;
            }
            StackFrame item;
            if(frame.exceptionBoundary) {
                item.kind = StackFrameKind::NativeBoundary;
                item.function = "<native boundary>";
            } else {
                item.function = frame.funcMeta ? "<anonymous>" : "<script>";
                if(frame.funcMeta) {
                    if(const auto *entry = rt.atomTable.get(frame.funcMeta->name); entry && entry->str)
                        item.function = entry->str->toStdStr();
                    if(item.function.empty())
                        item.function = "<anonymous>";
                }
                if(code) {
                    item.source = code->sourceName();
                    item.snapshot = code->sourceSnapshot();
                    if(const auto loc = pc ? code->lineAtBc(*pc) : Opt<Common::SourceLocation>{}) {
                        item.hasLocation = true;
                        item.line = loc->start().line;
                        item.column = loc->start().column;
                    }
                }
            }
            _fault.tailFramesOmitted |= frame.tailElided;
            _fault.frames.push_back(std::move(item));
        };
        if(_stackTop) {
            append(*_curFrame, chunk, instructionPc);
            for(size_t i = _stackTop - 1; i > 0; --i) {
                const auto &caller = _callStack[i - 1];
                // 最底部仅接收返回值的宿主帧不制造额外调用者。
                if(caller.exceptionBoundary && i == 1)
                    continue;
                const auto pc =
                    caller.pcIsInstruction ? Opt<u64>{ caller.pc } : caller.chunk->instructionBefore(caller.pc);
                append(caller, caller.chunk, pc);
            }
        } else {
            CallFrame fallback;
            append(fallback, chunk, instructionPc);
        }
        const auto &origin = _fault.frames.front();
        _fault.source = origin.source;
        _fault.line = origin.line;
        _fault.column = origin.column;
        _fault.valid = origin.hasLocation;
        _fault.snapshot = origin.snapshot;
    }

    void VMState::unwind() {
        Chunk *lastChunk{}; // 弹空前最后的帧（终态兜底定位用）
        u64 lastPc{};
        while(true) {
            const CallFrame *cFrame = _curFrame;
            // run 的 pc 是扁平字节码偏移，因此这里查询字节码空间的 try 区间表
            const Opt<ThrowHandler> th = cFrame->chunk->findBcThrowHandler(getPC());
            if(!th) {
                if(cFrame->ret)
                    prevFrame()->getReg(*cFrame->ret) = Value{};
                lastChunk = cFrame->chunk;
                lastPc = getPC();
                freeCallFrame();
                if(_stackTop == 0) {
                    // 位置作为元数据记录（顶层展示层渲染），不写入 message；
                    // 抛出点已记录时保留最早位置，此处仅兜底（如原生边界穿越）
                    recordFault(lastChunk, lastPc);
                    // 未捕获异常：Exception 对象优先输出 message（与 TJS2 行为一致，
                    // 否则只显示 <object> 无法定位语料失败点）
                    if(_exValue.isObject()) {
                        if(auto *obj = _exValue.asObject().unwrap(); dynamic_cast<DataObject *>(obj)) {
                            const Atom msgAtom = rt.atomTable.intern("message"_str);
                            if(obj->hasProp(msgAtom)) {
                                throw std::runtime_error(fmt::format("{}", obj->getProp(msgAtom)));
                            }
                        }
                    }
                    throw std::runtime_error(fmt::format("{}", _exValue));
                }
                continue;
            }

            if(th->exValueReg != ThrowHandler::exValueRegNone)
                regRef(th->exValueReg) = _exValue;

            if(traceDispatchEnabled())
                std::fprintf(stderr, "[cial-trace] caught script exception: %s\n  trace:%s\n",
                             exceptionText(rt, _exValue).c_str(), formatFaultTrace(fault()).toStdStr().c_str());
            setPC(th->tryEnd);
            clearException();
            if(!cFrame->exceptionBoundary)
                resetFault(); // 只有脚本 handler 消费诊断；宿主哨兵保留首次抛出点
            return;
        }
    }

    // 当前帧的脚本接收者（super.member 的目标实例）。super 的成员查找以类对象
    // 为基座，但 property 的 setter/getter 必须以真实实例为 this 执行。
    static DataObject *currentReceiver(VMState &vmState) {
        CallFrame *frame = vmState.curFrame();
        if(!frame || !frame->thisObj.isObject() || frame->thisObj.isNull())
            return nullptr;
        return dynamic_cast<DataObject *>(frame->thisObj.requireObject());
    }

    // super.property 的访问绑定到实例已有的 Property：同一个实例+同一个 PropMeta
    // 只应存在一个属性对象，逐次新建既多出垃圾（真实游戏每秒上千次）也与 TJS2 的
    // “槽位里就是那个 property”语义不符。只有实例槽位不是该属性时才新建。
    static Value propertyForReceiver(VMState &vmState, DataObject *receiver, const Atom atom, PropMeta *propMeta) {
        Value own = receiver->getProp(atom);
        if(own.isObject() && !own.isNull()) {
            if(auto *object = own.asObject().value();
               object && object->typeId() == TypeId::Property && static_cast<Property *>(object)->propMeta == propMeta)
                return own;
        }
        const auto holder = vmState.context.rt().create<Property>(receiver, propMeta);
        return Value{ holder.get() };
    }

    static bool propObjectSet(VMState &vmState, const Value &src, const Value &dst) {
        if(dst.isObject()) {
            // typeId 直判替代 dynamic_cast（Property 为 final，二者等价）
            if(const auto *obj = dst.asObject().value(); obj && obj->typeId() == TypeId::Property) {
                const auto *prop = static_cast<const Property *>(obj);
                // TJS2 tjsObject.cpp:1397-1414：property 的 PropSet 返回
                // INVALIDTYPE（无 setter）时回退为普通成员替换，不中断脚本。
                // KAG 的类继承会在构造期写基类只读属性，语料依赖该回退。
                if(!prop->propMeta->setFunc)
                    return false;
                prop->invokeSet(vmState, src);
                return true;
            }
        }
        return false;
    }

    static bool propObjectGet(VMState &vmState, const Value &src, Value &dst, const u64 resumePc) {
        if(src.isObject()) {
            if(const auto object = src.asObject().unwrap()) {
                if(object->typeId() == TypeId::Property) {
                    if(auto *frame = vmState.curFrame())
                        frame->pc = resumePc;
                    dst = static_cast<const Property *>(object)->invokeGet(vmState);
                    return true;
                }
            }
        }
        return false;
    }

    // ── 成员访问共享体（GProp/GPropC、DProp/DPropC 等成对指令共用）──
    // 寄存器成员名形态先做整数成员名分支（数组下标）并 intern，随后进入此处

    // super 成员回退目标：脚本类对象自身与其脚本基类都没有该成员时，原生基类
    // 成员只存在于实例的 native facet（脚本类的 ClassMeta 由脚本成员构成，宿主
    // 原生基类在 VM 侧没有成员表）。仅当目标类确实是接收者的脚本祖先时才回退，
    // 避免普通类对象访问被实例成员污染。
    //
    // 必须取 facet 而不是实例：实例槽位可能正是当前类自己的 property
    // （AffineLayer.property type 的 getter 写 `super.type`），从实例读会取回
    // 同一个 Property 造成自递归。
    static Object *superNativeTarget(vm::VMState &vmState, CallFrame *cur, const ClassObject *klass) {
        if(!cur->thisObj.isObject() || cur->thisObj.isNull())
            return nullptr;
        auto *receiver = dynamic_cast<DataObject *>(cur->thisObj.requireObject());
        if(!receiver || !receiver->nativeBase())
            return nullptr;
        std::unordered_set<const ClassMeta *> visited;
        auto isAncestor = [&](const ClassMeta *current, auto &self) -> bool {
            if(!current || !visited.insert(current).second)
                return false;
            if(current == klass->meta)
                return true;
            for(const Atom parentName : current->extends) {
                if(!vmState.globalHas(parentName))
                    continue;
                const Value parent = vmState.resolveGlobalBase(parentName, vmState.getPC());
                if(!parent.isObject() || parent.isNull())
                    continue;
                if(auto *parentClass = dynamic_cast<ClassObject *>(parent.requireObject())) {
                    if(self(parentClass->meta, self))
                        return true;
                }
            }
            return false;
        };
        if(!isAncestor(receiver->klass()->meta, isAncestor))
            return nullptr;
        return receiver->nativeBase();
    }

    // obj.member 读：原生成员（方法/count 属性）→ Global/Class/普通对象分支 →
    // 非对象值的原生 property 表。getter 经 invokeGet 嵌套 run 同步完成，恒 Continue
    static void propGetMember(VMState &vmState, CallFrame *cur, const Value &val, const Atom atom, Value &dst,
                              const u64 resumePc) {
        if(val.isObject()) {
            auto *obj = val.requireObject();

            // 原生成员统一通过开放类型键查表；
            // 未命中落到对象自身 getProp。
            const TypeId tid = obj->typeId();
            const auto member = vmState.context.findNativeMember(obj->nativeTypeKey(), atom);
            if(auto *getter = member.getter) {
                cur->pc = resumePc;
                dst = getter(val);
                return;
            }
            const auto accessor = member.accessor;
            if(accessor.getter) {
                const RootGuard<NativeFunction> activeGetter{ &vmState.rt, accessor.getter };
                cur->pc = resumePc;
                dst = activeGetter->callDirect(vmState, val, 0, nullptr);
                return;
            }
            if(auto *nativeFn = member.method) {
                nativeFn = vmState.rt.create<NativeFunction>(*nativeFn).get();
                nativeFn->setThisObj(val);
                dst = Value{ nativeFn };
                return;
            }
            // 未命中落到对象自身 getProp（count 读在 Array::getProp 有兜底）

            if(tid == TypeId::Global) {
                // for global, proxy object, maybe get extends object in dataObject?
                auto *global = static_cast<GlobalObject *>(obj);
                if(global->proxy) {
                    throw std::runtime_error("Not implemented");
                }
                auto tmp = global->getProp(atom);
                propObjectGet(vmState, tmp, tmp, resumePc); // 顶层 property 读（字节码 SPD/GPD 经 this=全局）
                dst = tmp;
                return;
            }

            if(tid == TypeId::Class) {
                Value tmp;
                auto *klass = static_cast<ClassObject *>(obj);
                bool resolved = false;
                // 编译器补的空 finalize 只是占位：让 findClassMethod 沿基类链
                // 找真实 finalize，而不是直接返回占位函数。
                bool ownSyntheticFinalize = false;
                if(klass->meta) {
                    if(const i64 index = klass->meta->hasMember(atom); index > -1) {
                        const auto shape = klass->meta->getMemberShape(index);
                        ownSyntheticFinalize = shape.isMethod && !shape.isStatic &&
                            klass->meta->getMember(index).funcMeta->syntheticFinalizer;
                    }
                }
                if(PropMeta *propMeta = findClassProperty(vmState, klass->meta, atom)) {
                    if(auto *receiver = currentReceiver(vmState)) {
                        tmp = propertyForReceiver(vmState, receiver, atom, propMeta);
                        resolved = true;
                    }
                }
                if(!resolved && (!klass->hasProp(atom) || ownSyntheticFinalize)) {
                    if(auto *method = findClassMethod(vmState, klass->meta, atom)) {
                        tmp = Value{ vmState.rt.create<Function>(method).get() };
                        resolved = true;
                    } else if(auto *base = findClassBase(vmState, klass->meta, atom)) {
                        // TJS2 派生类对象允许按基类名取出祖先 Class 对象：
                        // Action.tjs 使用 typeof Derived.BaseClass 判断 handler。
                        tmp = Value{ base };
                        resolved = true;
                    }
                } else if(!resolved) {
                    tmp = obj->getProp(atom);
                    resolved = true;
                }
                if(!resolved) {
                    // `super.name` 取到的是直接基类对象，成员可能定义在更上层脚本类
                    // （AffineLayer 的 super.setPos 来自 KAGLayer 之上）。TJS2 的类
                    // 上下文 PropGet 沿 SuperClassGetter 链继续查找，这里照做。
                    for(const Atom parentName : klass->meta->extends | std::views::reverse) {
                        if(!vmState.globalHas(parentName))
                            continue;
                        const Value parent = vmState.global(parentName);
                        if(!parent.isObject() || parent.isNull())
                            continue;
                        if(auto *parentClass = dynamic_cast<ClassObject *>(parent.requireObject())) {
                            if(auto *method = findClassMethod(vmState, parentClass->meta, atom)) {
                                tmp = Value{ vmState.rt.create<Function>(method).get() };
                                resolved = true;
                                break;
                            }
                        }
                    }
                }
                if(!resolved) {
                    // 类静态成员沿基类链解析（同上 getThis 的说明）：
                    // Derived.CONST 与派生类方法里的裸名同语义。
                    Value inherited;
                    if(classStaticInBases(vmState, klass, atom, inherited)) {
                        tmp = inherited;
                        resolved = true;
                    }
                }
                if(!resolved) {
                    // 原生基类成员（Layer.setPos/Layer.type 等）只存在于实例的
                    // native facet，见 superNativeTarget 的说明。
                    Object *nativeBase = superNativeTarget(vmState, cur, klass);
                    if(nativeBase && nativeBase->hasProp(atom)) {
                        tmp = nativeBase->getProp(atom);
                        resolved = true;
                    }
                }
                if(!resolved) {
                    tmp = obj->getProp(atom);
                }
                propObjectGet(vmState, tmp, tmp, resumePc);
                // 构造器名访问返回 ClassObject 本身（super.<Ctor>() 路径），非 Function。
                // 仅当调用点有对象接收者时才绑定 this：类对象的静态成员/构造器也能在
                // 无接收者的上下文（顶层或普通函数内的裸名读取）被取出，
                // 此时 cur->thisObj 为 void，直接 asObject().value() 会抛
                // TypeError("Invalid type get as Object")。
                if(tmp.isObject()) {
                    if(auto *fun = dynamic_cast<Function *>(tmp.asObject().value())) {
                        if(cur->thisObj.isObject() && !cur->thisObj.isNull())
                            fun->thisObj = cur->thisObj.asObject().value();
                    }
                }
                dst = tmp;
                return;
            }

            auto tmp = obj->getProp(atom);
            propObjectGet(vmState, tmp, tmp, resumePc);
            dst = tmp;
            return;
        }

        // Native property（如 str.length / octet.length）
        // void 等无方法表的值：TJS2 对 `void.x` 抛类型转换错误，但 KAG 的
        // option.tjs:273 在 kag 尚未创建时读取 `kag.showFixedPitchOnlyInFontSelector`，
        // Ciallang 的加载顺序会提前执行到这里；保持返回 void 以兼容启动。
        if(val.isVoid()) {
            dst = Value{};
            return;
        }
        const NativeTypeKey tId = ValueToNativeTypeKey::getId(val);
        if(auto *getter = vmState.context.findProperty(tId, atom)) {
            cur->pc = resumePc;
            dst = getter(val);
            return;
        }

        // Native method
        NativeFunction *nativeFn = vmState.context.findMethod(tId, atom);
        if(!nativeFn) {
            // 成员不存在:脚本可捕获的运行期异常(与对象成员缺失同语义)
            const auto *entry = vmState.rt.atomTable.get(atom);
            const std::string nameStr = entry && entry->str ? entry->str->toStdStr() : "?atom?";
            throw std::runtime_error("in native object Not found property: " + nameStr);
        }
        nativeFn = vmState.rt.create<NativeFunction>(*nativeFn).get();
        nativeFn->setThisObj(val);
        dst = Value{ nativeFn };
    }

    // obj.member = v 写：槽位当前值是 Property 对象则调 setter（invokeSet 只压
    // 帧不执行，与 DGlobal 同款检测栈变化交还主循环）；普通成员纯写。
    // Global 不豁免：字节码路径顶层 property 写入即 SPD this.x（this=全局），
    // TJS2 PropSet 对 property 槽同样触发 setter。返回 true 表示 setter 已压帧
    static bool propSetMember(VMState &vmState, const Value &objVal, const Atom atom, const Value &src,
                              const u64 resumePc) {
        if(!objVal.isObject()) {
            throw std::runtime_error("dprop obj is not object");
        }
        auto *obj = objVal.requireObject();
        // `super.member = v`：目标是基类对象。脚本类成员已在上面按普通类对象处理，
        // 原生基类成员（Layer.type 等）只在实例 facet 上，需转到 facet 写，
        // 否则会把值挂到类对象上、原生 setter 永不执行。
        // 用 dynamic_cast 而不是 typeId：宿主包装的原生类（bridge HostObject）
        // 以 TypeId::Object 出现，typeId 判断会漏掉它们。
        if(auto *klass = dynamic_cast<ClassObject *>(obj); klass && klass->meta) {
            // super.property = v：属性定义在脚本类链上时必须执行 setter（this=实例），
            // 不能被原生基类同名成员截获——KAG 的 AffineLayer.left 就靠它重算位置。
            if(auto *receiver = currentReceiver(vmState)) {
                if(PropMeta *propMeta = findClassProperty(vmState, klass->meta, atom)) {
                    Value property = propertyForReceiver(vmState, receiver, atom, propMeta);
                    if(propObjectSet(vmState, src, property))
                        return true;
                }
            }
            if(auto *nativeBase = superNativeTarget(vmState, vmState.curFrame(), klass);
               nativeBase && nativeBase->hasProp(atom)) {
                nativeBase->setProp(atom, src);
                return false;
            }
        }
        const auto accessor = vmState.context.findAccessor(obj->nativeTypeKey(), atom);
        if(accessor.getter || accessor.setter) {
            if(!accessor.setter)
                throw std::runtime_error("native property is read-only");
            Value argument = src;
            const RootGuard<NativeFunction> activeSetter{ &vmState.rt, accessor.setter };
            vmState.curFrame()->pc = resumePc;
            activeSetter->callDirect(vmState, objVal, 1, &argument);
            return false;
        }
        Value curVal{};
        bool hasCur = false;
        if(obj->hasProp(atom)) {
            hasCur = true;
            curVal = obj->getProp(atom);
        }
        if(hasCur && propObjectSet(vmState, src, curVal)) {
            return true;
        }
        obj->setProp(atom, src);
        return false;
    }

    /**
     * 扁平字节码解释器主循环。
     *
     * 嵌套进入（property getter / 类默认值初始化 / 构造函数）时，
     * entryStackTop 记录进入时的栈深：被调帧执行完毕（栈回落到入口之下）即返回，
     * 交还给触发嵌套调用的 dispatch 继续。
     */
    void VMState::processPendingNativeInvalidation() {
        CallFrame *frame = _curFrame;
        if(!frame || !frame->pendingNativeInvalidation)
            return;
        Object *object = frame->pendingNativeInvalidation;
        frame->pendingNativeInvalidation = nullptr;
        object->invalidateNative();
    }

    void VMState::drainFinalizers() {
        auto &gc = rt.markSweep;
        if(gc.drainingFinalizers || gc.pendingFinalizers.empty())
            return;
        gc.drainingFinalizers = true;
        const bool savedZF = _zf;
        DEFER {
            gc.drainingFinalizers = false;
            _zf = savedZF;
        };
        // 新回调产生的垃圾留给下一安全点，避免一条指令无限延迟。
        size_t remaining = gc.pendingFinalizers.size();
        while(remaining-- && !gc.pendingFinalizers.empty()) {
            auto *object = gc.pendingFinalizers.front();
            if(!object->canFinalizeIn(*this)) {
                gc.pendingFinalizers.erase(gc.pendingFinalizers.begin());
                gc.pendingFinalizers.push_back(object);
                continue;
            }
            DEFER { gc.pendingFinalizers.erase(gc.pendingFinalizers.begin()); };
            object->finalizeDeferred(*this);
        }
    }

    void VMState::run() {
        const bool tail = _tailRecursionEnabled;
        // Debug 走编译期门控实例（见 runLoop 注释）
#define CIAL_RUN(record, native)                                                                                       \
    do {                                                                                                               \
        if(_debugHook) {                                                                                               \
            if(tail)                                                                                                   \
                runLoop<record, native, true, true>();                                                                 \
            else                                                                                                       \
                runLoop<record, native, false, true>();                                                                \
        } else {                                                                                                       \
            if(tail)                                                                                                   \
                runLoop<record, native, true, false>();                                                                \
            else                                                                                                       \
                runLoop<record, native, false, false>();                                                               \
        }                                                                                                              \
    } while(false)
        if(_executionTrace) {
            CIAL_RUN(true, false);
        } else if(_integerJit) {
            CIAL_RUN(false, true);
        } else {
            CIAL_RUN(false, false);
        }
#undef CIAL_RUN
    }

    namespace {
        // FETCH_NEW_FRAME 冷路径：帧首次进入派发环时编码（幂等）并填充帧级
        // 字节码缓存。惰性编码不变量保持——仅进入派发环的 chunk 才编码；
        // 外提 noinline 防止冷块内联膨胀改变派发环的寄存器分配/布局
        CIAL_COLD_NOINLINE void fillFrameBytecodeCache(CallFrame *cur, Chunk *chunk) {
            chunk->toBytecode();
            cur->bcConstants = chunk->getConstants().data();
            cur->bcRegs = cur->regs();
            const Vec<u8> &codeVec = chunk->code();
            cur->bcBase = codeVec.data();
            cur->bcSize = codeVec.size();
        }
    } // namespace

    template <bool Record, bool Native, bool Tail, bool Debug>
    void VMState::runLoop() {
        const size_t entryStackTop = _stackTop;
        if(entryStackTop == 0)
            return;

        ExecutionTrace::RunGuard traceRun{ Record ? _executionTrace : nullptr };

        for(;;) {
        FETCH_NEW_FRAME:
            if constexpr(Native)
                _integerJit->breakTrace();
            CallFrame *cur = _curFrame;
            u64 pc = cur->pc;
            Chunk *chunk = cur->chunk;
            // 帧级字节码缓存（CallFrame::bcBase）：chunk 一次 toBytecode 后
            // code/constants 布局不可变，寄存器池只增块不迁移已分配块——首次
            // 取帧冷路径填充（外提防内联膨胀改变派发环寄存器分配），调用/返回
            // 重取帧时直接复用，免 toBytecode 检查与 Vec/池取址的依赖加载链
            if(!cur->bcBase)
                fillFrameBytecodeCache(cur, chunk);
            const Constant *constants = cur->bcConstants;
            Value *regs = cur->bcRegs;
            const u8 *ip = cur->bcBase;
            const size_t bcSize = cur->bcSize;

            while(pc < bcSize) {
                DispatchRet r{};
                const u64 instructionPc = pc;
                [[maybe_unused]] bool dispatched = false;
                try {
                    if(!rt.markSweep.pendingFinalizers.empty() && !rt.markSweep.drainingFinalizers) {
                        cur->pc = pc;
                        cur->pcIsInstruction = true;
                        DEFER { cur->pcIsInstruction = false; };
                        drainFinalizers();
                    }
                    if constexpr(Record)
                        _executionTrace->record(*chunk, pc, rt, cur->funcMeta);
                    if constexpr(Debug)
                        if(_debugHook)
                            _debugHook->onInstruction(*this, *cur, pc);
                    if constexpr(Native) {
                        if(_integerJit->tryRun(*chunk, regs, pc, _zf))
                            continue;
                    }
                    switch(static_cast<VmOpCode>(ip[pc++])) {
#define DISPATCH_CASE(op)                                                                                              \
    case VmOpCode::op:                                                                                                 \
        if constexpr(Tail && VmOpCode::op == VmOpCode::CallV)                                                          \
            r = dispatchTailCallV(cur, regs, ip, pc);                                                                  \
        else                                                                                                           \
            r = dispatch##op(cur, constants, regs, ip, pc);                                                            \
        break;
                        CIAL_BYTECODE_OPCODE_ENUMS(DISPATCH_CASE)
#undef DISPATCH_CASE
                    }
                    dispatched = true;
                } catch(ScriptExceptionCarrier &carried) {
                    // 回调异常（VM::callValue 哨兵截获）：转入脚本异常协议，
                    // 由下方 unwind 恢复外层脚本 try/catch（栈空时 unwind 抛终态）
                    _pending = PendingCF::Throw;
                    _exValue = carried.value;
                    if(_exValue.isObject())
                        rt.addHandleVal(_exValue.asObject().value());
                    carried.value = Value{}; // 所有权移交 _exValue，防析构减引用
                    // 位置作为元数据记录；回调重入的调用点即本帧当前指令
                    recordFault(cur->chunk, instructionPc);
                    cur->pc = instructionPc; // 故障指令起始位置（pc 已越过操作数）
                } catch(const std::exception &e) {
                    if(_pending != PendingCF::None) {
                        throw; // 脚本异常传播中,不吞噬
                    }
                    // 原生异常(属性缺失/操作数类型错误等)转脚本异常:
                    // 有 catch 处理器则被脚本 try/catch 捕获(TJS2 语义),
                    // 无则最终仍向上报告。
                    // 包装为 Exception 实例(语料 catch(e) 后访问 e.message):
                    // 直接构造 DataObject 挂 message 槽位,不执行 TJS 构造器
                    _pending = PendingCF::Throw;
                    recordFault(cur->chunk, instructionPc);
                    if(traceDispatchEnabled())
                        std::fprintf(stderr, "[cial-trace] caught native exception: %s\n  trace:%s\n", e.what(),
                                     formatFaultTrace(fault()).toStdStr().c_str());
                    // 出错时把调用栈各帧的局部变量/实参打印出来，直接定位哪个
                    // 变量是对象、哪个是数值。CIAL_TRACE_MEMBER/CALL 开启即可，
                    // 无需全量 dispatch 追踪（真实游戏下开销可接受）。
                    if((traceDispatchEnabled() || debug_trace::enabled("CIAL_TRACE_MEMBER") ||
                        debug_trace::enabled("CIAL_TRACE_CALL")) &&
                       (std::strstr(e.what(), "unsupported operand") || std::strstr(e.what(), "not indexable") ||
                        std::strstr(e.what(), "dprop obj is not object") ||
                        std::strstr(e.what(), "Invalid type get as") || std::strstr(e.what(), "dispatch failed"))) {
                        for(size_t frameIndex = _stackTop; frameIndex > 0; --frameIndex) {
                            const CallFrame &frame = _callStack[frameIndex - 1];
                            std::string functionName;
                            if(frame.funcMeta) {
                                functionName = atomText(rt, frame.funcMeta->name);
                                if(functionName.empty())
                                    functionName = "<anonymous>";
                            } else {
                                functionName = frame.exceptionBoundary ? "<native boundary>" : "<script>";
                            }
                            std::fprintf(stderr, "[cial-error] frame %zu %s\n", frameIndex, functionName.c_str());
                            if(!frame.funcMeta || frame.chunk == nullptr)
                                continue;
                            for(const auto &local : frame.funcMeta->localVars) {
                                const auto regIndex = local.reg.index();
                                if(regIndex >= frame.chunk->getRegCount())
                                    continue;
                                std::fprintf(stderr, "[cial-error]   %s %%u%d = %s\n",
                                             atomText(rt, local.identifier).c_str(), static_cast<unsigned>(regIndex),
                                             valueSummary(rt, frame.getReg(regIndex)).c_str());
                            }
                        }
                    }
                    const Atom excAtom = rt.atomTable.intern("Exception"_str);
                    bool wrapped = false;
                    if(const Value *klassVal = context.global()->findPropRef(excAtom);
                       klassVal && klassVal->isObject()) {
                        if(auto *klass = dynamic_cast<ClassObject *>(klassVal->asObject().unwrap())) {
                            auto *obj = rt.create<DataObject>(this, klass).get();
                            obj->setProp(rt.atomTable.intern("message"_str), Value{ String{ e.what() } });
                            // 统一暴露 message/trace/cause/file/line：cause 保留原始
                            // 原生错误文本，file/line 指向抛出点（line 为 1 基）。
                            obj->setProp(rt.atomTable.intern("cause"_str), Value{ String{ e.what() } });
                            const auto &currentFault = fault();
                            if(!currentFault.frames.empty() || currentFault.snapshot)
                                obj->setProp(rt.atomTable.intern("trace"_str), Value{ formatFaultTrace(currentFault) });
                            if(!currentFault.source.empty())
                                obj->setProp(rt.atomTable.intern("file"_str), Value{ String{ currentFault.source } });
                            if(currentFault.valid)
                                obj->setProp(rt.atomTable.intern("line"_str),
                                             Value{ Integer{ static_cast<i64>(currentFault.line) + 1 } });
                            _exValue = Value{ obj };
                            rt.addHandleVal(obj); // 根保护至 clearException
                            wrapped = true;
                        }
                    }
                    if(!wrapped) {
                        _exValue = Value{ String{ e.what() } };
                    }
                    // 故障位置作为元数据记录（顶层展示层渲染），message 保持纯文本
                    cur->pc = instructionPc;
                }

                if constexpr(Native) {
                    if(dispatched && r == DispatchRet::Continue && _pending == PendingCF::None)
                        _integerJit->observe(*chunk, instructionPc, pc);
                    else
                        _integerJit->breakTrace();
                }

                if(r == DispatchRet::Call) {
                    goto FETCH_NEW_FRAME;
                }

                if(r == DispatchRet::Return) {
                    break;
                }

                if(_pending == PendingCF::Throw) {
                    // 同步故障指令起始位置到帧上（unwind 依据它查找 try 区间，
                    // 且 Throw 指令本身必须落在其 try 区间内）；
                    // unwind 可能释放当前帧及以上帧，之后以 _curFrame 为准重新取指
                    cur->pc = instructionPc;
                    recordFault(chunk, instructionPc); // 脚本 throw：以抛出点为故障位置
                    unwind();
                    if(_curFrame != cur) {
                        goto FETCH_NEW_FRAME;
                    }
                    pc = _curFrame->pc;
                }
            }

            // 内层循环退出：Return / 帧代码执行到末尾
            if(_stackTop > 1) {
                freeCallFrame();
                if(_stackTop < entryStackTop)
                    return; // 嵌套进入：目标帧已完成，交还原调用方
                continue; // 取父帧，从其保存的 pc 继续
            }
            break; // 最底层帧执行完毕
        }
    }

#define DISPATCH_OP_METHOD(op)                                                                                         \
    DispatchRet VMState::dispatch##op(CallFrame *cur, const Constant *constants, Value *regs, const u8 *ip, u64 &pc)

    DISPATCH_OP_METHOD(NOP) { return DispatchRet::Continue; }

    DISPATCH_OP_METHOD(MarkSuperCall) {
        _superCtorMark = true;
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(Debugger) {
        if(_debugHook) {
            cur->pc = pc;
            _debugHook->onDebugger(*this, *cur, pc);
            return DispatchRet::Continue;
        }
        std::string regsDump = dumpCurRegisters();
        std::string localVarDump = dumpCurLocalVars();
        std::string instructionsDump = dumpCurInstructions();
        std::string constantsDump = dumpCurConstants();

        fmt::println("========================");
        fmt::println("========= Dump =========");
        fmt::println("========================");
        fmt::println("========= reg =========");
        fmt::println("{}", regsDump);
        fmt::println("======= local var =======");
        fmt::println("{}", localVarDump);
        fmt::println("========= const =========");
        fmt::println("{}", constantsDump);
        fmt::println("========= inst =========");
        fmt::println("{}", instructionsDump);
        DEBUG_BREAK();
        return DispatchRet::Continue;
    }

    // ── 栈操作 ───────────────────────────────────────────────
    DISPATCH_OP_METHOD(Push) {
        const u16 r1 = read<u16>(ip, pc);
        push(regs[r1]);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(PopN) {
        const i64 count = decodeSleb128(ip, pc, 10);
        pop(static_cast<size_t>(count));
        return DispatchRet::Continue;
    }

    // ── 上下文对象 ───────────────────────────────────────────
    DISPATCH_OP_METHOD(Global) {
        const u16 r1 = read<u16>(ip, pc);
        regs[r1] = Value{ context.global() };
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(Super) {
        const u16 r1 = read<u16>(ip, pc);
        auto *dataObj = dynamic_cast<DataObject *>(cur->thisObj.asObject().unwrap());
        const auto *owner = cur->funcMeta ? cur->funcMeta->ownerClass : nullptr;
        // 基类名必须经 resolveGlobalBase：KAG 用惰性 property 注册系统类，
        // 裸 global() 会拿到 Property 对象或 void，`super.X(...)` 随即不可调用。
        if(owner) {
            // super is lexical: a base method invoked on a derived instance
            // still refers to the base of its declaring class.
            if(owner->constructor == cur->funcMeta) {
                for(const Atom parent : owner->extends) {
                    if(!globalHas(parent))
                        continue;
                    const Value base = resolveGlobalBase(parent, pc);
                    if(base.isObject() && !base.isNull()) {
                        regs[r1] = base;
                        return DispatchRet::Continue;
                    }
                }
            } else {
                for(const Atom parent : owner->extends | std::views::reverse) {
                    if(!globalHas(parent))
                        continue;
                    const Value base = resolveGlobalBase(parent, pc);
                    if(base.isObject() && !base.isNull()) {
                        regs[r1] = base;
                        return DispatchRet::Continue;
                    }
                }
            }
        } else {
            // Bytecode/legacy metadata may not carry a declaring class.
            if(dataObj->getSuperClass()) {
                regs[r1] = Value{ dataObj->getSuperClass() };
                return DispatchRet::Continue;
            }
            for(const Atom parent : dataObj->klass()->meta->extends) {
                if(!globalHas(parent))
                    continue;
                const Value base = resolveGlobalBase(parent, pc);
                if(base.isObject() && !base.isNull()) {
                    regs[r1] = base;
                    return DispatchRet::Continue;
                }
            }
        }
        throw std::runtime_error("super used in class without base class");
    }

    DISPATCH_OP_METHOD(This) {
        const u16 r1 = read<u16>(ip, pc);
        regs[r1] = Value{ cur->thisObj };
        return DispatchRet::Continue;
    }

    // ── 标志/失效 ────────────────────────────────────────────
    DISPATCH_OP_METHOD(Test) {
        const u16 r1 = read<u16>(ip, pc);
        _zf = regs[r1].asBool();
        if(execTraceEnabled()) {
            _execTraceTest = regs[r1];
            _execTraceTestValid = true;
            _execTraceTestLoc = execTraceLoc(cur->chunk, pc);
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(Inv) {
        const u16 r1 = read<u16>(ip, pc);
        if(regs[r1].isNull())
            throw std::runtime_error("null object access");
        // invalidate 会把 finalize 帧压栈（如果类定义了 finalize）；
        // run 缓存了当前帧，必须跳到新帧执行完再回来
        const size_t top = _stackTop;
        // 与 TJS2 VM_INV 一致：对任意对象调用 Invalidate，返回是否真正失效。
        // DataObject 走脚本 finalize；宿主包装（HostObject/NativeFacet）在桥接里
        // 转发到 iTJSDispatch2::Invalidate，native Layer 依赖它从父层摘除。
        auto *object = regs[r1].isObject() ? regs[r1].asObject().unwrap() : nullptr;
        const bool invalidated = object && object->invalidate();
        // finalize 可重入并扩容寄存器池，写回须重新取得所属帧的窗口。
        cur->regs()[r1] = Value{ Integer{ invalidated } };
        if(_stackTop != top) {
            // invalidate() 只压入 finalize 帧，脚本 finalize 稍后才执行；native
            // 基类失效必须等它退出（finalize 里仍会读 window 等 native 成员）。
            cur->pendingNativeInvalidation = object;
            cur->pc = pc;
            return DispatchRet::Call;
        }
        if(object)
            object->invalidateNative();
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(Throw) {
        const u16 r1 = read<u16>(ip, pc);
        throwException(regs[r1]);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(Ret) {
        const u16 r1 = read<u16>(ip, pc);
        // 顶层帧（无父帧/无返回寄存器）直接结束，不回写
        if(_stackTop > 1 && cur->ret) {
            Value &value = regs[r1];
            Value &dst = (cur - 1)->getReg(*cur->ret);
            if(value.isIntegerFast() && dst.isIntegerFast()) {
                // 整数直写:跳过 Value 拷贝构造/析构(数值递归的返回主路径)
                dst.asIntegerStore(value.asIntegerUnsafe());
            } else {
                dst = value;
            }
        }
        execTraceReturn(regs[r1]);
        return DispatchRet::Return;
    }

    // ── 跳转（u32 目标已在编译期回填） ───────────────────────
    DISPATCH_OP_METHOD(Jmp) {
        pc = read<u32>(ip, pc);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(JmpE) {
        const u32 addr = read<u32>(ip, pc);
        if(execTraceEnabled())
            execTraceBranch(_zf);
        if(_zf)
            pc = addr;
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(JmpNE) {
        const u32 addr = read<u32>(ip, pc);
        if(execTraceEnabled())
            execTraceBranch(!_zf);
        if(!_zf)
            pc = addr;
        return DispatchRet::Continue;
    }

    // ── 类型转换/单目 ─────────────────────────────────────────
    DISPATCH_OP_METHOD(ToInt) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        Value &dst = regs[r2];
        dst = regs[r1];
        if(const auto r = dst.toInteger(); r.isFailed()) {
            throw r.getErr();
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(ToReal) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        Value &dst = regs[r2];
        dst = regs[r1];
        if(const auto r = dst.toReal(); r.isFailed()) {
            throw r.getErr();
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(ToString) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        Value &dst = regs[r2];
        dst = regs[r1];
        if(const auto r = dst.toString(); r.isFailed()) {
            throw r.getErr();
        }
        return DispatchRet::Continue;
    }

    // #s：取操作数字符串化后首字符的字符码（空串为 0）。TJS2 语义:整数 65 → "65"
    // → '6' → 54;octet 无字符串转换,抛错(语料 test_variant 期望其进入 catch)
    DISPATCH_OP_METHOD(Asc) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        Value strVal = regs[r1];
        if(strVal.isOctet()) {
            throw std::runtime_error("'#' operator expects a string operand");
        }
        if(!strVal.isString()) {
            if(const auto r = strVal.toString(); r.isFailed()) {
                throw r.getErr();
            }
        }
        const String *str = strVal.asString().unwrap();
        const auto units = Common::toUtf16({ str->getData(), str->length() });
        regs[r2] = Value{ Integer{ units.empty() ? 0 : units.front() } };
        return DispatchRet::Continue;
    }

    // $n：转换为一个 UTF-16 码元（与 charAt 使用相同单位）
    DISPATCH_OP_METHOD(Chr) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        const Value &src = regs[r1];
        if(!src.isInteger() && !src.isReal()) {
            throw std::runtime_error("'$' operator expects an integer operand");
        }
        const char16_t code = static_cast<char16_t>(
            src.isInteger() ? src.asIntegerUnsafe() : static_cast<Integer>(src.asReal().unwrap().value()));
        regs[r2] = Value{ String{ Common::fromUtf16({ &code, 1 }) } };
        return DispatchRet::Continue;
    }

    static void typeOfValue(const Value &src, Value &dst) {
        // 与 TJS 一致的类型名:Integer/Real/String/Object/void/Octet

        switch(src.type()) {
            case ValueType::Integer:
                dst = Value{ String{ "Integer" } };
                break;
            case ValueType::Real:
                dst = Value{ String{ "Real" } };
                break;
            case ValueType::String:
                dst = Value{ String{ "String" } };
                break;
            case ValueType::Octet:
                dst = Value{ String{ "Octet" } };
                break;
            case ValueType::Object:
                dst = Value{ String{ "Object" } };
                break;
            case ValueType::Void:
                dst = Value{ String{ "void" } };
                break;
        }
    }

    DISPATCH_OP_METHOD(TypeOf) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        typeOfValue(regs[r1], regs[r2]);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(LNot) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        Value &dst = regs[r2];
        dst = regs[r1];
        dst.toLogicalNot();
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(ChgSign) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        Value &dst = regs[r2];
        dst = regs[r1];
        if(const auto r = dst.toSignChange(); r.isFailed()) {
            throw r.getErr();
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(ChgThis) {
        const u16 r1 = read<u16>(ip, pc); // 函数
        const u16 r2 = read<u16>(ip, pc); // 新 this
        if(!regs[r1].isObject() || regs[r1].isNull())
            throw std::runtime_error("incontextof expects a function");
        auto *callable = regs[r1].requireObject();
        Object *newThis = regs[r2].isObject() && !regs[r2].isNull() ? regs[r2].requireObject() : nullptr;
        // incontextof 的接收者可换绑。这里克隆新闭包而不是改写共享对象的
        // thisObj：同一成员被多个实例取出时（KAG 的
        // `orig = this.diffOrigLoadImages; (orig incontextof lay)(...)`），
        // 原地改写会让所有持有者串绑到最后一次换绑的接收者。
        if(auto *fn = dynamic_cast<Function *>(callable)) {
            auto bound = rt.create<Function>(fn->meta);
            bound->thisObj = newThis;
            regs[r1] = Value{ bound.get() };
        } else if(auto *nativeFn = dynamic_cast<NativeFunction *>(callable)) {
            auto bound = rt.create<NativeFunction>(*nativeFn);
            bound->setThisObj(Value{ newThis });
            regs[r1] = Value{ bound.get() };
        } else if(auto *prop = dynamic_cast<Property *>(callable)) {
            auto bound = rt.create<Property>(newThis, prop->propMeta);
            regs[r1] = Value{ bound.get() };
        } else if(rt.hostRebindHook) {
            // 宿主桥接包装的可调用对象（krkr2 的 HostObject）：由注册方给出
            // 换绑后的副本；未注册或拒绝时按类型错误处理。
            auto *rebound = rt.hostRebindHook(callable, newThis);
            if(!rebound)
                throw std::runtime_error("incontextof expects a function");
            regs[r1] = Value{ rebound };
        } else {
            throw std::runtime_error("incontextof expects a function");
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(ChkInv) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        // 原版 VM_CHKINV（tjsInterCodeExec.cpp:1213）：非对象值恒有效（true）；
        // 对象走 IsValid：DataObject 跟踪脚本失效，宿主包装转发到宿主 IsValid。
        if(regs[r1].isNull()) {
            throw std::runtime_error("null object access");
        } else if(auto *object = regs[r1].isObject() ? regs[r1].asObject().unwrap() : nullptr) {
            regs[r2] = Value{ Integer{ object->isValid() } };
        } else {
            regs[r2] = Value{ Integer{ true } };
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(EvalStr) {
        // 后缀 `!` 即时求值（tjs.y priority_expr "!" → T_EVAL → VM_EVAL 对应物）：
        // src 字符串化为 TJS 表达式编译执行；空串/非串原值不变（原版 Eval 语义）。
        // 嵌套执行用 eval() 同款双帧模式（tmp 宿主帧承接返回值 + 栈平衡）——外层
        // 脚本帧存活时不能用单帧模式，否则嵌套 run 会继续执行外层帧
        const u16 src = read<u16>(ip, pc); // 与 encode 同序：先 src 后 dst
        const u16 dst = read<u16>(ip, pc);
        const Value &val = regs[src];
        if(!val.isString() || val.asString().unwrap()->isEmpty()) {
            regs[dst] = val;
            return DispatchRet::Continue;
        }
        const String expr = *val.asString().unwrap();

        // 先按表达式编译；失败再按语句/程序编译。TJS2 的 e! 在结果被丢弃时
        // 以“语句模式”编译（VM_EVAL result==NULL，不注入 return），KAG 的
        // window.func 里 with (this) .clipleft=...; 这类语句依赖该行为。
        Common::SourceFile sourceFile{};
        sourceFile.setSourceName("<eval>");
        Common::Result r{};
        sourceFile.load(r, expr.toStdStr());
        if(r.isFailed())
            throw std::runtime_error(fmt::format("cannot evaluate expression: [{}]", expr.toStdStr()));
        Opt<vm::Chunk> compiled;
        bool needsResult = true;
        {
            syntax::Parser parser{ sourceFile, context.pp() };
            syntax::ExprNode *node = parser.parseExpression(r, true);
            if(!r.isFailed() && node) {
                inter::IRGenerator codeGen{ r, rt, sourceFile };
                OptReg retReg{ inter::Register{ 0xFFFF } };
                compiled = codeGen.parseAst(node, retReg);
                if(r.isFailed() || !compiled || !retReg || compiled->getRegCount() == 0 ||
                   compiled->getInstVec().empty()) {
                    compiled = {};
                } else {
                    // 表达式块以 Ret 收尾：返回值经 Ret 写回 tmp 帧槽位，嵌套 run
                    // 在本帧弹出后即停。
                    compiled->emit<inter::Ret>(*retReg);
                }
            }
        }
        if(!compiled) {
            needsResult = false;
            r = Common::Result{};
            syntax::Parser parser{ sourceFile, context.pp() };
            syntax::AstNode *program = parser.parse(r);
            if(r.isFailed() || !program)
                throw std::runtime_error(fmt::format("cannot evaluate expression: [{}]", expr.toStdStr()));
            inter::IRGenerator codeGen{ r, rt, sourceFile };
            OptReg noResult{};
            compiled = codeGen.parseAst(program, noResult);
            if(r.isFailed() || !compiled || compiled->getInstVec().empty())
                throw std::runtime_error(fmt::format("cannot evaluate expression: [{}]", expr.toStdStr()));
        }
        auto evalChunk = std::move(*compiled).toHeap(rt);

        constexpr u16 retSlot = 0;
        constexpr u16 excSlot = 1; // 异常值槽：须非 0（unwind 以 exValueRegNone 判"无槽位"，
        // 但 0 是合法寄存器——回归 2026-10-30 前的 exValueReg=0 哨兵会丢失异常值）
        vm::Chunk tmpChunk{};
        tmpChunk.setRegCount(2); // reg0 = 返回值槽，reg1 = 哨兵异常值槽
        tmpChunk.emit<inter::NOP>();
        tmpChunk.addThrowHandler({ 0, 1, excSlot }); // 全区哨兵：截住 unwind
        tmpChunk.toBytecode(); // 哨兵表必须显式落 bc 层（callValue 同款陷阱）

        cur->pc = pc;
        // Eval 在调用者上下文执行：表达式里的 this 必须与调用帧相同
        // （KAG 的 UI .func eval 用 this.partremove=... 依赖这一点）。
        Value callerThis = cur->thisObj;
        DataObject *callerThisData = cur->thisData;
        const size_t tmpSp = getRegPoolTop(); // tmp 帧 reg0 的池内位置（异常值落点 = tmpSp + excSlot）
        allocCallFrame(&tmpChunk);
        curFrame()->exceptionBoundary = true;
        makeClosure();
        allocCallFrame(evalChunk.get(), retSlot);
        curFrame()->inheritThisObj(callerThis, callerThisData);
        makeClosure();
        const size_t stackTop = context.stackTop();
        run();

        // 哨兵路径：eval/tmp 帧均被弹出（栈深 -2）→ 载体解开 native 调用链
        if(context.stackTop() == stackTop - 2)
            throw ScriptExceptionCarrier{ poolAt(tmpSp + excSlot) };

        const Value ret = needsResult ? reg(retSlot) : Value{};
        if(stackTop - 1 != context.stackTop())
            freeCallFrame();
        freeCallFrame();
        _curFrame->regs()[dst] = ret; // 嵌套 run 可能迁移寄存器池，重取当前窗口
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(ChkIns) {
        const u16 r1 = read<u16>(ip, pc); // 值(任意类型),同时是输出 bool 的槽位
        const u16 r2 = read<u16>(ip, pc); // 类名字符串
        Value &dst = regs[r1];
        if(const Value &src = regs[r2]; src.isString()) {
            const String &name = *src.asString().unwrap();
            // TJS2 语义:基础类型用类型名匹配(Integer/Real 同属 "Number"),
            // 其余走对象的类名 instanceOf
            bool result = false;
            if(name == "Object") {
                result = !dst.isVoid();
            } else if(dst.isInteger() || dst.isReal()) {
                result = name == "Number";
            } else if(dst.isString()) {
                result = name == "String";
            } else if(dst.isOctet()) {
                result = name == "Octet";
            } else if(dst.isObject() && !dst.isNull()) {
                const Atom atom = rt.atomTable.intern(name);
                result = dst.requireObject()->instanceOf(atom);
            }
            dst = Value{ Integer{ result } };
            return DispatchRet::Continue;
        }
        dst = Value{ Integer{ false } };
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(TestVoid) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        regs[r2] = Value{ Integer{ regs[r1].isVoid() } };
        return DispatchRet::Continue;
    }

    // ── 装载 ─────────────────────────────────────────────────
    DISPATCH_OP_METHOD(Load) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 cIdx = read<u16>(ip, pc);
        regs[r1] = constants[cIdx].createValue(&rt);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(LoadImm) {
        const u16 r1 = read<u16>(ip, pc);
        const i64 imm = decodeSleb128(ip, pc, 10);
        if(regs[r1].isIntegerFast())
            regs[r1].asIntegerStore(imm);
        else
            regs[r1] = Value{ imm };
        return DispatchRet::Continue;
    }

    // ── 全局/this/局部变量访问 ────────────────────────────────
    // 属性 setter（Property::invokeSet）只压帧不执行，需要返回 Call
    // 让主循环跳到新帧；getter（invokeGet）内部嵌套 run 执行完毕，不影响本帧。
    DISPATCH_OP_METHOD(DGlobal) {
        const u32 atom = read<u32>(ip, pc);
        const u16 r1 = read<u16>(ip, pc);
        const Atom a{ atom };
        const Value &srcVal = regs[r1];
        if(debug_trace::member(atomText(rt, a)))
            std::fprintf(stderr, "[cial-member] set global.%s = %s\n", atomText(rt, a).c_str(),
                         valueSummary(rt, srcVal).c_str());
        if(const Value *slot = cachedGlobal(a); slot && slot->isIntegerFast() && srcVal.isIntegerFast()) {
            const_cast<Value *>(slot)->asIntegerStore(srcVal.asIntegerUnsafe());
            return DispatchRet::Continue;
        }
        if(globalHas(a) && propObjectSet(*this, srcVal, global(a))) {
            cur->pc = pc;
            return DispatchRet::Call;
        }
        global(a, Value{ srcVal });
        return DispatchRet::Continue;
    }

    void VMState::loadGlobal(const Atom atom, Value &dst, const u64 resumePc) {
        if(const Value *g = cachedGlobal(atom)) {
            // 数值循环先走纯整数拷贝，避免进入对象/属性分派的判型链。
            if(g->isIntegerFast() && dst.isIntegerFast()) {
                dst.asIntegerStore(g->asIntegerUnsafe());
                return;
            }
            // Property 触发 getter 的慢路径之外,直接从槽位零拷贝取值。
            // 注意寄存器写入可能触发 setter 语义无关,只读安全;
            // Property 调用可能修改 _props(重入),先拷出再降级慢路径。
            // typeId 直判替代 dynamic_cast（Property 为 final，二者等价）：
            // 循环体内的对象型全局读（如 arr.push 的 arr）每次省一次 RTTI 遍历
            if(g->isObject() && !g->isNull() && g->asObject().unwrap()->typeId() == TypeId::Property) {
                // 全局声明的 property（thisObj = 全局对象）读取触发 getter；
                // &o.x 捕获的成员本体引用（thisObj = o 等实例）是普通值，透传
                const auto *prop = static_cast<const Property *>(g->asObject().unwrap());
                if(prop->thisObj == context.global()) {
                    Value srcVal = *g;
                    propObjectGet(*this, srcVal, srcVal, resumePc);
                    dst = srcVal;
                    return;
                }
                dst = *g;
                return;
            }
            dst = *g;
            return;
        }
        // TJS2：读取未声明的全局变量得到 void，不抛异常。KAG 用
        // `if (typeof global.kag != "Object" || !kag || ...)` 做存在性判断，
        // 其中裸名 `kag` 在首次启动时尚未创建。
        dst = Value{};
    }

    DISPATCH_OP_METHOD(GGlobal) {
        const Atom atom{ read<u32>(ip, pc) };
        const u16 dst = read<u16>(ip, pc);
        loadGlobal(atom, regs[dst], pc);
        if(debug_trace::member(atomText(rt, atom))) {
            std::fprintf(stderr, "[cial-member] get global.%s -> %s\n", atomText(rt, atom).c_str(),
                         valueSummary(rt, regs[dst]).c_str());
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(GThis) {
        const u32 atom = read<u32>(ip, pc);
        const u16 r1 = read<u16>(ip, pc);
        if(!cur->thisData && (!cur->closure || !cur->closure->funcMeta) &&
           (!cur->thisObj.isObject() || cur->thisObj.isNull() || cur->thisObj.asObject().value() == _globalObject)) {
            loadGlobal(Atom{ atom }, regs[r1], pc);
            return DispatchRet::Continue;
        }
        Value srcVal = getThis({ atom });
        propObjectGet(*this, srcVal, srcVal, pc);
        if(debug_trace::member(atomText(rt, Atom{ atom }))) {
            std::fprintf(stderr, "[cial-member] get this.%s this=%s -> %s\n", atomText(rt, Atom{ atom }).c_str(),
                         valueSummary(rt, cur->thisObj).c_str(), valueSummary(rt, srcVal).c_str());
        }
        if(traceDispatchEnabled()) {
            const Atom a{ atom };
            std::fprintf(stderr, "[cial-trace] this-get %s this=%s -> %s\n", atomText(rt, a).c_str(),
                         valueSummary(rt, cur->thisObj).c_str(), valueSummary(rt, srcVal).c_str());
        }
        regs[r1] = srcVal;
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(DThis) {
        const u32 atom = read<u32>(ip, pc);
        const u16 r1 = read<u16>(ip, pc);
        const Atom a{ atom };
        const Value &srcVal = regs[r1];
        if(!cur->thisData && (!cur->closure || !cur->closure->funcMeta) && srcVal.isIntegerFast() &&
           (!cur->thisObj.isObject() || cur->thisObj.isNull() || cur->thisObj.asObject().value() == _globalObject)) {
            if(const Value *slot = cachedGlobal(a); slot && slot->isIntegerFast()) {
                const_cast<Value *>(slot)->asIntegerStore(srcVal.asIntegerUnsafe());
                return DispatchRet::Continue;
            }
        }

        if(hasThis(a)) {
            if(propObjectSet(*this, srcVal, getThis(a))) {
                cur->pc = pc;
                return DispatchRet::Call;
            }
        }

        setThis(a, srcVal);
        if(debug_trace::member(atomText(rt, a))) {
            std::fprintf(stderr, "[cial-member] set this.%s this=%s = %s\n", atomText(rt, a).c_str(),
                         valueSummary(rt, cur->thisObj).c_str(), valueSummary(rt, srcVal).c_str());
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(GLocal) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        // 局部变量读取是纯拷贝（TJS2 对应 VM_CP）：不触发 property getter。
        // 否则 &prop 引用存入局部变量后一读就被触发，Property 无法作为一等值传递；
        // 属性触发只应发生在对象成员访问（GProp/GThis/GGlobal）
        regs[r2] = regs[r1];
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(DLocal) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        // 局部变量写入是纯写：目标槽位即使持有 Property 对象（& 引用）也不调 setter，
        // setter 只在写 this/global 成员（DThis/DGlobal）或 *p 解引用（DerefSet）时触发
        regs[r2] = regs[r1];
        return DispatchRet::Continue;
    }

    // ── 算术/位运算（三寄存器） ───────────────────────────────
    // 整数特化：双 int 时绕开 Ret<Value> 装配（optional 构造/析构），
    // 直接写寄存器槽——循环体算术的主路径
#define DISPATCH_RRR_INT(op, optr, method)                                                                             \
    DISPATCH_OP_METHOD(op) {                                                                                           \
        const u16 r1 = read<u16>(ip, pc);                                                                              \
        const u16 r2 = read<u16>(ip, pc);                                                                              \
        const u16 r3 = read<u16>(ip, pc);                                                                              \
        Value &a = regs[r1];                                                                                           \
        Value &b = regs[r2];                                                                                           \
        if(a.isIntegerFast() && b.isIntegerFast()) {                                                                   \
            const Integer result = a.asIntegerUnsafe() optr b.asIntegerUnsafe();                                       \
            if(regs[r3].isIntegerFast())                                                                               \
                regs[r3].asIntegerStore(result);                                                                       \
            else                                                                                                       \
                regs[r3] = Value{ result };                                                                            \
            return DispatchRet::Continue;                                                                              \
        }                                                                                                              \
        regs[r3] = (a.method(b)).unwrap();                                                                             \
        return DispatchRet::Continue;                                                                                  \
    }

#define DISPATCH_RRR(op, expr)                                                                                         \
    DISPATCH_OP_METHOD(op) {                                                                                           \
        const u16 r1 = read<u16>(ip, pc);                                                                              \
        const u16 r2 = read<u16>(ip, pc);                                                                              \
        const u16 r3 = read<u16>(ip, pc);                                                                              \
        regs[r3] = (expr);                                                                                             \
        return DispatchRet::Continue;                                                                                  \
    }

    DISPATCH_RRR_INT(Add, +, add)
    DISPATCH_OP_METHOD(Sub) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        const u16 r3 = read<u16>(ip, pc);
        Value &a = regs[r1];
        Value &b = regs[r2];
        if(a.isIntegerFast() && b.isIntegerFast()) {
            const Integer result = a.asIntegerUnsafe() - b.asIntegerUnsafe();
            if(regs[r3].isIntegerFast())
                regs[r3].asIntegerStore(result);
            else
                regs[r3] = Value{ result };
            return DispatchRet::Continue;
        }
        auto result = a.sub(b);
        if(result.isFailed() && traceDispatchEnabled()) {
            std::fprintf(stderr, "[cial-trace] sub-fail r%%%u=%s - r%%%u=%s pc=%llu\n", static_cast<unsigned>(r1),
                         valueSummary(rt, a).c_str(), static_cast<unsigned>(r2), valueSummary(rt, b).c_str(),
                         static_cast<unsigned long long>(pc));
            if(cur->funcMeta) {
                for(const auto &local : cur->funcMeta->localVars) {
                    if(local.reg.index() == r1 || local.reg.index() == r2)
                        std::fprintf(stderr, "  local %s -> %%%u\n", atomText(rt, local.identifier).c_str(),
                                     static_cast<unsigned>(local.reg.index()));
                }
            }
        }
        regs[r3] = result.unwrap();
        return DispatchRet::Continue;
    }
    DISPATCH_RRR_INT(Mul, *, mul)
    DISPATCH_RRR(Div, (regs[r1].div(regs[r2]).unwrap()))
    DISPATCH_RRR(Idiv, (regs[r1].idiv(regs[r2]).unwrap()))
    DISPATCH_RRR(Mod, (regs[r1].mod(regs[r2]).unwrap()))

    DISPATCH_RRR(BXor, (regs[r1].bitwiseXor(regs[r2]).unwrap()))
    DISPATCH_RRR(BOr, (regs[r1].bitwiseOr(regs[r2]).unwrap()))
    DISPATCH_RRR(BAnd, (regs[r1].bitwiseAnd(regs[r2]).unwrap()))
    DISPATCH_RRR(BlShift, (regs[r1].bitwiseLeftShift(regs[r2]).unwrap()))
    DISPATCH_RRR(BrShift, (regs[r1].bitwiseRightShift(regs[r2]).unwrap()))
    DISPATCH_RRR(BurShift, (regs[r1].bitwiseUnsignedRightShift(regs[r2]).unwrap()))

    // ── 比较/逻辑（结果为 bool） ──────────────────────────────
#define DISPATCH_CMP(op, expr)                                                                                         \
    DISPATCH_OP_METHOD(op) {                                                                                           \
        const u16 r1 = read<u16>(ip, pc);                                                                              \
        const u16 r2 = read<u16>(ip, pc);                                                                              \
        const u16 r3 = read<u16>(ip, pc);                                                                              \
        regs[r3] = Value{ (expr) };                                                                                    \
        if(execTraceEnabled())                                                                                         \
            execTraceCondition(regs[r3], cur->chunk, pc);                                                              \
        return DispatchRet::Continue;                                                                                  \
    }

    DISPATCH_CMP(EQ, regs[r1].equals(regs[r2]))
    DISPATCH_CMP(NEQ, !regs[r1].equals(regs[r2]))
    DISPATCH_CMP(AbsEQ, regs[r1].discernEquals(regs[r2]))
    DISPATCH_CMP(AbsNEQ, !regs[r1].discernEquals(regs[r2]))
    DISPATCH_OP_METHOD(LT) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        const u16 r3 = read<u16>(ip, pc);
        const Value &a = regs[r1];
        const Value &b = regs[r2];
        if(a.isIntegerFast() && b.isIntegerFast()) {
            regs[r3] = Value{ Integer{ a.asIntegerUnsafe() < b.asIntegerUnsafe() } };
            if(execTraceEnabled())
                execTraceCondition(regs[r3], cur->chunk, pc);
            return DispatchRet::Continue;
        }
        regs[r3] = Value{ a.littlerThan(b).unwrap() };
        if(execTraceEnabled())
            execTraceCondition(regs[r3], cur->chunk, pc);
        return DispatchRet::Continue;
    }

    DISPATCH_CMP(LE, !regs[r1].greaterThan(regs[r2]).unwrap())
    DISPATCH_CMP(GT, regs[r1].greaterThan(regs[r2]).unwrap())
    DISPATCH_CMP(GE, !regs[r1].littlerThan(regs[r2]).unwrap())
    DISPATCH_CMP(LAnd, regs[r1].logicalAnd(regs[r2]))
    DISPATCH_CMP(LOr, regs[r1].logicalOr(regs[r2]))

    // ── M3：比较直写 _zf（省 %F 物化与 Test，配 JmpE/JmpNE 直连分支） ──
    DISPATCH_OP_METHOD(CompareTest) {
        const u8 kind = ip[pc++];
        const u16 lhs = read<u16>(ip, pc);
        const u16 rhs = read<u16>(ip, pc);
        const u16 dst = read<u16>(ip, pc);
        const Value &a = regs[lhs], &b = regs[rhs];
        bool result{};
        if(a.isIntegerFast() && b.isIntegerFast()) {
            const Integer x = a.asIntegerUnsafe(), y = b.asIntegerUnsafe();
            switch(kind) {
                case 0:
                case 2:
                    result = x == y;
                    break;
                case 1:
                case 3:
                    result = x != y;
                    break;
                case 4:
                    result = x < y;
                    break;
                case 5:
                    result = x <= y;
                    break;
                case 6:
                    result = x > y;
                    break;
                case 7:
                    result = x >= y;
                    break;
                default:
                    throw std::runtime_error("invalid fused comparison");
            }
        } else {
            switch(kind) {
                case 0:
                    result = a.equals(b);
                    break;
                case 1:
                    result = !a.equals(b);
                    break;
                case 2:
                    result = a.discernEquals(b);
                    break;
                case 3:
                    result = !a.discernEquals(b);
                    break;
                case 4:
                    result = a.littlerThan(b).unwrap();
                    break;
                case 5:
                    result = !a.greaterThan(b).unwrap();
                    break;
                case 6:
                    result = a.greaterThan(b).unwrap();
                    break;
                case 7:
                    result = !a.littlerThan(b).unwrap();
                    break;
                default:
                    throw std::runtime_error("invalid fused comparison");
            }
        }
        if(regs[dst].isIntegerFast())
            regs[dst].asIntegerStore(Integer{ result });
        else
            regs[dst] = Value{ Integer{ result } };
        _zf = result;
        if(execTraceEnabled())
            execTraceCondition(regs[dst], cur->chunk, pc);
        return DispatchRet::Continue;
    }

    // ── 立即数融合族（ImmediateOperandFusionOptimizer 生成）────────────
    // 语义 = 对应三寄存器指令以 Value{imm} 作右操作数：右操作数恒为整数，
    // 整数快路径条件退化为仅判左操作数；慢路径构造临时 Value 走同一 Value 方法
    DISPATCH_OP_METHOD(BinaryImm) {
        const u8 kind = ip[pc++];
        const u16 r1 = read<u16>(ip, pc);
        const Integer imm = decodeSleb128(ip, pc, 10);
        const u16 r3 = read<u16>(ip, pc);
        Value &a = regs[r1];
        if(a.isIntegerFast()) {
            const Integer x = a.asIntegerUnsafe();
            Integer result{};
            switch(kind) {
                case 0:
                    result = x + imm;
                    break;
                case 1:
                    result = x - imm;
                    break;
                case 2:
                    result = x * imm;
                    break;
                default:
                    throw std::runtime_error("invalid fused arithmetic");
            }
            if(regs[r3].isIntegerFast())
                regs[r3].asIntegerStore(result);
            else
                regs[r3] = Value{ result };
            return DispatchRet::Continue;
        }
        const Value b{ imm };
        switch(kind) {
            case 0:
                regs[r3] = a.add(b).unwrap();
                break;
            case 1:
                regs[r3] = a.sub(b).unwrap();
                break;
            case 2:
                regs[r3] = a.mul(b).unwrap();
                break;
            default:
                throw std::runtime_error("invalid fused arithmetic");
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(CompareTestImm) {
        const u8 kind = ip[pc++];
        const u16 lhs = read<u16>(ip, pc);
        const Integer imm = decodeSleb128(ip, pc, 10);
        const u16 dst = read<u16>(ip, pc);
        const Value &a = regs[lhs];
        bool result{};
        if(a.isIntegerFast()) {
            const Integer x = a.asIntegerUnsafe();
            switch(kind) {
                case 0:
                case 2:
                    result = x == imm;
                    break;
                case 1:
                case 3:
                    result = x != imm;
                    break;
                case 4:
                    result = x < imm;
                    break;
                case 5:
                    result = x <= imm;
                    break;
                case 6:
                    result = x > imm;
                    break;
                case 7:
                    result = x >= imm;
                    break;
                default:
                    throw std::runtime_error("invalid fused comparison");
            }
        } else {
            const Value b{ imm };
            switch(kind) {
                case 0:
                    result = a.equals(b);
                    break;
                case 1:
                    result = !a.equals(b);
                    break;
                case 2:
                    result = a.discernEquals(b);
                    break;
                case 3:
                    result = !a.discernEquals(b);
                    break;
                case 4:
                    result = a.littlerThan(b).unwrap();
                    break;
                case 5:
                    result = !a.greaterThan(b).unwrap();
                    break;
                case 6:
                    result = a.greaterThan(b).unwrap();
                    break;
                case 7:
                    result = !a.littlerThan(b).unwrap();
                    break;
                default:
                    throw std::runtime_error("invalid fused comparison");
            }
        }
        if(regs[dst].isIntegerFast())
            regs[dst].asIntegerStore(Integer{ result });
        else
            regs[dst] = Value{ Integer{ result } };
        _zf = result;
        if(execTraceEnabled())
            execTraceCondition(regs[dst], cur->chunk, pc);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(CmpEQ) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        _zf = regs[r1].equals(regs[r2]);
        if(execTraceEnabled())
            execTraceCondition(Value{ Integer{ static_cast<i64>(_zf) } }, cur->chunk, pc);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(CmpDEQ) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        _zf = regs[r1].discernEquals(regs[r2]);
        if(execTraceEnabled())
            execTraceCondition(Value{ Integer{ static_cast<i64>(_zf) } }, cur->chunk, pc);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(CmpLT) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        _zf = regs[r1].littlerThan(regs[r2]).unwrap();
        if(execTraceEnabled())
            execTraceCondition(Value{ Integer{ static_cast<i64>(_zf) } }, cur->chunk, pc);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(CmpGT) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        _zf = regs[r1].greaterThan(regs[r2]).unwrap();
        if(execTraceEnabled())
            execTraceCondition(Value{ Integer{ static_cast<i64>(_zf) } }, cur->chunk, pc);
        return DispatchRet::Continue;
    }

    // 自增/自减单指令（旧版 INC/DEC 基型）：int ±1 / real ±1.0、其余报错
    // （TJS increment 语义；字符串不拼接）
    DISPATCH_OP_METHOD(Inc) {
        const u16 r1 = read<u16>(ip, pc);
        Value &v = regs[r1];
        if(v.isIntegerFast())
            v = Value{ Integer{ v.asIntegerUnsafe() + 1 } };
        else if(v.isReal())
            v = Value{ Real{ v.asReal().unwrap().value() + 1.0 } };
        else
            throw std::runtime_error("increment expects a number");
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(Dec) {
        const u16 r1 = read<u16>(ip, pc);
        Value &v = regs[r1];
        if(v.isIntegerFast())
            v = Value{ Integer{ v.asIntegerUnsafe() - 1 } };
        else if(v.isReal())
            v = Value{ Real{ v.asReal().unwrap().value() - 1.0 } };
        else
            throw std::runtime_error("decrement expects a number");
        return DispatchRet::Continue;
    }

    // 按位非（旧版 BNOT/bitnot）
    DISPATCH_OP_METHOD(BNot) {
        const u16 r1 = read<u16>(ip, pc); // src
        const u16 r2 = read<u16>(ip, pc); // dst
        Value v = regs[r1];
        if(const auto r = v.bitNot(); r.isFailed())
            throw r.getErr();
        regs[r2] = v;
        return DispatchRet::Continue;
    }

    // 数值规范化（旧版 NUM/tonumber）
    DISPATCH_OP_METHOD(ToNumber) {
        const u16 r1 = read<u16>(ip, pc); // src
        const u16 r2 = read<u16>(ip, pc); // dst
        Value v = regs[r1];
        if(const auto r = v.toNumber(); r.isFailed())
            throw r.getErr();
        regs[r2] = v;
        return DispatchRet::Continue;
    }

    // 转 octet（旧版 OCTET/ToOctet）：void → 空 octet、octet 不变、其余报错
    DISPATCH_OP_METHOD(ToOctet) {
        const u16 r1 = read<u16>(ip, pc); // src
        const u16 r2 = read<u16>(ip, pc); // dst
        const Value &v = regs[r1];
        if(v.isOctet()) {
            regs[r2] = v;
            return DispatchRet::Continue;
        }
        if(v.isVoid()) {
            auto *payload = SharedPayload<Octet>::makeSingle(Octet(nullptr, 0));
            regs[r2] = Value{};
            regs[r2].type(ValueType::Octet);
            regs[r2].octetStore(payload);
            return DispatchRet::Continue;
        }
        throw std::runtime_error("cannot convert to octet");
    }

    // ── 调用/属性 ────────────────────────────────────────────
    DISPATCH_OP_METHOD(Call) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 r2 = read<u16>(ip, pc);
        const i64 imm = decodeSleb128(ip, pc, 10);
        auto *object = regs[r2].requireObject();
        cur->pc = pc;
        object->call(*this, r1, imm);
        return DispatchRet::Call;
    }

    // 变长实参调用。Function 被调者走实参直写：一次分配被调帧窗口，实参寄存器
    // 直接拷入 %0..%arity-1（缺位补 void，超额/hasCollapse 按调用序备份窗口尾区，
    // 语义与 Function::call 一致），省去 N×push 的池顶中转与逐次 allocFrame。
    // 其余可调用对象（NativeFunction/类对象/property 闭包/容器）回落压栈 + 虚
    // call 旧路径（压帧约定：池顶实参区与被调 %0.. 重合）。
    // 两路径都先读全寄存器号——压栈/扩池后再读 ip 无碍，但不依赖边读边写
    DISPATCH_OP_METHOD(CallV) {
        constexpr u64 maxCallArgs = 64;
        const u16 dst = read<u16>(ip, pc);
        const u16 func = read<u16>(ip, pc);
        const u64 argc = decodeUleb128(ip, pc, 10);
        if(argc > maxCallArgs)
            throw std::runtime_error("too many arguments");
        u16 argRegs[maxCallArgs]{};
        for(u64 i = 0; i < argc; ++i)
            argRegs[i] = read<u16>(ip, pc);

        return invokeCallV(cur, regs, dst, func, argRegs, argc, pc);
    }

    DispatchRet VMState::dispatchTailCallV(CallFrame *cur, Value *regs, const u8 *ip, u64 &pc) {
        const u16 dst = read<u16>(ip, pc);
        const u16 func = read<u16>(ip, pc);
        const u64 argc = decodeUleb128(ip, pc, 10);
        if(argc > 64)
            throw std::runtime_error("too many arguments");
        u16 args[64]{};
        for(u64 i = 0; i < argc; ++i)
            args[i] = read<u16>(ip, pc);
        if(regs[func].isObject()) {
            auto *callee = regs[func].requireObject();
            if(callee && callee->typeId() == TypeId::Function) {
                auto *meta = static_cast<Function *>(callee)->meta;
                if(meta == cur->funcMeta && meta->tailRecursionSafe != 0 &&
                   trySelfTailCall(cur, regs, callee, dst, args, static_cast<u32>(argc), pc))
                    return DispatchRet::Call;
            }
        }
        return invokeCallV(cur, regs, dst, func, args, argc, pc);
    }

    DISPATCH_OP_METHOD(CallMethodV) {
        const u16 receiverReg = read<u16>(ip, pc);
        const u16 dst = read<u16>(ip, pc);
        const u16 func = read<u16>(ip, pc);
        const u64 argc = decodeUleb128(ip, pc, 10);
        if(argc > 64)
            throw std::runtime_error("too many arguments");
        u16 args[64]{};
        for(u64 i = 0; i < argc; ++i)
            args[i] = read<u16>(ip, pc);
        return invokeCallV(cur, regs, dst, func, args, argc, pc, &regs[receiverReg]);
    }

    namespace {
        // 无外部调用、动态状态访问或堆对象操作的函数，帧局部数值才可安全丢弃。
        bool numericSelfRecursion(const FuncMeta &meta) {
            using inter::TacOpCode;
            const auto &chunk = *meta.chunk;
            if(meta.hasCollapse || !chunk.getThrowHandlers().empty())
                return false;
            bool hasTailReturn = false;
            const auto &instructions = meta.chunk->getInstVec();
            for(size_t i = 0; i + 1 < instructions.size(); ++i) {
                if(instructions[i]->opcode() == TacOpCode::CallV && instructions[i + 1]->opcode() == TacOpCode::Ret &&
                   static_cast<const inter::CallV &>(*instructions[i]).dst ==
                       instructions[i + 1]->getOp1().value<inter::Register>())
                    hasTailReturn = true;
            }
            if(!hasTailReturn)
                return false;
            Vec<bool> selfRegisters(chunk.getRegCount(), false);
            for(const auto &instruction : meta.chunk->getInstVec()) {
                if(instruction->opcode() == TacOpCode::GThis) {
                    if(instruction->getOp1().value<Atom>() != meta.name)
                        return false;
                    selfRegisters[instruction->getOp2().value<inter::Register>().index()] = true;
                }
            }
            for(const auto &instruction : meta.chunk->getInstVec()) {
                Opt<inter::Register> destination;
                switch(instruction->opcode()) {
                    case TacOpCode::NOP:
                    case TacOpCode::Ret:
                    case TacOpCode::Test:
                    case TacOpCode::Jmp:
                    case TacOpCode::JmpE:
                    case TacOpCode::JmpNE:
                    case TacOpCode::GThis:
                        continue;
                    case TacOpCode::Load: {
                        const auto kind = chunk.getConstant(instruction->getOp2().value<ConstIdx>()).type();
                        if(kind != ConstantType::None && kind != ConstantType::Real)
                            return false;
                        destination = instruction->getOp1().value<inter::Register>();
                        break;
                    }
                    case TacOpCode::LoadImm:
                        destination = instruction->getOp1().value<inter::Register>();
                        break;
                    case TacOpCode::GLocal:
                    case TacOpCode::DLocal:
                    case TacOpCode::TestVoid:
                    case TacOpCode::ChgSign:
                    case TacOpCode::LNot:
                        destination = instruction->getOp2().value<inter::Register>();
                        break;
                    case TacOpCode::Add:
                    case TacOpCode::Sub:
                    case TacOpCode::Mul:
                    case TacOpCode::Div:
                    case TacOpCode::Idiv:
                    case TacOpCode::Mod:
                    case TacOpCode::EQ:
                    case TacOpCode::NEQ:
                    case TacOpCode::AbsEQ:
                    case TacOpCode::AbsNEQ:
                    case TacOpCode::LT:
                    case TacOpCode::LE:
                    case TacOpCode::GT:
                    case TacOpCode::GE:
                    case TacOpCode::CompareTest:
                    // 立即数融合族：语义与上方三寄存器形态一致（右操作数为整数）
                    case TacOpCode::BinaryImm:
                    case TacOpCode::CompareTestImm:
                        destination = instruction->getOp3().value<inter::Register>();
                        break;
                    case TacOpCode::CallV: {
                        const auto &call = static_cast<const inter::CallV &>(*instruction);
                        if(!selfRegisters[call.func.index()])
                            return false;
                        destination = call.dst;
                        break;
                    }
                    default:
                        return false;
                }
                if(destination && selfRegisters[destination->index()]) {
                    // 常量/数值/void 写入不会把 self 寄存器变成另一个可调用
                    // 对象；函数末尾的隐式 void 回退（`load self *0`）就属于
                    // 这种不可达定义，不能据此拒绝整个函数。
                    const auto op = instruction->opcode();
                    const bool scalar = op == TacOpCode::Load || op == TacOpCode::LoadImm ||
                        op == TacOpCode::TestVoid || op == TacOpCode::ChgSign || op == TacOpCode::LNot;
                    if(!scalar)
                        return false; // 函数寄存器不得有其他定义（包含跨块重用）。
                }
            }
            return true;
        }

        bool tailNumber(const Value &value) { return value.isIntegerFast() || value.isReal() || value.isVoid(); }
    } // namespace

    bool VMState::trySelfTailCall(CallFrame *cur, Value *regs, Object *callee, const u16 dst, const u16 *argRegs,
                                  const u32 argc, const u64 pc) {
        auto *fn = static_cast<Function *>(callee);
        auto *meta = fn->meta;
        if(meta->tailRecursionSafe < 0)
            meta->tailRecursionSafe = numericSelfRecursion(*meta) ? 1 : 0;
        if(!meta->tailRecursionSafe || argc != meta->arity || cur->actualArgc != meta->arity || cur->closure ||
           !(cur->thisObj.isVoid() || (cur->thisObj.isObject() && cur->thisObj.asObject().unwrap() == _globalObject)))
            return false;
        const auto &code = cur->chunk->code();
        if(pc + 3 > code.size() || code[pc] != static_cast<u8>(VmOpCode::Ret))
            return false;
        u64 next = pc + 1;
        if(read<u16>(code.data(), next) != dst)
            return false;
        const Value *globalSelf = context.global()->findPropRef(meta->name);
        if(!globalSelf || !globalSelf->isObject() || globalSelf->asObject().unwrap() != callee ||
           (fn->thisObj && fn->thisObj != context.global()))
            return false;
        for(u32 i = 0; i < cur->chunk->getRegCount(); ++i)
            if(!tailNumber(regs[i]) && !(regs[i].isObject() && regs[i].asObject().unwrap() == callee))
                return false;
        for(u32 i = 0; i < argc; ++i)
            if(!tailNumber(regs[argRegs[i]]))
                return false;
        Value arguments[64];
        for(u32 i = 0; i < argc; ++i)
            arguments[i] = regs[argRegs[i]];
        for(u32 i = 0; i < cur->chunk->getRegCount(); ++i)
            regs[i] = Value{};
        for(u32 i = 0; i < argc; ++i)
            regs[i] = arguments[i];
        cur->pc = 0;
        cur->tailElided = true;
        ++_tailCallsEliminated;
        return true;
    }

    namespace {
        // 临时诊断：CIAL_DUMP_FUNC_SOURCE 匹配源码名时，首次进入函数打印其
        // 字节码与局部变量寄存器映射，用于定位“隐式 void 返回读到陈旧寄存器”
        // 这类只有真实语料才触发的编译/寄存器问题。
        void dumpFunctionChunk(const Runtime &rt, const FuncMeta *meta) {
            static const char *filter = std::getenv("CIAL_DUMP_FUNC_SOURCE");
            static std::unordered_set<const FuncMeta *> dumped;
            if(filter == nullptr || *filter == '\0' || meta == nullptr || meta->chunk == nullptr)
                return;
            const auto &source = meta->chunk->sourceName();
            if(source.find(filter) == std::string::npos || !dumped.insert(meta).second)
                return;
            std::string locals;
            for(const auto &local : meta->localVars)
                locals += " " + atomText(rt, local.identifier) + "%" + std::to_string(local.reg.index());
            std::fprintf(stderr, "[cial-dump] %s argc=%u locals:%s\n%s\n", source.c_str(),
                         static_cast<unsigned>(meta->arity), locals.c_str(), meta->chunk->dumpInstructions().getData());
        }
    } // namespace

    DispatchRet VMState::invokeCallV(CallFrame *cur, Value *regs, const u16 dst, const u16 func, const u16 *argRegs,
                                     const u64 argc, const u64 pc, const Value *receiver) {
        // MarkSuperCall 标记只对紧随其后的调用生效；先取快照再复位，避免泄漏。
        const bool superCtorCall = _superCtorMark;
        _superCtorMark = false;
        _callIsSuperCtor = superCtorCall;
        const Value &funcVal = regs[func];
        if(traceDispatchEnabled()) {
            const char *kind = "value";
            std::string name;
            if(funcVal.isObject() && !funcVal.isNull()) {
                auto *callee = funcVal.requireObject();
                switch(callee->typeId()) {
                    case TypeId::Function:
                        kind = "script";
                        name = atomText(rt, static_cast<Function *>(callee)->meta->name);
                        break;
                    case TypeId::NativeFunction:
                        kind = "native";
                        break;
                    case TypeId::Class:
                        kind = "class";
                        name = atomText(rt, static_cast<ClassObject *>(callee)->meta->className);
                        break;
                    default:
                        kind = "object";
                        break;
                }
            }
            std::string args;
            for(u64 i = 0; i < argc && i < 4; ++i) {
                if(i != 0)
                    args += ", ";
                args += valueSummary(rt, regs[argRegs[i]]);
            }
            if(argc > 4)
                args += fmt::format(", ... ({} args)", argc);
            std::fprintf(stderr, "[cial-trace] dispatch kind=%s name=%s argc=%zu receiver=%s args=[%s]\n", kind,
                         name.c_str(), static_cast<size_t>(argc),
                         valueSummary(rt, receiver && receiver->isObject() ? *receiver : cur->thisObj).c_str(),
                         args.c_str());
        }
        if(funcVal.isObject()) {
            auto *callee = funcVal.requireObject();
            // typeId 一次虚调用判型（替代 dynamic_cast）：Function 走直写压帧，
            // NativeFunction 走免池同步快路径，其余回落通用 call
            if(callee && callee->typeId() == TypeId::Function) {
                auto *fn = static_cast<Function *>(callee);
                const FuncMeta *meta = fn->meta;
                if(debug_trace::call(atomText(rt, meta->name))) {
                    std::string args;
                    for(u64 i = 0; i < argc && i < 6; ++i) {
                        if(i != 0)
                            args += ", ";
                        args += valueSummary(rt, regs[argRegs[i]]);
                    }
                    std::fprintf(stderr, "[cial-call] %s argc=%zu receiver=%s args=[%s]\n",
                                 atomText(rt, meta->name).c_str(), static_cast<size_t>(argc),
                                 valueSummary(rt, receiver && receiver->isObject() ? *receiver : cur->thisObj).c_str(),
                                 args.c_str());
                }
                const Value traceReceiver = receiver && receiver->isObject() ? *receiver : cur->thisObj;
                const u64 traceSeq = execTraceCallEnter(meta, traceReceiver, argc, argRegs, regs, cur->chunk, pc);
                const u32 arity = meta->arity;
                const u32 argc32 = static_cast<u32>(argc);
                const bool needTail = argc32 > arity || meta->hasCollapse;
                // 压帧前取：调用者 this（调用点绑定）与函数的绑定 this（incontextof）
                const Value callerThis = cur->thisObj;
                Object *boundThis = fn->thisObj;
                // `obj.f(...)` 直接成员调用：TJS2 的属性读取产生 {f, obj} 闭包，
                // 调用点接收者即 objthis，优先于函数对象自身的绑定。缺了这一步
                // `this` 会回落到调用者的 this（KAG 的
                // `with (layer) .resetFrame()` 里裸名回调依赖 this == layer）。
                // `super.m()` 的接收者是基类对象，语义上仍是「在派生实例上调用
                // 基类方法」，实例身份由调用者 this 提供，不能替换。
                if(receiver && receiver->isObject() && !receiver->isNull()) {
                    auto *receiverObj = receiver->requireObject();
                    // 显式 incontextof 绑定的闭包被调用点接收者覆盖会丢失
                    // 原对象（KAG 的 tagHandlers 字典里保存的处理器闭包）。
                    // 仅当函数没有显式绑定时才采用调用点接收者。
                    if(!fn->thisObj && receiverObj->typeId() != TypeId::Class)
                        boundThis = receiverObj;
                }

                // 直写布局：%0 = 新分配基址，窗口整体在调用者上方（无槽位别名）
                allocCallFrame(fn->meta, dst, needTail ? argc : 0, /*argWindowDirect=*/true);
                dumpFunctionChunk(rt, fn->meta);
                CallFrame *nf = curFrame();
                nf->traceSeq = traceSeq;
                nf->actualArgc = argc32;
                Value *w = nf->regs();
                const u32 head = argc32 < arity ? argc32 : arity;
                for(u32 i = 0; i < head; ++i)
                    w[i] = regs[argRegs[i]];
                for(u32 i = head; i < arity; ++i)
                    w[i] = Value{}; // 缺位实参补 void（prologue TestVoid 守卫依赖）
                if(needTail) {
                    // 超额实参/collapse 声明：全部实参按调用序备份到窗口尾区
                    // （frameArg 读取源；CollapseArgs 写参数槽不丢原始值）
                    const u16 tail = meta->chunk->getRegCount();
                    for(u32 j = 0; j < argc32; ++j)
                        w[tail + j] = regs[argRegs[j]];
                }
                if(boundThis) {
                    if(callerThis.isObject() && boundThis == callerThis.asObject().unwrap()) {
                        // 顶层 chg_this 把全局函数绑定 this=GlobalObject：与调用者
                        // thisObj 同对象（全局函数调用的常态），thisData 直接沿用
                        // 调用者缓存，免每次调用对 GlobalObject 的必败 dynamic_cast
                        nf->inheritThisObj(callerThis, cur->thisData);
                    } else {
                        nf->setThisObj(Value{ boundThis });
                    }
                } else if(callerThis.isObject()) {
                    // TJS2 调用点绑定语义：clo.ObjThis 为空时 this 取调用者的 this；
                    // thisData 沿用调用者缓存（thisObj 同一对象的纯函数），免对
                    // GlobalObject 的必败 dynamic_cast（全局函数递归每次调用一次）
                    nf->inheritThisObj(callerThis, cur->thisData);
                } else {
                    nf->setThisObjNull();
                }
                // 交还主循环前同步调用者 pc（被调帧 Return 后从这继续）
                cur->pc = pc;
                return DispatchRet::Call;
            }

            // 原生同步调用：回调在本次 dispatch 内同步完成，帧/chunk/寄存器窗口
            // 均未变——返回 Continue 让主循环直接续内层取指（pc 已推进），免
            // FETCH_NEW_FRAME 全段重取（toBytecode 幂等检查、chunk/regs/ip 重取）。
            // 实参 placement new 到栈缓冲直传回调（免池压弹与 getArgs 中转）：
            // 实参对象的 GC 根仍在调用者寄存器槽（回调期间不被覆盖），栈副本
            // 无需注册；Value 具有非平凡构造/析构，禁止直接声明数组默认初始化
            // 全部 64 槽（每次调用 1KB 冗余流量），只构造实际数量并在回调后析构
            if(callee->typeId() == TypeId::NativeFunction) {
                auto *nativeFn = static_cast<NativeFunction *>(callee);
                const u64 nativeTraceSeq = execTraceNativeEnter(argc, argRegs, regs, cur->chunk, pc);
                constexpr u64 maxDirectArgs = 64;
                alignas(Value) unsigned char argBuf[maxDirectArgs * sizeof(Value)];
                auto *const localArgs = reinterpret_cast<Value *>(argBuf);
                const u64 n = argc < maxDirectArgs ? argc : maxDirectArgs;
                u64 built = 0;
                DEFER {
                    while(built > 0)
                        localArgs[--built].~Value();
                };
                for(; built < n; ++built)
                    new(argBuf + built * sizeof(Value)) Value(regs[argRegs[built]]);
                // 缺省参数：槽补 void 到 _arity（argCount 仍传实际 argc，
                // 回调对尾部 void 做 TestVoid 判缺省，与 callWithThis 池顶
                // [args..., void...] 布局等价）
                const u64 full =
                    static_cast<u64>(nativeFn->arity()) > argc ? static_cast<u64>(nativeFn->arity()) : argc;
                for(; built < full && built < maxDirectArgs; ++built)
                    new(argBuf + built * sizeof(Value)) Value();
                cur->pc = pc;
                const Value recv = receiver && !receiver->isVoid() ? *receiver : nativeFn->boundThis();
                const Value nativeResult = nativeFn->callDirect(*this, recv, n, localArgs);
                execTraceNativeReturn(nativeTraceSeq, nativeResult);
                regs[dst] = nativeResult;
                return DispatchRet::Continue;
            }
        }

        // 其余可调用对象（类对象 new/property 闭包/容器等，call 内压帧）：压栈 +
        // 虚 call 旧路径（压帧约定：池顶实参区与被调 %0.. 重合），主循环重取新帧。
        // 成员读取未命中返回 void 是 TJS2 的正常语义（脚本用 typeof 探测），
        // 直接调用 void 应按脚本异常报告，而不是裸 requireObject 触发 C++ TypeError。
        if(!funcVal.isObject() || funcVal.isNull()) {
            // 被调者为 void/null：直接打印真实的调用点（取调用指令起的行号，
            // 而不是帧 pc 的旧值）与当前帧局部变量，便于在真实游戏里定位
            // “哪个成员读成了 void 又被调用”。
            if(auto ipc = cur->chunk->instructionBefore(pc)) {
                if(auto loc = cur->chunk->lineAtBc(*ipc)) {
                    std::fprintf(stderr, "[cial-call] void call target at %s:%d:%d in %s\n",
                                 cur->chunk->sourceName().c_str(), loc->start().line + 1, loc->start().column + 1,
                                 cur->funcMeta ? atomText(rt, cur->funcMeta->name).c_str() : "<script>");
                }
            }
            if(cur->funcMeta) {
                for(const auto &local : cur->funcMeta->localVars) {
                    const auto regIndex = local.reg.index();
                    if(regIndex >= cur->chunk->getRegCount())
                        continue;
                    std::fprintf(stderr, "[cial-call]   local %s = %s\n", atomText(rt, local.identifier).c_str(),
                                 valueSummary(rt, regs[regIndex]).c_str());
                }
            }
            throw std::runtime_error("call target is not callable: " + std::string(funcVal.name()));
        }
        for(u64 i = 0; i < argc; ++i)
            push(regs[argRegs[i]]);
        cur->pc = pc;
        regs[func].requireObject()->call(*this, dst, argc);
        return DispatchRet::Call;
    }

    namespace {
        // 下标 → Array 的 0 基位置；负数从尾数（-1 = 末元素）；越界返回 npos
        constexpr size_t npos = static_cast<size_t>(-1);

        size_t arrayIndex(const i64 idx, const size_t n) {
            if(idx >= 0)
                return static_cast<u64>(idx) < n ? static_cast<size_t>(idx) : npos;
            const auto u = static_cast<u64>(-idx);
            return u <= n && u > 0 ? n - static_cast<size_t>(u) : npos;
        }
    } // namespace

    // 本帧实际实参读取：超额调用（argCount > arity）时全部实参由
    // Function::call 按调用顺序复制在窗口顶部保留区 regCount..；
    // 未超额时 %0..%actualArgc-1 即实参（与池顶重合）
    static Value frameArg(const CallFrame *cur, const Value *regs, const u32 i) {
        // collapse 声明的帧：Function::call 已把全部实参按调用序备份到尾区
        // （CollapseArgs 会覆盖参数槽，原始值只在尾区）
        if(cur->funcMeta && cur->funcMeta->hasCollapse)
            return regs[cur->chunk->getRegCount() + i];
        if(cur->actualArgc > cur->funcMeta->arity)
            return regs[cur->chunk->getRegCount() + i];
        return regs[i];
    }

    // 省略透传调用（旧版 argc=-1，TJS `f(...)`）：把本帧实际实参
    // %0..%actualArgc-1 原样转发。压池可能迁移寄存器窗口，先拷贝再压
    DISPATCH_OP_METHOD(CallOmit) {
        const u16 r1 = read<u16>(ip, pc); // dst
        const u16 r2 = read<u16>(ip, pc); // func
        const u32 argc = cur->actualArgc;
        Vec<Value> args{};
        args.reserve(argc);
        for(u32 i = 0; i < argc; ++i)
            args.push_back(frameArg(cur, regs, i));
        // 被调者与实参都在压池前取值：push 扩池会迁移寄存器窗口使 regs 悬空
        const Value callee = regs[r2];
        if(!callee.isObject() || callee.isNull()) {
            // `f(...)` 的被调者不是可调用对象。给出比「非对象转对象」更可定位的
            // 消息：KAG 大量使用 `super.finalize(...)`/`orig(...)` 透传形态，
            // 这里取到 void 通常意味着成员本身不存在。
            throw std::runtime_error("call target is not callable in `f(...)`");
        }
        for(const auto &v : args)
            push(v);
        cur->pc = pc;
        callee.requireObject()->call(*this, r1, static_cast<size_t>(argc));
        return DispatchRet::Call;
    }

    // 展开调用（旧版 argc=-2，TJS `f(1, arr*, *)`）：entries 逐条
    // Normal/Expand(Array 元素)/UnnamedExpand(本帧 unnamed 实参) 收集后统一压池
    DISPATCH_OP_METHOD(CallExpand) {
        const u16 r1 = read<u16>(ip, pc); // dst
        const u16 r2 = read<u16>(ip, pc); // func
        const u64 unnamedBase = decodeUleb128(ip, pc, 10);
        const u64 count = decodeUleb128(ip, pc, 10);
        Vec<Value> args{};
        for(u64 k = 0; k < count; ++k) {
            const u8 type = ip[pc++]; // 1 字节 fatType（read<> 需 ≥2 字节）
            const u16 reg = read<u16>(ip, pc);
            switch(type) {
                case 0: // fatNormal
                    args.push_back(regs[reg]);
                    break;
                case 1: {
                    // fatExpand：展开 Array 元素
                    const auto &obj = regs[reg];
                    auto *arr = obj.isObject() ? dynamic_cast<Array *>(obj.asObject().unwrap()) : nullptr;
                    if(!arr)
                        throw std::runtime_error("expand call '*' expects an array");
                    for(auto &el : arr->elements)
                        args.push_back(el);
                    break;
                }
                default: {
                    // fatUnnamedExpand：本帧 unnamed 实参（%base..）
                    const u32 base = static_cast<u32>(unnamedBase);
                    for(u32 i = base; i < cur->actualArgc; ++i)
                        args.push_back(frameArg(cur, regs, i));
                    break;
                }
            }
        }
        // 被调者在压池前取值（同 CallOmit）
        const Value callee = regs[r2];
        for(const auto &v : args)
            push(v);
        cur->pc = pc;
        callee.requireObject()->call(*this, r1, args.size());
        return DispatchRet::Call;
    }

    // collapse 参数收拢（旧版 FuncDeclCollapseBase，TJS `function f(a, b*)`）：
    // 本帧实际实参 %base..%actualArgc-1 收拢成新 Array 写 dst；无超额实参时
    // 写空 Array（TJS2 无条件建 Array）
    DISPATCH_OP_METHOD(CollapseArgs) {
        const u16 r1 = read<u16>(ip, pc); // dst（TJS 位置 ra[-3-base]）
        const u64 base = decodeUleb128(ip, pc, 10);
        const u32 argc = cur->actualArgc;
        const size_t n = argc > base ? argc - base : 0;
        auto arr = rt.create<Array>(&rt, n);
        for(size_t i = 0; i < n; ++i)
            arr->elements[i] = frameArg(cur, regs, static_cast<u32>(base + i));
        regs[r1] = Value{ arr.get() };
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(TypeOfMember) {
        const u16 objReg = read<u16>(ip, pc);
        const u16 keyReg = read<u16>(ip, pc);
        const u16 dstReg = read<u16>(ip, pc);
        const Value object = regs[objReg];
        const Value key = regs[keyReg];
        Value value;
        // 整数成员名按 TJS2 的 PropGetByNum 语义先字符串化（小数键 "1.5" 也是
        // 合法成员名）。只有 Array 把它当下标；字典/对象仍按字符串键查成员。
        // 这里曾对任何整数键都要求 Array，`typeof dict[1]` 直接抛裸异常。
        if(object.isObject() && key.isInteger()) {
            if(auto *array = dynamic_cast<Array *>(object.requireObject())) {
                const size_t pos = arrayIndex(key.asInteger().unwrap(), array->elements.size());
                if(pos == npos) {
                    regs[dstReg] = Value{ String{ "undefined" } };
                    return DispatchRet::Continue;
                }
                value = array->elements[pos];
                typeOfValue(value, regs[dstReg]);
                return DispatchRet::Continue;
            }
            // 非数组：落到下面的字符串键路径（key 已整数，toString 必成功）。
        }
        {
            // 键可能是 Real 等非字符串类型；按 TJS2 先做字符串化再查成员。
            Value keyText = key;
            if(!keyText.isString()) {
                if(const auto r = keyText.toString(); r.isFailed())
                    throw r.getErr();
            }
            const Atom atom = rt.atomTable.intern(*keyText.asString().unwrap());
            if(object.isObject()) {
                if(auto *dict = dynamic_cast<Dictionary *>(object.requireObject()); dict && !dict->isClassObject) {
                    // 与 GetIndex 的键槽读取一致：缺失的 "save" 等键不能被
                    // Dictionary 类的静态方法误判为存在，否则 postfix-if
                    // 守卫会放行，随后的嵌套 SetIndex 收到 void receiver。
                    if(const auto it = dict->members.find(atom); it != dict->members.end())
                        typeOfValue(it->second, regs[dstReg]);
                    else
                        regs[dstReg] = Value{ String{ "undefined" } };
                    return DispatchRet::Continue;
                }
            }
            const auto member = context.findNativeMember(ValueToNativeTypeKey::getId(object), atom);
            bool exists = !object.isObject() || object.requireObject()->hasProp(atom);
            if(!exists && object.requireObject()->typeId() == TypeId::Class) {
                auto *klass = static_cast<ClassObject *>(object.requireObject());
                exists = findClassMethod(*this, klass->meta, atom) != nullptr ||
                    findClassBase(*this, klass->meta, atom) != nullptr;
            }
            if(!exists && !member.method && !member.getter && !member.accessor.getter) {
                regs[dstReg] = Value{ String{ "undefined" } };
                return DispatchRet::Continue;
            }
            propGetMember(*this, cur, object, atom, value, pc);
        }
        typeOfValue(value, regs[dstReg]);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(GProp) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u16 r2 = read<u16>(ip, pc); // member
        const u16 r3 = read<u16>(ip, pc); // dst
        const auto &val = regs[r1];
        // 整数成员名（旧版 PropGetByNum）在 TJS2 里先字符串化再走通用
        // PropGet，数组下标只是 Array::PropGet 的实现细节。这里曾把整数键
        // 硬编码为数组下标，字典/对象的 `dict[1]` 直接抛裸异常。
        if(regs[r2].isInteger()) {
            if(auto *arr = val.isObject() ? dynamic_cast<Array *>(val.asObject().unwrap()) : nullptr) {
                // TJS2 ARRAY_GET_VAL（tjsArray.cpp:1383-1390）：读越界得到 void，
                // 不抛异常。KAG 用 `arr[i]` 做存在性探测，依赖该语义。
                const auto i = regs[r2].asInteger().unwrap();
                const size_t pos = arrayIndex(i, arr->elements.size());
                regs[r3] = pos == npos ? Value{} : arr->elements[pos];
                return DispatchRet::Continue;
            }
            if(!val.isObject()) {
                // 非对象值的整数成员名没有可查的类型表，按缺失处理。
                regs[r3] = Value{};
                return DispatchRet::Continue;
            }
            // 非数组对象：落到字符串键路径。
        }
        if(!regs[r2].isString()) {
            if(const auto r = regs[r2].toString(); r.isFailed())
                throw r.getErr();
        }
        const String &name = *regs[r2].asString().unwrap();
        propGetMember(*this, cur, val, rt.atomTable.intern(name), regs[r3], pc);
        if(debug_trace::member(name.toStdStr()))
            std::fprintf(stderr, "[cial-member] get prop.%s obj=%s -> %s\n", name.toStdStr().c_str(),
                         valueSummary(rt, val).c_str(), valueSummary(rt, regs[r3]).c_str());
        return DispatchRet::Continue;
    }

    // 成员名编译期 Atom 直引（同 GProp，跳过名字寄存器与 dispatch 再 intern）
    const VMState::NativeMemberCache &VMState::nativeMember(NativeTypeKey type, Atom atom, u64 site) {
        auto &entry = _nativeCache[(site ^ atom.v ^ type.hash()) % 64];
        const u64 revision = context.nativeRevision();
        if(entry.type != type || entry.atom != atom || entry.revision != revision) {
            const auto member = context.findNativeMember(type, atom);
            entry = { type, atom, revision, member.method, member.getter, member.accessor };
        }
        return entry;
    }

    DISPATCH_OP_METHOD(GMethodC) {
        const u16 obj = read<u16>(ip, pc);
        const Atom atom{ read<u32>(ip, pc) };
        const u16 dst = read<u16>(ip, pc);
        const u16 receiver = read<u16>(ip, pc);
        // 只读引用替代栈拷贝：native 判定/propGetMember 均不修改源槽
        const Value &value = regs[obj];
        {
            const auto &entry = nativeMember(ValueToNativeTypeKey::getId(value), atom, pc);
            if(entry.method && !entry.getter && !entry.accessor.getter) {
                regs[receiver] = value;
                regs[dst] = Value{ entry.method };
                return DispatchRet::Continue;
            }
        }
        // 非原生成员（脚本方法/property 闭包/getter 结果）：接收者仍是
        // 被读取的对象。此前这里写 void，导致调用时 this 回落到调用者的
        // this（KAG 的 `orig = this.diffOrigLoadImages; orig(...)` 与
        // with(...) 里的方法调用都依赖 this == 原对象）。
        // `super.m()` 读的是基类对象上的成员：基类对象只是词法查找基座，
        // 不是 this，保持 void 让实例身份来自调用者。
        if(!value.isObject() || value.requireObject()->typeId() != TypeId::Class)
            regs[receiver] = value;
        else
            regs[receiver] = Value{};
        propGetMember(*this, cur, value, atom, regs[dst], pc);
        if(debug_trace::member(atomText(rt, atom)))
            std::fprintf(stderr, "[cial-member] get method.%s obj=%s -> %s\n", atomText(rt, atom).c_str(),
                         valueSummary(rt, value).c_str(), valueSummary(rt, regs[dst]).c_str());
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(GPropC) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u32 atomV = read<u32>(ip, pc); // 成员名 Atom
        const u16 r3 = read<u16>(ip, pc); // dst
        propGetMember(*this, cur, regs[r1], Atom{ atomV }, regs[r3], pc);
        if(debug_trace::member(atomText(rt, Atom{ atomV }))) {
            std::fprintf(stderr, "[cial-member] get member.%s obj=%s -> %s\n", atomText(rt, Atom{ atomV }).c_str(),
                         valueSummary(rt, regs[r1]).c_str(), valueSummary(rt, regs[r3]).c_str());
        }
        if(traceDispatchEnabled()) {
            const Atom a{ atomV };
            std::fprintf(stderr, "[cial-trace] member-get %s obj=%s -> %s\n", atomText(rt, a).c_str(),
                         valueSummary(rt, regs[r1]).c_str(), valueSummary(rt, regs[r3]).c_str());
        }
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(DProp) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u16 r2 = read<u16>(ip, pc); // member
        const u16 r3 = read<u16>(ip, pc); // src
        const auto &objVal = regs[r1];
        // 整数成员名（旧版 PropSetByNum）：同 GProp，先字符串化，只有 Array
        // 把它当写下标（越界自动扩展补 void）；字典按字符串键写入。
        if(regs[r2].isInteger()) {
            if(auto *arr = objVal.isObject() ? dynamic_cast<Array *>(objVal.asObject().unwrap()) : nullptr) {
                const auto i = regs[r2].asInteger().unwrap();
                if(i >= 0) {
                    const auto u = static_cast<u64>(i);
                    if(u >= arr->elements.size())
                        arr->elements.resize(static_cast<size_t>(u) + 1);
                    arr->elements[static_cast<size_t>(u)] = regs[r3];
                } else {
                    const auto u = static_cast<u64>(-i);
                    if(u == 0 || u > arr->elements.size())
                        throw std::runtime_error("array index out of range");
                    arr->elements[arr->elements.size() - static_cast<size_t>(u)] = regs[r3];
                }
                return DispatchRet::Continue;
            }
            if(!objVal.isObject())
                throw std::runtime_error("dprop obj is not object");
        }
        if(!regs[r2].isString()) {
            if(const auto r = regs[r2].toString(); r.isFailed())
                throw r.getErr();
        }
        const String &name = *regs[r2].asString().unwrap();
        if(debug_trace::member(name.toStdStr()))
            std::fprintf(stderr, "[cial-member] set prop.%s obj=%s = %s\n", name.toStdStr().c_str(),
                         valueSummary(rt, objVal).c_str(), valueSummary(rt, regs[r3]).c_str());
        if(propSetMember(*this, objVal, rt.atomTable.intern(name), regs[r3], pc)) {
            cur->pc = pc;
            return DispatchRet::Call;
        }
        return DispatchRet::Continue;
    }

    // 成员名编译期 Atom 直引（同 DProp，跳过名字寄存器与 dispatch 再 intern）
    DISPATCH_OP_METHOD(DPropC) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u32 atomV = read<u32>(ip, pc); // 成员名 Atom
        const u16 r3 = read<u16>(ip, pc); // src
        if(debug_trace::member(atomText(rt, Atom{ atomV })))
            std::fprintf(stderr, "[cial-member] set member.%s obj=%s = %s\n", atomText(rt, Atom{ atomV }).c_str(),
                         valueSummary(rt, regs[r1]).c_str(), valueSummary(rt, regs[r3]).c_str());
        if(propSetMember(*this, regs[r1], Atom{ atomV }, regs[r3], pc)) {
            cur->pc = pc;
            return DispatchRet::Call;
        }
        return DispatchRet::Continue;
    }

    // &obj.member = v：写槽位本体，绕过 setter（旧版 SPDS）——& 作赋值左值，
    // 用于注册/覆盖 property 引用成员
    DISPATCH_OP_METHOD(DPropRaw) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u16 r2 = read<u16>(ip, pc); // member
        const u16 r3 = read<u16>(ip, pc); // src
        const auto &objVal = regs[r1];
        if(!objVal.isObject()) {
            throw std::runtime_error("'&' operand is not an object");
        }
        if(regs[r2].isInteger()) {
            // 整数成员名：数组下标写（越界扩展补 void）
            auto *arr = dynamic_cast<Array *>(objVal.asObject().unwrap());
            if(!arr)
                throw std::runtime_error("integer member access expects an array");
            const auto i = regs[r2].asInteger().unwrap();
            if(i >= 0) {
                const auto u = static_cast<u64>(i);
                if(u >= arr->elements.size())
                    arr->elements.resize(static_cast<size_t>(u) + 1);
                arr->elements[static_cast<size_t>(u)] = regs[r3];
            } else {
                const auto u = static_cast<u64>(-i);
                if(u == 0 || u > arr->elements.size())
                    throw std::runtime_error("array index out of range");
                arr->elements[arr->elements.size() - static_cast<size_t>(u)] = regs[r3];
            }
            return DispatchRet::Continue;
        }
        const String &name = *regs[r2].asString().unwrap();
        objVal.requireObject()->setProp(rt.atomTable.intern(name), regs[r3]);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(DPropRawC) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u32 atomV = read<u32>(ip, pc); // 成员名 Atom
        const u16 r3 = read<u16>(ip, pc); // src
        const auto &objVal = regs[r1];
        if(!objVal.isObject()) {
            throw std::runtime_error("'&' operand is not an object");
        }
        objVal.requireObject()->setProp(Atom{ atomV }, regs[r3]);
        return DispatchRet::Continue;
    }

    // delete obj.member：删除成员，dst 写入是否删除成功（bool，TJS2 DeleteMember 语义）
    DISPATCH_OP_METHOD(DelProp) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u16 r2 = read<u16>(ip, pc); // member
        const u16 r3 = read<u16>(ip, pc); // dst
        const auto &objVal = regs[r1];
        if(!objVal.isObject()) {
            regs[r3] = Value{ Integer{ false } };
            return DispatchRet::Continue;
        }
        // 动态成员名与 g_prop/d_prop 一致：键先转字符串再 intern。
        // KAG 的 `delete allActions[target]` 用图层对象作字典键，读取路径
        // 已在 GetIndex/GProp 做转换，删除路径曾直接 asString 抛
        // "Invalid type get as String"。
        Value key = regs[r2];
        if(key.isVoid()) {
            regs[r3] = Value{ Integer{ false } };
            return DispatchRet::Continue;
        }
        if(const auto converted = key.toString(); converted.isFailed())
            throw converted.getErr();
        const Atom atom = rt.atomTable.intern(*key.asString().unwrap());
        regs[r3] = Value{ Integer{ objVal.requireObject()->delProp(atom) } };
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(DelPropC) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u32 atomV = read<u32>(ip, pc); // 成员名 Atom
        const u16 r3 = read<u16>(ip, pc); // dst
        const auto &objVal = regs[r1];
        if(!objVal.isObject()) {
            regs[r3] = Value{ Integer{ false } };
            return DispatchRet::Continue;
        }
        regs[r3] = Value{ Integer{ objVal.requireObject()->delProp(Atom{ atomV }) } };
        return DispatchRet::Continue;
    }

    // &obj.member：取成员本体（旧版 GPDS）——property 不触发 getter，直接得到
    // Property 对象；普通成员与 GProp 等价
    DISPATCH_OP_METHOD(GPropRaw) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u16 r2 = read<u16>(ip, pc); // member
        const u16 r3 = read<u16>(ip, pc); // dst
        const auto &val = regs[r1];
        if(regs[r2].isInteger()) {
            // 整数成员名：数组下标读
            auto *arr = val.isObject() ? dynamic_cast<Array *>(val.asObject().unwrap()) : nullptr;
            if(!arr)
                throw std::runtime_error("integer member access expects an array");
            // 同 TJS2 ARRAY_GET_VAL：越界读为 void。
            const size_t pos = arrayIndex(regs[r2].asInteger().unwrap(), arr->elements.size());
            regs[r3] = pos == npos ? Value{} : arr->elements[pos];
            return DispatchRet::Continue;
        }
        const String &name = *regs[r2].asString().unwrap();
        if(!val.isObject()) {
            throw std::runtime_error("'&' operand is not an object");
        }
        regs[r3] = val.requireObject()->getProp(rt.atomTable.intern(name));
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(GPropRawC) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u32 atomV = read<u32>(ip, pc); // 成员名 Atom
        const u16 r3 = read<u16>(ip, pc); // dst
        const auto &val = regs[r1];
        if(!val.isObject()) {
            throw std::runtime_error("'&' operand is not an object");
        }
        regs[r3] = val.requireObject()->getProp(Atom{ atomV });
        return DispatchRet::Continue;
    }

    // &identifier：取 this/global 槽位本体（旧版 GPDS 的符号形态）——
    // 不触发 getter；getThis 内置 thisData→closure→global 的查找
    DISPATCH_OP_METHOD(GRefRaw) {
        const u32 atom = read<u32>(ip, pc);
        const u16 r1 = read<u16>(ip, pc);
        regs[r1] = getThis({ atom });
        return DispatchRet::Continue;
    }

    // *p：强制属性访问读（旧版 GETP）——Property 调 getter（invokeGet 内嵌套 run
    // 同步完成）；非 Property 按 TJS2 语义报错
    DISPATCH_OP_METHOD(DerefGet) {
        const u16 r1 = read<u16>(ip, pc); // prop
        const u16 r2 = read<u16>(ip, pc); // dst
        const auto &propVal = regs[r1];
        if(!propVal.isObject() || propVal.isNull()) {
            throw std::runtime_error("'*' operand is not a property");
        }
        auto *prop = propVal.requireObject()->typeId() == TypeId::Property
            ? static_cast<Property *>(propVal.asObject().unwrap())
            : nullptr;
        if(!prop) {
            throw std::runtime_error("'*' operand is not a property");
        }
        cur->pc = pc;
        regs[r2] = prop->invokeGet(*this);
        return DispatchRet::Continue;
    }

    // *p = v：强制属性访问写（旧版 SETP）——Property 调 setter；invokeSet 只压帧
    // 不执行，与 DGlobal 同款：检测栈变化后交还主循环（DispatchRet::Call）
    DISPATCH_OP_METHOD(DerefSet) {
        const u16 r1 = read<u16>(ip, pc); // prop
        const u16 r2 = read<u16>(ip, pc); // src
        const auto &propVal = regs[r1];
        if(!propVal.isObject() || propVal.isNull()) {
            throw std::runtime_error("'*' operand is not a property");
        }
        auto *prop = propVal.requireObject()->typeId() == TypeId::Property
            ? static_cast<Property *>(propVal.asObject().unwrap())
            : nullptr;
        if(!prop) {
            throw std::runtime_error("'*' operand is not a property");
        }
        const size_t top = _stackTop;
        prop->invokeSet(*this, regs[r2]);
        if(_stackTop != top) {
            cur->pc = pc;
            return DispatchRet::Call;
        }
        return DispatchRet::Continue;
    }

    // [a, b, ...]：分配 count 长度的新 Array（元素 void，随后逐个 SetIndex 填充）
    DISPATCH_OP_METHOD(NewArray) {
        const u16 r1 = read<u16>(ip, pc);
        const i64 count = decodeSleb128(ip, pc, 10);
        regs[r1] = Value{ rt.create<Array>(&rt, static_cast<size_t>(count < 0 ? 0 : count)).get() };
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(NewDict) {
        const u16 r1 = read<u16>(ip, pc);
        regs[r1] = Value{ rt.create<Dictionary>().get() };
        return DispatchRet::Continue;
    }

    // a[i] 读：数组整数下标（负=从尾，越界报脚本异常）、字典键（字符串化）、
    // 字符串按 UTF-16 码元下标访问（负数/大于长度抛错，等于长度为空串）；其余对象按成员名访问
    DISPATCH_OP_METHOD(GetIndex) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u16 r2 = read<u16>(ip, pc); // idx
        const u16 r3 = read<u16>(ip, pc); // dst
        const Value &obj = regs[r1];
        const Value &idx = regs[r2];
        if(obj.isObject()) {
            if(auto *arr = dynamic_cast<Array *>(obj.asObject().unwrap())) {
                const auto i = idx.isVoid() ? 0 : idx.asInteger().unwrap();
                const size_t pos = arrayIndex(i, arr->elements.size());
                // TJS2 ARRAY_GET_VAL（tjsArray.cpp:1383-1390）：越界读为 void。
                // KAG 用 `arr[i]` 探测尾部，依赖它而不是比较 count。
                regs[r3] = pos == npos ? Value{} : arr->elements[pos];
                return DispatchRet::Continue;
            }
            if(auto *dict = dynamic_cast<Dictionary *>(obj.asObject().unwrap())) {
                Value key = idx;
                if(key.isVoid()) {
                    throw std::runtime_error("dictionary key is void");
                }
                if(const auto r = key.toString(); r.isFailed()) {
                    throw std::runtime_error("dictionary key must be convertible to string");
                }
                const Atom atom = rt.atomTable.intern(*key.asString().unwrap());
                // TJS2 的字典下标读取未命中时返回 void（archive_exists[name] 等
                // 存在性探测依赖它），不缺省抛异常。
                if(const auto it = dict->members.find(atom); it != dict->members.end())
                    regs[r3] = it->second;
                else
                    regs[r3] = Value{};
                return DispatchRet::Continue;
            }
            // 其余对象：成员名访问。必须走与 obj.member 相同的解析，
            // 否则类 property（getter）与原生成员表都会被绕过：
            // KAG 的 EnvGraphicLayer 用 `target["left"] = v` 驱动移动动画，
            // 直接 getProp 会取回 Property 对象本体而不是 getter 结果。
            Value key = idx;
            if(const auto r = key.toString(); r.isFailed()) {
                throw std::runtime_error("index must be convertible to string");
            }
            const Atom atom = rt.atomTable.intern(*key.asString().unwrap());
            propGetMember(*this, cur, obj, atom, regs[r3], pc);
            return DispatchRet::Continue;
        }
        if(obj.isString()) {
            const String *str = obj.asString().unwrap();
            const auto i = idx.isVoid() ? 0 : idx.asInteger().unwrap();
            const auto units = Common::toUtf16({ str->getData(), str->length() });
            const auto n = static_cast<i64>(units.size());
            if(i < 0 || i > n)
                throw std::runtime_error("string index out of range");
            regs[r3] =
                Value{ String{ Common::fromUtf16(std::u16string_view(units).substr(static_cast<size_t>(i), 1)) } };
            return DispatchRet::Continue;
        }
        throw std::runtime_error(fmt::format("value is not indexable: {} ({})", obj.name(), obj));
    }

    // a[i] = v 写：数组越界自动扩展补 void（TJS2 行为）；负下标从尾；
    // 字典键写入；其余对象按成员名写入
    DISPATCH_OP_METHOD(SetIndex) {
        const u16 r1 = read<u16>(ip, pc); // obj
        const u16 r2 = read<u16>(ip, pc); // idx
        const u16 r3 = read<u16>(ip, pc); // src
        const Value &obj = regs[r1];
        const Value &idx = regs[r2];
        if(!obj.isObject()) {
            throw std::runtime_error(fmt::format("value is not indexable: {} ({})", obj.name(), obj));
        }
        if(auto *arr = dynamic_cast<Array *>(obj.asObject().unwrap())) {
            const auto i = idx.isVoid() ? 0 : idx.asInteger().unwrap();
            if(i >= 0) {
                const auto u = static_cast<u64>(i);
                if(u >= arr->elements.size())
                    arr->elements.resize(static_cast<size_t>(u) + 1);
                arr->elements[static_cast<size_t>(u)] = regs[r3];
                return DispatchRet::Continue;
            }
            const auto u = static_cast<u64>(-i);
            if(u == 0 || u > arr->elements.size())
                throw std::runtime_error("array index out of range");
            arr->elements[arr->elements.size() - static_cast<size_t>(u)] = regs[r3];
            return DispatchRet::Continue;
        }
        Value key = idx;
        if(key.isVoid()) {
            throw std::runtime_error("index is void");
        }
        if(const auto r = key.toString(); r.isFailed()) {
            throw std::runtime_error("index must be convertible to string");
        }
        const Atom atom = rt.atomTable.intern(*key.asString().unwrap());
        // 与 obj.member = v 同路径：槽位是类 property 时调 setter，
        // 而不是把值直接写进原生基类（KAG 的 target["left"] = v 动画依赖它）。
        if(propSetMember(*this, obj, atom, regs[r3], pc)) {
            cur->pc = pc;
            return DispatchRet::Call;
        }
        return DispatchRet::Continue;
    }

    // with(obj)：压入 with 上下文栈（裸词链 .member 的查找基座）；
    // 对象挂 Runtime handle 保 GC，帧释放/异常 unwind 时随帧截断
    DISPATCH_OP_METHOD(WithPush) {
        const u16 r1 = read<u16>(ip, pc);
        // TJS2 的 with 接受任意表达式；非对象（void/null）时这段 with 体
        // 只是没有附加查找基座，不应中断脚本。压 nullptr 占位保持
        // WithPop 与帧 withDepth 的配对（KAG 的
        // `with (未创建的全局) { ... }` 依赖该容错）。
        if(!regs[r1].isObject()) {
            withStack.push_back(nullptr);
            return DispatchRet::Continue;
        }
        auto *obj = regs[r1].requireObject();
        if(!obj) {
            withStack.push_back(nullptr);
            return DispatchRet::Continue;
        }
        rt.addHandleVal(obj);
        withStack.push_back(obj);
        return DispatchRet::Continue;
    }

    DISPATCH_OP_METHOD(WithPop) {
        if(!withStack.empty()) {
            if(withStack.back())
                rt.removeHandleVal(withStack.back());
            withStack.pop_back();
        }
        return DispatchRet::Continue;
    }

    // 裸词链基座 .member：取 with 栈顶对象；空栈（无 with 包裹）得 global——
    // TJS2 顶层裸词链语义（语料 test_with 的 .gvarl = 7 写全局）
    DISPATCH_OP_METHOD(GetWith) {
        const u16 r1 = read<u16>(ip, pc);
        // 跳过 WithPush 为 void/null 表达式压入的占位（内层 with 无基座时
        // 裸词链仍应看到外层 with 的对象）；全空时按 TJS2 顶层语义落到 global。
        for(auto it = withStack.rbegin(); it != withStack.rend(); ++it) {
            if(*it) {
                regs[r1] = Value{ *it };
                return DispatchRet::Continue;
            }
        }
        // 没有 with 基座时，TJS2 的 `.member` 等价于 `this.member`：
        // 顶层 this 就是 global，函数/eval 里则是调用接收者。KAG 的
        // `e!` 求值（`with (this) .clipleft=...,.clipwidth=...;`）在逗号
        // 后半段正好走到这里，若回落到 global 就会把参数写到全局，图层
        // 尺寸/裁剪等参数全部丢失。
        CallFrame *frame = curFrame();
        if(frame && frame->thisObj.isObject() && !frame->thisObj.isNull()) {
            regs[r1] = frame->thisObj;
            return DispatchRet::Continue;
        }
        regs[r1] = Value{ context.global() };
        return DispatchRet::Continue;
    }

    // /pattern/flags 正则字面量：常量为 lexer 编码的 "pattern\nflags"（无 flags 时尾随 '\n'）
    // → RegExp 对象（构造时编译，非法模式抛脚本异常）
    DISPATCH_OP_METHOD(NewRegExp) {
        const u16 r1 = read<u16>(ip, pc);
        const u16 cIdx = read<u16>(ip, pc);
        const auto &constant = constants[cIdx];
        // 短串内联在 Value 内，不能借用 createValue 临时对象的字符串。
        const Value encodedValue = constant.createValue(&rt);
        const String &encoded = *encodedValue.asString().unwrap();
        const char *data = encoded.getData();
        const u32 len = encoded.length();
        u32 sep = 0;
        while(sep < len && data[sep] != '\n')
            ++sep;
        // 模式段 [0, sep) + flags 段 (sep, len)；无 flags 时空串
        const String pattern{ data, sep };
        const String flags{ sep + 1 < len ? data + sep + 1 : "", sep + 1 < len ? len - sep - 1 : 0 };
        regs[r1] = Value{ rt.create<RegExp>(&rt, pattern, flags).get() };
        return DispatchRet::Continue;
    }
} // namespace cial::vm
