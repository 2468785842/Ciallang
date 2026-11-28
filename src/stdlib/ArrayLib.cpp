// Copyright (c) 2026/10/24
//

#include <algorithm>
#include "RegExpLib.hpp"
#include "runtime/Context.hpp"

#include "ArrayLib.hpp"

#include "types/Array.hpp"
#include "types/Dictionary.hpp"
#include "types/TypeConverter.hpp"
#include "vm/VM.hpp"

namespace cial::stdlib {
    void registerArrayLib(Context &context) {
        // count/length 属性（get；写走 Array::setProp）
        const auto arrayCount = [](const Value &thisObj) {
            return Value{ Integer{
                static_cast<Integer>(dynamic_cast<Array &>(*thisObj.requireObject()).elements.size()) } };
        };
        context.nativeType<Array>()
            .doc("动态数组；支持字面量 []、下标访问、push/pop/sort 等。")
            .method("assign"_str, &stdlib::arrayAssign,
                    api::signature({ { .name = "source", .type = "any" } }, "void",
                                   "清空后用源数组或字典重建（字典展平为 name/value 序列）。"))
            .method("find"_str, &stdlib::arrayFind,
                    api::signature({ { .name = "item", .type = "any" }, { .name = "start", .type = "Integer" } },
                                   "Integer", "返回首次出现的下标，找不到为 -1。"))
            .method("add"_str, &stdlib::arrayAdd,
                    api::signature({ { .name = "item", .type = "any" } }, "Integer",
                                   "追加一个元素并返回它的索引（TJS2 Array.add）。"))
            .method("push"_str, &stdlib::arrayPush,
                    api::signature({ { .name = "values", .type = "any", .collapse = true } }, "Integer",
                                   "末尾追加元素，返回新长度。\n@param values "
                                   "要追加的零个或多个脚本值；允许混合类型，按顺序存入。\n@returns "
                                   "修改后的元素个数。\n@example var items = []; items.push(1, \"hello\");"))
            .method("pop"_str, &stdlib::arrayPop, api::signature({}, "any", "移除并返回末元素；空数组返回 void。"))
            .method("unshift"_str, &stdlib::arrayUnshift,
                    api::signature({ { .name = "values", .type = "any", .collapse = true } }, "Integer",
                                   "头部插入元素，返回新长度。\n@param values "
                                   "插入的任意脚本值；按实参顺序依次插到头部。\n@returns 修改后的元素个数。"))
            .method("shift"_str, &stdlib::arrayShift, api::signature({}, "any", "移除并返回首元素；空数组返回 void。"))
            .method(
                "insert"_str, &stdlib::arrayInsert,
                api::signature(
                    { { .name = "index", .type = "Integer" }, { .name = "values", .type = "any", .collapse = true } },
                    "Integer",
                    "在指定位置插入元素，返回新长度。\n@param index 插入位置；负数或超出长度时追加到末尾。\n@param "
                    "values 插入的脚本值；元素可以混合类型。\n@returns 修改后的元素个数。"))
            .method(
                "remove"_str, &stdlib::arrayRemove,
                api::signature({ { .name = "index", .type = "Integer" } }, "any", "移除并返回指定元素；越界抛出异常。"))
            .method("clear"_str, &stdlib::arrayClear, api::signature({}, "void", "清空元素。"))
            .method(
                "erase"_str, &stdlib::arrayErase,
                api::signature({ { .name = "index", .type = "Integer" } }, "void", "删除指定位置的元素，支持负下标。"))
            .method("reverse"_str, &stdlib::arrayReverse, api::signature({}, "void", "原地反转元素顺序。"))
            .method("join"_str, &stdlib::arrayJoin,
                    api::signature({ { .name = "delim", .type = "String", .optional = true, .defaultText = "\",\"" } },
                                   "String", "用分隔符连接数组元素。"))
            .method("split"_str, &stdlib::arraySplitWith,
                    api::signature(
                        { { .name = "pattern", .type = "String | RegExp" },
                          { .name = "text", .type = "String" },
                          { .name = "reserved", .type = "void", .optional = true, .defaultText = "void" },
                          { .name = "purgeempty", .type = "Boolean", .optional = true, .defaultText = "false" } },
                        "Array",
                        "拆分文本并替换自身元素。\n@param pattern RegExp 按正则拆分，String "
                        "按分隔字符集合拆分。\n@param text 待拆分文本。\n@param reserved 保留位置，传 void。\n@param "
                        "purgeempty true 时删除空片段。\n@returns 当前数组；所有片段均为 String。"))
            .method("sort"_str, &stdlib::arraySort,
                    api::signature(
                        { { .name = "order", .type = "String | Function", .optional = true, .defaultText = "'+'" },
                          { .name = "stable", .type = "Boolean", .optional = true, .defaultText = "false" } },
                        "void",
                        "原地排序。\n@param order 排序模式：+/- 常规升降序，0/9 数值升降序，a/z "
                        "字符串升降序；或比较函数(left, right)，返回真值表示 left 在前。\n@param stable "
                        "是否保持相等元素原有顺序，默认 false。\n@returns void；修改当前数组。\n@throws "
                        "比较函数抛出的脚本异常原样传播。"))
            .property("count"_str, arrayCount,
                      ApiMeta{ .ret = "Integer",
                               .doc = "元素个数；可写入以调整数组长度。",
                               .accessSpecified = true,
                               .hasGetter = true,
                               .hasSetter = true })
            .property("length"_str, arrayCount,
                      ApiMeta{ .ret = "Integer",
                               .doc = "元素个数；可写入以调整数组长度。",
                               .accessSpecified = true,
                               .hasGetter = true,
                               .hasSetter = true });
        context.registerClass<Array>("Array"_str, &context.rt())->isClassObject = true;
    }

