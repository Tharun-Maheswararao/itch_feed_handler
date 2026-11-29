// See include/fh/stats/exception_counter.hpp.
#include "fh/stats/exception_counter.hpp"

#include <dlfcn.h>

#include <atomic>
#include <cstdlib>

namespace {
std::atomic<uint64_t> g_throws{0};
using ThrowFn = void (*)(void*, void*, void (*)(void*));
}  // namespace

namespace fh {
uint64_t exception_count() noexcept { return g_throws.load(std::memory_order_relaxed); }
}  // namespace fh

// The ABI's signature is (void*, std::type_info*, destructor). Declared here
// with C linkage and opaque pointers, without <cxxabi.h>, whose declaration
// differs in detail between libstdc++ and libc++.
extern "C" [[noreturn]] void __cxa_throw(void* obj, void* type, void (*dtor)(void*)) {
    g_throws.fetch_add(1, std::memory_order_relaxed);
    static const ThrowFn real = reinterpret_cast<ThrowFn>(dlsym(RTLD_NEXT, "__cxa_throw"));
    if (!real) std::abort();
    real(obj, type, dtor);
    std::abort();  // the runtime's __cxa_throw never returns
}
