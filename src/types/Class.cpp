// Copyright (c) 2024/5/21 下午8:44
//
// /\  _` \   __          /\_ \  /\_ \
// \ \ \/\_\ /\_\     __  \//\ \ \//\ \      __      ___      __
//  \ \ \/_/_\/\ \  /'__`\  \ \ \  \ \ \   /'__`\  /' _ `\  /'_ `\
//   \ \ \L\ \\ \ \/\ \L\.\_ \_\ \_ \_\ \_/\ \L\.\_/\ \/\ \/\ \L\ \
//    \ \____/ \ \_\ \__/.\_\/\____\/\____\ \__/.\_\ \_\ \_\ \____ \
//     \/___/   \/_/\/__/\/_/\/____/\/____/\/__/\/_/\/_/\/_/\/___L\ \
//                                                            /\____
//                                                            \_/__/
//

#include "Class.hpp"

#include <fmt/format.h>
#include <unordered_set>

#include "Property.hpp"
#include "vm/VM.hpp"
#include "vm/VMState.hpp"

namespace cial {

    bool DataObject::needsFinalization() const noexcept {
        if(!_isValid || !_class || !_class->meta)
            return false;
        const auto idx = _class->meta->hasMember(_finalizeAtom);
        if(idx < 0 || !_class->meta->getMemberShape(idx).isMethod)
            return false;
        const auto *method = _class->meta->getMember(idx).funcMeta;
        return method && !method->syntheticFinalizer;
    }

    void DataObject::finalizeDeferred(vm::VMState &vmState) {
        if(!_isValid)
            return;
        _isValid = false; // 回调重入/显式 invalidate/复活均不重复终结
        const auto idx = _class->meta->hasMember(vmState.rt.atomTable.intern("finalize"_str));
        if(idx < 0)
            return;
        auto fn = vmState.rt.create<Function>(_class->meta->getMember(idx).funcMeta);
        fn->thisObj = this;
        VM vm{ &vmState };
        vm.callValue(Value{ fn.get() }, 0, nullptr);
    }

    FuncMeta *findClassMethod(vm::VMState &state, const ClassMeta *meta, Atom name) {
        std::unordered_set<const ClassMeta *> visited;
        auto find = [&](const ClassMeta *current, auto &self) -> FuncMeta * {
            if(!current || !visited.insert(current).second) return nullptr;
            const auto index = current->hasMember(name);
            if(index >= 0) {
                const auto shape = current->getMemberShape(index);
                return shape.isMethod && !shape.isStatic ? current->getMember(index).funcMeta : nullptr;
            }
            for(const Atom parent : current->extends | std::views::reverse) {
                if(!state.globalHas(parent)) continue;
                const Value base = state.global(parent);
                if(base.isObject() && !base.isNull()) {
                    if(auto *klass = dynamic_cast<ClassObject *>(base.requireObject())) {
                        if(auto *method = self(klass->meta, self)) return method;
                    }
                }
            }
            return nullptr;
        };
        return find(meta, find);
    }

    ClassObject::ClassObject(ClassMeta *classMeta, Runtime *rt) : meta(classMeta), _rt(rt) {}
    namespace {
        void invokeClassScript(FuncMeta *meta, DataObject *instance, vm::VMState &state,
                               size_t count = 0) {
            if(!meta) return;
            Vec<Value> args;
            if(count) {
                const auto *source = state.curFrame()->getArgs(count);
                args.assign(source, source + count);
            }
            auto function = state.rt.create<Function>(meta);
            function->thisObj = instance;
            VM vm{ &state };
            vm.callValue(Value{ function.get() }, count, args.data());
        }

