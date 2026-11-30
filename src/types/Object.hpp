// Copyright (c) 2024/5/23 下午9:37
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

#pragma once

#include "NativeTypeKey.hpp"
#include "TypeId.hpp"
#include "Value.hpp"
#include "runtime/AtomTable.hpp"
#include "runtime/gc.hpp"

namespace cial::vm {
    class VMState;
    class Register;
} // namespace cial::vm

namespace cial {
    class Object : public MarkSweepHeader {
        friend class Context;

    public:
        static constexpr TypeId nativeTypeId = TypeId::Object;
        explicit Object() = default;
        explicit Object(const Atom name) : _name{ name } {}

        ~Object() noexcept override = default;

        [[nodiscard]] Atom getName() const noexcept { return _name; }

        void setName(const Atom atom) noexcept { _name = atom; }

        // 动态类型标识：一次虚调用替代 NativeRegister 分派处的 dynamic_cast 链
        // （Array/Dictionary/RegExp 等有原生方法表的子类覆写）
        [[nodiscard]] virtual TypeId typeId() const noexcept { return TypeId::Object; }

        [[nodiscard]] virtual NativeTypeKey nativeTypeKey() const noexcept { return typeId(); }

        [[nodiscard]] virtual void *nativePayload(NativeTypeKey) const noexcept { return nullptr; }

        virtual void call(vm::VMState &vmState, u32 ret, size_t argCount) = 0;

        virtual bool instanceOf(Atom a) { return false; }

        virtual void setProp(Atom a, const Value &v) { throw std::runtime_error("Not support"); }

        virtual Value getProp(Atom a) { throw std::runtime_error("Not support"); }

        [[nodiscard]] virtual bool hasProp(Atom a) const { throw std::runtime_error("Not support"); }

        // delete obj.member（TJS2 DeleteMember）：返回是否删除了成员
        [[nodiscard]] virtual bool delProp(Atom a) { throw std::runtime_error("Not support"); }

        // invalidate obj / obj isvalid（TJS2 VM_INV / VM_CHKINV）。
        // 返回是否确实失效；默认对象不跟踪失效状态（与旧实现一致）。
        // 宿主桥接的 native 包装覆写它并转发到 iTJSDispatch2::Invalidate。
        virtual bool invalidate() { return false; }

        // invalidate() 之后需要释放的外部资源（宿主桥接的 native 实例）。
        // 脚本 finalize 会压帧延后执行，VMState::Inv 在帧退出后才调用这里。
        virtual void invalidateNative() {}

        [[nodiscard]] virtual bool isValid() const noexcept { return true; }

    private:
        Atom _name = ATOM_INVALID;
    };

    // 外部 Object 子类可直接使用此基类，无需修改 TypeId / TypeTraits。
    template <typename Derived, typename Base = Object>
    class NativeObjectType : public Base {
    public:
        static constexpr TypeId nativeTypeId = TypeId::None;
        using Base::Base;
        [[nodiscard]] NativeTypeKey nativeTypeKey() const noexcept override { return nativeTypeKeyFor<Derived>(); }
    };

} // namespace cial
