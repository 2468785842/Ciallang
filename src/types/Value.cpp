// Copyright (c) 2024/5/23 下午9:09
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

#include <cstring>

#include "Value.hpp"

#include "Object.hpp"
#include "Octet.hpp"
#include "String.hpp"
#include "TypeConverter.hpp"
#include "common/UTF16.hpp"

namespace cial {

    Object *Value::requireObjectSlow(std::source_location loc) const {
        // 错误路径保留 asObject 的类型转换协议；null 单独报告对象访问错误。
        // source_location 由 requireObject 的默认参数捕获，诊断里能直接看到
        // 是哪个调用点把非对象值当对象用了。
        auto *object = asObject().unwrap(loc);
        if(!object)
            throw std::runtime_error("null object access");
        return object;
    }

    Value::Value(String value) {
        if(value.length() <= String::SHORT_STR_LEN) {
            new(&_smallString) String(std::move(value));
            tag() |= inlineStringTag << 5;
        } else {
            _data.string = SharedPayload<String>::makeSingle(std::move(value));
            type(ValueType::String);
        }
    }
    Value::Value(Octet value) {
        _data.octet = SharedPayload<Octet>::makeSingle(std::move(value));
        type(ValueType::Octet);
    }


    CIAL_COLD_NOINLINE Ret<Integer> Value::asIntegerSlow() const noexcept {
        switch(type()) {
            case ValueType::Void:
                return Ret<Integer>::ok(0);
            case ValueType::Integer:
                return Ret<Integer>::ok(_data.integer);
            case ValueType::Real:
                return Ret<Integer>::ok(static_cast<Integer>(_data.real.value()));
            case ValueType::String:
                return TypeConverter::stringToInteger(*asString().value());
            case ValueType::Octet:
                // TJS2 语义:octet 不参与算术(语料 test_variant 期望 octet 算术
                // 被 catch 捕获),这里必须报错而非取首字节
                return Ret<Integer>::err(ErrCode::InvalidCast,
                                         String{ fmt::format("Invalid type cast to Integer (got {})", *this) });
            case ValueType::Object:
                break;
        }
        return Ret<Integer>::err(ErrCode::InvalidCast,
                                 String{ fmt::format("Invalid type cast to Integer (got {})", *this) });
    }

    Ret<Real> Value::asReal() const noexcept {
        switch(type()) {
            case ValueType::Void:
                return Ret<Real>::ok(Real{ 0.0 });
            case ValueType::Integer:
                return Ret<Real>::ok(Real{ static_cast<double>(_data.integer) });
            case ValueType::Real:
                return Ret<Real>::ok(_data.real);
            case ValueType::String:
                return TypeConverter::stringToReal(*asString().value());
            case ValueType::Object:
                break;
            case ValueType::Octet:
                // 同 asInteger:octet 不参与算术
                return Ret<Real>::err(ErrCode::InvalidCast,
                                      String{ fmt::format("Invalid type cast to Real (got {})", *this) });
        }
        return Ret<Real>::err(ErrCode::InvalidCast, String{ fmt::format("Invalid type cast to Real (got {})", *this) });
    }

    Ret<String *> Value::asString() const noexcept {
        if(type() == ValueType::String) {
            return Ret<String *>::ok(isInlineString() ? const_cast<String *>(&_smallString) : _data.string->data);
        }
        return Ret<String *>::err(ErrCode::TypeError,
                                  String{ fmt::format("Invalid type get as String (got {})", *this) });
    }

    Ret<Octet *> Value::asOctet() const noexcept {
        if(type() == ValueType::Octet) {
            return Ret<Octet *>::ok(_data.octet->data);
        }
        return Ret<Octet *>::err(ErrCode::TypeError,
                                 String{ fmt::format("Invalid type get as Octet (got {})", *this) });
    }


