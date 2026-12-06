#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace vaapi_recorder {

/// Fixed-size log-bucket histogram for per-session latency collection.
///
/// Keeping every frame's duration is wasteful:
/// an hour at 60 fps would be hundreds of thousands of samples per stage. The
/// buckets cover sub-microsecond to second-scale stalls while staying tiny and
/// allocation-free after construction. Recording is opt-in so the production
/// path pays only one relaxed atomic load per frame.
class DurationHistogram {
public:
    static constexpr size_t kBuckets = 256;

    void setEnabled(bool enabled) { m_enabled.store(enabled, std::memory_order_relaxed); }
    bool enabled() const { return m_enabled.load(std::memory_order_relaxed); }

    void record(std::chrono::steady_clock::duration duration) {
        if (!m_enabled.load(std::memory_order_relaxed)) return;

        auto micros = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
        if (micros < 0) micros = 0;

        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_buckets[static_cast<size_t>(bucketFor(static_cast<uint64_t>(micros)))];
        ++m_count;
    }

    struct Summary {
        uint64_t count = 0;
        double p50Ms = 0.0;
        double p95Ms = 0.0;
        double p99Ms = 0.0;
        double maxMs = 0.0;
    };

    Summary summary() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        Summary result;
        result.count = m_count;
        if (m_count == 0) return result;

        const uint64_t p50Rank = (m_count + 1) / 2;
        const uint64_t p95Rank = (m_count * 95 + 99) / 100;
        const uint64_t p99Rank = (m_count * 99 + 99) / 100;
        uint64_t seen = 0;
        bool gotP50 = false;
        bool gotP95 = false;
        for (size_t i = 0; i < kBuckets; ++i) {
            if (m_buckets[i] == 0) continue;
            seen += m_buckets[i];
            if (!gotP50 && seen >= p50Rank) {
                result.p50Ms = bucketUpperUs(i) / 1000.0;
                gotP50 = true;
            }
            if (!gotP95 && seen >= p95Rank) {
                result.p95Ms = bucketUpperUs(i) / 1000.0;
                gotP95 = true;
            }
            if (seen >= p99Rank) {
                result.p99Ms = bucketUpperUs(i) / 1000.0;
                break;
            }
        }
        for (size_t i = kBuckets; i > 0; --i) {
            if (m_buckets[i - 1] != 0) {
                result.maxMs = bucketUpperUs(i - 1) / 1000.0;
                break;
            }
        }
        return result;
    }

private:
    static size_t bucketFor(uint64_t micros) {
        if (micros == 0) return 0;

        // Eight sub-buckets per power of two gives ~12.5% resolution, which is
        // plenty for p50/p95 guardrail comparisons.
        unsigned bit = 0;
        for (uint64_t value = micros; value > 1; value >>= 1) ++bit;
        const unsigned shift = bit > 3 ? bit - 3 : 0;
        const unsigned fraction = static_cast<unsigned>((micros >> shift) & 7u);
        return std::min<size_t>(static_cast<size_t>(bit) * 8u + fraction, kBuckets - 1);
    }

    static double bucketUpperUs(size_t bucket) {
        const unsigned bit = static_cast<unsigned>(bucket / 8);
        const unsigned fraction = static_cast<unsigned>(bucket % 8);
        if (bit >= 40) return 1.0e9; // clamp the top of the histogram at 1000 s
        const uint64_t base = uint64_t{1} << bit;
        const uint64_t step = std::max<uint64_t>(1, base / 8);
        return static_cast<double>(base + static_cast<uint64_t>(fraction + 1) * step - 1);
    }

    mutable std::mutex m_mutex;
    std::array<uint64_t, kBuckets> m_buckets{};
    uint64_t m_count = 0;
    std::atomic<bool> m_enabled{false};
};

} // namespace vaapi_recorder
