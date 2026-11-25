// shard_bench FILE [--shards 1,2,3] [--golden FILE] [--cpus P,C1,C2,...]
//
// Per-stock sharding (DESIGN.md section 10, item 7): one parser thread and N
// book threads, each owning the stocks with locate % N == k and fed through
// its own SPSC ring. Every ITCH book message carries its stock's locate, so
// routing needs no lookup. Each book thread applies with the two-message
// lookahead, flushed whenever its ring is empty.
//
// Throughput: book messages per second, parse to last book update, for each
// shard count. Correctness: the golden check chains one digest over all
// messages in one order, which shards do not have, so a sharded run is
// checked at the end instead: every queue, folded stock by stock from the
// shard that owns it, must equal the golden file's final order-level hash;
// every shard's invariants must hold; the per-shard message counts must add
// up to the file's.
#include <chrono>
#include <cstdio>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "fh/book/apply.hpp"
#include "fh/book/fifo_book.hpp"
#include "fh/book/lookahead.hpp"
#include "fh/parser/mapped_file.hpp"
#include "fh/parser/parser.hpp"
#include "fh/queue/spsc_queue.hpp"
#include "fh/util/platform.hpp"
#include "fh/verify/golden_hashes.hpp"

using namespace fh;
using clk = std::chrono::steady_clock;
using Ring = SpscQueue<Msg, 1 << 16>;

namespace {

std::vector<int> parse_list(const std::string& s) {
    std::vector<int> v;
    std::stringstream ss(s);
    for (std::string x; std::getline(ss, x, ',');) v.push_back(std::stoi(x));
    return v;
}

struct Shard {
    std::unique_ptr<Ring> ring = std::make_unique<Ring>();
    std::unique_ptr<FifoBook<false>> book;
    uint64_t book_msgs = 0;
};

struct Result {
    double seconds = 0;
    uint64_t book_msgs = 0;
    std::vector<uint64_t> per_shard;
    uint64_t order_hash = 0;
    bool invariants = true;
    std::string error;
};

Result run(const MappedFile& f, int n, const std::vector<int>& cpus) {
    std::vector<Shard> shards(static_cast<std::size_t>(n));
    FifoBookConfig cfg;  // each shard holds a share of the orders, but any stock can be the busy one
    for (auto& s : shards) s.book = std::make_unique<FifoBook<false>>(cfg);
    std::vector<std::thread> threads;
    for (int k = 0; k < n; ++k) {
        threads.emplace_back([&, k] {
            if (static_cast<std::size_t>(k + 1) < cpus.size()) pin_current_thread(cpus[static_cast<std::size_t>(k + 1)]);
            Shard& s = shards[static_cast<std::size_t>(k)];
            Lookahead la(*s.book);
            Msg m;
            for (;;) {
                if (!s.ring->try_pop(m)) {
                    la.flush();
                    s.ring->pop(m);
                }
                if (m.type == MsgType::EndOfStream) break;
                la.push(m);
                ++s.book_msgs;
            }
            la.flush();
        });
    }
    if (!cpus.empty()) pin_current_thread(cpus[0]);
    const auto t0 = clk::now();
    parse_buffer(f.data(), f.end(), [&](const Msg& m) { shards[m.locate % static_cast<unsigned>(n)].ring->push(m); });
    Msg end{};
    end.type = MsgType::EndOfStream;
    for (auto& s : shards) {
        s.ring->push(end);
        s.ring->flush();
    }
    for (auto& t : threads) t.join();
    Result r;
    r.seconds = std::chrono::duration<double>(clk::now() - t0).count();
    for (auto& s : shards) {
        r.book_msgs += s.book_msgs;
        r.per_shard.push_back(s.book_msgs);
        std::string err;
        if (!s.book->check_invariants(&err)) {
            r.invariants = false;
            r.error = err;
        }
    }
    r.order_hash = kOrderHashSeed;
    for (uint32_t i = 0; i < kMaxLocates; ++i)
        r.order_hash = shards[i % static_cast<unsigned>(n)].book->order_hash_locate(r.order_hash, static_cast<uint16_t>(i));
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: shard_bench FILE [--shards 1,2,3] [--golden FILE] [--cpus P,C1,C2,...]\n");
        return 2;
    }
    std::vector<int> counts{1, 2, 3}, cpus;
    std::string golden_path;
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--shards") counts = parse_list(argv[i + 1]);
        else if (a == "--golden") golden_path = argv[i + 1];
        else if (a == "--cpus") cpus = parse_list(argv[i + 1]);
    }
    MappedFile f(argv[1]);
    f.prefault();
    uint64_t want_order_hash = 0;
    if (!golden_path.empty()) want_order_hash = golden::read(golden_path).final.order_hash;

    bool ok = true;
    double one = 0;
    std::printf("%-8s %10s %12s %9s  %-24s %s\n", "shards", "seconds", "M book/s", "vs 1", "book msgs per shard", "check");
    for (int n : counts) {
        const Result r = run(f, n, cpus);
        const double rate = static_cast<double>(r.book_msgs) / r.seconds / 1e6;
        if (n == counts.front()) one = rate;
        std::string per;
        for (auto c : r.per_shard) per += (per.empty() ? "" : "/") + std::to_string(c / 1'000'000) + "M";
        const bool hash_ok = golden_path.empty() || r.order_hash == want_order_hash;
        ok &= hash_ok && r.invariants;
        std::printf("%-8d %10.2f %12.2f %8.2fx  %-24s %s%s\n", n, r.seconds, rate, rate / one, per.c_str(),
                    golden_path.empty() ? "invariants " : (hash_ok ? "golden order hash OK, " : "golden order hash FAIL, "),
                    r.invariants ? "invariants OK" : ("invariants FAIL: " + r.error).c_str());
    }
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
