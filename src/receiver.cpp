#include "fh/net/receiver.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <memory>
#include <thread>

#include "fh/book/apply.hpp"
#include "fh/book/fifo_book.hpp"
#include "fh/book/lookahead.hpp"
#include "fh/net/live_stats.hpp"
#include "fh/net/recording.hpp"
#include "fh/net/udp.hpp"
#include "fh/queue/spsc_queue.hpp"
#include "fh/recovery/snapshot.hpp"
#include "fh/util/platform.hpp"

namespace fh::net {

namespace {

using clk = std::chrono::steady_clock;
using Ring = SpscQueue<Msg, 1 << 16>;

// Runs on the receiver thread: the arbiter's in-order output.
struct RxSink {
    RxSink(Ring& r, uint32_t s, std::FILE* c) : ring(r), shift(s), capture(c) {}

    Ring& ring;
    uint32_t shift;
    std::FILE* capture;
    ParseStats parse;
    Msg scratch{};
    uint64_t rng = 0x9E3779B97F4A7C15ull;

    // Trading-day events (ITCH 'S' messages), sessions separated by '|'.
    // A fixed buffer: nothing allocates while the feed runs.
    char day_events[64] = {};
    std::size_t day_len = 0;
    uint8_t day_state = 0;
    void note_day(char c) {
        if (day_len + 1 < sizeof day_events) day_events[day_len++] = c;
    }

    // Arbiter: a new session starts (the next day). The book thread checks
    // and clears the book before the new session's first message.
    void session_started(const mold::Session&, bool first) {
        if (first) return;
        note_day('|');
        Msg c{};
        c.type = MsgType::SessionStart;
        ring.push(c);
    }

    // What happened during the current gap, set by the receive loop.
    bool requested = false, snapshotted = false;
    uint64_t by_line = 0, by_retransmit = 0, by_snapshot = 0;
    LatencyHistogram line_ns, retransmit_ns, snapshot_ns;

    bool sample() noexcept {  // xorshift64: 1 in 2^shift
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return (rng >> (64 - shift)) == 0;
    }

    void on_message(uint64_t, const uint8_t* m, uint16_t len, uint64_t rx_ns, uint8_t line) {
        if (capture) {
            uint8_t l[2];
            store_be16(l, len);
            std::fwrite(l, 1, 2, capture);
            std::fwrite(m, 1, len, capture);
        }
        if (len == 0) return;  // a zero-length block: framing only, like the file parser
        if (m[0] == 'S' && len >= 12) {
            day_state = m[11];
            note_day(static_cast<char>(m[11]));
        }
        ++parse.messages;
        ++parse.counts[m[0]];
        if (!decode(m, len, scratch, parse)) return;
        scratch.stamp = rx_ns;
        // Recovered packets carry the time recovery got them, not a wire
        // arrival: they are applied but never timed.
        scratch.flags = line != arb::kLineRecovery && sample() ? kMsgSampled : 0;
        ring.push(scratch);
    }

    void gap_closed(uint64_t opened, uint64_t closed) {
        const uint64_t d = closed > opened ? closed - opened : 0;
        if (snapshotted) {
            ++by_snapshot;
            snapshot_ns.record(d);
        } else if (requested) {
            ++by_retransmit;
            retransmit_ns.record(d);
        } else {
            ++by_line;
            line_ns.record(d);
        }
        requested = snapshotted = false;
    }
};

struct BookResult {
    uint64_t book_msgs = 0, sessions_checked = 0;
    uint64_t checkpoints = 0, matched = 0, skipped = 0, first_mismatch = 0;
    bool final_match = false, invariants = false, capacity_ok = false;
    std::string invariant_error;
    LatencyHistogram latency;
};

// Live latency on the book thread: a second histogram for the current
// interval, published and restarted when a sampled message finds the
// interval over (so a quiet feed publishes nothing new, and finish() sends
// the last part).
struct LiveLatency {
    LiveCounters* live = nullptr;
    uint64_t interval_ns = 0, end_ns = 0;
    LatencyHistogram h;