    namespace {
        Array *asArray(const Value &thisObj) {
            // typeId 直判替代 dynamic_cast（Array 为 final，二者等价）：
            // 原生方法热路径每次调用省一次 libc++abi RTTI 遍历
            auto *obj = thisObj.requireObject();
            if(obj->typeId() != TypeId::Array)
                throw std::runtime_error("Array receiver required");
            return static_cast<Array *>(obj);
        }

        // 数组元素 → 字符串（join 用）；TJS2 的字符串化语义
        String elementToString(const Value &v) {
            if(v.isString())
                return *v.asString().unwrap();
            if(v.isVoid())
                return ""_str;
            if(v.isInteger())
                return String(std::to_string(v.asIntegerUnsafe()).c_str());
            if(v.isObject())
                return "<object>"_str;
            Value tmp = v;
            if(const auto r = tmp.toString(); !r.isFailed() && tmp.isString())
                return *tmp.asString().unwrap();
            return ""_str;
        }
    } // namespace

    Value arrayInsert(VM *, const Value &thisObj, const size_t argCount, Value *args) {
        auto *arr = asArray(thisObj);
        if(argCount < 2)
            return Value{};
        auto index = static_cast<i64>(args[0].asInteger().unwrap());
        const auto size = static_cast<i64>(arr->elements.size());
        if(index < 0)
            index += size;
        if(index < 0 || index > size)
            throw std::runtime_error("array insert index out of range");
        arr->elements.insert(arr->elements.begin() + index, args[1]);
        return Value{};
    }

    Value arrayRemove(VM *, const Value &thisObj, const size_t argCount, Value *args) {
        auto *arr = asArray(thisObj);
        if(argCount < 1)
            return Value{ Integer{ 0 } };
        const bool eraseAll = argCount < 2 || args[1].asBool();
        const Value target = args[0];
        i64 removed = 0;
        for(auto it = arr->elements.begin(); it != arr->elements.end();) {
            if(it->equals(target)) {
                it = arr->elements.erase(it);
                ++removed;
                if(!eraseAll)
                    break;
            } else {
                ++it;
            }
        }
        return Value{ Integer{ static_cast<Integer>(removed) } };
    }

    Value arrayFind(VM *, const Value &thisObj, const size_t argCount, Value *args) {
        auto *arr = asArray(thisObj);
        if(argCount < 1)
            return Value{ Integer{ -1 } };
        i64 start = argCount >= 2 ? static_cast<i64>(args[1].asInteger().unwrap()) : 0;
        const auto size = static_cast<i64>(arr->elements.size());
        if(start < 0)
            start += size;
        if(start < 0)
            start = 0;
        for(i64 i = start; i < size; ++i) {
            if(arr->elements[static_cast<size_t>(i)].equals(args[0]))
                return Value{ Integer{ static_cast<Integer>(i) } };
        }
        return Value{ Integer{ -1 } };
    }

