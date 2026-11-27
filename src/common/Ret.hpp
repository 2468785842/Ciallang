//
// Created by LiDong on 2026/1/7.
//
#pragma once

#include <cassert>
#ifdef CIAL_RET_DIAGNOSTICS
#include <array>
#include <mutex>
#include <source_location>
#include <sstream>
#include <stdexcept>
#include <string>
#endif
#include "types/String.hpp"

namespace cial {
    enum class ErrCode {
        None,
        TypeError,
        RangeError,
        DivideByZero,
        InvalidCast,
    };

    struct Err : std::exception {
        ErrCode code{ ErrCode::None };
        String msg{};

        Err() = default;

        Err(const ErrCode code, String msg) noexcept : code(code), msg(std::move(msg)) {}

        Err(Err &&err) noexcept : code(err.code), msg(std::move(err.msg)) {}

        Err(const Err &err) noexcept : code(err.code), msg(err.msg) {}

        Err &operator=(Err &&err) noexcept {
            if(this != &err) {
                this->~Err();
                new(this) Err(std::move(err));
            }
            return *this;
        }

        Err &operator=(const Err &err) noexcept {
            if(this != &err) {
                this->~Err();
                new(this) Err(err);
            }
            return *this;
        }

        ~Err() noexcept override = default;

        [[nodiscard]] const char *what() const noexcept override { return msg.getData(); }
    };

#ifdef CIAL_RET_DIAGNOSTICS
    // Temporary KrKr2 KAG diagnostics. Disabled by default.
    namespace RetDebug {
        inline std::array<std::string, 32> failures{};
        inline size_t nextFailure = 0;
        inline size_t failureCount = 0;
        inline std::mutex failureMutex;
        [[noreturn]] inline void fail(const char *operation, const Err *error,
                                     std::source_location loc) {
            std::ostringstream out;
            out << "Ret::" << operation << " at " << loc.file_name() << ':'
                << loc.line() << " (" << loc.function_name() << ')';
            if(error)
                out << ": ErrCode=" << static_cast<int>(error->code)
                    << " message=" << error->what();
            else
                out << ": no stored error";
            auto message = out.str();
            {
                std::lock_guard<std::mutex> lock(failureMutex);
                failures[nextFailure] = message;
                nextFailure = (nextFailure + 1) % failures.size();
                if(failureCount < failures.size()) ++failureCount;
            }
            throw std::runtime_error(message);
        }
        [[nodiscard]] inline std::string dumpFailures() {
            std::lock_guard<std::mutex> lock(failureMutex);
            std::string result;
            const auto first = (nextFailure + failures.size() - failureCount) % failures.size();
            for(size_t i = 0; i < failureCount; ++i)
                result += failures[(first + i) % failures.size()] + "\n";
            return result;
        }
    } // namespace RetDebug
#endif

    template <typename T>
    class Ret {
    public:
        static Ret ok(T value) noexcept {
            Ret r;
            r._value = std::move(value);
            r._ok = true;
            return r;
        }

        static Ret err(const ErrCode code, String msg) noexcept {
            Ret r;
            r._error = Err{ code, std::move(msg) };
            r._ok = false;
            return r;
        }

        static Ret err(Err error) noexcept {
            Ret r;
            r._error = std::move(error);
            r._ok = false;
            return r;
        }

        [[nodiscard]] bool isOk() const noexcept { return _ok; }
        [[nodiscard]] bool isFailed() const noexcept { return !_ok; }

#ifdef CIAL_RET_DIAGNOSTICS
        [[nodiscard]] const T &value(
            std::source_location loc = std::source_location::current()) const {
            if(!_ok) RetDebug::fail("value", _error ? &*_error : nullptr, loc);
#else
        [[nodiscard]] const T &value() const {
            assert(_ok);
#endif
            return *_value;
        }

#ifdef CIAL_RET_DIAGNOSTICS
        [[nodiscard]] const Err &getErr(
            std::source_location loc = std::source_location::current()) const {
            if(_ok || !_error) RetDebug::fail("getErr", nullptr, loc);
#else
        [[nodiscard]] const Err &getErr() const {
            assert(!_ok);
#endif
            return *_error;
        }

        T unwrap(std::source_location loc = std::source_location::current()) {
#ifdef CIAL_RET_DIAGNOSTICS
            if(isFailed())
                RetDebug::fail("unwrap", &*_error, loc);
#else
            (void)loc;
#endif
            if(isFailed())
                throw *_error;
            return std::move(*_value);
        }

    private:
        bool _ok = false;
        Opt<T> _value;
        // 惰性构造：成功路径不创建 Err（Err 含 vptr 与 String，逐指令构造/析构代价高）
        Opt<Err> _error;
    };

    template <>
    class Ret<void> {
    public:
        static Ret ok() noexcept {
            Ret r;
            r._ok = true;
            return r;
        }

        static Ret err(const ErrCode code, String msg) noexcept {
            Ret r;
            r._error = Err{ code, std::move(msg) };
            r._ok = false;
            return r;
        }

        static Ret err(Err error) noexcept {
            Ret r;
            r._ok = false;
            r._error = std::move(error);
            return r;
        }

        [[nodiscard]] bool isOk() const noexcept { return _ok; }
        [[nodiscard]] bool isFailed() const noexcept { return !_ok; }

#ifdef CIAL_RET_DIAGNOSTICS
        [[nodiscard]] Err getErr(
            std::source_location loc = std::source_location::current()) const {
            if(_ok || !_error) RetDebug::fail("getErr", nullptr, loc);
#else
        [[nodiscard]] Err getErr() const {
            assert(!_ok);
#endif
            return *_error;
        }

    private:
        bool _ok = false;
        Opt<Err> _error;
    };

} // namespace cial
