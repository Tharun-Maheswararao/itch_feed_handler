// Publisher -> loopback UDP -> receiver, in one process.
//
//   Net.*        Stage C2 "done when": clean run, both lines live, one line down,
//                byte-for-byte capture
//   Recovery.*   Stage C3 test matrix, each row with three loss seeds
//
// Every scenario must end with the whole stream delivered and every golden
// checkpoint matched (or, after a snapshot, skipped only before it).
#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <thread>

#include "fh/mold/message_index.hpp"
#include "fh/mold/publisher.hpp"
#include "fh/net/receiver.hpp"
#include "fh/net/recording.hpp"
#include "fh/net/udp_rx.hpp"
#include "fh/recovery/servers.hpp"
#include "fh/testing/itch_writer.hpp"
#include "fh/verify/golden_replay.hpp"

using namespace fh;

namespace {

// Publisher rate. Sanitizer builds run 5-15x slower and set FH_NET_RATE lower,
// so the receiver keeps up and only injected loss causes gaps.
double test_rate() {
    static const double r = std::getenv("FH_NET_RATE") ? std::atof(std::getenv("FH_NET_RATE")) : 500'000;
    return r;
}

struct Feed {
    std::vector<uint8_t> bytes;
    golden::File gold;
    std::unique_ptr<mold::MessageIndex> index;
};

const Feed& feed() {
    static const Feed f = [] {
        Feed x;
        x.bytes = synth::synthetic_feed(400'000, 21, 48);
        x.gold = golden::build(x.bytes.data(), x.bytes.data() + x.bytes.size(), 32'768);
        x.index = std::make_unique<mold::MessageIndex>(x.bytes.data(), x.bytes.data() + x.bytes.size());
        return x;
    }();
    return f;
}

struct Scenario {
    mold::PublisherConfig pub;
    net::ReceiverConfig rx;
    std::string capture;
    bool retransmit = false, snapshot = false;
    recovery::RetransmitConfig rt;
    std::chrono::milliseconds server_down{0};  // retransmit server ignores requests this long after start
    bool server_dead = false;                  // ... or for the whole run
    std::chrono::milliseconds snapshot_delay{0};  // snapshot server sleeps this long before serving
    bool snapshot_follow = false;
    bool linger = false;  // after run(), repeat end of session until the receiver is done (as itch_publisher does)
};

struct Outcome {
    net::ReceiverReport rep;
    mold::PublisherStats pub;
    recovery::RetransmitStats rt;
    recovery::SnapshotStats snap;
    uint64_t replica_seq = 0;
};

Outcome run(Scenario s) {
    net::UdpRxConfig u;
    u.line[0] = u.line[1] = "127.0.0.1:0";
    net::UdpRx rx(u);
    s.pub.session = mold::Session::from("NETTEST001");
    if (s.pub.rate == 0 && s.pub.speedup == 0) s.pub.rate = test_rate();
    for (int l = 0; l < 2; ++l) s.pub.line[l] = "127.0.0.1:" + std::to_string(rx.port(l));
    const auto& f = feed();
    mold::Publisher p(f.bytes.data(), f.bytes.data() + f.bytes.size(), s.pub);
    auto next_seq = [&p] { return p.next_seq(); };

    std::unique_ptr<recovery::RetransmitServer> rts;
    std::unique_ptr<recovery::SnapshotServer> snaps;
    if (s.retransmit) {
        rts = std::make_unique<recovery::RetransmitServer>(*f.index, s.pub.session, next_seq, s.rt);
        s.rx.recovery.retransmit = "127.0.0.1:" + std::to_string(rts->port());
        if (s.server_down.count() || s.server_dead) rts->set_down(true);
    }
    if (s.snapshot) {
        snaps = std::make_unique<recovery::SnapshotServer>(f.bytes.data(), f.bytes.data() + f.bytes.size(), next_seq,
                                                           "127.0.0.1:0", s.snapshot_follow);
        if (s.snapshot_delay.count()) snaps->set_serve_delay(s.snapshot_delay);
        s.rx.recovery.snapshot = "127.0.0.1:" + std::to_string(snaps->port());
    }
    s.rx.recovery.max_orders = 1u << 20;
    s.rx.golden = &f.gold;
    s.rx.capture_path = s.capture;
    s.rx.idle_timeout = std::chrono::milliseconds(1500);
    if (s.rx.recovery_timeout == net::ReceiverConfig{}.recovery_timeout)
        s.rx.recovery_timeout = std::chrono::milliseconds(5000);
    s.rx.warmup_messages = 0;

    Outcome o;
    std::atomic<bool> ready{false};
    s.rx.ready = &ready;
    std::atomic<bool> rx_done{false};
    std::thread t([&] {
        o.rep = net::run_receiver(rx, s.rx);
        rx_done.store(true, std::memory_order_release);
    });
    while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
    std::thread revive;
    if (rts && s.server_down.count())
        revive = std::thread([&] {
            std::this_thread::sleep_for(s.server_down);
            rts->set_down(false);
        });
    o.pub = p.run();
    while (s.linger && !rx_done.load(std::memory_order_acquire)) {
        p.repeat_end_of_session();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (s.linger) o.pub = p.stats();
    t.join();
    if (revive.joinable()) revive.join();
    if (rts) {
        rts->stop();
        o.rt = rts->stats();
    }
    if (snaps) {
        if (s.snapshot_follow) {  // give the replica a moment to reach the end
            for (int i = 0; i < 200 && snaps->replica_seq() < p.next_seq() - 1; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        o.replica_seq = snaps->replica_seq();
        snaps->stop();
        o.snap = snaps->stats();
    }
    return o;
}

void expect_verified(const net::ReceiverReport& r) {
    EXPECT_TRUE(r.complete) << r.stop_reason;
    EXPECT_EQ(r.checkpoints, feed().gold.checkpoints.size());
    EXPECT_EQ(r.checkpoints_matched + r.checkpoints_skipped, r.checkpoints) << "first mismatch " << r.first_mismatch;
    EXPECT_TRUE(r.final_match);
    EXPECT_TRUE(r.invariants) << r.invariant_error;
    EXPECT_TRUE(r.capacity_ok);
}

}  // namespace

// ---- Stage C2 --------------------------------------------------------------------

// Clean run on one host: every checkpoint matches, no gaps. Both lines are
// live, so every packet also arrives twice and each message is applied once.
TEST(Net, CleanRunMatchesGoldenWithBothLinesLive) {
    const auto o = run({});
    expect_verified(o.rep);
    EXPECT_EQ(o.rep.arb.gaps, 0u);
    // Every packet's second copy is a duplicate, except any still in flight
    // when one line's end of session completes the run.
    EXPECT_LE(o.rep.arb.duplicates, o.pub.packets);
    EXPECT_GE(o.rep.arb.duplicates + 4, o.pub.packets);
    EXPECT_EQ(o.rep.messages, o.pub.messages);
    EXPECT_EQ(o.rep.ts_counts[0] + o.rep.ts_counts[1] + o.rep.ts_counts[2],
              o.rep.arb.packets[0] + o.rep.arb.packets[1]);
    EXPECT_GT(o.rep.wire_to_book_ns.count(), 0u);
}

// Byte-for-byte round trip through the network and the arbiter.
TEST(Net, CaptureReproducesTheFile) {
    char path[] = "/tmp/fh_capture_XXXXXX";
    const int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    close(fd);
    Scenario s;
    s.capture = path;
    const auto o = run(s);
    expect_verified(o.rep);
    std::ifstream in(path, std::ios::binary);
    const std::vector<uint8_t> back((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_TRUE(back == feed().bytes);
    std::remove(path);
}

// Kill line A a third of the way in: line B alone finishes the book.
TEST(Net, LineADiesMidRun) {
    Scenario s;
    s.pub.loss.kill_from[0] = 3000;
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_EQ(o.rep.arb.packets[0], 3000u);
}

// Live counters: a line every interval while the run goes, each counter
// never going backwards, and a final line with the report's totals.
TEST(Net, LiveCountersTrackTheRun) {
    char path[] = "/tmp/fh_stats_XXXXXX";
    const int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    close(fd);
    Scenario s;
    s.pub.loss.seed = 5;
    s.pub.loss.drop[0] = 0.01;
    s.rx.stats_path = path;
    s.rx.stats_interval = std::chrono::milliseconds(20);
    const auto o = run(s);
    expect_verified(o.rep);

    auto field = [](const std::string& line, const std::string& key) -> long long {
        const auto at = line.find("\"" + key + "\": ");
        if (at == std::string::npos) return -1;
        const std::string v = line.substr(at + key.size() + 4);
        if (v.rfind("true", 0) == 0) return 1;
        if (v.rfind("false", 0) == 0) return 0;
        return std::stoll(v);
    };
    std::ifstream in(path);
    std::vector<std::string> lines;
    for (std::string l; std::getline(in, l);) lines.push_back(l);
    std::remove(path);
    ASSERT_GE(lines.size(), 3u);  // the run takes well over 3 intervals
    const char* counters[] = {"t_ms", "packets_a", "packets_b", "messages", "book_msgs", "gaps", "lat_interval"};
    for (std::size_t i = 0; i < lines.size(); ++i) {
        ASSERT_EQ(lines[i].front(), '{');
        ASSERT_EQ(lines[i].back(), '}');
        EXPECT_EQ(field(lines[i], "final"), i + 1 == lines.size() ? 1 : 0);
        for (const char* c : counters) {
            ASSERT_GE(field(lines[i], c), 0) << c;
            if (i) {
                EXPECT_GE(field(lines[i], c), field(lines[i - 1], c)) << c << " went down at line " << i;
            }
        }
    }
    const std::string& last = lines.back();
    const auto& r = o.rep;
    EXPECT_EQ(field(last, "messages"), (long long)r.messages);
    EXPECT_EQ(field(last, "book_msgs"), (long long)r.book_msgs);
    EXPECT_EQ(field(last, "packets_a"), (long long)r.arb.packets[0]);
    EXPECT_EQ(field(last, "packets_b"), (long long)r.arb.packets[1]);
    EXPECT_EQ(field(last, "duplicates"), (long long)r.arb.duplicates);
    EXPECT_EQ(field(last, "gaps"), (long long)r.arb.gaps);
    EXPECT_EQ(field(last, "gap_open"), 0);
    EXPECT_EQ(field(last, "ring_depth"), 0);
    EXPECT_GT(field(last, "lat_interval"), 0);
    // Some line in the middle saw messages flowing.
    bool flowing = false;
    for (std::size_t i = 0; i + 1 < lines.size(); ++i) flowing |= field(lines[i], "msgs_per_sec") > 0;
    EXPECT_TRUE(flowing);
}

// Line A drops 2%, both lines duplicate and reorder: still each message once.
TEST(Net, LinesFillEachOthersGaps) {
    Scenario s;
    s.pub.loss.seed = 77;
    s.pub.loss.drop[0] = 0.02;
    s.pub.loss.duplicate = 0.02;
    s.pub.loss.reorder = 0.02;
    const auto o = run(s);
    expect_verified(o.rep);
}

// ---- Sessions: day after day, and a restart in the middle of one ------------------

// Two trading days back to back, each its own MoldUDP64 session. The
// receiver follows into day 2 after day 1's end of session: sequence numbers
// restart, the book is checked and cleared at the change, and both days
// match the golden file in full. Day 2 has loss on line A, which line B
// fills, so gap handling works after the reset too.
TEST(Sessions, FollowsTheNextDaysSession) {
    net::UdpRxConfig u;
    u.line[0] = u.line[1] = "127.0.0.1:0";
    net::UdpRx rx(u);
    const auto& f = feed();
    mold::PublisherConfig day[2];
    for (int d = 0; d < 2; ++d) {
        day[d].session = mold::Session::from(d == 0 ? "NETTEST001" : "NETTEST002");
        day[d].rate = test_rate();
        for (int l = 0; l < 2; ++l) day[d].line[l] = "127.0.0.1:" + std::to_string(rx.port(l));
    }
    day[1].loss.seed = 9;
    day[1].loss.drop[0] = 0.01;

    net::ReceiverConfig c;
    c.golden = &f.gold;
    c.sessions = 2;
    c.idle_timeout = std::chrono::milliseconds(1500);
    c.next_session_timeout = std::chrono::milliseconds(5000);
    c.warmup_messages = 0;
    std::atomic<bool> ready{false};
    c.ready = &ready;
    net::ReceiverReport rep;
    std::thread t([&] { rep = net::run_receiver(rx, c); });
    while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
    uint64_t sent = 0;
    for (auto& d : day) {
        mold::Publisher p(f.bytes.data(), f.bytes.data() + f.bytes.size(), d);
        sent += p.run().messages;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the night
    }
    t.join();

    EXPECT_TRUE(rep.complete) << rep.stop_reason;
    EXPECT_EQ(rep.sessions, 2u);
    EXPECT_EQ(rep.sessions_ended, 2u);
    EXPECT_EQ(rep.messages, sent);
    EXPECT_EQ(rep.checkpoints, 2 * f.gold.checkpoints.size());
    EXPECT_EQ(rep.checkpoints_matched, rep.checkpoints) << "first mismatch " << rep.first_mismatch;
    EXPECT_TRUE(rep.final_match);
    EXPECT_TRUE(rep.invariants) << rep.invariant_error;
    EXPECT_EQ(rep.book_msgs, 2 * f.gold.final.book_msgs);
    EXPECT_EQ(rep.day_events, "OC|OC");  // the synthetic day opens and closes
    EXPECT_TRUE(rep.passed());
}

// Without --sessions the receiver stops at the end of its session, as before.
TEST(Sessions, OneSessionByDefault) {
    const auto o = run({});
    expect_verified(o.rep);
    EXPECT_EQ(o.rep.sessions, 1u);
    EXPECT_EQ(o.rep.sessions_ended, 1u);
    EXPECT_EQ(o.rep.day_events, "OC");
}

// A receiver dies in the middle of the day; a fresh one (new sockets, empty
// book) starts in its place. Its first packet is far past sequence 1, so it
// takes a snapshot, continues from there and verifies every checkpoint after
// it and the final book.
//
// The publisher holds at the restart point while one receiver gives way to
// the other, and again after the replacement's first packet until the
// snapshot has been served. Left running, a stall of a few hundred ms
// anywhere (stopping the first receiver, the replay behind the snapshot)
// let the day run on: the replacement started after the end of session, or
// fell more than the snapshot threshold behind and took a second snapshot
// that already held the close.
TEST(Sessions, RestartMidDayFromASnapshot) {
    const auto& f = feed();
    uint16_t port[2];
    std::unique_ptr<net::UdpRx> rx1;
    {
        net::UdpRxConfig u;
        u.line[0] = u.line[1] = "127.0.0.1:0";
        rx1 = std::make_unique<net::UdpRx>(u);
        port[0] = rx1->port(0);
        port[1] = rx1->port(1);
    }
    mold::PublisherConfig pc;
    pc.session = mold::Session::from("NETTEST001");
    pc.rate = test_rate();
    pc.heartbeat = std::chrono::seconds(60);
    for (int l = 0; l < 2; ++l) pc.line[l] = "127.0.0.1:" + std::to_string(port[l]);
    mold::Publisher p(f.bytes.data(), f.bytes.data() + f.bytes.size(), pc);
    auto next_seq = [&p] { return p.next_seq(); };
    recovery::RetransmitServer rts(*f.index, pc.session, next_seq);
    recovery::SnapshotServer snaps(f.bytes.data(), f.bytes.data() + f.bytes.size(), next_seq, "127.0.0.1:0", false);

    auto config = [&] {
        net::ReceiverConfig c;
        c.golden = &f.gold;
        c.recovery.retransmit = "127.0.0.1:" + std::to_string(rts.port());
        c.recovery.snapshot = "127.0.0.1:" + std::to_string(snaps.port());
        c.recovery.max_orders = 1u << 20;
        c.recovery.snapshot_threshold = 50'000;
        c.idle_timeout = std::chrono::milliseconds(1500);
        c.recovery_timeout = std::chrono::milliseconds(5000);
        c.warmup_messages = 0;
        return c;
    };
    const uint64_t total = f.gold.final.book_msgs;  // book messages; the stream has a few more

    // Waits for a condition the test needs before its next step; on timeout
    // the step goes ahead and the checks below report what went wrong.
    auto wait_for = [](auto done) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!done() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return done();
    };

    // The first receiver, stopped once the publisher is 40% of the way in.
    std::atomic<bool> stop{false}, ready1{false};
    net::ReceiverConfig c1 = config();
    c1.ready = &ready1;
    net::ReceiverReport first;
    std::thread t1([&] { first = net::run_receiver(*rx1, c1, &stop); });
    while (!ready1.load(std::memory_order_acquire)) std::this_thread::yield();
    p.pause_at(total * 2 / 5);
    mold::PublisherStats ps;
    std::thread pub([&] { ps = p.run(); });
    EXPECT_TRUE(wait_for([&] { return p.paused(); }));
    const uint64_t cut = p.next_seq();  // the first message the first receiver never saw
    stop = true;
    t1.join();
    rx1.reset();  // the process is gone: its sockets close

    // The replacement, on the same ports. One packet, starting at `cut`,
    // shows it the gap; the rest of the day follows once the snapshot that
    // fills it has been served.
    net::UdpRxConfig u;
    for (int l = 0; l < 2; ++l) u.line[l] = "127.0.0.1:" + std::to_string(port[l]);
    net::UdpRx rx2(u);
    std::atomic<bool> ready2{false};
    net::ReceiverConfig c2 = config();
    c2.ready = &ready2;
    net::ReceiverReport second;
    std::thread t2([&] { second = net::run_receiver(rx2, c2); });
    while (!ready2.load(std::memory_order_acquire)) std::this_thread::yield();
    p.pause_at(cut + 1);
    EXPECT_TRUE(wait_for([&] { return snaps.stats().served > 0; }));
    p.pause_at(0);
    t2.join();
    pub.join();
    rts.stop();
    snaps.stop();

    EXPECT_STREQ(first.stop_reason, "stopped");
    EXPECT_FALSE(first.complete);
    EXPECT_GT(first.messages, 0u);
    expect_verified(second);
    EXPECT_EQ(second.snapshots_loaded, 1u);
    EXPECT_EQ(snaps.stats().served, 1u);
    EXPECT_EQ(snaps.stats().last_seq, cut - 1);  // the book just before the restart point
    EXPECT_EQ(second.messages, ps.messages - (cut - 1));  // and every message from there on
    EXPECT_GT(second.checkpoints_skipped, 0u);
    EXPECT_GT(second.checkpoints_matched, 0u);
    EXPECT_EQ(second.day_events, "C");  // it joined after the open
}

// ---- Capture and replay, bit for bit ---------------------------------------------

// Record a run that needs everything (late join from a snapshot, loss on
// both lines filled by the other line and by re-requests, duplicates,
// reordering), then replay the recording through the same receiver code:
// the same messages byte for byte, the same gaps filed the same way with
// the same durations, the same checkpoints and final book.
TEST(Replay, RecordingReplaysBitForBit) {
    char rec_path[] = "/tmp/fh_rec_XXXXXX", cap1[] = "/tmp/fh_cap1_XXXXXX", cap2[] = "/tmp/fh_cap2_XXXXXX";
    for (char* p : {rec_path, cap1, cap2}) {
        const int fd = mkstemp(p);
        ASSERT_GE(fd, 0);
        close(fd);
    }
    Scenario s;
    s.retransmit = s.snapshot = true;
    s.rx.recovery.snapshot_threshold = 50'000;
    s.pub.heartbeat = std::chrono::seconds(60);
    s.pub.loss.seed = 12;
    s.pub.loss.drop_ranges.push_back({0, 2999, 3});  // join late: snapshot first
    s.pub.loss.drop[0] = s.pub.loss.drop[1] = 0.01;
    s.pub.loss.drop_both = 0.003;
    s.pub.loss.duplicate = s.pub.loss.reorder = 0.01;
    s.rx.record_path = rec_path;
    s.capture = cap1;
    const auto live = run(s).rep;
    expect_verified(live);
    ASSERT_EQ(live.snapshots_loaded, 1u);
    ASSERT_GT(live.gaps_by_retransmit, 0u);
    ASSERT_GT(live.gaps_by_line, 0u);

    net::ReplayRx rx(rec_path);
    net::ReceiverConfig c;
    c.golden = &feed().gold;
    c.capture_path = cap2;
    c.warmup_messages = 0;
    const auto again = net::run_receiver(rx, c);
    expect_verified(again);
    EXPECT_STREQ(again.stop_reason, "end of session");

    auto slurp = [](const char* p) {
        std::ifstream in(p, std::ios::binary);
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    const auto a = slurp(cap1), b = slurp(cap2);
    EXPECT_FALSE(a.empty());
    EXPECT_TRUE(a == b) << "replay delivered different bytes";
    for (char* p : {rec_path, cap1, cap2}) std::remove(p);

    const auto &x = live.arb, &y = again.arb;
    for (int l = 0; l < 3; ++l) EXPECT_EQ(x.packets[l], y.packets[l]) << "line " << l;
    EXPECT_EQ(x.messages, y.messages);
    EXPECT_EQ(x.duplicates, y.duplicates);
    EXPECT_EQ(x.overlaps, y.overlaps);
    EXPECT_EQ(x.buffered, y.buffered);
    EXPECT_EQ(x.overflow, y.overflow);
    EXPECT_EQ(x.stale, y.stale);
    EXPECT_EQ(x.gaps, y.gaps);
    EXPECT_EQ(x.resets, y.resets);
    EXPECT_EQ(live.gaps_by_line, again.gaps_by_line);
    EXPECT_EQ(live.gaps_by_retransmit, again.gaps_by_retransmit);
    EXPECT_EQ(live.gaps_by_snapshot, again.gaps_by_snapshot);
    EXPECT_EQ(live.gap_requests, again.gap_requests);
    EXPECT_EQ(live.snapshots_loaded, again.snapshots_loaded);
    EXPECT_EQ(live.snapshots_discarded, again.snapshots_discarded);
    EXPECT_EQ(live.retransmit_fill_ns.max(), again.retransmit_fill_ns.max());
    EXPECT_EQ(live.retransmit_fill_ns.percentile(0.5), again.retransmit_fill_ns.percentile(0.5));
    EXPECT_EQ(live.line_fill_ns.max(), again.line_fill_ns.max());
    EXPECT_EQ(live.messages, again.messages);
    EXPECT_EQ(live.book_msgs, again.book_msgs);
    EXPECT_EQ(live.checkpoints_matched, again.checkpoints_matched);
    EXPECT_EQ(live.checkpoints_skipped, again.checkpoints_skipped);
    EXPECT_EQ(live.day_events, again.day_events);
}

// A truncated recording is refused when opened, not halfway through.
TEST(Replay, TruncatedRecordingIsRefused) {
    char path[] = "/tmp/fh_rec_XXXXXX";
    const int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    const uint8_t bad[8 + 10] = {'F', 'H', 'R', 'E', 'C', '0', '0', '1', 0, 0, 0, 0, 200, 0, 0, 0, 1, 2};
    ASSERT_EQ(write(fd, bad, sizeof bad), static_cast<ssize_t>(sizeof bad));
    close(fd);
    EXPECT_THROW(net::ReplayRx r(path), std::runtime_error);
    std::remove(path);
}

// ---- Stage C3: the recovery test matrix -------------------------------------------

class Recovery : public ::testing::TestWithParam<uint64_t> {
protected:
    Scenario base() const {
        Scenario s;
        s.retransmit = s.snapshot = true;
        s.pub.loss.seed = GetParam();
        return s;
    }
};

// Random 1% loss on line A only: line B fills every gap, nothing is re-requested.
TEST_P(Recovery, LossOnOneLineIsFilledByTheOther) {
    Scenario s = base();
    s.pub.loss.drop[0] = 0.01;
    s.rx.recovery.gap_timeout = std::chrono::milliseconds(20);  // generous: B is never that late on loopback
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_GT(o.pub.dropped[0], 0u);
    EXPECT_EQ(o.rep.gap_requests, 0u);
    EXPECT_EQ(o.rt.requests, 0u);
    EXPECT_EQ(o.rep.snapshots_loaded, 0u);
}

// Independent 1% loss on both lines: the other line fills most, the few
// packets lost on both are re-requested.
TEST_P(Recovery, IndependentLossOnBothLines) {
    Scenario s = base();
    s.pub.loss.drop[0] = s.pub.loss.drop[1] = 0.01;
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_EQ(o.rep.snapshots_loaded, 0u);
}

// The same packets dropped on both lines: only a re-request can fill them.
TEST_P(Recovery, SameSequenceDroppedOnBothLines) {
    Scenario s = base();
    s.pub.loss.drop_both = 0.005;
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_GT(o.rep.gaps_by_retransmit, 0u);
    EXPECT_GT(o.rep.recovery.packets, 0u);
    EXPECT_EQ(o.rep.snapshots_loaded, 0u);
}

// 500 consecutive packets (about 20,000 messages) lost on both lines: more
// than one round of re-requests (8 x 2048 messages in flight).
TEST_P(Recovery, BurstOf500PacketsOnBothLines) {
    Scenario s = base();
    s.pub.loss.drop_ranges.push_back({2000 + GetParam() * 100, 2499 + GetParam() * 100, 3});
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_GE(o.rep.recovery.rerequests, 10u);
    EXPECT_GT(o.rep.gaps_by_retransmit, 0u);
    EXPECT_EQ(o.rep.snapshots_loaded, 0u);
}

// A gap wider than the reorder buffer: packets that do not fit are counted
// as overflow and the whole range is recovered. The gap timer is long (20 ms,
// ~240 packets at this rate) so the 64-slot buffer fills before the
// re-request goes out (scaled for slower test rates); with the default
// 500 us it is filled first.
TEST_P(Recovery, GapBiggerThanTheReorderBuffer) {
    Scenario s = base();
    s.rx.arb.buffer_packets = 64;
    s.rx.recovery.gap_timeout = std::chrono::milliseconds(static_cast<int>(20 * 500'000 / test_rate()));
    s.pub.loss.drop_ranges.push_back({3000, 3299, 3});
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_GT(o.rep.arb.overflow, 0u);
    EXPECT_EQ(o.rep.snapshots_loaded, 0u);
}

// Duplicates and reordering on both lines, plus some loss: each message once.
TEST_P(Recovery, DuplicatesAndReordering) {
    Scenario s = base();
    s.pub.loss.duplicate = 0.05;
    s.pub.loss.reorder = 0.05;
    s.pub.loss.drop_both = 0.002;
    const auto o = run(s);
    expect_verified(o.rep);
    // Every surplus copy is dropped: one per packet from the other line, plus
    // the injected duplicates, less the few packets lost on both lines. A
    // surplus copy counts as a duplicate when its twin was already delivered
    // and as a buffer duplicate when its twin was still waiting in the
    // reorder buffer; which of the two depends on thread timing (a loaded
    // runner buffers more), so only the sum is checked.
    const auto& a = o.rep.arb;
    const uint64_t surplus = a.duplicates + a.buffer_dups + a.stale + a.overlaps;
    const uint64_t sent_extra = o.pub.packets + o.pub.duplicated[0] + o.pub.duplicated[1];
    EXPECT_LE(surplus, sent_extra);
    EXPECT_GE(surplus + o.pub.packets / 100, sent_extra);  // both-line loss is 0.2%
    EXPECT_GT(a.duplicates, 0u);
}

// The retransmit server ignores everything for its first 120 ms (at 500 K
// msgs/s; scaled for slower test rates): the client retries with backoff
// (2, 4, 8 ... ms) and recovers once it answers.
TEST_P(Recovery, RetransmitServerDownForAWhile) {
    Scenario s = base();
    s.server_down = std::chrono::milliseconds(static_cast<int>(120 * 500'000 / test_rate()));
    s.pub.loss.drop_ranges.push_back({200, 219, 3});  // inside the down period
    s.rx.recovery.max_retries = 12;
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_GT(o.rt.while_down, 0u);
    EXPECT_GT(o.rep.recovery.retries, 0u);
    EXPECT_GT(o.rep.gaps_by_retransmit, 0u);
    EXPECT_EQ(o.rep.snapshots_loaded, 0u);
}

// The retransmit server only keeps the newest 1,000 messages, so a gap is
// already too old when the request arrives: retries run out and the receiver
// resyncs from a snapshot. The book matches from that point on.
TEST_P(Recovery, GapBeyondRetentionResyncsFromASnapshot) {
    Scenario s = base();
    s.rt.retention = 1000;
    s.rx.recovery.request_timeout = std::chrono::microseconds(500);
    s.rx.recovery.max_retries = 2;
    s.pub.loss.drop_ranges.push_back({4000, 4049, 3});
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_GT(o.rt.refused_retention, 0u);
    EXPECT_GE(o.rep.recovery.exhausted, 1u);
    EXPECT_GE(o.rep.snapshots_loaded, 1u);
    EXPECT_GE(o.rep.gaps_by_snapshot, 1u);
}

// Late join: the receiver's first packet is ~3,000 packets in. The gap from
// sequence 1 is wider than the snapshot threshold, so it goes straight to a
// snapshot; checkpoints before it are skipped, every one after it matches.
TEST_P(Recovery, LateJoinStartsFromASnapshot) {
    Scenario s = base();
    s.rx.recovery.snapshot_threshold = 50'000;
    // Nothing at all reaches the late joiner before it joins: at slow test
    // rates an idle-line heartbeat would otherwise reveal part of the gap
    // early, and that part is (correctly) recovered differently.
    s.pub.heartbeat = std::chrono::seconds(60);
    s.pub.loss.drop_ranges.push_back({0, 2999 + GetParam() * 10, 3});
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_EQ(o.rep.snapshots_loaded, 1u);
    EXPECT_GT(o.rep.checkpoints_skipped, 0u);
    EXPECT_GT(o.rep.checkpoints_matched, 0u);
    EXPECT_EQ(o.rep.recovery.rerequests, 0u);
}

// Line A dies for good, line B loses a little: the run completes on B,
// with re-requests for what B lost.
TEST_P(Recovery, LineADiesPermanently) {
    Scenario s = base();
    s.pub.loss.kill_from[0] = 1500;
    s.pub.loss.drop[1] = 0.003;
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_EQ(o.rep.arb.packets[0], 1500u);
}

// A gap nothing can fill (retransmit server never answers, no snapshot
// server): the receiver must give up after recovery_timeout without a
// packet and report it, not wait for ever. It used to: every failed request
// restarted the timer (found when an EC2 benchmark ran into the instance's
// 3-hour power-off).
TEST(RecoveryLimits, UnrecoverableGapEndsTheRunInsteadOfHanging) {
    Scenario s;
    s.retransmit = true;
    s.server_dead = true;
    s.rx.recovery.request_timeout = std::chrono::microseconds(500);
    s.rx.recovery.max_retries = 2;
    s.rx.recovery_timeout = std::chrono::milliseconds(1500);
    s.pub.loss.drop_ranges.push_back({5000, 5009, 3});
    const auto t0 = std::chrono::steady_clock::now();
    const auto o = run(s);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_FALSE(o.rep.complete);
    EXPECT_STREQ(o.rep.stop_reason, "gap not recovered within the recovery timeout");
    EXPECT_GT(o.rep.recovery.exhausted, 0u);
    EXPECT_LT(secs, 30.0);
}

// A snapshot server that takes longer to answer than the recovery timeout
// (on EC2 it replays the whole day first, about 70 s): the download in
// progress counts as progress, so the receiver waits for it and completes.
// Packets in the feed at the publisher's default payload.
uint64_t feed_packets() {
    const auto& f = feed();
    const uint8_t* p = f.bytes.data();
    uint64_t n = 0;
    while (p < f.bytes.data() + f.bytes.size() && mold::take(p, f.bytes.data() + f.bytes.size(), mold::kDefaultPayload).count)
        ++n;
    return n;
}

// The close of the day lost on both lines: the last 20 data packets and every
// end-of-session packet of the burst run() sends. Nothing after them reveals
// the tail, so only the end of session repeated while the publisher lingers
// tells the receiver where the session ends. (Found at full speed on two
// c7i.metal-24xl hosts: the receiver stopped "idle before end of session".)
Scenario lost_close() {
    Scenario s;
    s.retransmit = true;
    const uint64_t n = feed_packets();
    s.pub.loss.drop_ranges.push_back({n - 20, n - 1, 3});
    s.pub.loss.drop_ends = 3;
    s.pub.heartbeat = std::chrono::milliseconds(100);
    return s;
}

TEST(RecoveryLimits, LostCloseOfTheDayIsRecoveredFromTheRepeatedEnd) {
    Scenario s = lost_close();
    s.linger = true;
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_GE(o.rep.gaps_by_retransmit, 1u);  // the tail came back by re-request
    EXPECT_EQ(o.pub.ends_dropped, 6u);  // the burst, on both lines
    EXPECT_GE(o.pub.ends, 2u);          // at least one repeat on each line got through
    EXPECT_TRUE(o.rep.passed());
}

TEST(RecoveryLimits, WithoutTheRepeatALostCloseIsNeverNoticed) {
    const auto o = run(lost_close());
    EXPECT_FALSE(o.rep.complete);
    EXPECT_STREQ(o.rep.stop_reason, "idle before end of session");
    EXPECT_FALSE(o.rep.passed());
}

TEST(RecoveryLimits, ASlowSnapshotIsWaitedFor) {
    Scenario s;
    s.retransmit = s.snapshot = true;
    s.snapshot_delay = std::chrono::milliseconds(3000);
    s.rx.recovery_timeout = std::chrono::milliseconds(1000);
    s.rx.recovery.snapshot_threshold = 50'000;
    s.pub.heartbeat = std::chrono::seconds(60);
    s.pub.loss.drop_ranges.push_back({0, 2999, 3});  // late join
    const auto o = run(s);
    expect_verified(o.rep);  // complete, not "gap not recovered within the recovery timeout"
    // Live data kept arriving during the 3 s, so a second snapshot may follow.
    EXPECT_GE(o.rep.snapshots_loaded, 1u);
}

// With follow on, the snapshot replica keeps up with the publisher without
// any request, so a snapshot at the live edge needs no replay.
TEST(RecoveryLimits, FollowingReplicaKeepsUpWithThePublisher) {
    Scenario s;
    s.snapshot = true;
    s.snapshot_follow = true;
    const auto o = run(s);
    expect_verified(o.rep);
    EXPECT_EQ(o.snap.served, 0u);
    EXPECT_EQ(o.replica_seq, o.pub.messages);
}

INSTANTIATE_TEST_SUITE_P(Seeds, Recovery, ::testing::Values(1, 2, 3));
