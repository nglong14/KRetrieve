// Linux TCP server: one epoll I/O loop and a fixed pool of query workers.
#pragma once

#include "index.hpp"
#include "net.hpp"
#include "protocol.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

namespace kretrieve {

// Local monotonic timings (microseconds) owned by handle_request when tracing is enabled.
// Worker-level queue wait, injected delay, and total duration are owned by the server handler.
struct ShardTrace {
  int64_t search_us = 0;
  size_t hits = 0;
  const char* outcome = "ok";
};

// Answer one request frame. nullopt means "close the connection without a reply":
// a non-QueryRequest frame, or a request whose budget_us ran out since `received`
// (the coordinator has already given up on it). A malformed body yields BadRequest.
std::optional<Frame> handle_request(const InvertedIndex& index, const Frame& request,
                                    Clock::time_point received = Clock::now(),
                                    ShardTrace* trace = nullptr);

// Called concurrently from worker threads with the time the frame was read off the
// socket, so queueing counts against the budget. Same nullopt contract as handle_request.
using RequestHandler = std::function<std::optional<Frame>(const Frame&, Clock::time_point)>;

// Frame server used by both shards and the coordinator.
class FrameServer {
 public:
  static constexpr size_t kDefaultMaxQueue = 16;

  // workers=0 selects min(connection cap, CPU count). Once `max_queue` requests are
  // waiting for a busy worker, further requests get an immediate Overloaded reply.
  FrameServer(RequestHandler handler, Fd listener, size_t max_connections, size_t workers = 0,
              size_t max_queue = kDefaultMaxQueue);
  // index must outlive the server.
  FrameServer(const InvertedIndex& index, Fd listener, size_t max_connections, size_t workers = 0,
              size_t max_queue = kDefaultMaxQueue);
  FrameServer(const FrameServer&) = delete;
  FrameServer& operator=(const FrameServer&) = delete;

  // Call once. Shutdown drops queued work, closes sockets, and joins active searches.
  void run();
  // Thread-safe and async-signal-safe: only writes one byte to a pipe.
  void stop();

 private:
  RequestHandler handler_;
  Fd listener_;
  Fd stop_read_;
  Fd stop_write_;
  size_t max_connections_;
  size_t worker_count_;
  size_t max_queue_;
};

}  // namespace kretrieve
