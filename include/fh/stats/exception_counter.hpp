// Exception counter: proves a code path throws nothing after warmup.
//
// Linked with fh_alloc_counter (src/exception_counter.cpp). It defines
// __cxa_throw, the Itanium C++ ABI entry every `throw` goes through, counts
// the call and hands over to the C++ runtime's own (dlsym RTLD_NEXT). An
// exception caught and handled inside the hot path still counts: a throw is
// a heap allocation and a stack unwind, tens of microseconds, whether or not
// anything outside ever sees it.
//
// Coverage: on Linux every throw is counted, including the ones from inside
// libstdc++ (std::vector::at, std::stoi, ...), which reach __cxa_throw
// through the dynamic linker. On macOS libc++ binds its own throws to
// libc++abi directly (two-level namespace), so only throws compiled into
// the program are counted there. CI checks on Linux.
#pragma once

#include <cstdint>

namespace fh {

uint64_t exception_count() noexcept;  // throws so far, in every thread

}  // namespace fh
