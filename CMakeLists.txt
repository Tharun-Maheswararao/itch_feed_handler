cmake_minimum_required(VERSION 3.20)
project(itch_feed_handler LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(FH_NATIVE "Tune for the build machine (-march/-mcpu=native)" ON)
option(FH_USE_CHRONO "Use std::chrono::steady_clock instead of the CPU counter" OFF)
option(FH_BUILD_TESTS "Build unit tests" ON)
set(FH_SANITIZE "" CACHE STRING "Sanitizers, e.g. address,undefined or thread")
option(FH_WITH_BOOST "Build the boost::lockfree::spsc_queue baseline if Boost is found" ON)
option(FH_INJECT_ORDERING_BUG "Deliberate bug: publish the SPSC head with a relaxed store" OFF)
option(FH_INJECT_HOT_ALLOC "Deliberate bug: FifoBook::add grows a std::vector (perfguard must fail)" OFF)
option(FH_INJECT_SLOW_BOOK "Deliberate regression: FifoBook::add does extra work (the Cachegrind gate must fail)" OFF)
option(FH_ENABLE_PUBLISH "Build the ZeroMQ + Protobuf snapshot publisher (bench --publish)" OFF)
option(FH_ENABLE_XDP "Build the AF_XDP receive path (Linux: libxdp, libbpf, clang for the BPF program)" OFF)
option(FH_ENABLE_DPDK "Build the DPDK receive path (Linux: libdpdk)" OFF)

find_package(Threads REQUIRED)

set(FH_FLAGS -Wall -Wextra -Wpedantic -Wno-gnu-anonymous-struct)
if(FH_NATIVE)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
    list(APPEND FH_FLAGS -mcpu=native)
  else()
    list(APPEND FH_FLAGS -march=native)
  endif()
endif()
if(FH_SANITIZE)
  list(APPEND FH_FLAGS -fsanitize=${FH_SANITIZE} -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${FH_SANITIZE})
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  list(REMOVE_ITEM FH_FLAGS -Wno-gnu-anonymous-struct)
endif()

# Recorded in every benchmark CSV so results say how they were built.
string(TOUPPER "${CMAKE_BUILD_TYPE}" _bt)
string(REPLACE ";" " " _flags_str "${FH_FLAGS}")
set(FH_FLAGS_STRING "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${_bt}} ${_flags_str}")
string(STRIP "${FH_FLAGS_STRING}" FH_FLAGS_STRING)

add_library(fh_core
  src/report.cpp
  src/sysinfo.cpp
  src/live_view.cpp)
target_include_directories(fh_core PUBLIC include)
target_include_directories(fh_core SYSTEM PUBLIC third_party)  # rigtorp/SPSCQueue.h
if(FH_WITH_BOOST)
  find_package(Boost 1.70 QUIET CONFIG)
  if(Boost_FOUND)
    message(STATUS "Boost ${Boost_VERSION}: boost::lockfree::spsc_queue baseline enabled")
    target_link_libraries(fh_core PUBLIC Boost::headers)
    target_compile_definitions(fh_core PUBLIC FH_HAVE_BOOST)
  else()
    message(STATUS "Boost not found: boost queue baseline disabled")
  endif()
endif()
if(FH_INJECT_ORDERING_BUG)
  message(WARNING "FH_INJECT_ORDERING_BUG: SpscQueue publishes with a relaxed store (experiment build)")
  target_compile_definitions(fh_core PUBLIC FH_INJECT_ORDERING_BUG)
endif()
if(FH_INJECT_HOT_ALLOC)
  message(WARNING "FH_INJECT_HOT_ALLOC: FifoBook allocates on every add (experiment build)")
  target_compile_definitions(fh_core PUBLIC FH_INJECT_HOT_ALLOC)
endif()
if(FH_INJECT_SLOW_BOOK)
  message(WARNING "FH_INJECT_SLOW_BOOK: FifoBook::add does extra work (experiment build)")
  target_compile_definitions(fh_core PUBLIC FH_INJECT_SLOW_BOOK)
endif()
target_compile_options(fh_core PUBLIC ${FH_FLAGS})
target_compile_definitions(fh_core PRIVATE
  FH_CXX_FLAGS="${FH_FLAGS_STRING}"
  FH_BUILD_TYPE="${CMAKE_BUILD_TYPE}")
if(FH_USE_CHRONO)
  target_compile_definitions(fh_core PUBLIC FH_USE_CHRONO)
endif()
target_link_libraries(fh_core PUBLIC Threads::Threads)

# Replaces global operator new/delete with counting versions (Version 2's
# zero-allocation proof), and counts every throw (__cxa_throw). Linked only into tests and tools that check it.
# Not in sanitizer builds: their runtimes define operator new themselves
# (ThreadSanitizer's as a strong symbol, so linking both fails).
if(NOT FH_SANITIZE)
  add_library(fh_alloc_counter STATIC src/alloc_counter.cpp src/exception_counter.cpp)
  target_link_libraries(fh_alloc_counter PUBLIC ${CMAKE_DL_LIBS})
  target_link_libraries(fh_alloc_counter PUBLIC fh_core)
  add_executable(fifo_check tools/fifo_check.cpp)
  target_link_libraries(fifo_check PRIVATE fh_alloc_counter)
  # PerfGuard measurement core: per-message latency + allocation gate.
  add_executable(perfguard tools/perfguard.cpp)
  target_link_libraries(perfguard PRIVATE fh_alloc_counter)
endif()

add_executable(golden_hashes tools/golden_hashes.cpp)
target_link_libraries(golden_hashes PRIVATE fh_core)
add_executable(shard_bench tools/shard_bench.cpp)
target_link_libraries(shard_bench PRIVATE fh_core)

# Version 2 network path (Stages C1-C3): MoldUDP64 publisher, kernel-socket
# receiver, arbitration and recovery. POSIX sockets only, no extra libraries.
add_library(fh_net STATIC
  src/net_udp.cpp
  src/mold_publisher.cpp
  src/udp_rx.cpp
  src/receiver.cpp
  src/live_stats.cpp
  src/recording.cpp
  src/recovery_servers.cpp
  src/recovery_client.cpp)
target_link_libraries(fh_net PUBLIC fh_core)

# Kernel bypass (Stage C4): the same RxPath interface, Linux only.
if(FH_ENABLE_XDP OR FH_ENABLE_DPDK)
  find_package(PkgConfig REQUIRED)
endif()
if(FH_ENABLE_XDP)
  pkg_check_modules(LIBXDP REQUIRED IMPORTED_TARGET libxdp)
  pkg_check_modules(LIBBPF REQUIRED IMPORTED_TARGET libbpf)
  find_program(FH_BPF_CLANG NAMES clang clang-18 clang-17 clang-16 REQUIRED)
  if(CMAKE_LIBRARY_ARCHITECTURE)
    set(_multiarch ${CMAKE_LIBRARY_ARCHITECTURE})
  else()
    set(_multiarch ${CMAKE_SYSTEM_PROCESSOR}-linux-gnu)
  endif()
  set(FH_XDP_OBJ ${CMAKE_CURRENT_BINARY_DIR}/xdp_feed.bpf.o)
  add_custom_command(
    OUTPUT ${FH_XDP_OBJ}
    COMMAND ${FH_BPF_CLANG} -O2 -g -target bpf -I/usr/include/${_multiarch}
            -c ${CMAKE_CURRENT_SOURCE_DIR}/bpf/xdp_feed.bpf.c -o ${FH_XDP_OBJ}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/bpf/xdp_feed.bpf.c
    COMMENT "clang -target bpf xdp_feed.bpf.c")
  add_custom_target(fh_xdp_prog ALL DEPENDS ${FH_XDP_OBJ})
  target_sources(fh_net PRIVATE src/xdp_rx.cpp)
  target_link_libraries(fh_net PUBLIC PkgConfig::LIBXDP PkgConfig::LIBBPF)
  target_compile_definitions(fh_net PUBLIC FH_HAVE_XDP FH_XDP_OBJECT="${FH_XDP_OBJ}")
  add_dependencies(fh_net fh_xdp_prog)
  message(STATUS "AF_XDP receive path: libxdp ${LIBXDP_VERSION}, libbpf ${LIBBPF_VERSION}")
endif()
if(FH_ENABLE_DPDK)
  pkg_check_modules(LIBDPDK REQUIRED IMPORTED_TARGET libdpdk)
  target_sources(fh_net PRIVATE src/dpdk_rx.cpp)
  target_link_libraries(fh_net PUBLIC PkgConfig::LIBDPDK)
  # DPDK's headers use GNU extensions that -Wpedantic reports.
  target_include_directories(fh_net SYSTEM PRIVATE ${LIBDPDK_INCLUDE_DIRS})
  target_compile_definitions(fh_net PUBLIC FH_HAVE_DPDK)
  message(STATUS "DPDK receive path: ${LIBDPDK_VERSION}")
endif()

add_executable(itch_publisher tools/itch_publisher.cpp)
target_link_libraries(itch_publisher PRIVATE fh_net)
add_executable(itch_receiver tools/itch_receiver.cpp)
target_link_libraries(itch_receiver PRIVATE fh_net)
if(NOT FH_SANITIZE)
  # The receiver reports heap allocations after warmup (must be zero).
  target_link_libraries(itch_receiver PRIVATE fh_alloc_counter)
  target_compile_definitions(itch_receiver PRIVATE FH_HAVE_ALLOC_COUNTER)
endif()

# Version 1.1 snapshot publisher. Off by default, so the sanitizer jobs and
# the benchmarks build exactly as before and need neither library.
if(FH_ENABLE_PUBLISH)
  # Protobuf 22+ (Homebrew) needs its own CMake package, which also links
  # abseil; older releases (Ubuntu 24.04 ships 3.21) only have FindProtobuf.
  find_package(Protobuf CONFIG QUIET)
  if(NOT Protobuf_FOUND)
    find_package(Protobuf REQUIRED)
  endif()
  find_package(cppzmq CONFIG REQUIRED)
  message(STATUS "Snapshot publisher: Protobuf ${Protobuf_VERSION}, cppzmq ${cppzmq_VERSION}")

  # protoc called directly: protobuf_generate() places its output differently
  # in protobuf's own package and in CMake's FindProtobuf.
  set(FH_PROTO_OUT ${CMAKE_CURRENT_BINARY_DIR}/proto)
  file(MAKE_DIRECTORY ${FH_PROTO_OUT})
  add_custom_command(
    OUTPUT ${FH_PROTO_OUT}/book_snapshot.pb.cc ${FH_PROTO_OUT}/book_snapshot.pb.h
    COMMAND protobuf::protoc -I ${CMAKE_CURRENT_SOURCE_DIR}/proto --cpp_out=${FH_PROTO_OUT}
            ${CMAKE_CURRENT_SOURCE_DIR}/proto/book_snapshot.proto
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/proto/book_snapshot.proto protobuf::protoc
    COMMENT "protoc book_snapshot.proto")
  add_library(fh_proto STATIC ${FH_PROTO_OUT}/book_snapshot.pb.cc)
  target_include_directories(fh_proto SYSTEM PUBLIC ${FH_PROTO_OUT})
  target_link_libraries(fh_proto PUBLIC protobuf::libprotobuf)

  add_library(fh_publish STATIC src/snapshot_publisher.cpp)
  target_link_libraries(fh_publish PUBLIC fh_core PRIVATE fh_proto cppzmq)
  target_compile_definitions(fh_publish PUBLIC FH_ENABLE_PUBLISH)
endif()

add_executable(feed_handler src/main.cpp)
target_link_libraries(feed_handler PRIVATE fh_core)
if(FH_ENABLE_PUBLISH)
  target_link_libraries(feed_handler PRIVATE fh_publish)
endif()

add_executable(micro_bench bench/micro_bench.cpp)
target_link_libraries(micro_bench PRIVATE fh_core)

add_executable(queue_stress bench/queue_stress.cpp)
target_link_libraries(queue_stress PRIVATE fh_core)

if(FH_BUILD_TESTS)
  enable_testing()
  find_package(GTest QUIET)
  if(NOT GTest_FOUND)
    include(FetchContent)
    FetchContent_Declare(googletest
      URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
  endif()
  include(GoogleTest)
  foreach(t parser spsc_queue order_map book golden_compare histogram seqlock queue_stress fifo_book)
    add_executable(test_${t} tests/test_${t}.cpp)
    target_link_libraries(test_${t} PRIVATE fh_core GTest::gtest_main)
    gtest_discover_tests(test_${t} DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 600)
  endforeach()
  foreach(t mold arbiter net frame)
    add_executable(test_${t} tests/test_${t}.cpp)
    target_link_libraries(test_${t} PRIVATE fh_net GTest::gtest_main)
    # Loopback UDP tests bind their own ports: run them one at a time.
    gtest_discover_tests(test_${t} DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE)
  endforeach()
  # The allocation proof replaces global new/delete, which the sanitizers'
  # own allocators also do, so it only runs in non-sanitizer builds.
  if(NOT FH_SANITIZE)
    add_executable(test_fifo_alloc tests/test_fifo_alloc.cpp)
    target_link_libraries(test_fifo_alloc PRIVATE fh_alloc_counter GTest::gtest_main)
    gtest_discover_tests(test_fifo_alloc DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 600)
  endif()
  if(FH_ENABLE_PUBLISH)
    add_executable(test_snapshot_publisher tests/test_snapshot_publisher.cpp)
    target_link_libraries(test_snapshot_publisher PRIVATE fh_publish cppzmq GTest::gtest_main)
    gtest_discover_tests(test_snapshot_publisher DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 600)
  endif()
endif()
