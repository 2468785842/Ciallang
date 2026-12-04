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

#include <cstdio>
#include <fmt/format.h>
#include <unordered_set>

#include "Property.hpp"
#include "vm/DebugTrace.hpp"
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

    namespace {
        ClassObject *findClassBase(vm::VMState &state, const ClassMeta *meta, const Atom name,
                                   std::unordered_set<const ClassMeta *> &visited) {
            if(!meta || !visited.insert(meta).second)
                return nullptr;
            const auto basePc = state.curFrame() ? state.getPC() : 0;
            for(const Atom parent : meta->extends | std::views::reverse) {
                if(!state.globalHas(parent))
                    continue;
                // Class member lookup uses the same lazy base resolution as instance lookup.
                const Value base = state.resolveGlobalBase(parent, basePc);
                auto *klass =
                    base.isObject() && !base.isNull() ? dynamic_cast<ClassObject *>(base.requireObject()) : nullptr;
                if(!klass)
                    continue;
                if(klass->meta && klass->meta->className == name)
                    return klass;
                if(auto *ancestor = findClassBase(state, klass->meta, name, visited))
                    return ancestor;
            }
            return nullptr;
        }
    } // namespace

    ClassObject *findClassBase(vm::VMState &state, const ClassMeta *meta, const Atom name) {
        std::unordered_set<const ClassMeta *> visited;
        return findClassBase(state, meta, name, visited);
    }

    namespace {
        // 沿 extends 链遍历（与 findClassMethod 同口径，基类名可能是惰性 property）。
        template <typename Visitor>
        void walkClassChain(vm::VMState &state, const ClassMeta *meta, Visitor visit) {
            std::unordered_set<const ClassMeta *> visited;
            auto walk = [&](const ClassMeta *current, auto &self) -> bool {
                if(!current || !visited.insert(current).second)
                    return false;
                if(visit(current))
                    return true;
                for(const Atom parent : current->extends | std::views::reverse) {
                    if(!state.globalHas(parent))
                        continue;
                    const Value base = state.resolveGlobalBase(parent, state.curFrame() ? state.getPC() : 0);
                    if(base.isObject() && !base.isNull()) {
                        if(auto *klass = dynamic_cast<ClassObject *>(base.requireObject())) {
                            if(self(klass->meta, self))
                                return true;
                        }
                    }
                }
                return false;
            };
            walk(meta, walk);
        }
    } // namespace

    PropMeta *findClassProperty(vm::VMState &state, const ClassMeta *meta, const Atom name) {
        PropMeta *found = nullptr;
        walkClassChain(state, meta, [&](const ClassMeta *current) {
            const auto index = current->hasMember(name);
            if(index < 0)
                return false;
            const auto shape = current->getMemberShape(index);
            if(!shape.isProp)
                return false;
            found = current->getMember(index).propMeta;
            return true;
        });
        return found;
    }

    bool classDeclaresField(vm::VMState &state, const ClassMeta *meta, const Atom name) {
        bool declared = false;
        walkClassChain(state, meta, [&](const ClassMeta *current) {
            const auto index = current->hasMember(name);
            if(index < 0)
                return false;
            const auto shape = current->getMemberShape(index);
            if(!shape.isProp && !shape.isVar)
                return false;
            declared = true;
            return true;
        });
        return declared;
    }

    FuncMeta *findClassMethod(vm::VMState &state, const ClassMeta *meta, Atom name) {
        std::unordered_set<const ClassMeta *> visited;
        // 编译器为没有 finalize 的类补的空 finalize 只是占位，不能遮蔽基类的
        // 真实 finalize：KAG 的 KAGEnvSimpleLayer.finalize 通过
        // global.KAGEnvLayer.finalize() 调用继承实现来回收 targetLayer。
        FuncMeta *synthetic = nullptr;
        auto find = [&](const ClassMeta *current, auto &self) -> FuncMeta * {
            if(!current || !visited.insert(current).second)
                return nullptr;
            const auto index = current->hasMember(name);
            if(index >= 0) {
                const auto shape = current->getMemberShape(index);
                if(!shape.isMethod || shape.isStatic)
                    return nullptr; // 派生类的字段/静态成员遮蔽基类方法
                auto *method = current->getMember(index).funcMeta;
                if(!method->syntheticFinalizer)
                    return method;
                if(!synthetic)
                    synthetic = method;
            }
            for(const Atom parent : current->extends | std::views::reverse) {
                if(!state.globalHas(parent))
                    continue;
                // 基类名可能指向惰性 property，必须解引用 getter。
                const Value base = state.resolveGlobalBase(parent, state.curFrame() ? state.getPC() : 0);
                if(base.isObject() && !base.isNull()) {
                    if(auto *klass = dynamic_cast<ClassObject *>(base.requireObject())) {
                        if(auto *method = self(klass->meta, self))
                            return method;
                    }
                }
            }
            return nullptr;
        };
        if(auto *method = find(meta, find))
            return method;
        return synthetic;
    }

    ClassObject::ClassObject(ClassMeta *classMeta, Runtime *rt) : meta(classMeta), _rt(rt) {}
    namespace {
        using ClassBases = Vec<std::pair<Atom, ClassObject *>>;

        void invokeClassScript(FuncMeta *meta, DataObject *instance, vm::VMState &state, size_t count = 0) {
            if(!meta)
                return;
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
        void initClassFields(DataObject *dataObject, const ClassObject *clazz, vm::VMState &vmState,
                             const ClassBases &topBases) {
            // 1. 定义一个用于追踪已访问类的集合
            std::unordered_set<ClassObject *> visited;

            // 2. 定义递归初始化函数
            auto initRecursive = [&](ClassObject *currentClass, auto &self_ref) -> void {
                if(!currentClass || visited.contains(currentClass)) {
                    return; // 跳过空类或已初始化的类
                }

                // 先递归初始化当前类的所有基类 (Base classes first)
                for(Atom ext : currentClass->meta->extends) {
                    const Value base = vmState.resolveGlobalBase(ext, vmState.getPC());
                    auto *parent =
                        base.isObject() && !base.isNull() ? dynamic_cast<ClassObject *>(base.requireObject()) : nullptr;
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
            // 基类表达式在本次构造开始时只求值一次（ClassObject::call 传入），
            // 这里复用结果：既初始化基类字段，也登记 super 链，避免重复执行
            // 惰性 property getter。TJS2 同样在实例化时求值，而不是类定义期。
            for(const auto &[ext, baseClass] : topBases) {
                if(baseClass) {
                    initRecursive(baseClass, initRecursive);
                    dataObject->setSuperClass(ext, baseClass);
                }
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
                      const size_t argCount, const ClassBases &bases) {
            initClassFields(dataObject, clazz, vmState, bases);

            invokeClassScript(clazz->meta->constructor, dataObject, vmState, argCount);
        }
    } // namespace

    /**
     * WARN: This runtime prioritizes behavioral compatibility over architectural elegance.
     */
    void ClassObject::call(vm::VMState &vmState, const u32 ret, const size_t argCount) {

        if(!meta)
            throw std::runtime_error("The current class cannot be initialized.");

        if(debug_trace::enabled("CIAL_TRACE_CALL")) {
            std::string className;
            if(const auto *entry = vmState.rt.atomTable.get(meta->className); entry && entry->str)
                className = entry->str->toStdStr();
            std::fprintf(stderr, "[cial-call] new %s argc=%zu\n", className.c_str(), argCount);
        }

        // 每次实例化只求值一次 extends 基类表达式；字段初始化与 super 链登记
        // 复用同一结果，避免惰性 property getter 被执行两次。
        auto resolveTopBases = [&]() {
            ClassBases bases;
            for(const Atom ext : meta->extends) {
                const Value base = vmState.resolveGlobalBase(ext, vmState.getPC());
                auto *parent =
                    base.isObject() && !base.isNull() ? dynamic_cast<ClassObject *>(base.requireObject()) : nullptr;
                bases.emplace_back(ext, parent);
            }
            return bases;
        };

        if(!meta->constructor) {
            // 注意：无构造器类的 new 在原版 TJS2 为未定义行为（无规范语义）。
            // 此处按参考实现实测行为对齐（对拍：仅成员字段初始化（递归含基类），
            // 基类构造器不执行，B.b 保持字段默认值），较旧实现直接报错更宽容，
            // 兼容依赖此形态的脚本；super 解析走 extends 兜底（Super dispatch 已有）
            const auto bases = resolveTopBases();
            const auto dataObject = vmState.rt.create<DataObject>(&vmState, this);
            // initClassFields 同时登记 super 链，无构造器类的 super.m() 也可见。
            initClassFields(dataObject.get(), this, vmState, bases);
            vmState.pop(argCount);
            vmState.regRef(ret) = Value{ dataObject.get() };
            return;
        }

        // call super class constructor function?
        if(CallFrame *curFrame = vmState.curFrame(); curFrame->thisObj.isObject()) {
            if(auto *dataObject = dynamic_cast<DataObject *>(curFrame->thisObj.asObject().value())) {
                const auto *owner = curFrame->funcMeta && curFrame->funcMeta->ownerClass
                    ? curFrame->funcMeta->ownerClass
                    : dataObject->klass()->meta;
                for(const auto &extName : owner->extends) {

                    // extends may name a property/alias rather than the actual
                    // constructor. Match the resolved class as well as its name.
                    // 构造期已登记解析好的基类：super 构造直接用它识别 this，
                    // 不再执行惰性 getter；TJS2 的实例化一次 + super 访问一次
                    // 与这里的分解一致。
                    const bool sameName = extName == meta->constructor->name;
                    ClassObject *baseClass = dataObject->getSuperClass(extName);
                    if(!sameName && !baseClass) {
                        const Value base = vmState.resolveGlobalBase(extName, vmState.getPC());
                        baseClass = base.isObject() && !base.isNull()
                            ? dynamic_cast<ClassObject *>(base.requireObject())
                            : nullptr;
                    }
                    const bool sameClass = baseClass == this;
                    if(sameName || sameClass) {
                        invokeClassScript(meta->constructor, dataObject, vmState, argCount);
                        // 这里正在调用的 `this` 就是已解析的基类对象，无需再读
                        // 全局名（那会再执行一次惰性 property getter，甚至在
                        // 槽位已换成 void 时崩在 asObject().unwrap()）。
                        dataObject->setSuperClass(extName, this);
                        vmState.pop(argCount);
                        vmState.regRef(ret) = Value{ dataObject };
                        return;
                    }
                }
            }
        }

        const auto bases = resolveTopBases();
        const auto dataObject = vmState.rt.create<DataObject>(&vmState, this);
        newClass(dataObject.get(), this, vmState, ret, argCount, bases);

        for(const Atom extName : meta->extends) {
            if(dataObject->getSuperClass(extName))
                continue;
            // 派生类构造器没有显式 `super.Base()` 时，基类实例链仍由类定义决定：
            // TJS2 的 ctClass 初始化会为每个基类建立 SuperClassGetter，与是否调用
            // 基类构造器无关。缺了这一步 `super.m()` 会报「super class is not
            // initialized」，而 KAG 的派生层普遍省略基类构造器调用。
            // 正常路径已在 initClassFields 登记；仅当基类解析为 void/非类时重试。
            const Value base = vmState.resolveGlobalBase(extName, vmState.getPC());
            if(base.isObject() && !base.isNull()) {
                if(auto *parent = dynamic_cast<ClassObject *>(base.requireObject()))
                    dataObject->setSuperClass(extName, parent);
            }
            if(!dataObject->getSuperClass(extName))
                throw std::runtime_error("The super class is not initialized in the derived class constructor.");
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
        ++_rt->classRevision;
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
                // 类对象上的 property 定义本身可作为引用取出
                // （`&global.KAGEnvImage.disp incontextof this`）：返回
                // 带成员元数据的 Property，由 incontextof 换绑到实例。
                if(shape.isProp) {
                    const auto member = meta->getMember(i);
                    if(member.propMeta) {
                        const auto prop = _rt->create<Property>(nullptr, member.propMeta);
                        return Value{ prop.get() };
                    }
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
        if(_props.contains(a))
            return true;
        if(!meta)
            return false;
        const auto index = meta->hasMember(a);
        return (index >= 0 && meta->getMemberShape(index).isMethod) || (a == meta->className && meta->constructor);
    }

    bool ClassObject::delProp(const Atom a) {
        if(!_props.erase(a))
            return false;
        ++_slotRevision;
        ++_rt->classRevision;
        return true;
    }

    void DataObject::setProp(const Atom a, const Value &v) {
        // 类声明的字段/property 属于脚本侧，不能被原生基类的同名成员截获：
        // KAG 的 AffineLayer.property left 与原生 Layer.left 同名，构造期初始化
        // 若写进原生层，实例就再也不会执行 property setter，整幅画面随之偏移。
        if(!_props.contains(a) && _class && !classDeclaresField(*_vmState, _class->meta, a) && _nativeBase &&
           _nativeBase->hasProp(a)) {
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

        // 类对象上的**可调用**成员优先于类定义里的方法表：TJS2 的类方法本身
        // 就是类对象上的成员，`SomeClass.method = function(){...}` 之后所有
        // 实例都必须看到覆盖（KAG 的 diffimage.tjs 用 with(global.Layer) 重写
        // Layer.loadImages，实例调用必须走重写版）。
        // 只直查 _props 里的可调用值：类对象还存放字段默认值等非方法槽，
        // 无条件优先会遮蔽实例同名字段；也不能走 ClassObject::getProp，
        // 它在未命中时抛异常。
        if(_class) {
            // 类方法闭包缓存：按 Runtime::classRevision 失效（见 Class.hpp 成员注释）
            const auto revision = _vmState->rt.classRevision;
            if(_boundRevision != revision) {
                _boundMethods.clear();
                _boundRevision = revision;
            }
            const auto &classSlots = _class->props();
            if(const auto it = classSlots.find(a); it != classSlots.end()) {
                const auto &candidate = it->second;
                if(candidate.isObject() && !candidate.isNull()) {
                    const auto type = candidate.requireObject()->typeId();
                    if(type == TypeId::Function || type == TypeId::NativeFunction || type == TypeId::Property) {
                        // 类槽里的方法取出时绑定当前实例：KAG 的 diffimage.tjs 保存
                        // `diffOrigLoadImages = loadImages` 后经 `orig(...)` 回调，
                        // 未绑定实例的 this 会让它回落到 global 并再次取到重写后的
                        // 同名方法，形成无限递归。
                        if(const auto cached = _boundMethods.find(a); cached != _boundMethods.end())
                            return cached->second;
                        if(type == TypeId::Function) {
                            auto *fn = static_cast<Function *>(candidate.asObject().unwrap());
                            const auto bound = _vmState->context.rt().create<Function>(fn->meta);
                            bound->thisObj = this;
                            const Value value{ bound.get() };
                            _boundMethods.emplace(a, value);
                            return value;
                        }
                        if(type == TypeId::NativeFunction) {
                            auto *fn = static_cast<NativeFunction *>(candidate.asObject().unwrap());
                            const auto bound = _vmState->context.rt().create<NativeFunction>(*fn);
                            bound->setThisObj(Value{ this });
                            const Value value{ bound.get() };
                            _boundMethods.emplace(a, value);
                            return value;
                        }
                        return candidate;
                    }
                }
            }
        }

        if(const auto cached = _boundMethods.find(a); cached != _boundMethods.end())
            return cached->second;
        if(auto *meta = findClassMethod(*_vmState, _class->meta, a)) {
            const auto fun = _vmState->context.rt().create<Function>(meta);
            fun->thisObj = this;
            const Value value{ fun.get() };
            _boundMethods.emplace(a, value);
            return value;
        }

        if(_nativeBase && _nativeBase->hasProp(a))
            return _nativeBase->getProp(a);

        // TJS2 读取不存在的成员得到 void，不抛异常。KAG 依赖这一点做会话级
        // 探测（`typeof KAGPlugin`、`conductor.curStorage` 在插件缺失时），
        // 抛裸异常会直接中断整个脚本。
        return Value{};
    }

    bool DataObject::hasProp(const Atom a) const {

        if(_props.contains(a))
            return true;

        if(findClassMethod(*_vmState, _class->meta, a))
            return true;

        if(_nativeBase && _nativeBase->hasProp(a))
            return true;

        return false;
    }

    void DataObject::call(vm::VMState &vmState, const u32 ret, const size_t argCount) {
        throw std::runtime_error("Not implemented DataObject call");
    }

} // namespace cial