        // 成员字段初始化（newClass 前半段，对构造器无依赖）：基类递归 + 当前类
        // 覆盖 + initDefaultVal 默认值脚本；未声明自定义构造函数时只执行字段初始化。
        void initClassFields(DataObject *dataObject, const ClassObject *clazz, vm::VMState &vmState) {
            // 1. 定义一个用于追踪已访问类的集合
            std::unordered_set<ClassObject *> visited;

            // 2. 定义递归初始化函数
            auto initRecursive = [&](ClassObject *currentClass, auto &self_ref) -> void {
                if(!currentClass || visited.contains(currentClass)) {
                    return; // 跳过空类或已初始化的类
                }

                // 先递归初始化当前类的所有基类 (Base classes first)
                for(Atom ext : currentClass->meta->extends) {
                    auto *parent = dynamic_cast<ClassObject *>(vmState.global(ext).asObject().unwrap());
                    if(parent) {
                        self_ref(parent, self_ref);
                    }
                }

                for(i64 i = 0; i < currentClass->meta->memberShapeMetas.size(); ++i) {
                    auto memberShapeMeta = currentClass->meta->getMemberShape(i);

                    if(memberShapeMeta.isProp) {
                        const ClassFieldMeta fieldMeta = currentClass->meta->getMember(i);
                        auto *propMeta = fieldMeta.propMeta;
                        auto propVal = vmState.rt.create<Property>(dataObject, propMeta);
                        dataObject->setProp(memberShapeMeta.name, Value{ propVal.get() });
                        continue;
                    }

                    if(memberShapeMeta.isVar) {
                        dataObject->setProp(memberShapeMeta.name, Value{});
                        // continue;
                    }
                }

                // 初始化当前类的默认属性
                assert(currentClass->meta->arity == 0);
                if(currentClass->meta->initDefaultVal) {
                    invokeClassScript(currentClass->meta->initDefaultVal, dataObject, vmState);
                }

                // 标记为已处理
                visited.insert(currentClass);
            };

            // 3. 执行流程
            // 首先，遍历当前类 clazz 的 extends 向量
            for(Atom ext : clazz->meta->extends) {
                auto *baseClass = dynamic_cast<ClassObject *>(vmState.global(ext).asObject().unwrap());
                initRecursive(baseClass, initRecursive);
            }

            // 最后，初始化当前类 (this/clazz) 的属性，确保覆盖基类的同名属性
            {

                for(i64 i = 0; i < clazz->meta->memberShapeMetas.size(); ++i) {
                    auto memberShapeMeta = clazz->meta->getMemberShape(i);

                    if(memberShapeMeta.isProp) {
                        const ClassFieldMeta fieldMeta = clazz->meta->getMember(i);
                        auto *propMeta = fieldMeta.propMeta;
                        auto propVal = vmState.rt.create<Property>(dataObject, propMeta);
                        dataObject->setProp(memberShapeMeta.name, Value{ propVal.get() });
                        continue;
                    }

                    if(memberShapeMeta.isVar) {
                        dataObject->setProp(memberShapeMeta.name, Value{});
                        // continue;
                    }
                }

                assert(clazz->meta->arity == 0);
                invokeClassScript(clazz->meta->initDefaultVal, dataObject, vmState);
            }
        }

        void newClass(DataObject *dataObject, const ClassObject *clazz, vm::VMState &vmState, const u32 ret,
                      const size_t argCount) {
            initClassFields(dataObject, clazz, vmState);

            invokeClassScript(clazz->meta->constructor, dataObject, vmState, argCount);
        }
    } // namespace

    /**
     * WARN: This runtime prioritizes behavioral compatibility over architectural elegance.
     */
    void ClassObject::call(vm::VMState &vmState, const u32 ret, const size_t argCount) {

        if(!meta)
            throw std::runtime_error("The current class cannot be initialized.");

        if(!meta->constructor) {
            // 注意：无构造器类的 new 在原版 TJS2 为未定义行为（无规范语义）。
            // 此处按参考实现实测行为对齐（对拍：仅成员字段初始化（递归含基类），
            // 基类构造器不执行，B.b 保持字段默认值），较旧实现直接报错更宽容，
            // 兼容依赖此形态的脚本；super 解析走 extends 兜底（Super dispatch 已有）
            const auto dataObject = vmState.rt.create<DataObject>(&vmState, this);
            initClassFields(dataObject.get(), this, vmState);
            vmState.pop(argCount);
            vmState.regRef(ret) = Value{ dataObject.get() };
            return;
        }

        // call super class constructor function?
        if(CallFrame *curFrame = vmState.curFrame(); curFrame->thisObj.isObject()) {
            if(auto *dataObject = dynamic_cast<DataObject *>(curFrame->thisObj.asObject().value())) {
                const auto *owner = curFrame->funcMeta && curFrame->funcMeta->ownerClass
                    ? curFrame->funcMeta->ownerClass : dataObject->klass()->meta;
                for(const auto &extName : owner->extends) {

                    if(extName == meta->constructor->name) {
                        invokeClassScript(meta->constructor, dataObject, vmState, argCount);
                        const Value extVal = vmState.global(extName);
                        assert(extVal.isObject());
                        auto *clazzObject = dynamic_cast<ClassObject *>(extVal.asObject().unwrap());
                        dataObject->setSuperClass(extName, clazzObject);
                        vmState.pop(argCount);
                        vmState.regRef(ret) = Value{ dataObject };
                        return;
                    }
                }
            }
        }

        const auto dataObject = vmState.rt.create<DataObject>(&vmState, this);
        newClass(dataObject.get(), this, vmState, ret, argCount);

        for(const Atom extName : meta->extends) {
            if(!dataObject->getSuperClass(extName)) {
                throw std::runtime_error("The super class is not initialized in the derived class constructor.");
            }
        }

        vmState.pop(argCount);
        vmState.regRef(ret) = Value{ dataObject.get() };
    }

