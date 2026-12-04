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

#include "gc.hpp"

#include "Runtime.hpp"
#include "types/Class.hpp"
#include "types/String.hpp"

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
            // CIAL_GC_STATS_FILE：把同一份统计追加到文件，长跑时不受 stderr
            // 保留行数限制影响。
            FILE *sink = stderr;
            FILE *file = nullptr;
            if(const char *path = std::getenv("CIAL_GC_STATS_FILE"); path != nullptr && *path != '\0')
                file = std::fopen(path, "a");
            if(file)
                sink = file;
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
            std::fprintf(sink, "[cial-gc] %s live objects=%u types=%zu\n", after ? "after-collect" : "before-collect",
                         live, sorted.size());
            for(size_t i = 0; i < sorted.size() && i < 12; ++i)
                std::fprintf(sink, "[cial-gc]   %6u %s\n", sorted[i].first, sorted[i].second.c_str());
            if(file)
                std::fclose(file);
        }
    } // namespace

    MarkSweepHeader *MarkSweep::findIdleNode(const MarkFunc &mark) {
        // 只在空闲链为空时进来：分配路径是 O(1) 取链头，不再扫描整块池。
        reportPoolStats(*this);
        collect(mark);
        reportPoolStats(*this);

        // 回收后空闲节点仍低于水位，说明存活对象已经接近池容量：这样继续分配只会
        // 每次都整池回收（真实游戏里表现为 100% CPU、每帧越来越慢），扩容一段。
        if(_freeNodes < _lowWatermark)
            grow();

        // 终结回调需要留出执行空间：一池对象都在等待终结时补一小段。
        if(_freeList == nullptr && !pendingFinalizers.empty())
            initArena(64);

        if(_freeList == nullptr) {
            // 池耗尽是可恢复的运行期错误：由宿主按 std::exception 处理，
            // 不再 abort 或返回空指针（allocate 会解引用空节点）
            auto [used, total] = memoryInfo();
            throw std::runtime_error(fmt::format("GC pool exhausted (out of memory): used {}/{} bytes", used, total));
        }

        return _freeList;
    }

    // 一次扫完整池。清扫必须和标记在同一个安全点内完成：解释器在两次分配之间
    // 会用裸指针持有对象，把清扫摊到分配路径上会把这些对象释放掉（实测崩溃）。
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
                freeLink(cursor) = _freeList;
                _freeList = cursor;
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
            freeLink(cursor) = _freeList;
            _freeList = cursor;
            ++_freeNodes;
        }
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


    void Runtime::debugDumpLiveClasses(FILE *sink) const {
        std::unordered_map<std::string, u32> byClass;
        std::unordered_map<std::string, u32> byType;
        markSweep.visitLive([&](const MarkSweepHeader &node) {
            ++byType[typeid(node).name()];
            if(const auto *obj = dynamic_cast<const DataObject *>(&node)) {
                const auto *meta = obj->klass() ? obj->klass()->meta : nullptr;
                std::string name = "<no-class>";
                if(meta) {
                    if(const AtomEntry *entry = atomTable.get(meta->className); entry && entry->str)
                        name = entry->str->toStdStr();
                }
                ++byClass[name];
            }
        });
        std::vector<std::pair<u32, std::string>> sorted;
        for(auto &[name, count] : byClass)
            sorted.emplace_back(count, name);
        std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        u32 live = 0;
        for(auto &[name, count] : byType)
            live += count;
        std::fprintf(sink,
                     "[cial-gc] collections=%zu total=%.1fms max=%.2fms live=%u "
                     "capacity=%zu\n",
                     markSweep.collectCount, markSweep.collectTotalMs, markSweep.collectMaxMs, live,
                     markSweep.capacity());
        std::fprintf(sink, "[cial-gc] breakdown mark=%.1fms finalizers=%.1fms sweep=%.1fms\n", markSweep.collectMarkMs,
                     markSweep.collectFinalMs, markSweep.collectSweepMs);
        std::fprintf(sink, "[cial-gc] live script instances=%zu classes=%zu\n", byClass.size(), sorted.size());
        for(size_t i = 0; i < sorted.size() && i < 24; ++i)
            std::fprintf(sink, "[cial-gc]  %6u %s\n", sorted[i].first, sorted[i].second.c_str());
        std::vector<std::pair<u32, std::string>> types;
        for(auto &[name, count] : byType)
            types.emplace_back(count, name);
        std::sort(types.begin(), types.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        for(size_t i = 0; i < types.size() && i < 12; ++i)
            std::fprintf(sink, "[cial-gc]  %6u %s\n", types[i].first, types[i].second.c_str());
    }

} // namespace cial
