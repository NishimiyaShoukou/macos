// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace gaokun {

// Power-of-2 buckets covering [256 B .. 64 KiB] inside existing 256 KiB small-buffer slabs.
static constexpr uint64_t kSmallBufViewMinBytes = 256ULL;
static constexpr uint64_t kSmallBufViewMaxBytes = 64ULL * 1024ULL;
static constexpr size_t kSmallBufViewBucketCount = 9u; // 256, 512, 1K, 2K, 4K, 8K, 16K, 32K, 64K
static constexpr size_t kSmallBufViewMaxIdleCount = 128u;
static constexpr uint64_t kSmallBufViewMaxIdleBytes = 1024ULL * 1024ULL; // 1 MiB cap inside existing slabs

static inline uint64_t smallBufViewBucketBytes(uint64_t length) noexcept {
    if (length == 0ULL || length > kSmallBufViewMaxBytes) return 0ULL;
    uint64_t b = kSmallBufViewMinBytes;
    while (b < length) {
        b <<= 1u;
    }
    return b;
}

static inline int smallBufViewBucketIndex(uint64_t bucketBytes) noexcept {
    if (bucketBytes < kSmallBufViewMinBytes || bucketBytes > kSmallBufViewMaxBytes) return -1;
    if ((bucketBytes & (bucketBytes - 1ULL)) != 0ULL) return -1;
    int idx = 0;
    uint64_t v = bucketBytes >> 8u; // 256 -> 1
    while (v > 1ULL) {
        v >>= 1u;
        ++idx;
    }
    return (idx >= 0 && static_cast<size_t>(idx) < kSmallBufViewBucketCount) ? idx : -1;
}

// Bounded FIFO-evicting per-bucket idle view cache for NMV2SmallBufferSlab buffer views.
// Caller owns synchronization (e.g. `_smallBufLock`) and destroys evicted entries outside the lock.
template <typename Entry>
class SmallBufViewCache {
public:
    SmallBufViewCache(size_t maxCount = kSmallBufViewMaxIdleCount,
                      uint64_t maxBytes = kSmallBufViewMaxIdleBytes) noexcept
        : maxCount_(maxCount), maxBytes_(maxBytes) {}

    size_t count() const noexcept { return count_; }
    uint64_t bytes() const noexcept { return bytes_; }
    bool empty() const noexcept { return count_ == 0u; }

    // Pop an MRU idle view from the exact bucket `bucketBytes`.
    bool pop(uint64_t bucketBytes, Entry &out) {
        const int idx = smallBufViewBucketIndex(bucketBytes);
        if (idx < 0) return false;
        auto &q = buckets_[static_cast<size_t>(idx)];
        if (q.empty()) return false;
        out = std::move(q.back().entry);
        const uint64_t sz = q.back().size;
        q.pop_back();
        count_ -= 1u;
        bytes_ = (bytes_ >= sz) ? (bytes_ - sz) : 0ULL;
        return true;
    }

    // Push a retired view of size `bucketBytes`, appending any FIFO-evicted victims to `evicted`.
    // Returns false (without modifying cache) if `bucketBytes` is invalid or exceeds `maxBytes_`.
    bool push(uint64_t bucketBytes, Entry entry, std::vector<Entry> &evicted) {
        const int idx = smallBufViewBucketIndex(bucketBytes);
        if (idx < 0 || maxCount_ == 0u || bucketBytes > maxBytes_) return false;
        while (count_ >= maxCount_ || bytes_ + bucketBytes > maxBytes_) {
            if (!evictOldest(evicted)) return false;
        }
        buckets_[static_cast<size_t>(idx)].push_back(Slot{std::move(entry), bucketBytes, nextSeq_++});
        count_ += 1u;
        bytes_ += bucketBytes;
        return true;
    }

    // Drain every cached entry (for fault purge, memory-pressure reclaim, or device teardown).
    void drainAll(std::vector<Entry> &out) {
        if (count_ == 0u) return;
        out.reserve(out.size() + count_);
        for (size_t i = 0; i < kSmallBufViewBucketCount; ++i) {
            auto &q = buckets_[i];
            while (!q.empty()) {
                out.push_back(std::move(q.front().entry));
                q.pop_front();
            }
        }
        count_ = 0u;
        bytes_ = 0ULL;
    }

private:
    struct Slot {
        Entry entry;
        uint64_t size;
        uint64_t seq;
    };

    bool evictOldest(std::vector<Entry> &evicted) {
        size_t bestIdx = kSmallBufViewBucketCount;
        uint64_t bestSeq = UINT64_MAX;
        for (size_t i = 0; i < kSmallBufViewBucketCount; ++i) {
            if (!buckets_[i].empty() && buckets_[i].front().seq < bestSeq) {
                bestSeq = buckets_[i].front().seq;
                bestIdx = i;
            }
        }
        if (bestIdx >= kSmallBufViewBucketCount) return false;
        auto &q = buckets_[bestIdx];
        evicted.push_back(std::move(q.front().entry));
        const uint64_t sz = q.front().size;
        q.pop_front();
        count_ -= 1u;
        bytes_ = (bytes_ >= sz) ? (bytes_ - sz) : 0ULL;
        return true;
    }

    size_t maxCount_;
    uint64_t maxBytes_;
    size_t count_ = 0u;
    uint64_t bytes_ = 0ULL;
    uint64_t nextSeq_ = 1ULL;
    std::deque<Slot> buckets_[kSmallBufViewBucketCount];
};

} // namespace gaokun
