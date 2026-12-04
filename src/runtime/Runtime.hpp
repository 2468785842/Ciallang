/*
 * Copyright (c) 2025/12/24 上午8:08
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

#include <algorithm>
#include <functional>
#include <ranges>
#include <utility>

#include "AtomTable.hpp"

#include "runtime/gc.hpp"

namespace cial {
    namespace inter {
        class IRGenerator;
    }
    struct FuncMeta;
    class Array;
    class Value;

    class MarkSweepHeader;

    template <typename T>
    class RootGuard;

    /**
     * GC 额外根的提供方。Runtime 自身只追踪 RootGuard 句柄，
     * 寄存器池/调用栈/全局对象等运行时根由 Context 注册提供。
     * 没有它，执行期任何一次 GC 都会把活对象当垃圾回收。
     */
    class MarkRootProvider {
    public:
        virtual ~MarkRootProvider() = default;

        virtual void collectMark() const = 0;
    };

    // 高频属性名：构造期驻留一次，热路径（Array::isCountAtom / RegExp 属性协议）
    // 直接比较 Atom，省去每次访问的 intern 哈希 + map 查找
    struct WellKnownAtoms {
        Atom count{};
        Atom length{};
        Atom finalize{};
        // RegExp 匹配状态属性（tjsRegExp.cpp 同名属性）
        Atom reMatches{}, reStart{}, reIndex{}, reLastIndex{}, reInput{};
        Atom reLastMatch{}, reLastParen{}, reLeftContext{}, reRightContext{};
        // RegExp.last 静态属性（tTJSNC_RegExp::LastRegExp）
        Atom reLast{};
    };

    class Runtime {
    public:
        static constexpr Atom ATOM_OBJECT{ 1 };
        static constexpr Atom ATOM_FUNCTION{ 2 };
        static constexpr Atom ATOM_CLASS{ 3 };
        // 内置容器的类名 Atom：instanceof（VM_CHKINS）按名字匹配（TJS2
        // TJSDefaultIsInstanceOf 沿原生类链），Array/Dictionary/RegExp 需常量可比
        static constexpr Atom ATOM_ARRAY{ 4 };
        static constexpr Atom ATOM_DICTIONARY{ 5 };
        static constexpr Atom ATOM_REGEXP{ 6 };
        static constexpr Atom ATOM_PROPERTY{ 7 };

        AtomTable atomTable = [] {
            AtomTable at{};
            at.intern("Object"_str); // ATOM_OBJECT
            at.intern("Function"_str); // ATOM_FUNCTION
            at.intern("Class"_str); // ATOM_CLASS
            at.intern("Array"_str); // ATOM_ARRAY
            at.intern("Dictionary"_str); // ATOM_DICTIONARY
            at.intern("RegExp"_str); // ATOM_REGEXP
            at.intern("Property"_str); // ATOM_PROPERTY
            return std::move(at);
        }();

        // 类成员写入的全局版本号：实例上缓存的"绑定到 this 的类方法闭包"用它
        // 失效（脚本可能给任何类的类对象补/改方法，改完所有实例的缓存都要重取）。
        u64 classRevision{ 0 };

        WellKnownAtoms wkAtoms = [this] {
            WellKnownAtoms w{};
            w.count = atomTable.intern("count"_str);
            w.length = atomTable.intern("length"_str);
            w.finalize = atomTable.intern("finalize"_str);
            w.reMatches = atomTable.intern("matches"_str);
            w.reStart = atomTable.intern("start"_str);
            w.reIndex = atomTable.intern("index"_str);
            w.reLastIndex = atomTable.intern("lastIndex"_str);
            w.reInput = atomTable.intern("input"_str);
            w.reLastMatch = atomTable.intern("lastMatch"_str);
            w.reLastParen = atomTable.intern("lastParen"_str);
            w.reLeftContext = atomTable.intern("leftContext"_str);
            w.reRightContext = atomTable.intern("rightContext"_str);
            w.reLast = atomTable.intern("last"_str);
            return w;
        }();

        MarkSweep markSweep{ 512 };

        std::vector<MarkSweepHeader *> handles{};

        // RegExp.last 静态属性（tTJSNC_RegExp::LastRegExp）：最近一次执行过
        // test/exec 的 RegExp 实例（失败也更新；match/replace 不更新）。
        // 持有 GC 对象的全局数据，接入下方 collectMark 标记
        MarkSweepHeader *lastRegExp{};

        // `func incontextof obj` 的宿主换绑钩子：Ciallang 不认识的宿主可调用
        // 对象（例如 krkr2 桥接的 HostObject）由注册方返回一个以 newThis 为
        // 接收者的新可调用对象；返回 nullptr 表示不支持（VmState 报类型错误）。
        // 用回调而不是在 Object 上加虚函数，是因为宿主桥接在独立库里编译，
        // 不应把宿主类型带进 VM 核心头。
        std::function<Object *(Object *callable, Object *newThis)> hostRebindHook{};

        // Array.assign 的显式复制入口：宿主数组保持外部身份，仅在 assign
        // 时复制元素到已被 VM 保活的目标。返回 false 表示源不是宿主数组。
        std::function<bool(Object *source, Array *destination)> hostArrayAssignHook{};
        // 宿主成员枚举用于显式容器 assign；回调值由目标容器立即保活，
        // 对象元素仍保留宿主包装身份。false 表示不支持该外部对象。
        using MemberVisitor = std::function<void(Atom, const Value &)>;
        std::function<bool(Object *source, const MemberVisitor &visit)> hostEnumMembersHook{};

        explicit Runtime() = default;
        ~Runtime() { markSweep.destroyObjects(); } // handles 等成员仍存活时析构原生闭包

        explicit Runtime(const u32 gcSize) noexcept : markSweep{ gcSize } {}

        // CIAL_GC_DUMP：关停前按脚本类名统计仍存活的对象，用来判断长跑里到底是
        // 哪类实例在滞留（动态类型名对没有源码可读的现场很重要）。
        void debugDumpLiveClasses(FILE *sink) const;

        // 安全点回收：只能在 VM 两次 run 之间调用（宿主执行脚本的入口），
        // 不能在分配路径里调用——VM 内部存在跨分配持有裸指针的代码段。
        void collectIfLowWatermark() {
            markSweep.collectIfLow([this] { collectAllMark(); });
        }

        [[nodiscard]] size_t freeNodes() const noexcept { return markSweep.freeNodes(); }

        void addHandleVal(MarkSweepHeader *);

        void removeHandleVal(const MarkSweepHeader *);

        void collectMark() const {
            for(auto *handle : handles) {
                if(handle)
                    handle->marked();
            }
            if(lastRegExp)
                lastRegExp->marked();
            for(auto *pending : markSweep.pendingFinalizers)
                pending->marked();
        }

        void addMarkRoot(const MarkRootProvider *provider) { _markRoots.push_back(provider); }

        void removeMarkRoot(const MarkRootProvider *provider) {
            if(const auto it = std::ranges::find(_markRoots, provider); it != _markRoots.end()) {
                _markRoots.erase(it);
            }
        }

        /** 标记全部根：RootGuard 句柄 + 注册进来的运行时根（寄存器池/调用栈/全局对象等） */
        void collectAllMark() const {
            collectMark();
            for(const auto *provider : _markRoots) {
                provider->collectMark();
            }
        }

    private:
        std::vector<const MarkRootProvider *> _markRoots{};

        template <typename T, typename... Args>
            requires std::is_base_of_v<MarkSweepHeader, T>
        T *allocate(Args &&...args) {
            static_assert(sizeof(T) <= NODE_SIZE, "GC NODE_SIZE too small for object type");

            MarkSweepHeader *node = markSweep._freeList;
            // _next 是“遍历整池对象”的链，载荷里的指针是“空闲链”。两者都要在
            // 构造前取出：构造会把节点内存整块覆盖。
            MarkSweepHeader *chain = node->_next;
            MarkSweepHeader *nextFree = MarkSweep::freeLink(node);
            --markSweep._freeNodes;
            T *newObj = new(node) T(std::forward<Args>(args)...);
            newObj->_next = chain;
            newObj->_marked = false;
            newObj->_isFree = false;
            if(newObj->needsFinalization())
                markSweep.registerFinalizable(newObj);

            markSweep._freeList = nextFree;
            return newObj;
        }

    public:
        // 返回句柄析构即摘根；不要从 create<T>().get() 借出裸指针后跨越下一次 GC 分配。
        // 长期持有对象应保留 RootGuard/Handle，或交给 MarkRootProvider 可遍历的对象图。
        template <typename T, typename... Args>
            requires std::is_base_of_v<MarkSweepHeader, T>
        RootGuard<T> create(Args &&...args) {
            if(markSweep._freeList == nullptr) {
                markSweep.findIdleNode([this] { collectAllMark(); });
            }

            return RootGuard<T>{ this, allocate<T>(std::forward<Args>(args)...) };
        }

    private:
        friend class inter::IRGenerator;

        size_t _compilationDepth{};
        Vec<MarkSweepHeader *> _compilationRoots;

        void beginCompilation() noexcept { ++_compilationDepth; }

        void endCompilation() noexcept {
            if(--_compilationDepth == 0) {
                for(auto *root : _compilationRoots)
                    removeHandleVal(root);
                _compilationRoots.clear();
            }
        }

        template <typename T, typename... Args>
            requires std::is_base_of_v<MarkSweepHeader, T>
        T *createCompilationObject(Args &&...args) {
            auto object = create<T>(std::forward<Args>(args)...);
            addHandleVal(object.get());
            try {
                _compilationRoots.push_back(object.get());
            } catch(...) {
                removeHandleVal(object.get());
                throw;
            }
            return object.get();
        }
    };

    template <typename T>
    class RootGuard {
        Runtime *_rt;
        T *_ptr;

    public:
        RootGuard(Runtime *rt, T *ptr) : _rt(rt), _ptr(ptr) {
            if(_ptr)
                _rt->addHandleVal(_ptr);
        }

        ~RootGuard() {
            if(_ptr)
                _rt->removeHandleVal(_ptr);
        }

        RootGuard(const RootGuard &other) : RootGuard(other._rt, other._ptr) {}

        RootGuard(RootGuard &&other) noexcept : _rt(other._rt), _ptr(std::exchange(other._ptr, nullptr)) {}

        RootGuard &operator=(const RootGuard &other) {
            if(this != &other) {
                RootGuard copy{ other };
                std::swap(_rt, copy._rt);
                std::swap(_ptr, copy._ptr);
            }
            return *this;
        }

        RootGuard &operator=(RootGuard &&other) noexcept {
            if(this != &other) {
                RootGuard moved{ std::move(other) };
                std::swap(_rt, moved._rt);
                std::swap(_ptr, moved._ptr);
            }
            return *this;
        }

        T *get() const { return _ptr; }
        T *operator->() const { return _ptr; }
    };

} // namespace cial
