// bitcask/index_lane_set.hpp — 同一目录下各检索句柄的索引车道登记表（15.4.2）。
//
// 同进程内同目录的句柄共享一份 IndexAuthority（key 位置、LSN 分配），但文本 / 向量 / docmap 是每个
// Cask 自己的。写者提交的每个 LSN（索引任务或「已完成」）必须送达**全部**车道：否则别的句柄搜不到这次
// 写入，而它的读屏障按共享的 next_ord 等待，会永远等一个不来的 LSN。
//
// 登记与分发的先后：attach 在独占锁内取起始 LSN 并登记，分发在共享锁内进行。于是对任一 LSN，要么
// 分配早于登记（< 起始 LSN，登记方登记之后再扫 data 文件即可看到，或随后仍会送达），要么一定送达。
//
// 公平：glibc 的读写锁偏向读者，写者不断时登记 / 注销可能一直拿不到独占锁；故有独占方在等时，
// 新来的分发先到 gate_ 上让一让。不得在 for_each 的回调里等待别的线程的分发。
//
// 锁：分发持共享锁期间可能因目标队列满而阻塞；消费线程不取本锁，故必然推进。

#pragma once

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace bitcask {

struct IndexLane;

class IndexLaneSet {
public:
    // make() 在独占锁内执行（取起始 LSN + 建车道），返回的车道登记入表。
    template <class Make>
    IndexLane* attach(Make&& make) {
        Exclusive lk(*this);
        lanes_.reserve(lanes_.size() + 1);  // 先备好空间：建成车道后不再抛
        IndexLane* lane = make();
        if (lane) lanes_.push_back(lane);
        return lane;
    }
    // 返回后不会再有分发触碰该车道（须先于车道注销调用）。
    void detach(IndexLane* lane) noexcept {
        Exclusive lk(*this);
        std::erase(lanes_, lane);
    }
    template <class Fn>
    void for_each(Fn&& fn) const {
        if (waiting_.load(std::memory_order_relaxed) != 0) {
            std::lock_guard<std::mutex> g(gate_);
        }
        std::shared_lock lk(mu_);
        for (IndexLane* l : lanes_) fn(l);
    }

private:
    struct Exclusive {
        explicit Exclusive(IndexLaneSet& s) : s_(s) {
            s_.waiting_.fetch_add(1, std::memory_order_relaxed);
            gate_ = std::unique_lock(s_.gate_);
            lk_   = std::unique_lock(s_.mu_);
        }
        ~Exclusive() { s_.waiting_.fetch_sub(1, std::memory_order_relaxed); }
        Exclusive(const Exclusive&) = delete;
        Exclusive& operator=(const Exclusive&) = delete;

    private:
        IndexLaneSet&                       s_;
        std::unique_lock<std::mutex>        gate_;
        std::unique_lock<std::shared_mutex> lk_;
    };

    mutable std::mutex        gate_;
    std::atomic<unsigned>     waiting_{0};
    mutable std::shared_mutex mu_;
    std::vector<IndexLane*>   lanes_;
};

}  // namespace bitcask
