// A fixed-size, zeroed array for the order-level book's large tables (the
// order map and the node pools), backed by 2 MB pages where Linux allows.
//
// The book touches these tables at random, once or more per message, so on
// 4 KB pages most accesses also need a page-table walk (a TLB miss). Version
// 1's order map asks for transparent huge pages the same way; this gives the
// Version 2 tables the same. The region is 2 MB-aligned (huge pages need it),
// advised MADV_HUGEPAGE, then every page is touched at construction, so a
// replay never takes a page fault. It is mmap'd, not operator new'd, so the
// zero-allocation proof is unaffected. On macOS the pages are ordinary.
//
// T must be valid when all-zero bytes (the book's nodes and slots are).
#pragma once

#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

namespace fh {

template <class T>
class HugeBuffer {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    static constexpr std::size_t kHugePage = std::size_t{2} << 20;

    explicit HugeBuffer(std::size_t n) : n_(n) {
        const std::size_t bytes = (n * sizeof(T) + kHugePage - 1) / kHugePage * kHugePage;
        map_bytes_ = bytes + kHugePage;  // room to align the start to 2 MB
        void* m = ::mmap(nullptr, map_bytes_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) throw std::bad_alloc();
        map_ = static_cast<uint8_t*>(m);
        const auto a = (reinterpret_cast<std::uintptr_t>(map_) + kHugePage - 1) & ~(kHugePage - 1);
        data_ = reinterpret_cast<T*>(a);
#if defined(__linux__) && defined(MADV_HUGEPAGE)
        huge_ = ::madvise(data_, bytes, MADV_HUGEPAGE) == 0;
#endif
        // Touch every page now (anonymous memory reads as zero until then).
        const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        auto* bytes_p = reinterpret_cast<volatile uint8_t*>(data_);
        for (std::size_t off = 0; off < bytes; off += page) bytes_p[off] = 0;
    }
    ~HugeBuffer() {
        if (map_) ::munmap(map_, map_bytes_);
    }
    HugeBuffer(const HugeBuffer&) = delete;
    HugeBuffer& operator=(const HugeBuffer&) = delete;

    T& operator[](std::size_t i) noexcept { return data_[i]; }
    const T& operator[](std::size_t i) const noexcept { return data_[i]; }
    T* begin() noexcept { return data_; }
    T* end() noexcept { return data_ + n_; }
    std::size_t size() const noexcept { return n_; }
    bool huge_pages_requested() const noexcept { return huge_; }

private:
    std::size_t n_;
    std::size_t map_bytes_ = 0;
    uint8_t* map_ = nullptr;
    T* data_ = nullptr;
    bool huge_ = false;
};

}  // namespace fh
