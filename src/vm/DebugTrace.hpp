/*
 * 定向调试开关（仅排查用）：按环境变量选择性地打印少量成员读写/函数调用。
 * CIAL_TRACE_MEMBER=pose,poses,chstandinfo 逗号分隔成员名
 * CIAL_TRACE_CALL=_setDress,setPose  逗号分隔函数名
 * 与全量 CIAL_TRACE_DISPATCH 不同，输出规模只与关注的名字相关，可用于真实游戏。
 */
#pragma once

#include <cstdlib>
#include <string>
#include <string_view>

namespace cial::debug_trace {

    inline bool selected(const char *envName, const std::string_view name) {
        const char *value = std::getenv(envName);
        if(value == nullptr || *value == '\0' || name.empty())
            return false;
        const std::string_view list{ value };
        std::string_view::size_type pos = 0;
        while(pos <= list.size()) {
            auto comma = list.find(',', pos);
            if(comma == std::string_view::npos)
                comma = list.size();
            auto first = pos;
            while(first < comma && list[first] == ' ')
                ++first;
            auto last = comma;
            while(last > first && list[last - 1] == ' ')
                --last;
            if(list.substr(first, last - first) == name)
                return true;
            pos = comma + 1;
        }
        return false;
    }

    inline bool enabled(const char *envName) {
        const char *value = std::getenv(envName);
        return value != nullptr && *value != '\0';
    }
    inline bool member(const std::string_view name) { return selected("CIAL_TRACE_MEMBER", name); }
    inline bool call(const std::string_view name) { return selected("CIAL_TRACE_CALL", name); }

} // namespace cial::debug_trace
