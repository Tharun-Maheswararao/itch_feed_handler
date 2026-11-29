#include "fh/net/live_stats.hpp"

#include <cstdio>

namespace fh::net {

void LiveCounters::publish_latency(uint64_t samples, uint64_t p50, uint64_t p99, uint64_t max) noexcept {
    // Sequence lock without fences (ThreadSanitizer does not model them):
    // the fields are stored with release, so a reader that sees a new value
    // also sees the odd sequence before it, and loaded with acquire, so the
    // reader's second look at the sequence comes after them.
    constexpr auto rel = std::memory_order_release;
    const uint64_t s = book.seq.load(std::memory_order_relaxed);
    book.seq.store(s + 1, std::memory_order_relaxed);
    book.interval.store(get(book.interval) + 1, rel);
    book.samples.store(samples, rel);
    book.p50_ns.store(p50, rel);
    book.p99_ns.store(p99, rel);
    book.max_ns.store(max, rel);
    book.seq.store(s + 2, rel);
}

LiveSnapshot LiveCounters::read() const noexcept {
    LiveSnapshot s;
    s.packets_a = get(rx.packets_a);
    s.packets_b = get(rx.packets_b);
    s.packets_recovered = get(rx.packets_recovered);
    s.messages = get(rx.messages);
    s.duplicates = get(rx.duplicates);
    s.gaps = get(rx.gaps);
    s.gap_open = get(rx.gap_open) != 0;
    s.expected = get(rx.expected);
    s.overflow = get(rx.overflow);
    s.gap_requests = get(rx.gap_requests);
    s.snapshots_loaded = get(rx.snapshots_loaded);
    s.kernel_drops = get(rx.kernel_drops);
    s.sessions = get(rx.sessions);
    s.day_state = static_cast<char>(get(rx.day_state));
    s.book_msgs = get(book.book_msgs);
    // Sequence lock: retry while the book thread is replacing the latency.
    for (;;) {
        constexpr auto acq = std::memory_order_acquire;
        const uint64_t a = book.seq.load(acq);
        s.lat_interval = book.interval.load(acq);
        s.lat_samples = book.samples.load(acq);
        s.lat_p50_ns = book.p50_ns.load(acq);
        s.lat_p99_ns = book.p99_ns.load(acq);
        s.lat_max_ns = book.max_ns.load(acq);
        if ((a & 1) == 0 && book.seq.load(std::memory_order_relaxed) == a) break;
    }
    return s;
}

std::size_t format_json(const LiveSnapshot& s, uint64_t msgs_per_sec, char* buf, std::size_t n) noexcept {
    const char c = s.day_state;
    const char day[2] = {c >= 'A' && c <= 'Z' ? c : '\0', '\0'};
    const int len = std::snprintf(
        buf, n,
        "{\"t_ms\": %llu, \"final\": %s, \"packets_a\": %llu, \"packets_b\": %llu, \"packets_recovered\": %llu, "
        "\"messages\": %llu, \"book_msgs\": %llu, \"msgs_per_sec\": %llu, \"expected\": %llu, \"duplicates\": %llu, "
        "\"gaps\": %llu, \"gap_open\": %s, \"gap_requests\": %llu, \"snapshots_loaded\": %llu, \"overflow\": %llu, "
        "\"kernel_drops\": %llu, \"ring_depth\": %llu, \"sessions\": %llu, \"day_state\": \"%s\", \"lat_interval\": %llu, \"lat_samples\": %llu, "
        "\"p50_ns\": %llu, \"p99_ns\": %llu, \"max_ns\": %llu}\n",
        (unsigned long long)s.t_ms, s.final ? "true" : "false", (unsigned long long)s.packets_a, (unsigned long long)s.packets_b,
        (unsigned long long)s.packets_recovered, (unsigned long long)s.messages, (unsigned long long)s.book_msgs,
        (unsigned long long)msgs_per_sec, (unsigned long long)s.expected, (unsigned long long)s.duplicates, (unsigned long long)s.gaps,
        s.gap_open ? "true" : "false", (unsigned long long)s.gap_requests, (unsigned long long)s.snapshots_loaded,
        (unsigned long long)s.overflow, (unsigned long long)s.kernel_drops, (unsigned long long)s.ring_depth,
        (unsigned long long)s.sessions, day,
        (unsigned long long)s.lat_interval, (unsigned long long)s.lat_samples, (unsigned long long)s.lat_p50_ns,
        (unsigned long long)s.lat_p99_ns, (unsigned long long)s.lat_max_ns);
    if (len < 0) return 0;
    return static_cast<std::size_t>(len) < n ? static_cast<std::size_t>(len) : n - 1;
}

}  // namespace fh::net
