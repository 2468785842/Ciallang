/*
 * Copyright (c) 2024/6/23 下午8:18
 *
 * /\  _` \   __          /\_ \  /\_ \
 * \ \ \/\_\ /\_\     __  \//\ \ \//\ \      __      ___      __
 *  \ \ \/_/_\/\ \  /'__`\  \ \ \  \ \ \   /'__`\  /' _ `\  /'_ `\
 *   \ \ \L\ \\ \ \/\ \L\.\_ \_\ \_ \_\ \_/\ \L\.\_/\ \/\ \/\ \L\ \
 *    \ \____/ \ \_\ \__/.\_\/\____\/\____\ \__/.\_\ \_\ \_\ \____ \
 *     \/___/   \/_/\/__/\/_/\/____/\/____/\/__/\/_/\/_/\/_/\/___L\ \
 *                                                            /\____/
 *                                                            \_/__/
 *
 */
#pragma once

#include <chrono>
#include <cstdlib>
#include <functional>
#include <new>

#include "types/Types.hpp"

namespace cial::vm {
    class VMState;
}

namespace cial {

    class MarkSweepHeader {
        friend class MarkSweep;
        friend class Runtime;

    public:
        MarkSweepHeader() = default;
        virtual ~MarkSweepHeader() = default;

        virtual bool needsFinalization() const noexcept { return false; }
        virtual bool canFinalizeIn(const vm::VMState &) const noexcept { return true; }
        virtual void finalizeDeferred(vm::VMState &) {}

        // 标记自身并入队；子对象遍历延后到 drainMarkQueue（显式工作队列），
        // 深对象图不再消耗宿主线程栈。守卫语义与旧递归版一致：对象图可能有环，
        // 已标记节点不得重复入队，否则遍历不终止。
        virtual void marked() noexcept {
            if(!_marked) {
                _marked = true;
                markQueue().push_back(this);
            }
        }

        // 枚举子对象：仅在自身已标记、由工作队列弹出时调用（无并发、无重入）。
        // 子对象经 marked()（基类）标记并入队；默认无子对象。
        virtual void markChildren() noexcept {}

        // 标记工作队列：仅由 VM 安全点的 collect/drainMarkQueue 访问（单线程协议，
        // 见 MarkSweep::collect 注释），每线程一份避免多 Runtime 串扰
        static Vec<MarkSweepHeader *> &markQueue() noexcept {
            static thread_local Vec<MarkSweepHeader *> queue;
            return queue;
        }

    protected:
        // 派生类 markChildren() 遍历子对象；漏调基类标记语义由基类 marked() 承担，
        // 派生类不再自行判守卫
        bool _marked{ false };

    private:
        MarkSweepHeader *_next{ nullptr };
        bool _isFree{ false };
    };

    // 类型 trait
    // template <typename T>
    // static constexpr bool is_gc_object_v = std::is_base_of_v<RefCountHeader, T>;

    static constexpr size_t NODE_SIZE = 512; // Byte

    class MarkSweep {
        friend class Runtime;

    public:
        using MarkFunc = std::function<void()>;
        explicit MarkSweep(const size_t size) : _lowWatermark(size / 4), _maxNodes(nodesCap(size)) { growBy(size); }

        ~MarkSweep() {
            destroyObjects();
            for(MarkSweepHeader *cursor = _head; cursor; cursor = cursor->_next)
                cursor->~MarkSweepHeader();
            for(void *arena : _arenas)
                free(arena);
        }

        // 排空标记队列：弹出已标记节点并枚举其子对象，子对象经 marked() 再入队，
        // 直至队列为空。标记集合与旧递归遍历一致，仅访问顺序不同（对 sweep 与
        // 弱引用不可观察）；队列峰值 ≤ 活跃对象数（每项一个指针）
        static void drainMarkQueue() noexcept {
            auto &queue = MarkSweepHeader::markQueue();
            while(!queue.empty()) {
                MarkSweepHeader *node = queue.back();
                queue.pop_back();
                node->markChildren();
            }
        }

        void collect(const MarkFunc &mark) {
            const auto collectStart = std::chrono::steady_clock::now();
            mark();
            drainMarkQueue();
            const auto afterMark = std::chrono::steady_clock::now();
            // 先快照所有不可达对象，再标记队列；对象之间的环不能使另一个
            // 待终结对象被遗漏。回调仅由 VM 安全点执行，绝不在 sweep 重入。
            const size_t first = pendingFinalizers.size();
            size_t kept = 0;
            for(const auto *node : finalizable) {
                if(node->_isFree)
                    continue; // 已在上轮被回收
                finalizable[kept++] = const_cast<MarkSweepHeader *>(node);
                if(!node->_marked && node->needsFinalization())
                    pendingFinalizers.push_back(const_cast<MarkSweepHeader *>(node));
            }
            finalizable.resize(kept);
            for(size_t i = first; i < pendingFinalizers.size(); ++i)
                pendingFinalizers[i]->marked();
            drainMarkQueue();
            const auto afterFinalizers = std::chrono::steady_clock::now();
            sweep();
            const auto afterSweep = std::chrono::steady_clock::now();
            const auto span = [](auto from, auto to) {
                return std::chrono::duration<double, std::milli>(to - from).count();
            };
            collectMarkMs += span(collectStart, afterMark);
            collectFinalMs += span(afterMark, afterFinalizers);
            collectSweepMs += span(afterFinalizers, afterSweep);
            // 停顿统计（CIAL_GC_STATS 时由宿主在关停前打印）
            const auto elapsed =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - collectStart).count();
            ++collectCount;
            collectTotalMs += elapsed;
            if(elapsed > collectMaxMs)
                collectMaxMs = elapsed;
        }

