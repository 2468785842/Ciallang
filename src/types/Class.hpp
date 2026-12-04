/*
 * Copyright (c) 2024/6/8 上午10:23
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

#include <map>
#include <ranges>

#include "Object.hpp"
#include "Value.hpp"
#include "vm/Constant.hpp"
#include "vm/VMState.hpp"

namespace cial {

    class ClassObject;
    FuncMeta *findClassMethod(vm::VMState &state, const ClassMeta *meta, Atom name);
    // 沿继承链查找类声明的 property（含 meta 自身），未声明返回 nullptr。
    PropMeta *findClassProperty(vm::VMState &state, const ClassMeta *meta, Atom name);
    bool classDeclaresField(vm::VMState &state, const ClassMeta *meta, Atom name);
    ClassObject *findClassBase(vm::VMState &state, const ClassMeta *meta, Atom name);

    class ClassObject : public Object {
    public:
        ClassMeta *meta;

        explicit ClassObject(ClassMeta *classMeta, Runtime *rt);

        void call(vm::VMState &vmState, u32 ret, size_t argCount) override;

        void markChildren() noexcept override {
            if(meta)
                meta->marked();
            for(auto &v : _props | std::views::values) {
                if(v.isObject() && !v.isNull()) {
                    v.asObject().value()->marked();
                }
            }
        }

        bool instanceOf(const Atom a) override { return a == Runtime::ATOM_CLASS; }

        static constexpr TypeId nativeTypeId = TypeId::Class;
        [[nodiscard]] TypeId typeId() const noexcept override { return TypeId::Class; }

        [[nodiscard]] FuncMeta *getFunc(const Atom a) const {
            const i64 i = this->meta->hasMember(a);
            if(i < 0)
                return nullptr;
            const auto v = this->meta->getMemberShape(i);
            const ClassFieldMeta fieldMeta = this->meta->getMember(i);

            if(v.isMethod) {
                return fieldMeta.funcMeta;
            }
            return nullptr;
        }

        void setProp(Atom a, const Value &v) override;

        Value getProp(Atom a) override;

        [[nodiscard]] bool hasProp(Atom a) const override;

        [[nodiscard]] bool delProp(Atom a) override;

        [[nodiscard]] const Map<Atom, Value> &props() const noexcept { return _props; }
        [[nodiscard]] u64 slotRevision() const noexcept { return _slotRevision; }

    protected:
        Runtime *_rt;
        Map<Atom, Value> _props{}; // static
        u64 _slotRevision{}; // 插入/删除使全局槽缓存失效，更新值不改变槽地址
    };

    class DataObject final : public Object {
    public:
        DataObject() = delete;

        explicit DataObject(vm::VMState *vmState, ClassObject *klass) :
            _vmState(vmState), _class(klass), _finalizeAtom(vmState->rt.wkAtoms.finalize) {}

        // GC 终结走保活队列，在 VM 安全点执行；显式 invalidate 保持同步调用。
        ~DataObject() noexcept override = default;

        [[nodiscard]] bool needsFinalization() const noexcept override;
        [[nodiscard]] bool canFinalizeIn(const vm::VMState &state) const noexcept override {
            return _vmState == &state;
        }
        void finalizeDeferred(vm::VMState &vmState) override;

        void call(vm::VMState &vmState, u32 ret, size_t argCount) override;

        [[nodiscard]] ClassObject *klass() const noexcept { return _class; }

        // A host-backed base contributes members without changing script
        // instance identity. The facet is a GC edge owned by this instance.
        void setNativeBase(Object *base) noexcept { _nativeBase = base; }
        [[nodiscard]] Object *nativeBase() const noexcept { return _nativeBase; }

        void markChildren() noexcept override {
            if(_class)
                _class->marked();
            if(_nativeBase)
                _nativeBase->marked();

            for(auto &v : _props | std::views::values) {
                if(v.isObject() && !v.isNull()) {
                    v.asObject().value()->marked();
                }
            }

            for(const auto &clazz : _superClass | std::views::values) {
                clazz->marked();
            }

            for(auto &v : _boundMethods | std::views::values) {
                if(v.isObject() && !v.isNull()) {
                    v.asObject().value()->marked();
                }
            }
        }

        bool instanceOf(const Atom a) override {
            return a == _class->meta->className || _superClass.contains(a) ||
                (_nativeBase && _nativeBase->instanceOf(a));
        }

        void setProp(Atom a, const Value &v) override;

        Value getProp(Atom a) override;

        [[nodiscard]] bool hasProp(Atom a) const override;

        [[nodiscard]] bool delProp(Atom a) override;

        void setSuperClass(const Atom a, ClassObject *clazz) {
            if(!_superClass.contains(a))
                _lastSuperClass = clazz;
            _superClass[a] = clazz;
        }

        ClassObject *getSuperClass(const Atom a) {
            if(const auto it = _superClass.find(a); it != _superClass.cend())
                return it->second;
            return nullptr;
        }

        [[nodiscard]] ClassObject *getSuperClass() const { return _lastSuperClass; }

        bool invalidate() override {
            if(!_isValid)
                return false;
            // 先复位，finalize 回调期间再次进入也不会重复执行
            _isValid = false;
            const Atom finalizeAtom = _vmState->context.rt().atomTable.intern("finalize"_str);
            // 没有 finalize 成员的类不能碰寄存器池：
            // 旧实现无条件 pushVoid(1) 却只在有 finalize 时 pop(1)，
            // GC sweep 批量析构时池指针会被逐个顶穿。
            // 沿基类链找真实 finalize：派生类没有自己的 finalize 时，TJS2 会
            // 执行继承实现（编译器补的空 finalize 不能遮蔽它）。
            if(FuncMeta *finalizeMeta = findClassMethod(*_vmState, _class->meta, finalizeAtom);
               finalizeMeta && !finalizeMeta->syntheticFinalizer) {
                const size_t abs = _vmState->getRegPoolTop() - _vmState->curFrame()->getSP();
                _vmState->pushVoid(1);
                Function finalizeFun{ finalizeMeta };
                finalizeFun.thisObj = this;
                finalizeFun.call(*_vmState, static_cast<u32>(abs), 0);
                _vmState->pop(1);
            }
            return true;
        }

        // 原生基类的失效晚于脚本 finalize：finalize 里仍会读 native 成员
        // （KAG 的 window.stopAction(this)），提前失效会让这些读取拿到
        // INVALIDOBJECT。VMState::Inv 在 finalize 帧退出后再调用这里。
        void invalidateNative() override {
            if(_nativeBase)
                _nativeBase->invalidate();
        }

        [[nodiscard]] bool isValid() const noexcept override {
            return _isValid && (!_nativeBase || _nativeBase->isValid());
        }

    private:
        bool _isValid{ true }; // 保留这个字段只是为了兼容性,我们不需要使用它, 主要是配合invalidate
        vm::VMState *_vmState; // 保留vm以便析构函数调用finalize方法, 兼容性
        ClassObject *_class{};
        Atom _finalizeAtom{};
        Map<Atom, Value> _props{};
        Map<Atom, ClassObject *> _superClass{};
        ClassObject *_lastSuperClass{};
        Object *_nativeBase{};
        // 绑定到本实例的类方法闭包缓存。每次读类方法都新建绑定闭包是最大的
        // GC 分配源（KAG 里每帧成千上万个短命 Function），缓存后同一实例对
        // 同一名字只建一次；类对象被写入时用 Runtime::classRevision 整体失效。
        Map<Atom, Value> _boundMethods{};
        u64 _boundRevision{ ~0ull };
    };

    class GlobalObject : public ClassObject {
    public:
        DataObject *proxy{};

        explicit GlobalObject(Runtime *rt) : ClassObject(nullptr, rt) {}

        // Global 判定优先于 Class（继承链上 Global ⊂ Class，dynamic_cast 语义等价）
        static constexpr TypeId nativeTypeId = TypeId::Global;
        [[nodiscard]] TypeId typeId() const noexcept override { return TypeId::Global; }

        void markChildren() noexcept override {
            ClassObject::markChildren();
            if(proxy)
                proxy->marked();
        }

        Value getProp(const Atom a) override {
            if(const auto it = _props.find(a); it != _props.end())
                return it->second;
            // TJS2 的属性读取未命中返回 void（PropHit 失败后 TJSDefaultPropGet 的
            // 结果），KAG 大量依赖 typeof global.x / global.x == void 做探测。
            return Value{};
        }

        // delete global.member（旧版 delete 裸标识符降糖到此）：
        // 命中返回是否删除了成员，未命中返回 false，由 DelPropC 写回表达式值。
        [[nodiscard]] bool delProp(const Atom a) override {
            const auto erased = _props.erase(a) != 0;
            if(erased)
                ++_slotRevision;
            return erased;
        }

        // 热路径只读访问:命中时零拷贝返回内部槽引用
        [[nodiscard]] const Value *findPropRef(const Atom a) const noexcept {
            if(const auto it = _props.find(a); it != _props.end())
                return &it->second;
            return nullptr;
        }
    };
} // namespace cial