    void record(uint64_t now, uint64_t d, uint64_t n) noexcept {
        h.record(d);
        if (!end_ns) end_ns = now + interval_ns;
        if (now >= end_ns) {
            finish(n);
            end_ns = now + interval_ns;
        }
    }
    void finish(uint64_t n) noexcept {
        LiveCounters::put(live->book.book_msgs, n);
        if (!h.count()) return;
        live->publish_latency(h.count(), h.percentile(0.5), h.percentile(0.99), h.max());
        h = LatencyHistogram{};
    }
};

void book_loop(Ring& ring, FifoBook<true>& book, const ReceiverConfig& cfg, recovery::RecoveryClient* rec,
               const std::atomic<const uint8_t*>& snap_src, LiveCounters* live, BookResult& r) {
    pin_current_thread(cfg.cpu_book);
    const golden::File* g = cfg.golden;
    uint64_t n = 0, digest = 0;
    std::unique_ptr<LiveLatency> ll;  // allocated here, before the first message
    if (live) {
        ll = std::make_unique<LiveLatency>();
        ll->live = live;
        ll->interval_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(cfg.stats_interval).count());
    }
    std::size_t next = 0;
    uint64_t earlier = 0;  // book messages of earlier sessions
    bool finals = true, invariants = true;
    // A session's end (the next one starting, or the end of the run): its
    // final book against the golden file, and the invariants.
    auto end_session = [&] {
        if (g) {
            r.checkpoints += g->checkpoints.size();
            finals = finals && golden::Checkpoint{n, digest, book.order_hash()} == g->final;
        }
        if (invariants && !book.check_invariants(&r.invariant_error)) invariants = false;
        ++r.sessions_checked;
        earlier += n;
    };
    auto check = [&] {
        const golden::Checkpoint& want = g->checkpoints[next];
        const golden::Checkpoint mine{n, digest, cfg.verify_queue_order ? book.order_hash() : want.order_hash};
        if (mine == want) ++r.matched;
        else if (!r.first_mismatch) r.first_mismatch = n;
        ++next;
    };
    // Everything that follows a book update, per message, in order.
    auto after = [&](const Msg& m) {
        digest = golden::chain(digest, book.hash());
        ++n;
        if (m.flags & kMsgSampled) {
            const uint64_t now = realtime_ns();
            const uint64_t d = now > m.stamp ? now - m.stamp : 0;
            r.latency.record(d);
            if (ll) ll->record(now, d, earlier + n);
        }
        if (g && n % g->every == 0 && next < g->checkpoints.size()) check();
    };
    // While messages are queued, apply each two messages late so its memory
    // is already being fetched (lookahead.hpp). When the ring is empty,
    // apply what is held at once: a quiet feed is never delayed.
    Lookahead la(book, after);
    Msg m;
    for (;;) {
        if (!ring.try_pop(m)) {
            la.flush();
            ring.pop(m);
        }
        if (m.type == MsgType::EndOfStream) {
            la.flush();
            break;
        }
        if (m.type == MsgType::SessionStart) {
            la.flush();
            end_session();
            book.clear();
            n = digest = 0;
            next = 0;
            continue;
        }
        if (m.type == MsgType::SnapshotLoad) {
            la.flush();
            // The book after message m.ref, from the recovery thread's buffer.
            // The snapshot also carries the book-message count and level
            // digest at that point, so the per-message chain continues and
            // every later checkpoint is checked in full.
            // (From the recovery thread's buffer, or from a recording.)
            const uint8_t* snap = snap_src.load(std::memory_order_acquire);
            recovery::SnapshotHeader h;
            recovery::read_snapshot_header(snap, h);
            book.clear();
            recovery::load_snapshot(book, snap);
            if (rec) rec->snapshot_consumed();
            n = h.book_msgs;
            digest = h.level_digest;
            while (g && next < g->checkpoints.size() && g->checkpoints[next].book_msgs <= n) {
                if (g->checkpoints[next].book_msgs == n) check();
                else {
                    ++r.skipped;
                    ++next;
                }
            }
            continue;
        }
        la.push(m);
    }
    end_session();
    r.book_msgs = earlier;
    if (ll) ll->finish(earlier);
    r.final_match = g && finals;
    r.invariants = invariants;
    r.capacity_ok = book.fifo_counters().capacity_ok();
}

}  // namespace