    bool Value::asBool() const noexcept {
        switch(this->type()) {
            case ValueType::Void:
                return false;
            case ValueType::Object:
                return _data.object != nullptr;
            case ValueType::String: {
                // TJS2 的字符串真值先解析数值，再转整数；KAG 省略值的
                // 裸属性是字符串 "true"，也必须参与关键字数值解析。
                // asInteger 的严格首字符检查会把它误判为假，跳过标签分支。
                const auto number = TypeConverter::stringToNumber(*asString().value());
                if(number.isFailed())
                    return false;
                const auto integer = number.value().asInteger();
                return !integer.isFailed() && integer.value() != 0;
            }
            case ValueType::Octet:
                return _data.octet != nullptr;
            case ValueType::Integer:
                return _data.integer != 0;
            case ValueType::Real:
                return _data.real.value() != 0;
        }
        return false;
    }

    const char *Value::name() const {
        switch(type()) {
            case ValueType::Integer:
                return "integer";
            case ValueType::Real:
                return "real";
            case ValueType::Void:
                return "void";
            case ValueType::Object:
                return "object";
            case ValueType::String:
                return "string";
            case ValueType::Octet:
                return "octet";
            default:
                return "unknown";
        }
    }

    Ret<void> Value::toInteger() noexcept {
        const auto r = this->asInteger();
        if(r.isFailed())
            return Ret<void>::err(r.getErr());

        *this = Value{ Integer{ r.value() } };
        return Ret<void>::ok();
    }

    Ret<void> Value::toReal() noexcept {
        const auto r = this->asReal();
        if(r.isFailed())
            return Ret<void>::err(r.getErr());

        *this = Value{ r.value() };
        return Ret<void>::ok();
    }

    Ret<void> Value::toString() noexcept {

        switch(type()) {
            case ValueType::Object: {
                const String s = _data.object ? TypeConverter::objectToString(*_data.object) : "(object 0x0)"_str;
                this->~Value();
                new(this) Value{ s };
                return Ret<void>::ok();
            }

            case ValueType::String:
                return Ret<void>::ok();

            case ValueType::Integer: {
                const String s = TypeConverter::integerToString(_data.integer);
                this->~Value();
                new(this) Value{ s };
                return Ret<void>::ok();
            }

            case ValueType::Real: {
                const String s = TypeConverter::realToString(_data.real);
                this->~Value();
                new(this) Value{ s };
                return Ret<void>::ok();
            }

            case ValueType::Void:
                // 原版 ToString（tjsVariant.cpp:411-415）：void → 空串（String=NULL）；
                // `(string)void` 与 `"a" + void` 同此路径，octet 仍抛错（:443-445）
                this->~Value();
                new(this) Value{ String{} };
                return Ret<void>::ok();

            case ValueType::Octet:
                break;
        }

        return Ret<void>::err(ErrCode::InvalidCast, "Invalid type cast to String"_str);
    }

    Ret<void> Value::toOctet() const noexcept {
        if(type() == ValueType::Octet)
            return Ret<void>::ok();
        return Ret<void>::err(ErrCode::InvalidCast, "Invalid type cast to Octet"_str);
    }

    Ret<void> Value::toObject() const noexcept {
        if(type() == ValueType::Object)
            return Ret<void>::ok();
        return Ret<void>::err(ErrCode::InvalidCast, "Invalid type cast to Object"_str);
    }

    Ret<void> Value::bitNot() noexcept {
        const auto r = asInteger();
        if(r.isFailed())
            return Ret<void>::err(r.getErr());
        *this = Value{ Integer{ ~r.value() } };
        return Ret<void>::ok();
    }

    Ret<void> Value::toNumber() noexcept {
        switch(type()) {
            case ValueType::Integer:
            case ValueType::Real:
                return Ret<void>::ok();
            case ValueType::Void:
                *this = Value{ Integer{ 0 } };
                return Ret<void>::ok();
            case ValueType::String: {
                const auto number = TypeConverter::stringToNumber(*asString().value());
                if(number.isFailed())
                    return Ret<void>::err(number.getErr());
                *this = number.value();
                return Ret<void>::ok();
            }
            default:
                break;
        }
        return Ret<void>::err(ErrCode::InvalidCast, "cannot convert to number"_str);
    }

    void Value::toLogicalNot() noexcept {
        const auto r = asBool();
        *this = Value{ Integer{ !r } };
    }