    void ClassObject::setProp(const Atom a, const Value &v) {
        const auto [it, inserted] = _props.try_emplace(a, v);
        if(inserted)
            ++_slotRevision;
        else
            it->second = v;
    }

    Value ClassObject::getProp(const Atom a) {
        if(const auto it = _props.find(a); it != _props.end())
            return it->second;

        if(meta) {
            if(const i64 i = meta->hasMember(a); i > -1) {
                auto shape = meta->getMemberShape(i);
                if(!shape.isStatic && shape.isMethod) {
                    const auto fun = _rt->create<Function>(meta->getMember(i).funcMeta);
                    return Value{ fun.get() };
                }
            }
            // 构造器不在成员表（Parser 单独分离），但 super.<Ctor>() 形态需要访问：
            // 返回类对象本身（而非 Function），Call 时走 ClassObject::call 的
            // super 构造分支完成 setSuperClass——与全局 A() 直调同路径
            if(a == meta->className && meta->constructor) {
                return Value{ this };
            }
        }

        throw std::runtime_error("in class object Not found property");
    }

    bool ClassObject::hasProp(const Atom a) const {
        if(_props.contains(a)) return true;
        if(!meta) return false;
        const auto index = meta->hasMember(a);
        return (index >= 0 && meta->getMemberShape(index).isMethod) ||
               (a == meta->className && meta->constructor);
    }

    bool ClassObject::delProp(const Atom a) {
        if(!_props.erase(a))
            return false;
        ++_slotRevision;
        return true;
    }

    void DataObject::setProp(const Atom a, const Value &v) {
        if(!_props.contains(a) && _nativeBase && _nativeBase->hasProp(a)) {
            _nativeBase->setProp(a, v);
            return;
        }
        _props[a] = v;
    }

    // 仅删除实例自有成员；类定义的方法/属性不删（与 TJS2 delete 语义一致：
    // delete 只作用于对象自身添加的成员）
    bool DataObject::delProp(const Atom a) {
        if(_props.erase(a))
            return true;
        return _nativeBase && _nativeBase->delProp(a);
    }

    Value DataObject::getProp(const Atom a) {

        if(const auto it = _props.find(a); it != _props.end())
            return it->second;

        if(auto *meta = findClassMethod(*_vmState, _class->meta, a)) {
            const auto fun = _vmState->context.rt().create<Function>(meta);
            fun->thisObj = this;
            return Value{ fun.get() };
        }

        if(_nativeBase && _nativeBase->hasProp(a))
            return _nativeBase->getProp(a);

        throw std::runtime_error("in data object Not found property");
    }

    bool DataObject::hasProp(const Atom a) const {

        if(_props.contains(a))
            return true;

        if(findClassMethod(*_vmState, _class->meta, a)) return true;

        if(_nativeBase && _nativeBase->hasProp(a))
            return true;

        return false;
    }

    void DataObject::call(vm::VMState &vmState, const u32 ret, const size_t argCount) {
        throw std::runtime_error("Not implemented DataObject call");
    }

} // namespace cial