TsSource ReceiverReport::ts_source() const {
    int best = 0;
    for (int i = 1; i < 3; ++i)
        if (ts_counts[i] > ts_counts[best]) best = i;
    return static_cast<TsSource>(best);
}

ReceiverReport run_receiver(RxPath& path, const ReceiverConfig& cfg, const std::atomic<bool>* stop) {
    ReceiverReport rep;
    rep.transport = path.name();
    rep.golden_used = cfg.golden != nullptr;
    rep.queue_order_checked = cfg.verify_queue_order;

    // Everything is allocated here, before the first packet.
    auto ring = std::make_unique<Ring>();
    auto book = std::make_unique<FifoBook<true>>();
    std::FILE* capture = nullptr;
    std::unique_ptr<char[]> capture_buf;
    if (!cfg.capture_path.empty()) {
        capture = std::fopen(cfg.capture_path.c_str(), "wb");
        if (!capture) throw std::runtime_error("cannot write " + cfg.capture_path);
        capture_buf = std::make_unique<char[]>(4 << 20);
        std::setvbuf(capture, capture_buf.get(), _IOFBF, 4 << 20);
    }
    std::unique_ptr<recovery::RecoveryClient> rec;
    if (cfg.recovery.enabled() && !path.replay()) {  // a replay's recovery is in the recording
        rec = std::make_unique<recovery::RecoveryClient>(cfg.recovery);
        rec->start();
        rep.recovery_used = true;
    }
    auto recovered = std::make_unique<recovery::Recovered>();
    RxSink sink(*ring, cfg.sample_shift, capture);
    arb::ArbiterConfig acfg = cfg.arb;
    acfg.follow_sessions = cfg.sessions != 1;
    auto arbiter = std::make_unique<arb::Arbiter<RxSink>>(sink, acfg);
    // Live counters and the thread that writes them out.
    std::unique_ptr<LiveCounters> live;
    int stats_fd = -1;
    std::atomic<bool> stats_stop{false};
    std::thread stats_thread;
    const auto t0 = clk::now();
    auto snapshot_now = [&](bool final) {
        LiveSnapshot s = live->read();
        s.t_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(clk::now() - t0).count());
        s.ring_depth = ring->size_approx();
        s.final = final;
        return s;
    };
    auto write_line = [&](const LiveSnapshot& s, uint64_t prev_msgs, uint64_t prev_ms) {
        char buf[1024];
        const uint64_t dt = s.t_ms - prev_ms;
        const uint64_t rate = dt ? (s.messages - prev_msgs) * 1000 / dt : 0;
        const std::size_t len = format_json(s, rate, buf, sizeof buf);
        for (std::size_t off = 0; off < len;) {
            const ssize_t w = ::write(stats_fd, buf + off, len - off);
            if (w <= 0) break;
            off += static_cast<std::size_t>(w);
        }
    };
    if (!cfg.stats_path.empty()) {
        stats_fd = cfg.stats_path == "-" ? 1 : ::open(cfg.stats_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (stats_fd < 0) throw std::runtime_error("cannot write " + cfg.stats_path);
        live = std::make_unique<LiveCounters>();
        stats_thread = std::thread([&] {
            uint64_t prev_msgs = 0, prev_ms = 0;
            auto next = clk::now() + cfg.stats_interval;
            while (!stats_stop.load(std::memory_order_relaxed)) {
                if (clk::now() < next) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    continue;
                }
                next += cfg.stats_interval;
                const LiveSnapshot s = snapshot_now(false);
                write_line(s, prev_msgs, prev_ms);
                prev_msgs = s.messages;
                prev_ms = s.t_ms;
            }
        });
    }
    std::unique_ptr<Recorder> recorder;
    if (!cfg.record_path.empty()) recorder = std::make_unique<Recorder>(cfg.record_path);
    std::atomic<const uint8_t*> snap_src{nullptr};
    BookResult br;
    std::thread book_thread([&] { book_loop(*ring, *book, cfg, rec.get(), snap_src, live.get(), br); });

    pin_current_thread(cfg.cpu_rx);
    const int64_t sys0 = system_udp_buffer_drops();
    constexpr int kBatch = 64;
    RxPacket pk[kBatch];
    auto last_packet = t0;
    auto first_packet = t0;
    bool any = false, warm = false;
    uint64_t alloc_base = 0, throw_base = 0;
    uint32_t idle_polls = 0;
    const uint64_t gap_timeout_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(cfg.recovery.gap_timeout).count());
    uint64_t requested_to = 0, published_expected = 0;
    uint64_t gap_seen_ns = 0;  // when this thread first saw the current gap (0 = no gap)
    uint32_t live_batches = 0;
    uint64_t sessions_seen = 0;
    // Has the run's last session ended? (sessions == 0: never by count.)
    auto all_sessions_done = [&] {
        return arbiter->done() && cfg.sessions != 0 && arbiter->stats().sessions >= cfg.sessions;
    };
    // The receiver thread's live counters: a dozen relaxed stores after each
    // batch. Kernel drops cost a system call on some paths (AF_XDP, DPDK),
    // so they go out every 1024 batches and when idle.
    auto publish_live = [&](bool with_drops) {
        using L = LiveCounters;
        const arb::ArbStats& a = arbiter->stats();
        L::put(live->rx.packets_a, a.packets[0]);
        L::put(live->rx.packets_b, a.packets[1]);
        L::put(live->rx.packets_recovered, a.packets[2]);
        L::put(live->rx.messages, sink.parse.messages);
        L::put(live->rx.duplicates, a.duplicates);
        L::put(live->rx.gaps, a.gaps);
        L::put(live->rx.gap_open, arbiter->in_gap() ? 1 : 0);
        L::put(live->rx.expected, arbiter->expected());
        L::put(live->rx.overflow, a.overflow);
        L::put(live->rx.gap_requests, rep.gap_requests);
        L::put(live->rx.snapshots_loaded, rep.snapshots_loaded);
        L::put(live->rx.sessions, a.sessions);
        L::put(live->rx.day_state, sink.day_state);
        if (with_drops) L::put(live->rx.kernel_drops, path.drops());
    };
    auto request_time = t0;
    if (cfg.ready) cfg.ready->store(true, std::memory_order_release);
    if (cfg.announce_ready) {
        std::printf("receiver ready\n");
        std::fflush(stdout);
    }

    // A snapshot from the recovery thread (live) or a recording (replay).
    auto on_snapshot = [&](const uint8_t* data, uint64_t now) {
        recovery::SnapshotHeader h;
        recovery::read_snapshot_header(data, h);
        if (recorder) recorder->record(kSnapshot, 0, TsSource::UserPoll, now, data, static_cast<uint32_t>(h.total_bytes()));
        if (h.seq + 1 > arbiter->expected()) {
            // Load before any later message reaches the book: the
            // control message goes first, then the buffered packets
            // after the snapshot drain behind it.
            snap_src.store(data, std::memory_order_relaxed);  // published by the ring push
            Msg c{};
            c.type = MsgType::SnapshotLoad;
            c.ref = h.seq;
            ring->push(c);
            sink.snapshotted = true;
            arbiter->reset_to(h.seq + 1, now);
            ++rep.snapshots_loaded;
        } else {
            // The gap filled another way while the snapshot was on
            // its way: loading it would move the book backwards.
            if (rec) rec->snapshot_consumed();
            ++rep.snapshots_discarded;
        }
    };

    for (;;) {
        bool progress = false;
        const int n = path.poll(pk, kBatch);
        if (n > 0) {
            for (int i = 0; i < n; ++i) {
                const RxPacket& p = pk[i];
                if (p.line >= kLineSnapshot) {  // replay only
                    if (p.line == kLineSnapshot) {
                        on_snapshot(p.data, p.rx_ns);
                    } else {
                        sink.requested = true;
                        ++rep.gap_requests;
                    }
                    continue;
                }
                if (p.line != arb::kLineRecovery) ++rep.ts_counts[static_cast<int>(p.ts_source)];
                if (recorder) recorder->record(kPacket, p.line, p.ts_source, p.rx_ns, p.data, p.len);
                arbiter->on_packet(p.data, p.len, p.line, p.rx_ns);
            }
            path.release(n);
            progress = true;
        }

        // A new session restarts the sequence numbers: forget the last
        // session's request and gap state.
        if (arbiter->stats().sessions != sessions_seen) {
            sessions_seen = arbiter->stats().sessions;
            requested_to = published_expected = gap_seen_ns = 0;
        }

        if (rec) {
            while (rec->poll(*recovered)) {
                progress = true;
                const uint64_t now = realtime_ns();
                if (recovered->kind == recovery::Recovered::Packet) {
                    if (recorder)
                        recorder->record(kPacket, arb::kLineRecovery, TsSource::UserPoll, now, recovered->data,
                                         recovered->len);
                    arbiter->on_packet(recovered->data, recovered->len, arb::kLineRecovery, now);
                } else {
                    on_snapshot(rec->snapshot_data(), now);
                }
            }
            // Gap timer: give the other line gap_timeout to fill it first,
            // counted from when this thread saw the gap, not from the
            // packet's arrival stamp. After a stall of this thread the
            // stamp is old while the other line's copy is still unread in
            // its socket, and counting from the stamp re-requested at once
            // what the next poll would have delivered (seen on a loaded CI
            // runner).
            if (!arbiter->in_gap()) gap_seen_ns = 0;
            else if (!gap_seen_ns) gap_seen_ns = realtime_ns();
            if (arbiter->in_gap() && arbiter->has_session()) {
                const uint64_t e = arbiter->expected();
                const auto now_steady = clk::now();
                const bool outstanding = requested_to > e && now_steady - request_time < cfg.recovery_timeout;
                if (!outstanding && realtime_ns() - gap_seen_ns >= gap_timeout_ns) {
                    const uint64_t to = arbiter->gap_end();
                    if (rec->request({e, to, arbiter->session()})) {
                        requested_to = to;
                        request_time = now_steady;
                        sink.requested = true;
                        ++rep.gap_requests;
                        if (recorder) recorder->record(kRequest, 0, TsSource::UserPoll, realtime_ns(), nullptr, 0);
                    }
                }
            }
            if (arbiter->expected() != published_expected) {
                published_expected = arbiter->expected();
                rec->publish_expected(published_expected);
            }
        }

        if (progress) {
            if (live) publish_live(++live_batches % 1024 == 0);
            if (!any) first_packet = clk::now();
            any = true;
            idle_polls = 0;
            if (!warm && sink.parse.messages >= cfg.warmup_messages) {
                warm = true;
                if (cfg.alloc_count) alloc_base = cfg.alloc_count();
                if (cfg.throw_count) throw_base = cfg.throw_count();
            }
            if (all_sessions_done()) {
                rep.complete = true;
                rep.stop_reason = cfg.sessions == 1 ? "end of session" : "end of the last session";
                break;
            }
            continue;
        }
        if (stop && stop->load(std::memory_order_relaxed)) {
            rep.stop_reason = "stopped";
            break;
        }
        if (path.finished()) {
            rep.stop_reason = "end of recording";
            break;
        }
        // Reading the clock costs more than a poll: only when idle a while.
        if (++idle_polls % 256 == 0) {
            if (live && idle_polls % 65536 == 0) publish_live(true);
            const auto now = clk::now();
            if (!any && now - t0 > cfg.start_timeout) {
                rep.stop_reason = "no packet arrived";
                break;
            }
            // With a gap open and recovery on, allow recovery_timeout without
            // any packet, from the lines or from recovery; otherwise
            // idle_timeout. Sending a request is not progress: if the
            // servers are gone, every request fails at once, and counting
            // them would keep the receiver waiting for ever. A snapshot
            // download in progress does count (the server sends nothing
            // while it replays); the client's snapshot_timeout bounds it.
            const bool recovering = rec && arbiter->in_gap();
            if (recovering && rec->fetching_snapshot()) last_packet = now;  // bounded by snapshot_timeout
            // Between sessions (the current one ended, more are wanted) the
            // feed is silent until the next day: next_session_timeout.
            if (any && arbiter->done() && now - last_packet > cfg.next_session_timeout) {
                rep.complete = cfg.sessions == 0;  // following without a count: every session seen ended
                rep.stop_reason = "no next session within the timeout";
                break;
            }
            if (any && !arbiter->done() &&
                now - last_packet > (recovering ? cfg.recovery_timeout : cfg.idle_timeout)) {
                rep.stop_reason = arbiter->in_gap() ? (recovering ? "gap not recovered within the recovery timeout"
                                                                  : "idle with an unfilled gap")
                                                    : "idle before end of session";
                break;
            }
        } else if (idle_polls == 1) {
            last_packet = clk::now();
        }
    }
    if (warm && cfg.alloc_count) {
        rep.alloc_counted = true;
        rep.allocations_after_warmup = cfg.alloc_count() - alloc_base;
    }
    if (warm && cfg.throw_count) {
        rep.throws_counted = true;
        rep.exceptions_after_warmup = cfg.throw_count() - throw_base;
    }

    Msg end{};
    end.type = MsgType::EndOfStream;
    ring->push(end);
    book_thread.join();
    if (rec) {
        rec->stop();
        rep.recovery = rec->stats();
    }
    rep.seconds = std::chrono::duration<double>(clk::now() - t0).count();
    rep.active_seconds = any ? std::chrono::duration<double>(clk::now() - first_packet).count() : 0;
    if (capture) std::fclose(capture);
    recorder.reset();  // flush
    if (live) {
        // Every thread that writes the counters has stopped: the last line
        // carries the run's totals, the same numbers as the report.
        stats_stop.store(true, std::memory_order_relaxed);
        stats_thread.join();
        publish_live(true);
        write_line(snapshot_now(true), 0, 0);
        if (stats_fd != 1) ::close(stats_fd);
    }

    const int64_t sys1 = system_udp_buffer_drops();
    rep.system_drops = sys0 >= 0 && sys1 >= 0 ? sys1 - sys0 : -1;
    rep.path_drops = path.drops();
    rep.arb = arbiter->stats();
    rep.messages = sink.parse.messages;
    rep.book_msgs = br.book_msgs;
    rep.sessions = rep.arb.sessions;
    rep.sessions_ended = br.sessions_checked - (arbiter->done() ? 0 : 1);
    rep.day_events.assign(sink.day_events, sink.day_len);
    rep.checkpoints = br.checkpoints;
    rep.checkpoints_matched = br.matched;
    rep.checkpoints_skipped = br.skipped;
    rep.first_mismatch = br.first_mismatch;
    rep.final_match = br.final_match;
    rep.invariants = br.invariants;
    rep.invariant_error = br.invariant_error;
    rep.capacity_ok = br.capacity_ok;
    rep.wire_to_book_ns = br.latency;
    rep.gaps_by_line = sink.by_line;
    rep.gaps_by_retransmit = sink.by_retransmit;
    rep.gaps_by_snapshot = sink.by_snapshot;
    rep.line_fill_ns = sink.line_ns;
    rep.retransmit_fill_ns = sink.retransmit_ns;
    rep.snapshot_fill_ns = sink.snapshot_ns;
    return rep;
}