    Value arrayAssign(VM *vm, const Value &thisObj, const size_t argCount, Value *args) {
        auto *arr = asArray(thisObj);
        arr->elements.clear();
        if(argCount < 1 || !args[0].isObject() || args[0].isNull())
            return Value{};
        auto *source = args[0].requireObject();
        if(source->typeId() == TypeId::Array) {
            const auto *other = static_cast<Array *>(source);
            arr->elements.assign(other->elements.begin(), other->elements.end());
            return Value{};
        }
        // TJS2 tTJSArrayNI::Assign：非数组经 EnumMembers 展开为 name, value 对。
        // KAG 的 foreach(dict, func) 用 names.assign(dict) 遍历字典。
        if(source->typeId() == TypeId::Dictionary) {
            const auto *dict = static_cast<Dictionary *>(source);
            for(const auto &[atom, value] : dict->members) {
                const auto *entry = vm->rt().atomTable.get(atom);
                if(!entry || !entry->str)
                    continue;
                arr->elements.push_back(Value{ String{ *entry->str } });
                arr->elements.push_back(value);
            }
            return Value{};
        }
        if(vm->rt().hostArrayAssignHook && vm->rt().hostArrayAssignHook(source, arr))
            return Value{};
        if(vm->rt().hostEnumMembersHook)
            vm->rt().hostEnumMembersHook(source, [&](Atom name, const Value &value) {
                arr->elements.push_back(Value{ String{ *vm->rt().atomTable.get(name)->str } });
                arr->elements.push_back(value);
            });
        return Value{};
    }

    Value arrayAdd(VM *, const Value &thisObj, const size_t argCount, Value *args) {
        auto *arr = asArray(thisObj);
        if(argCount < 1)
            return Value{ Integer{ static_cast<Integer>(arr->elements.size()) - 1 } };
        arr->elements.push_back(args[0]);
        return Value{ Integer{ static_cast<Integer>(arr->elements.size()) - 1 } };
    }

    Value arrayPush(VM *, const Value &thisObj, const size_t argCount, Value *args) {
        auto *arr = asArray(thisObj);
        for(size_t i = 0; i < argCount; ++i)
            arr->elements.push_back(args[i]);
        return Value{ Integer{ static_cast<Integer>(arr->elements.size()) } };
    }

    Value arrayPop(VM *, const Value &thisObj, size_t) {
        auto *arr = asArray(thisObj);
        if(arr->elements.empty())
            return Value{};
        Value back = arr->elements.back();
        arr->elements.pop_back();
        return back;
    }

    Value arrayUnshift(VM *, const Value &thisObj, const size_t argCount, Value *args) {
        auto *arr = asArray(thisObj);
        for(size_t i = 0; i < argCount; ++i)
            arr->elements.insert(arr->elements.begin() + static_cast<i64>(i), args[i]);
        return Value{ Integer{ static_cast<Integer>(arr->elements.size()) } };
    }

    Value arrayShift(VM *, const Value &thisObj, size_t) {
        auto *arr = asArray(thisObj);
        if(arr->elements.empty())
            return Value{};
        Value front = arr->elements.front();
        arr->elements.erase(arr->elements.begin());
        return front;
    }

    void arrayClear(VM *, const Value &thisObj, size_t) { asArray(thisObj)->elements.clear(); }

    void arrayErase(VM *, const Value &thisObj, const size_t argCount, Value *args) {
        if(argCount < 1)
            throw std::runtime_error("Array.erase expects an index");
        auto *array = asArray(thisObj);
        auto index = args[0].asInteger().unwrap();
        const auto size = static_cast<Integer>(array->elements.size());
        if(index < 0)
            index += size;
        if(index < 0 || index >= size)
            throw std::runtime_error("array erase index out of range");
        array->elements.erase(array->elements.begin() + index);
    }

    void arrayReverse(VM *, const Value &thisObj, size_t) {
        auto *arr = asArray(thisObj);
        std::reverse(arr->elements.begin(), arr->elements.end());
    }

    Value arrayJoin(VM *, const Value &thisObj, const size_t argCount, Value *args) {
        auto *arr = asArray(thisObj);
        String delim = argCount >= 1 && args[0].isString() ? *args[0].asString().unwrap() : String(","_str);
        std::string out;
        for(size_t i = 0; i < arr->elements.size(); ++i) {
            if(i > 0)
                out.append(delim.getData(), delim.length());
            const String s = elementToString(arr->elements[i]);
            out.append(s.getData(), s.length());
        }
        return Value{ String(out.c_str(), static_cast<u32>(out.size())) };
    }