        // 无空闲节点时触发 collect，终结对象占满残余节点时扩池；仍无可分配
        // 节点则抛出 std::runtime_error，绝不返回空指针
        MarkSweepHeader *findIdleNode(const MarkFunc &mark);

        // 池满才回收会让整池都在装垃圾：真实游戏里回收后存活约 2.3 万节点，
        // 而分配高峰可达十余万。低于水位就提前回收，池子不必按垃圾峰值配置。
        void collectIfLow(const MarkFunc &mark) {
            if(_freeNodes < _lowWatermark)
                collect(mark);
        }
        [[nodiscard]] size_t freeNodes() const noexcept { return _freeNodes; }
        [[nodiscard]] size_t capacity() const noexcept { return _capacity; }

        void setLowWatermark(const size_t watermark) noexcept { _lowWatermark = watermark; }

        void sweep();
        void destroyObjects(); // 释放 C++ 资源；不执行脚本终结回调

        Vec<MarkSweepHeader *> pendingFinalizers;
        // 需要终结的对象注册表：回收时只遍历它，不再为找"不可达且需终结"的对象
        // 整池扫一遍（实测那一步占单次停顿的 45%）。
        Vec<MarkSweepHeader *> finalizable;
        void registerFinalizable(MarkSweepHeader *node) { finalizable.push_back(node); }
        bool drainingFinalizers{ false };

        // Byte Unit
        [[nodiscard]] std::pair<u32, u32> memoryInfo() const;

        // 诊断用：遍历存活节点（CIAL_GC_STATS 的类型直方图）。
        template <typename Visitor>
        void visitLive(Visitor visit) const {
            for(const MarkSweepHeader *cursor = _head; cursor; cursor = cursor->_next)
                if(!cursor->_isFree)
                    visit(*cursor);
        }

    private:
        MarkSweepHeader *_head{ nullptr };
        MarkSweepHeader *_freeList{ nullptr };
        size_t _freeNodes{ 0 };
        // 停顿统计：回收次数/总耗时/最长一次，关停时随 CIAL_GC_DUMP 一起打印。
        size_t collectCount{ 0 };
        double collectTotalMs{ 0 };
        double collectMaxMs{ 0 };
        double collectMarkMs{ 0 };
        double collectFinalMs{ 0 };
        double collectSweepMs{ 0 };
        size_t _lowWatermark{ 0 };
        size_t _capacity{ 0 };
        size_t _maxNodes{ 0 };
        Vec<void *> _arenas{};

        // 扩容上限：默认是初始容量的 4 倍，可用 CIAL_GC_MAX_NODES 覆盖。池子按需
        // 增长是为了不让"存活对象接近容量"变成每次分配都整池回收（真实游戏里
        // 表现为进程 100% CPU、每帧越来越慢），上限则防止真正的泄漏吃光内存。
        static size_t nodesCap(const size_t initial) noexcept {
            if(const char *value = std::getenv("CIAL_GC_MAX_NODES")) {
                const long long parsed = std::strtoll(value, nullptr, 10);
                if(parsed > 0 && parsed < (1LL << 24))
                    return static_cast<size_t>(parsed);
            }
            return initial * 4;
        }

        // 空闲节点把“下一个空闲节点”存放在载荷首字节：对象析构后载荷没人用，
        // 这样不必给每个节点加成员（不会顶到 NODE_SIZE 上限），分配也是 O(1)，
        // 不用再从头扫描整块池找空闲位。
        static MarkSweepHeader *&freeLink(MarkSweepHeader *node) noexcept {
            return *reinterpret_cast<MarkSweepHeader **>(reinterpret_cast<unsigned char *>(node) +
                                                         sizeof(MarkSweepHeader));
        }

        // 一整块连续内存链成遍历链与空闲链。逐节点 malloc 会让 50 万个 512 B 块
        // 散落在堆上：分配/清扫全是不命中的随机访问，启动也要 50 万次 malloc。
        MarkSweepHeader *initArena(const size_t count) {
            const size_t bytes = count * NODE_SIZE;
            auto *base = static_cast<unsigned char *>(malloc(bytes));
            if(base == nullptr)
                throw std::bad_alloc();
            _arenas.push_back(base);
            _capacity += count;
            _freeNodes += count;

            MarkSweepHeader *head = nullptr;
            for(size_t i = count; i-- > 0;) {
                auto *node = new(base + i * NODE_SIZE) MarkSweepHeader{};
                node->_marked = false;
                node->_isFree = true;
                node->_next = head;
                freeLink(node) = _freeList;
                _freeList = node;
                head = node;
            }
            return head;
        }

        // 建一段新节点，并接到遍历链（_head）最前面。忘记接线的话这段节点虽然
        // 能分配，却永远扫不到、也析构不到。
        void growBy(const size_t count) {
            MarkSweepHeader *segment = initArena(count);
            MarkSweepHeader *tail = segment;
            while(tail->_next != nullptr)
                tail = tail->_next;
            tail->_next = _head;
            _head = segment;
        }

        // 池满且回收腾不出空间时扩容一段，返回是否扩容成功。
        bool grow() {
            const size_t extra = _capacity / 2 > 65536 ? _capacity / 2 : 65536;
            if(_capacity + extra > _maxNodes)
                return false;
            growBy(extra);
            return true;
        }
    };

} // namespace cial