void print_report(const ReceiverReport& r, std::FILE* out) {
    auto ok = [](bool b) { return b ? "OK" : "FAIL"; };
    auto us = [](const LatencyHistogram& h, double q) { return static_cast<double>(h.percentile(q)) / 1e3; };
    const auto& a = r.arb;
    std::fprintf(out, "receiver: %s, %.2f s, stopped: %s\n", r.transport.c_str(), r.seconds, r.stop_reason);
    std::fprintf(out, "  packets A %llu, B %llu, recovered %llu; heartbeats %llu, end of session %llu\n",
                 (unsigned long long)a.packets[0], (unsigned long long)a.packets[1], (unsigned long long)a.packets[2],
                 (unsigned long long)a.heartbeats, (unsigned long long)a.ends);
    if (r.sessions > 1 || !r.day_events.empty())
        std::fprintf(out, "  sessions %llu (%llu ended); trading-day events %s\n", (unsigned long long)r.sessions,
                     (unsigned long long)r.sessions_ended, r.day_events.empty() ? "none" : r.day_events.c_str());
    std::fprintf(out, "  messages %llu (book %llu); duplicates %llu, overlaps %llu, buffered %llu, overflow %llu\n",
                 (unsigned long long)r.messages, (unsigned long long)r.book_msgs, (unsigned long long)a.duplicates,
                 (unsigned long long)a.overlaps, (unsigned long long)a.buffered, (unsigned long long)a.overflow);
    std::fprintf(out, "  gaps %llu: filled by the other line %llu, by re-request %llu, by snapshot %llu\n",
                 (unsigned long long)a.gaps, (unsigned long long)r.gaps_by_line,
                 (unsigned long long)r.gaps_by_retransmit, (unsigned long long)r.gaps_by_snapshot);
    if (r.gaps_by_line)
        std::fprintf(out, "    other line: open p50 %.1f us, p99 %.1f us\n", us(r.line_fill_ns, 0.5), us(r.line_fill_ns, 0.99));
    if (r.gaps_by_retransmit)
        std::fprintf(out, "    re-request: recovery time p50 %.1f us, p99 %.1f us, max %.1f us\n",
                     us(r.retransmit_fill_ns, 0.5), us(r.retransmit_fill_ns, 0.99),
                     static_cast<double>(r.retransmit_fill_ns.max()) / 1e3);
    if (r.gaps_by_snapshot)
        std::fprintf(out, "    snapshot: recovery time p50 %.1f ms, max %.1f ms\n", us(r.snapshot_fill_ns, 0.5) / 1e3,
                     static_cast<double>(r.snapshot_fill_ns.max()) / 1e6);
    if (r.recovery_used) {
        const auto& s = r.recovery;
        std::fprintf(out, "  recovery: %llu requests, %llu re-requests sent, %llu retries, %llu exhausted, %llu packets "
                          "recovered; snapshots %llu loaded, %llu discarded, %llu failed (%.1f MB)\n",
                     (unsigned long long)r.gap_requests, (unsigned long long)s.rerequests,
                     (unsigned long long)s.retries, (unsigned long long)s.exhausted, (unsigned long long)s.packets,
                     (unsigned long long)r.snapshots_loaded, (unsigned long long)r.snapshots_discarded,
                     (unsigned long long)s.snapshot_failures, static_cast<double>(s.snapshot_bytes) / 1e6);
    }
    std::fprintf(out, "  kernel drops: path %llu, system-wide %s\n", (unsigned long long)r.path_drops,
                 r.system_drops < 0 ? "unknown" : std::to_string(r.system_drops).c_str());
    if (r.wire_to_book_ns.count()) {
        const auto& h = r.wire_to_book_ns;
        std::fprintf(out, "  wire to book (%s, %llu samples): p50 %.2f us, p90 %.2f, p99 %.2f, p99.9 %.2f, max %.2f\n",
                     ts_source_name(r.ts_source()), (unsigned long long)h.count(), us(h, 0.5), us(h, 0.9),
                     us(h, 0.99), us(h, 0.999), static_cast<double>(h.max()) / 1e3);
    }
    std::fprintf(out, "  %-58s %s\n", "complete (every message to end of session)", ok(r.complete));
    if (r.golden_used) {
        std::fprintf(out, "  %-58s %s (%llu of %llu", r.queue_order_checked
                         ? "checkpoints match golden (level digest + queue order)"
                         : "checkpoints match golden (level digest)",
                     ok(r.checkpoints_matched + r.checkpoints_skipped == r.checkpoints),
                     (unsigned long long)r.checkpoints_matched, (unsigned long long)r.checkpoints);
        if (r.checkpoints_skipped)
            std::fprintf(out, ", %llu before a snapshot", (unsigned long long)r.checkpoints_skipped);
        std::fprintf(out, ")\n");
        if (r.first_mismatch) std::fprintf(out, "    first mismatch at book msg %llu\n", (unsigned long long)r.first_mismatch);
        std::fprintf(out, "  %-58s %s\n", "final book matches golden (level digest + queue order)", ok(r.final_match));
    }
    std::fprintf(out, "  %-58s %s\n", "invariants", ok(r.invariants));
    if (!r.invariants) std::fprintf(out, "    %s\n", r.invariant_error.c_str());
    std::fprintf(out, "  %-58s %s\n", "no pool overflow", ok(r.capacity_ok));
    if (r.alloc_counted)
        std::fprintf(out, "  %-58s %s (%llu)\n", "heap allocations after warmup", ok(r.allocations_after_warmup == 0),
                     (unsigned long long)r.allocations_after_warmup);
    if (r.throws_counted)
        std::fprintf(out, "  %-58s %s (%llu)\n", "exceptions thrown after warmup", ok(r.exceptions_after_warmup == 0),
                     (unsigned long long)r.exceptions_after_warmup);
    std::fprintf(out, "%s\n", r.passed() ? "PASS" : "FAIL");
}

