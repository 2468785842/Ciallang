// Copyright (c) 2026/10/24
//

#include "DictLib.hpp"
#include "runtime/Context.hpp"

#include "types/Dictionary.hpp"
#include "vm/VM.hpp"

namespace cial::stdlib {
    void registerDictLib(Context &context) {
        context.nativeType<Dictionary>()
            .doc("字典；支持字面量 %[] 与键值存取。")
            .method("assign"_str, &stdlib::dictAssign,
                    api::signature({ { .name = "dict", .type = "Dictionary" } }, "void", "复制源字典的全部成员"))
            .method("clear"_str, &stdlib::dictClear, api::signature({}, "void", "清空成员"))
            .method("erase"_str, &stdlib::dictErase,
                    api::signature({ { .name = "key", .type = "String" } }, "Boolean", "删除键，返回是否删除"))
            // count 属性
            .property(
                "count"_str,
                [](const Value &thisObj) {
                    return Value{ Integer{
                        static_cast<Integer>(dynamic_cast<Dictionary &>(*thisObj.requireObject()).members.size()) } };
                },
                ApiMeta{ .ret = "Integer",
                         .doc = "字典中的键值对数量；只读。",
                         .accessSpecified = true,
                         .hasGetter = true });
        context.registerClass<Dictionary>("Dictionary"_str, true);
    }

    namespace {
        Object *asDict(const Value &thisObj) {
            auto *obj = thisObj.requireObject();
            if(obj->typeId() != TypeId::Dictionary && !obj->instanceOf(Runtime::ATOM_DICTIONARY))
                throw std::runtime_error("Dictionary receiver required");
            return obj;
        }

        // 键统一字符串化（Atom 化）
        Atom keyToAtom(VM *vm, const Value &key) {
            if(key.isString())
                return vm->rt().atomTable.intern(*key.asString().unwrap());
            Value s = key;
            if(const auto r = s.toString(); r.isFailed())
                throw std::runtime_error("dictionary key must be convertible to string");
            return vm->rt().atomTable.intern(*s.asString().unwrap());
        }
    } // namespace

    void dictAssign(VM *vm, const Value &thisObj, const size_t argCount, Value *args) {
        if(argCount < 1)
            throw std::runtime_error("Dictionary.assign expects a dictionary");
        auto *dst = asDict(thisObj);
        auto *source = args[0].requireObject();
        if(source == dst)
            return;
        const bool clear = argCount < 2 || args[1].isVoid() || args[1].asBool();
        if(clear)
            dictClear(vm, thisObj, 0);
        if(auto *src = dynamic_cast<Dictionary *>(source)) {
            for(const auto &[name, value] : src->members)
                dst->setProp(name, value);
            return;
        }
        if(vm->rt().hostEnumMembersHook &&
           vm->rt().hostEnumMembersHook(source, [&](Atom name, const Value &value) { dst->setProp(name, value); }))
            return;
        throw std::runtime_error("Dictionary.assign expects a dictionary");
    }

    void dictClear(VM *vm, const Value &thisObj, size_t) {
        auto *obj = asDict(thisObj);
        if(auto *dict = dynamic_cast<Dictionary *>(obj)) {
            dict->members.clear();
            return;
        }
        Vec<Atom> keys;
        if(vm->rt().hostEnumMembersHook &&
           vm->rt().hostEnumMembersHook(obj, [&](Atom name, const Value &) { keys.push_back(name); })) {
            for(const auto key : keys)
                (void)obj->delProp(key);
            return;
        }
        throw std::runtime_error("Dictionary.clear cannot enumerate the receiver");
    }

    Value dictErase(VM *vm, const Value &thisObj, const size_t argCount, Value *args) {
        if(argCount < 1)
            throw std::runtime_error("Dictionary.erase expects a key");
        return Value{ Integer{ asDict(thisObj)->delProp(keyToAtom(vm, args[0])) } };
    }

} // namespace cial::stdlib
