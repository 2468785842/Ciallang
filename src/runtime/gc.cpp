// Copyright (c) 2025/9/29 14:34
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

//
// Created by LiDon on 2025/9/29.
//

// CIAL_GC_STATS 读取环境变量；MSVC 的 getenv 在 /WX + clang 下会触发
// 「使用不安全 CRT 函数」的弃用错误。
#define _CRT_SECURE_NO_WARNINGS

#include "gc.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fmt/format.h>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <vector>

namespace cial {

    namespace {
        // CIAL_GC_STATS：池接近耗尽时打印存活对象类型分布，用来判断是哪种对象
        // 在滞留（真实游戏里通常是脚本派生原生类的实例及其包装）。
        thread_local bool collecting = false;
        void reportPoolStats(const MarkSweep &pool) {
            const char *flag = std::getenv("CIAL_GC_STATS");
            if(flag == nullptr || *flag == '\0')
                return;
            const bool after = collecting;
            collecting = !collecting;
            std::unordered_map<std::string, u32> histogram;
            u32 live{ 0 };
            pool.visitLive([&](const MarkSweepHeader &node) {
                ++live;
                ++histogram[typeid(node).name()];
            });
            std::vector<std::pair<u32, std::string>> sorted;
            sorted.reserve(histogram.size());
            for(auto &[name, count] : histogram)
                sorted.emplace_back(count, name);
            std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
            std::fprintf(stderr, "[cial-gc] %s live objects=%u types=%zu\n", after ? "after-collect" : "before-collect",
                         live, sorted.size());
            for(size_t i = 0; i < sorted.size() && i < 12; ++i)
                std::fprintf(stderr, "[cial-gc]   %6u %s\n", sorted[i].first, sorted[i].second.c_str());
        }
    } // namespace

    MarkSweepHeader *MarkSweep::findIdleNode(const MarkFunc &mark) {
        find();
        if(!_nextFree) {
            reportPoolStats(*this);
            collect(mark);
            reportPoolStats(*this);
        }
        find();

        // 队列暂时保留了一整池对象时提供回调所需的分配空间。
        if(!_nextFree && !pendingFinalizers.empty()) {
            auto *extra = initFreeList(64);
            _freeNodes += 64;
            auto *tail = extra;
            while(tail->_next)
                tail = tail->_next;
            tail->_next = _head;
            _head = _nextFree = extra;
        }
        if(!_nextFree) {
            // 池耗尽是可恢复的运行期错误：由宿主按 std::exception 处理，
            // 不再 abort 或返回空指针（allocate 会解引用空节点）
            auto [used, total] = memoryInfo();
            throw std::runtime_error(fmt::format("GC pool exhausted (out of memory): used {}/{} bytes", used, total));
        }

        return _nextFree;
    }

    void MarkSweep::sweep() {
        for(MarkSweepHeader *cursor = _head; cursor; cursor = cursor->_next) {
            if(cursor->_isFree)
                continue;

            if(cursor->_marked)
                cursor->_marked = false;
            else {
                auto *next = cursor->_next;
                cursor->~MarkSweepHeader();
                new(cursor) MarkSweepHeader{};
                cursor->_next = next;
                cursor->_isFree = true;
                cursor->_marked = false;
                _nextFree = cursor;
                ++_freeNodes;
            }
        }
    }

    void MarkSweep::destroyObjects() {
        pendingFinalizers.clear();
        for(auto *cursor = _head; cursor; cursor = cursor->_next) {
            if(cursor->_isFree)
                continue;
            auto *next = cursor->_next;
            cursor->~MarkSweepHeader();
            new(cursor) MarkSweepHeader{};
            cursor->_next = next;
            cursor->_isFree = true;
            ++_freeNodes;
        }
        _nextFree = _head;
    }

    std::pair<u32, u32> MarkSweep::memoryInfo() const {
        u32 used{ 0 };
        u32 total{ 0 };
        for(const MarkSweepHeader *cursor = _head; cursor; cursor = cursor->_next) {
            if(!cursor->_isFree) {
                used += NODE_SIZE;
            }
            total += NODE_SIZE;
        }

        return { used, total };
    }

} // namespace cial