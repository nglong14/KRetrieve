// Lightweight sampling and thread-safe stderr emission for request traces.
#pragma once

#include "net.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace kretrieve {

// N=0 disables tracing, N=1 traces every request, N>1 traces when req_id % N == 0.
inline bool should_trace(uint64_t req_id, uint64_t trace_every) {
  return trace_every != 0 && (req_id % trace_every == 0);
}

inline int64_t elapsed_us(Clock::time_point from, Clock::time_point to) {
  return std::chrono::duration_cast<std::chrono::microseconds>(to - from).count();
}

// Writes one complete trace line ending in '\n' atomically under stderr's stdio lock.
inline void emit_trace_line(std::string_view line) {
  if (line.empty()) return;
  ::flockfile(stderr);
  std::fwrite(line.data(), 1, line.size(), stderr);
  if (line.back() != '\n') std::fputc('\n', stderr);
  std::fflush(stderr);
  ::funlockfile(stderr);
}

}  // namespace kretrieve