    // TJS2 sort（tjsArray.cpp）：参数0 为排序字母 '+'（默认升序）'-'（降序）
    // '0'/'9'（数值升/降）'a'/'z'（字符串升/降）或比较函数对象（回调返回真值 → lhs 在前）；
    // 参数1 为是否稳定排序；无返回值（原地排序）
    Value arraySort(VM *vm, const Value &thisObj, const size_t argCount, Value *args) {
        auto *arr = asArray(thisObj);
        char method = '+';
        bool stable = false;
        Value comparator{};

        if(argCount >= 1 && !args[0].isVoid()) {
            if(args[0].isObject()) {
                comparator = args[0];
                method = 0;
            } else {
                const String m = elementToString(args[0]);
                method = m.isEmpty() ? '+' : m.getData()[0];
                switch(method) {
                    case '+':
                    case '-':
                    case '0':
                    case '9':
                    case 'a':
                    case 'z':
                        break;
                    default:
                        method = '+';
                        break;
                }
            }
        }
        if(argCount >= 2 && !args[1].isVoid())
            stable = args[1].asBool();

        auto &items = arr->elements;
        const auto normalAsc = [](const Value &l, const Value &r) { return l.littlerThan(r).unwrap(); };
        const auto normalDesc = [](const Value &l, const Value &r) { return l.greaterThan(r).unwrap(); };
        // 数值序：双字符串先转数值再比（TJS2 tonumber 语义），其余按常规序
        const auto numAsc = [](const Value &l, const Value &r) {
            if(l.isString() && r.isString()) {
                const auto lr = l.asReal(), rr = r.asReal();
                if(!lr.isFailed() && !rr.isFailed())
                    return lr.value() < rr.value();
            }
            return l.littlerThan(r).unwrap();
        };
        const auto numDesc = [](const Value &l, const Value &r) {
            if(l.isString() && r.isString()) {
                const auto lr = l.asReal(), rr = r.asReal();
                if(!lr.isFailed() && !rr.isFailed())
                    return lr.value() > rr.value();
            }
            return l.greaterThan(r).unwrap();
        };
        // 字符串序：非字符串对按字符串化后比较（memcmp 字典序，String 无 operator<）
        const auto strCmp = [](const String &a, const String &b) {
            const size_t n = std::min(a.length(), b.length());
            const int c = n ? std::memcmp(a.getData(), b.getData(), n) : 0;
            if(c != 0)
                return c;
            return a.length() < b.length() ? -1 : a.length() > b.length() ? 1 : 0;
        };
        const auto strAsc = [&](const Value &l, const Value &r) {
            if(l.isString() && r.isString())
                return l.littlerThan(r).unwrap();
            return strCmp(elementToString(l), elementToString(r)) < 0;
        };
        const auto strDesc = [&](const Value &l, const Value &r) {
            if(l.isString() && r.isString())
                return l.greaterThan(r).unwrap();
            return strCmp(elementToString(r), elementToString(l)) < 0;
        };
        // 比较函数：回调返回真值 → lhs 在前（TJS2 tTJSArraySortCompare_Functional）
        const auto functional = [vm, &comparator](const Value &l, const Value &r) {
            const Value params[2] = { l, r };
            return vm->callValue(comparator, 2, params).asBool();
        };

        switch(method) {
            case '+':
                stable ? std::stable_sort(items.begin(), items.end(), normalAsc)
                       : std::sort(items.begin(), items.end(), normalAsc);
                break;
            case '-':
                stable ? std::stable_sort(items.begin(), items.end(), normalDesc)
                       : std::sort(items.begin(), items.end(), normalDesc);
                break;
            case '0':
                stable ? std::stable_sort(items.begin(), items.end(), numAsc)
                       : std::sort(items.begin(), items.end(), numAsc);
                break;
            case '9':
                stable ? std::stable_sort(items.begin(), items.end(), numDesc)
                       : std::sort(items.begin(), items.end(), numDesc);
                break;
            case 'a':
                stable ? std::stable_sort(items.begin(), items.end(), strAsc)
                       : std::sort(items.begin(), items.end(), strAsc);
                break;
            case 'z':
                stable ? std::stable_sort(items.begin(), items.end(), strDesc)
                       : std::sort(items.begin(), items.end(), strDesc);
                break;
            case 0:
                stable ? std::stable_sort(items.begin(), items.end(), functional)
                       : std::sort(items.begin(), items.end(), functional);
                break;
        }
        return Value{};
    }

} // namespace cial::stdlib
