// Bit-for-bit capture and replay of a receiver run (itch_receiver --record
// FILE, then --replay FILE).
//
// --capture writes what the arbiter *delivered*; that reproduces the book
// but not how the receiver got there. A recording holds the arbiter's
// whole input instead, in the order the receiver thread handled it:
//
//   kPacket    every packet from line A or B, and every recovered packet,
//              with its line and arrival stamp
//   kSnapshot  every snapshot the recovery thread fetched, its bytes in full
//              (loaded or discarded: the replay makes the same decision)
//   kRequest   every gap re-request the receiver sent (so the replay files
//              the gap under "re-request", as the live run did)
//
// Replaying it through the same receiver code (ReplayRx below) feeds the
// arbiter the same input in the same order, so the delivered messages, every
// gap and its duration, the checkpoints and the final book come out
// identical; only the wire-to-book latency differs, since the book's clock
// reads the time of the replay. An incident on a live feed becomes a test
// that fails the same way every time.
//
// File: "FHREC001", then records of a 16-byte header (kind u8, line u8,
// ts_source u8, pad u8, len u32, rx_ns u64, little-endian) and len bytes.
#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "fh/net/rx_path.hpp"

namespace fh::net {

inline constexpr char kRecordingMagic[8] = {'F', 'H', 'R', 'E', 'C', '0', '0', '1'};
enum RecordKind : uint8_t { kPacket = 0, kSnapshot = 1, kRequest = 2 };

// Line numbers ReplayRx uses for the two non-packet records.
inline constexpr uint8_t kLineSnapshot = 3;  // data = the snapshot's bytes
inline constexpr uint8_t kLineRequest = 4;   // no data

// Receiver thread: appends records through a 4 MB stdio buffer. Writing is
// on the hot path, so a recording run's latency is not a benchmark.
class Recorder {
public:
    explicit Recorder(const std::string& path);
    ~Recorder();
    void record(RecordKind kind, uint8_t line, TsSource ts, uint64_t rx_ns, const uint8_t* data, uint32_t len);

private:
    std::FILE* f_ = nullptr;
    std::unique_ptr<char[]> buf_;
};

// Reads a recording into memory and plays it back as an RxPath. Snapshot and
// request records come out as packets on kLineSnapshot / kLineRequest; the
// receiver handles them where the live run did.
class ReplayRx : public RxPath {
public:
    explicit ReplayRx(const std::string& path);
    int poll(RxPacket* out, int max) override;
    void release(int) override {}
    const char* name() const override { return name_.c_str(); }
    bool finished() const override { return pos_ >= bytes_.size(); }
    bool replay() const override { return true; }
    uint64_t records() const { return records_; }

private:
    std::vector<uint8_t> bytes_;
    std::size_t pos_ = 0;
    uint64_t records_ = 0;
    std::string name_;
};

}  // namespace fh::net