void write_json(const ReceiverReport& r, std::FILE* out) {
    const auto& h = r.wire_to_book_ns;
    const auto& a = r.arb;
    std::fprintf(out,
                 "{\"transport\": \"%s\", \"timestamp_source\": \"%s\", \"passed\": %s, \"complete\": %s, "
                 "\"stop_reason\": \"%s\", \"messages\": %llu, \"book_msgs\": %llu, \"seconds\": %.3f, "
                 "\"msgs_per_sec\": %.0f, \"samples\": %llu, \"p50_ns\": %llu, \"p90_ns\": %llu, \"p99_ns\": %llu, "
                 "\"p999_ns\": %llu, \"max_ns\": %llu, \"gaps\": %llu, \"gaps_by_line\": %llu, "
                 "\"gaps_by_retransmit\": %llu, \"gaps_by_snapshot\": %llu, \"recovery_p50_ns\": %llu, "
                 "\"recovery_p99_ns\": %llu, \"packets_recovered\": %llu, \"duplicates\": %llu, \"overflow\": %llu, "
                 "\"snapshots_loaded\": %llu, \"checkpoints\": %llu, \"checkpoints_matched\": %llu, \"checkpoints_skipped\": %llu, "
                 "\"final_match\": %s, \"queue_order_checked\": %s, \"kernel_drops\": %llu, \"system_drops\": %lld, "
                 "\"allocations_after_warmup\": %lld, \"exceptions_after_warmup\": %lld, \"sessions\": %llu, \"sessions_ended\": %llu, \"day_events\": \"%s\"}\n",
                 r.transport.c_str(), ts_source_name(r.ts_source()), r.passed() ? "true" : "false",
                 r.complete ? "true" : "false", r.stop_reason, (unsigned long long)r.messages,
                 (unsigned long long)r.book_msgs, r.active_seconds,
                 r.active_seconds > 0 ? static_cast<double>(r.messages) / r.active_seconds : 0.0,
                 (unsigned long long)h.count(), (unsigned long long)h.percentile(0.5),
                 (unsigned long long)h.percentile(0.9), (unsigned long long)h.percentile(0.99),
                 (unsigned long long)h.percentile(0.999), (unsigned long long)h.max(), (unsigned long long)a.gaps,
                 (unsigned long long)r.gaps_by_line, (unsigned long long)r.gaps_by_retransmit,
                 (unsigned long long)r.gaps_by_snapshot, (unsigned long long)r.retransmit_fill_ns.percentile(0.5),
                 (unsigned long long)r.retransmit_fill_ns.percentile(0.99), (unsigned long long)r.recovery.packets,
                 (unsigned long long)a.duplicates, (unsigned long long)a.overflow,
                 (unsigned long long)r.snapshots_loaded, (unsigned long long)r.checkpoints,
                 (unsigned long long)r.checkpoints_matched, (unsigned long long)r.checkpoints_skipped,
                 r.final_match ? "true" : "false", r.queue_order_checked ? "true" : "false",
                 (unsigned long long)r.path_drops, (long long)r.system_drops,
                 r.alloc_counted ? (long long)r.allocations_after_warmup : -1LL,
                 r.throws_counted ? (long long)r.exceptions_after_warmup : -1LL, (unsigned long long)r.sessions,
                 (unsigned long long)r.sessions_ended, r.day_events.c_str());
}

}  // namespace fh::net
