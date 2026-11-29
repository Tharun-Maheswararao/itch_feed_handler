#include "fh/net/recording.hpp"

#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace fh::net {

namespace {
constexpr std::size_t kHeader = 16;

void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
void put64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
uint32_t get32(const uint8_t* p) {
    uint32_t v = 0;
    for (int i = 3; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}
uint64_t get64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}
}  // namespace

Recorder::Recorder(const std::string& path) {
    f_ = std::fopen(path.c_str(), "wb");
    if (!f_) throw std::runtime_error("cannot write " + path);
    buf_ = std::make_unique<char[]>(4 << 20);
    std::setvbuf(f_, buf_.get(), _IOFBF, 4 << 20);
    std::fwrite(kRecordingMagic, 1, sizeof kRecordingMagic, f_);
}

Recorder::~Recorder() {
    if (f_) std::fclose(f_);
}

void Recorder::record(RecordKind kind, uint8_t line, TsSource ts, uint64_t rx_ns, const uint8_t* data, uint32_t len) {
    uint8_t h[kHeader] = {kind, line, static_cast<uint8_t>(ts), 0};
    put32(h + 4, len);
    put64(h + 8, rx_ns);
    std::fwrite(h, 1, kHeader, f_);
    if (len) std::fwrite(data, 1, len, f_);
}

ReplayRx::ReplayRx(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + path);
    bytes_.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (bytes_.size() < sizeof kRecordingMagic || std::memcmp(bytes_.data(), kRecordingMagic, sizeof kRecordingMagic) != 0)
        throw std::runtime_error(path + " is not a receiver recording");
    pos_ = sizeof kRecordingMagic;
    // Check the framing once, up front: poll() then trusts it.
    for (std::size_t p = pos_; p < bytes_.size();) {
        if (bytes_.size() - p < kHeader || get32(&bytes_[p + 4]) > bytes_.size() - p - kHeader)
            throw std::runtime_error(path + ": truncated record at byte " + std::to_string(p));
        p += kHeader + get32(&bytes_[p + 4]);
        ++records_;
    }
    name_ = "replay of " + path + " (" + std::to_string(records_) + " records)";
}

int ReplayRx::poll(RxPacket* out, int max) {
    int n = 0;
    while (n < max && pos_ < bytes_.size()) {
        const uint8_t* h = &bytes_[pos_];
        const uint32_t len = get32(h + 4);
        uint8_t line = h[1];
        if (h[0] == kSnapshot) line = kLineSnapshot;
        else if (h[0] == kRequest) line = kLineRequest;
        out[n++] = RxPacket{h + kHeader, len, line, get64(h + 8), static_cast<TsSource>(h[2])};
        pos_ += kHeader + len;
        // A snapshot or request ends the batch: the receiver acts on it
        // before the next packet, as the live run did.
        if (line >= kLineSnapshot) break;
    }
    return n;
}

}  // namespace fh::net
