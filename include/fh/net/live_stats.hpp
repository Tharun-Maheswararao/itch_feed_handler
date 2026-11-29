// Live counters for a running receiver, written once an interval as JSON
// lines (itch_receiver --stats FILE). A feed handler has to be watched while
// it runs, not only read about afterwards.
//
// Every field has exactly one writer thread, the receiver or the book
// thread, each on its own cache lines, which stores with relaxed atomics
// after each batch; the stats thread only loads. No locks and nothing on the
// hot path but a few plain stores. The latency fields are one interval's
// percentiles, replaced together under a sequence counter so the stats
// thread never prints p50 from one interval and p99 from another.
//
// The stats thread formats integers only (floating-point printf may allocate
// in some C libraries) into a stack buffer and calls write(): it never
// allocates, so the heap-allocations-after-warmup check covers it too.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace fh::net {

struct LiveSnapshot {
    uint64_t t_ms = 0;  // since the receiver started
    uint64_t packets_a = 0, packets_b = 0, packets_recovered = 0, messages = 0, book_msgs = 0;
    uint64_t duplicates = 0, gaps = 0, expected = 0, overflow = 0, gap_requests = 0, snapshots_loaded = 0;
    uint64_t kernel_drops = 0, ring_depth = 0, sessions = 0;
    char day_state = 0;  // last ITCH system event code (O S Q M E C), 0 before any
    bool gap_open = false;
    uint64_t lat_interval = 0, lat_samples = 0, lat_p50_ns = 0, lat_p99_ns = 0, lat_max_ns = 0;
    bool final = false;
};

class LiveCounters {
public:
    using C = std::atomic<uint64_t>;

    // Receiver thread.
    struct alignas(64) Rx {
        C packets_a{0}, packets_b{0}, packets_recovered{0}, messages{0}, duplicates{0}, gaps{0}, gap_open{0};
        C expected{1}, overflow{0}, gap_requests{0}, snapshots_loaded{0}, kernel_drops{0}, sessions{0}, day_state{0};
    } rx;

    // Book thread.
    struct alignas(64) Book {
        C book_msgs{0};
        C seq{0};  // odd while the latency fields are being replaced
        C interval{0}, samples{0}, p50_ns{0}, p99_ns{0}, max_ns{0};
    } book;

    static void put(C& c, uint64_t v) noexcept { c.store(v, std::memory_order_relaxed); }
    static uint64_t get(const C& c) noexcept { return c.load(std::memory_order_relaxed); }

    // Book thread: one finished interval's latency.
    void publish_latency(uint64_t samples, uint64_t p50, uint64_t p99, uint64_t max) noexcept;

    // Any thread. ring_depth and t_ms are filled in by the caller.
    LiveSnapshot read() const noexcept;
};

// One JSON object and a newline, into buf. Returns the length (<= n - 1).
// msgs_per_sec is the caller's rate over the last interval.
std::size_t format_json(const LiveSnapshot& s, uint64_t msgs_per_sec, char* buf, std::size_t n) noexcept;

}  // namespace fh::net