    Ret<void> Value::toSignChange() noexcept {
        if(!this->isReal()) {
            if(const auto r = asInteger(); !r.isFailed()) {
                *this = Value{ Integer{ -r.value() } };
                return Ret<void>::ok();
            }
        }
        const auto r = asReal();
        if(r.isFailed())
            return Ret<void>::err(r.getErr());
        *this = Value{ Real{ -r.value().value() } };
        return Ret<void>::ok();
    }

    namespace {
        // 二元运算错误路径：对象操作数区分具体内部类型（Property/Function/
        // HostObject 等），否则消息里只有 (object) 无法定位。
        String describeOperand(const Value &v) {
            if(v.isObject() && !v.isNull()) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "Object(typeId=%d)", static_cast<int>(v.asObject().unwrap()->typeId()));
                return String(buf);
            }
            return String{ fmt::format("{}", v) };
        }

        // 统一“原始操作数”文案：出错时立刻记录左右操作数的实际类型/值，
        // 而不是只报一个无法定位的 TypeError。
        String operandError(const char *op, const Value &lhs, const Value &rhs) {
            return String{ fmt::format("unsupported operand types for `{}`: {} and {}", op, describeOperand(lhs),
                                       describeOperand(rhs)) };
        }
    } // namespace

    Ret<Value> Value::add(const Value &value) const noexcept {
        // 整数快路径：避开字符串检查与类型转换往返
        if(isIntegerFast() && value.isIntegerFast())
            return Ret<Value>::ok(Value{ _data.integer + value._data.integer });

        // String+String 快路径：直接取负载拼接，跳过下面通用分支的
        // 两次 Value 拷贝（payload 引用计数往返）与 toString no-op 调用
        if(isString() && value.isString())
            return Ret<Value>::ok(Value{ String::concat(*asString().value(), *value.asString().value()) });

        if(isString() && value.isIntegerFast())
            return Ret<Value>::ok(
                Value{ String::concat(*asString().value(), TypeConverter::integerToString(value._data.integer)) });
        if(isIntegerFast() && value.isString())
            return Ret<Value>::ok(
                Value{ String::concat(TypeConverter::integerToString(_data.integer), *value.asString().value()) });

        if(this->isString() || value.isString()) {
            Value lhs = *this;
            if(auto lhsR = lhs.toString(); lhsR.isFailed())
                return Ret<Value>::err(ErrCode::TypeError, operandError("+", *this, value));

            Value rhs = value;
            if(auto rhsR = rhs.toString(); rhsR.isFailed())
                return Ret<Value>::err(ErrCode::TypeError, operandError("+", *this, value));

            auto s1 = lhs.asString();
            if(s1.isFailed())
                return Ret<Value>::err(ErrCode::TypeError, operandError("+", *this, value));

            auto s2 = rhs.asString();
            if(s2.isFailed())
                return Ret<Value>::err(ErrCode::TypeError, operandError("+", *this, value));

            return Ret<Value>::ok(Value{ String::concat(*s1.value(), *s2.value()) });
        }

        if(this->type() == value.type()) {
            if(this->type() == ValueType::Octet) {
                Octet oct{ *this->_data.octet->data, *value._data.octet->data };
                return Ret<Value>::ok(Value{ std::move(oct) });
            }

            if(this->isInteger()) {

                const auto lhs = this->asInteger();
                if(lhs.isFailed())
                    return Ret<Value>::err(ErrCode::TypeError, operandError("+", *this, value));

                const auto rhs = value.asInteger();
                if(rhs.isFailed())
                    return Ret<Value>::err(ErrCode::TypeError, operandError("+", *this, value));

                return Ret<Value>::ok(Value{ lhs.value() + rhs.value() });
            }
        }

        if(this->isVoid()) {
            if(value.isInteger() || value.isReal()) {
                return Ret<Value>::ok(value);
            }
        }

        if(value.isVoid()) {
            if(this->isInteger() || this->isReal()) {
                return Ret<Value>::ok(*this);
            }
        }

        const auto lhs = this->asReal();
        if(lhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("+", *this, value));

        const auto rhs = value.asReal();
        if(rhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("+", *this, value));

        return Ret<Value>::ok(Value{ lhs.value() + rhs.value() });
    }

    Ret<Value> Value::sub(const Value &value) const noexcept {
        if(isIntegerFast() && value.isIntegerFast())
            return Ret<Value>::ok(Value{ _data.integer - value._data.integer });
        if(!this->isReal() && !value.isReal()) {
            const auto lhs = this->asInteger();
            const auto rhs = value.asInteger();
            if(!lhs.isFailed() && !rhs.isFailed()) {
                return Ret<Value>::ok(Value{ lhs.value() - rhs.value() });
            }
        }

        const auto lhs = this->asReal();
        if(lhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("-", *this, value));
        const auto rhs = value.asReal();
        if(rhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("-", *this, value));
        return Ret<Value>::ok(Value{ lhs.value() - rhs.value() });
    }

    Ret<Value> Value::mul(const Value &value) const noexcept {
        if(isIntegerFast() && value.isIntegerFast())
            return Ret<Value>::ok(Value{ _data.integer * value._data.integer });
        if(!this->isReal() && !value.isReal()) {
            const auto lhs = this->asInteger();
            const auto rhs = value.asInteger();
            if(!lhs.isFailed() && !rhs.isFailed()) {
                return Ret<Value>::ok(Value{ lhs.value() * rhs.value() });
            }
        }

        const auto lhs = this->asReal();
        if(lhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("*", *this, value));
        const auto rhs = value.asReal();
        if(rhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("*", *this, value));
        return Ret<Value>::ok(Value{ lhs.value() * rhs.value() });
    }

    Ret<Value> Value::div(const Value &value) const noexcept {
        const auto lhs = this->asReal();
        const auto rhs = value.asReal();
        if(rhs.isFailed() || lhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("/", *this, value));
        if(rhs.value().value() == 0)
            return Ret<Value>::err(ErrCode::DivideByZero, "Divide by zero"_str);
        return Ret<Value>::ok(Value{ lhs.value() / rhs.value() });
    }

    Ret<Value> Value::idiv(const Value &value) const noexcept {
        const auto lhs = this->asInteger();
        const auto rhs = value.asInteger();
        if(rhs.isFailed() || lhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("\\\\", *this, value));
        if(rhs.value() == 0)
            return Ret<Value>::err(ErrCode::DivideByZero, "Divide by zero"_str);
        return Ret<Value>::ok(Value{ lhs.value() / rhs.value() });
    }

    Ret<Value> Value::modSlow(const Value &value) const noexcept {
        const auto lhs = this->asInteger();
        const auto rhs = value.asInteger();
        if(rhs.isFailed() || lhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("%", *this, value));
        if(rhs.value() == 0)
            return Ret<Value>::err(ErrCode::DivideByZero, "Divide by zero"_str);
        return Ret<Value>::ok(Value{ lhs.value() % rhs.value() });
    }

    Ret<Value> Value::bitwiseXor(const Value &value) const noexcept {
        const auto lhs = this->asInteger();
        const auto rhs = value.asInteger();
        if(lhs.isFailed() || rhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("^", *this, value));
        return Ret<Value>::ok(Value{ lhs.value() ^ rhs.value() });
    }

    Ret<Value> Value::bitwiseAnd(const Value &value) const noexcept {
        const auto lhs = this->asInteger();
        const auto rhs = value.asInteger();
        if(lhs.isFailed() || rhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("&", *this, value));
        return Ret<Value>::ok(Value{ lhs.value() & rhs.value() });
    }

    Ret<Value> Value::bitwiseOr(const Value &value) const noexcept {
        const auto lhs = this->asInteger();
        const auto rhs = value.asInteger();
        if(lhs.isFailed() || rhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("|", *this, value));
        return Ret<Value>::ok(Value{ lhs.value() | rhs.value() });
    }

    Ret<Value> Value::bitwiseLeftShift(const Value &value) const noexcept {
        const auto lhs = this->asInteger();
        const auto rhs = value.asInteger();
        if(lhs.isFailed() || rhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError("<<", *this, value));
        return Ret<Value>::ok(Value{ lhs.value() << rhs.value() });
    }

    Ret<Value> Value::bitwiseRightShift(const Value &value) const noexcept {
        const auto lhs = this->asInteger();
        const auto rhs = value.asInteger();
        if(lhs.isFailed() || rhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError(">>", *this, value));
        return Ret<Value>::ok(Value{ lhs.value() >> rhs.value() });
    }

    Ret<Value> Value::bitwiseUnsignedRightShift(const Value &value) const noexcept {
        const auto lhs = this->asInteger();
        const auto rhs = value.asInteger();
        if(lhs.isFailed() || rhs.isFailed())
            return Ret<Value>::err(ErrCode::TypeError, operandError(">>>", *this, value));
        return Ret<Value>::ok(Value{ static_cast<Integer>(static_cast<UInteger>(lhs.value()) >> rhs.value()) });
    }

    bool Value::equals(const Value &value) const noexcept {
        const ValueType t1 = this->type();
        const ValueType t2 = value.type();

        // 如果类型相同，进行直接比较
        if(t1 == t2) {
            switch(t1) {
                case ValueType::Integer: {
                    auto v1 = this->asInteger();
                    auto v2 = value.asInteger();
                    return !v1.isFailed() && !v2.isFailed() && v1.value() == v2.value();
                }
                case ValueType::Real: {
                    auto v1 = this->asReal();
                    auto v2 = value.asReal();
                    if(v1.isFailed() || v2.isFailed())
                        return false;
                    Real r1 = v1.value();
                    Real r2 = v2.value();
                    if(r1.isNan() || r2.isNan())
                        return false;
                    if(r1.isInfinity() && r2.isInfinity())
                        return r1.sign() == r2.sign();
                    return r1 == r2;
                }
                case ValueType::String: {
                    auto s1 = this->asString();
                    auto s2 = value.asString();
                    if(s1.isFailed() || s2.isFailed())
                        return false;
                    if(s1.value() == s2.value())
                        return true; // 相同指针
                    if(!s1.value() || !s2.value())
                        return false;
                    return *s1.value() == *s2.value();
                }
                case ValueType::Octet: {
                    auto o1 = this->asOctet();
                    auto o2 = value.asOctet();
                    if(o1.isFailed() || o2.isFailed())
                        return false;
                    if(o1.value() == o2.value())
                        return true; // 相同指针
                    if(!o1.value() || !o2.value())
                        return false;
                    if(o1.value()->getSize() != o2.value()->getSize())
                        return false;
                    return std::memcmp(o1.value()->getData(), o2.value()->getData(), o1.value()->getSize()) == 0;
                }
                case ValueType::Object: {
                    auto obj1 = this->asObject();
                    auto obj2 = value.asObject();
                    if(obj1.isFailed() || obj2.isFailed())
                        return false;
                    return obj1.value() == obj2.value(); // 指针比较，或根据需要深比较
                }
                case ValueType::Void:
                    return true;
                default:
                    return false;
            }
        }

        // 如果任一为String，尝试转换为String比较
        if(t1 == ValueType::String || t2 == ValueType::String) {
            Value lhs = *this;
            if(lhs.toString().isFailed())
                return false;
            Value rhsCopy = value;
            if(rhsCopy.toString().isFailed())
                return false;

            auto s1 = lhs.asString();
            auto s2 = rhsCopy.asString();
            if(s1.isFailed() || s2.isFailed())
                return false;
            if(!s1.value() && !s2.value())
                return true;
            if(!s1.value() || !s2.value())
                return false;
            return *s1.value() == *s2.value();
        }

        // 处理Void与数值/字符串的比较（相当于检查是否为0或空）
        if(t1 == ValueType::Void) {
            switch(t2) {
                case ValueType::Integer: {
                    auto v = value.asInteger();
                    return !v.isFailed() && v.value() == 0;
                }
                case ValueType::Real: {
                    auto v = value.asReal();
                    return !v.isFailed() && v.value().value() == 0.0;
                }
                default:
                    return false;
            }
        }

        if(t2 == ValueType::Void) {
            switch(t1) {
                case ValueType::Integer: {
                    auto v = this->asInteger();
                    return !v.isFailed() && v.value() == 0;
                }
                case ValueType::Real: {
                    auto v = this->asReal();
                    return !v.isFailed() && v.value().value() == 0.0;
                }
                default:
                    return false;
            }
        }

        // 否则，尝试转换为Real进行比较
        auto r1 = this->asReal();
        auto r2 = value.asReal();
        if(r1.isFailed() || r2.isFailed())
            return false;

        Real val1 = r1.value();
        Real val2 = r2.value();

        if(val1.isNan() || val2.isNan())
            return false;
        if(val1.isInfinity() && val2.isInfinity())
            return val1.sign() == val2.sign();
        return val1 == val2;
    }

    bool Value::discernEquals(const Value &value) const noexcept {
        if(this->type() == value.type()) {
            switch(this->type()) {
                case ValueType::Object:
                    return _data.object == value._data.object;
                case ValueType::String:
                case ValueType::Octet:
                    return equals(value);
                case ValueType::Void:
                    return true;
                case ValueType::Real: {
                    const Real r1 = _data.real;
                    const Real r2 = value._data.real;

                    if(r1.isNan() || r2.isNan())
                        return false;
                    if(r1.isInfinity() && r2.isInfinity())
                        return r1.sign() == r2.sign();
                    return r1 == r2;
                }
                case ValueType::Integer:
                    return _data.integer == value._data.integer;
            }
            return false;
        }
        return false;
    }

    bool Value::logicalAnd(const Value &value) const noexcept { return this->asBool() && value.asBool(); }

    bool Value::logicalOr(const Value &value) const noexcept { return this->asBool() || value.asBool(); }

    Ret<bool> Value::littlerThan(const Value &value) const noexcept {

        if(!this->isString() || !value.isString()) {
            if(this->isInteger() && value.isInteger()) {
                return Ret<bool>::ok(this->_data.integer < value._data.integer);
            }
            const auto lhs = this->asReal();
            const auto rhs = value.asReal();
            if(lhs.isFailed() || rhs.isFailed())
                return Ret<bool>::err(ErrCode::TypeError, operandError("<", *this, value));
            return Ret<bool>::ok(lhs.value() < rhs.value());
        }
        const auto lhs = this->asString();
        const auto rhs = value.asString();
        if(lhs.isFailed() || rhs.isFailed())
            return Ret<bool>::err(ErrCode::TypeError, operandError("<", *this, value));

        return Ret<bool>::ok(Common::toUtf16({ lhs.value()->getData(), lhs.value()->length() }) <
                             Common::toUtf16({ rhs.value()->getData(), rhs.value()->length() }));
    }

    Ret<bool> Value::greaterThan(const Value &value) const noexcept {

        if(!this->isString() || !value.isString()) {
            if(this->isInteger() && value.isInteger()) {
                return Ret<bool>::ok(this->_data.integer > value._data.integer);
            }
            const auto lhs = this->asReal();
            const auto rhs = value.asReal();
            if(lhs.isFailed() || rhs.isFailed())
                return Ret<bool>::err(ErrCode::TypeError, operandError(">", *this, value));
            return Ret<bool>::ok(lhs.value() > rhs.value());
        }

        const auto lhs = this->asString();
        const auto rhs = value.asString();
        if(lhs.isFailed() || rhs.isFailed())
            return Ret<bool>::err(ErrCode::TypeError, operandError(">", *this, value));

        return Ret<bool>::ok(Common::toUtf16({ lhs.value()->getData(), lhs.value()->length() }) >
                             Common::toUtf16({ rhs.value()->getData(), rhs.value()->length() }));
    }

    std::ostream &operator<<(std::ostream &os, const Value &d) {
        switch(d.type()) {
            case ValueType::Integer: {
                const auto r = d.asInteger();
                if(r.isFailed())
                    throw std::logic_error("Invalid type cast to Integer");
                return os << r.value();
            }
            case ValueType::Real: {
                const auto r = d.asReal();
                if(r.isFailed())
                    throw std::logic_error("Invalid type cast to Real");
                return os << r.value();
            }
            case ValueType::String: {
                const auto r = d.asString();
                if(r.isFailed())
                    throw std::logic_error("Invalid type cast to String");
                return os << "\"" << *r.value() << "\"";
            }
            case ValueType::Octet:
                return os << "<octet>";
            case ValueType::Object:
                return os << "<object>";
            case ValueType::Void:
                return os << "void";
        }
        return os << "unknown";
    }

} // namespace cial