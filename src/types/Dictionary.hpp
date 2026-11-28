// Copyright (c) 2026/10/24
//
// Dictionary 内建容器（TJS2 Dictionary）：字符串键的哈希字典。
// 键统一 Atom 化（下标写入时 toString + intern）；count 属性只读；
// 方法经 NativeRegister 的 TypeId::Dictionary 表分派（stdlib::DictLib 注册）。
#pragma once

#include <ranges>

#include "Object.hpp"
#include "Value.hpp"
#include "runtime/Runtime.hpp"

namespace cial {

    class Dictionary final : public Object {
    public:
        Map<Atom, Value> members{};

        // 标准库类对象暴露静态方法；普通字典的成员探测只查询键槽。
        const bool isClassObject;
        explicit Dictionary(const bool classObject = false) : isClassObject(classObject) {}

        static constexpr TypeId nativeTypeId = TypeId::Dictionary;
        [[nodiscard]] TypeId typeId() const noexcept override { return TypeId::Dictionary; }

        // instanceof "Dictionary"（TJS2 原生类链按名匹配）
        bool instanceOf(const Atom a) override { return a == Runtime::ATOM_DICTIONARY; }

        void call(vm::VMState &vmState, u32 ret, size_t argCount) override;

        void markChildren() noexcept override {
            for(auto &v : members | std::views::values) {
                if(v.isObject()) {
                    if(auto *h = v.asObject().unwrap()) {
                        h->marked();
                    }
                }
            }
        }

        void setProp(Atom a, const Value &v) override { members[a] = v; }

        Value getProp(Atom a) override {
            if(const auto it = members.find(a); it != members.end())
                return it->second;
            // TJS2 的字典成员读取未命中得到 void：KAG 用 `info.menu` 探测
            // 可选键，缺失时不应中断脚本。
            return Value{};
        }

        [[nodiscard]] bool hasProp(Atom a) const override { return members.contains(a); }

        [[nodiscard]] bool delProp(Atom a) override { return members.erase(a) > 0; }
    };

} // namespace cial
