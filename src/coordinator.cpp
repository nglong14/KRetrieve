#include "coordinator.hpp"

#include "net.hpp"
#include "trace.hpp"

#include <poll.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <exception>
#include <future>
#include <queue>
#include <stdexcept>
#include <string>
#include <utility>

namespace kretrieve {
namespace {

enum class AttemptOutcome {
  Ok,
  Deadline,
  ConnectErr,
  SendErr,
  Timeout,
  Overloaded,
  BadReply,
  Cancelled,
};

const char* outcome_name(AttemptOutcome outcome) {
  switch (outcome) {
    case AttemptOutcome::Ok:
      return "ok";
    case AttemptOutcome::Deadline:
      return "deadline";
    case AttemptOutcome::ConnectErr:
      return "connect_err";
    case AttemptOutcome::SendErr:
      return "send_err";
    case AttemptOutcome::Timeout:
      return "timeout";
    case AttemptOutcome::Overloaded:
      return "overloaded";
    case AttemptOutcome::BadReply:
      return "bad_reply";
    case AttemptOutcome::Cancelled:
      return "cancelled";
  }
  return "bad_reply";
}

struct AttemptTrace {
  uint16_t port = 0;
  int64_t start_us = 0;
  int64_t end_us = 0;
  AttemptOutcome outcome = AttemptOutcome::BadReply;
};

// Connect and send `query` with budget_us = time left, so the shard can drop work we
// stopped waiting for. An empty Fd means it failed.
Fd send_query(const ShardAddress& shard, uint64_t req_id, QueryRequest query,
              Clock::time_point deadline, AttemptOutcome* fail_outcome = nullptr) {
  const auto left = std::chrono::ceil<std::chrono::microseconds>(deadline - Clock::now());
  if (left.count() <= 0) {
    if (fail_outcome) *fail_outcome = AttemptOutcome::Deadline;
    return {};
  }
  query.budget_us = static_cast<uint64_t>(left.count());
  try {
    auto fd = connect_tcp(shard.host, shard.port, deadline);
    const auto frame = encode_frame({MsgType::QueryRequest, req_id, encode_request(query)});
    if (send_all(fd.get(), frame, deadline)) return fd;
    if (fail_outcome) *fail_outcome = AttemptOutcome::SendErr;
  } catch (const std::exception&) {
    if (fail_outcome) {
      *fail_outcome =
          Clock::now() >= deadline ? AttemptOutcome::Timeout : AttemptOutcome::ConnectErr;
    }
  }
  return {};
}

// nullopt unless the next frame is an Ok QueryResponse for req_id.
std::optional<QueryResponse> read_ok_reply(int fd, uint64_t req_id, Clock::time_point deadline,
                                           AttemptOutcome* fail_outcome = nullptr) {
  try {
    const auto reply = read_frame(fd, deadline);
    if (!reply) {
      if (fail_outcome) {
        *fail_outcome =
            Clock::now() >= deadline ? AttemptOutcome::Timeout : AttemptOutcome::BadReply;
      }
      return std::nullopt;
    }
    if (reply->type != MsgType::QueryResponse || reply->req_id != req_id) {
      if (fail_outcome) *fail_outcome = AttemptOutcome::BadReply;
      return std::nullopt;
    }
    auto response = decode_response(reply->body);
    if (!response) {
      if (fail_outcome) *fail_outcome = AttemptOutcome::BadReply;
      return std::nullopt;
    }
    if (response->status != ResponseStatus::Ok) {
      if (fail_outcome) {
        *fail_outcome = response->status == ResponseStatus::Overloaded ? AttemptOutcome::Overloaded
                                                                       : AttemptOutcome::BadReply;
      }
      return std::nullopt;
    }
    return response;
  } catch (const std::exception&) {
    if (fail_outcome) *fail_outcome = AttemptOutcome::BadReply;
    return std::nullopt;
  }
}

Frame reply(uint64_t req_id, const QueryResponse& response) {
  return {MsgType::QueryResponse, req_id, encode_response(response)};
}

}  // namespace

struct Coordinator::ShardRpcTrace {
  uint16_t port = 0;
  int64_t submit_us = 0;
  int64_t start_us = 0;
  int64_t pool_wait_us = 0;
  int64_t end_us = 0;
  int64_t rpc_us = 0;
  const char* mode = "direct";
  const char* winner = "none";
  const char* outcome = "error";
  AttemptTrace primary;
  bool has_replica = false;
  AttemptTrace replica;
};

namespace {

void append_line(std::string& out, const char* fmt, ...) {
  char buf[512];
  va_list args;
  va_start(args, fmt);
  const int n = std::vsnprintf(buf, sizeof buf, fmt, args);
  va_end(args);
  if (n > 0) out.append(buf, std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1));
}

}  // namespace

std::vector<ShardAddress> parse_shard_list(std::string_view list) {
  std::vector<ShardAddress> shards;
  while (true) {
    const auto comma = list.find(',');
    const auto item = list.substr(0, comma);
    const auto colon = item.rfind(':');
    uint16_t port = 0;
    const char* end = item.data() + item.size();
    if (colon == 0 || colon == std::string_view::npos ||
        std::from_chars(item.data() + colon + 1, end, port).ptr != end || port == 0) {
      throw std::invalid_argument("bad shard address (want host:port): " + std::string(item));
    }
    shards.push_back({std::string(item.substr(0, colon)), port});
    if (comma == std::string_view::npos) return shards;
    list.remove_prefix(comma + 1);
  }
}

std::vector<SearchHit> merge_top_k(std::span<const std::vector<SearchHit>> shard_hits, size_t k) {
  // Min-heap of the best k so far: the top is the worst kept hit.
  std::priority_queue<SearchHit, std::vector<SearchHit>, decltype(&ranks_before)> heap(
      ranks_before);
  if (k == 0) return {};
  for (const auto& hits : shard_hits) {
    for (const auto& hit : hits) {
      if (heap.size() < k) {
        heap.push(hit);
      } else if (ranks_before(hit, heap.top())) {
        heap.pop();
        heap.push(hit);
      }
    }
  }
  std::vector<SearchHit> out(heap.size());
  for (auto it = out.rbegin(); it != out.rend(); ++it) {
    *it = heap.top();
    heap.pop();
  }
  return out;
}

Coordinator::Coordinator(std::vector<ShardAddress> shards, size_t pool_threads,
                         std::vector<ShardAddress> replicas, std::chrono::microseconds hedge_after,
                         uint64_t trace_every)
    : shards_(std::move(shards)),
      replicas_(std::move(replicas)),
      hedge_after_(hedge_after),
      trace_every_(trace_every),
      pool_(pool_threads) {
  if (shards_.empty()) throw std::invalid_argument("coordinator needs at least one shard");
  if (!replicas_.empty() && replicas_.size() != shards_.size()) {
    throw std::invalid_argument("--replicas must have one address per --shards entry");
  }
  if (hedge_after_.count() > 0 && replicas_.empty()) {
    throw std::invalid_argument("--hedge-ms needs --replicas");
  }
}

std::optional<QueryResponse> Coordinator::ask_shard(size_t i, uint64_t req_id,
                                                    const QueryRequest& query,
                                                    Clock::time_point deadline,
                                                    Clock::time_point trace_origin,
                                                    ShardRpcTrace* trace) const {
  // ponytail: fixed hedge delay and no cap on hedge rate. Use an adaptive p95 or a hedge
  // budget if hedges under overload start to slow the replicas.
  const bool hedging = hedge_after_.count() > 0;
  const ShardAddress* replica = replicas_.empty() ? nullptr : &replicas_[i];
  struct LiveAttempt {
    bool is_replica = false;
    Fd fd;
  };
  std::vector<LiveAttempt> live;  // copies still waiting; destroying one cancels it

  auto attempt_trace = [&](bool is_replica) -> AttemptTrace* {
    if (!trace) return nullptr;
    return is_replica ? &trace->replica : &trace->primary;
  };
  auto finish_live = [&](AttemptOutcome other_outcome, int winner_idx = -1) {
    if (!trace) return;
    const auto end_us = elapsed_us(trace_origin, Clock::now());
    for (size_t j = 0; j < live.size(); ++j) {
      if (live[j].fd.get() < 0) continue;
      auto* attempt = attempt_trace(live[j].is_replica);
      attempt->end_us = end_us;
      attempt->outcome = static_cast<int>(j) == winner_idx ? AttemptOutcome::Ok : other_outcome;
    }
  };
  auto start_attempt = [&](const ShardAddress& addr, bool is_replica) {
    AttemptTrace* attempt = attempt_trace(is_replica);
    AttemptOutcome fail_reason = AttemptOutcome::ConnectErr;
    if (attempt) {
      attempt->port = addr.port;
      attempt->start_us = elapsed_us(trace_origin, Clock::now());
    }
    auto fd = send_query(addr, req_id, query, deadline, attempt ? &fail_reason : nullptr);
    if (fd.get() < 0 && attempt) {
      attempt->end_us = elapsed_us(trace_origin, Clock::now());
      attempt->outcome = fail_reason;
    }
    live.push_back({is_replica, std::move(fd)});
  };

  start_attempt(shards_[i], /*is_replica=*/false);
  const auto hedge_at = Clock::now() + hedge_after_;
  std::optional<Clock::time_point> failed_at;  // set when the replica replaces a failed primary

  auto done = [&](std::optional<QueryResponse> response, const char* winner, const char* outcome,
                  uint16_t port) {
    if (trace) {
      trace->winner = winner;
      trace->outcome = outcome;
      trace->port = port;
    }
    if (failed_at) {
      const auto us =
          std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - *failed_at);
      std::fprintf(stderr, "failover shard=%zu result=%s failover_ms=%.3f\n", i,
                   response ? "success" : "failure", static_cast<double>(us.count()) / 1000.0);
    }
    return response;
  };

  while (true) {
    std::erase_if(live, [](const LiveAttempt& a) { return a.fd.get() < 0; });
    if (Clock::now() >= deadline) {
      finish_live(AttemptOutcome::Timeout);
      return done(std::nullopt, "none", "timeout", shards_[i].port);
    }
    // Ask the replica once: right away if the primary failed, or when the primary is slow.
    if (replica && (live.empty() || (hedging && Clock::now() >= hedge_at))) {
      const bool is_failover = live.empty();
      if (is_failover) failed_at = Clock::now();
      if (trace) {
        trace->has_replica = true;
        trace->mode = is_failover ? "failover" : "hedge";
      }
      start_attempt(*replica, /*is_replica=*/true);
      replica = nullptr;
      continue;
    }
    if (live.empty()) return done(std::nullopt, "none", "error", shards_[i].port);

    std::array<pollfd, 2> fds{};
    for (size_t k = 0; k < live.size(); ++k) fds[k] = {live[k].fd.get(), POLLIN, 0};
    const auto wake = replica && hedging ? std::min(hedge_at, deadline) : deadline;
    const int ready = poll(fds.data(), live.size(), remaining_ms(wake));
    if (ready < 0 && errno != EINTR) {
      finish_live(AttemptOutcome::BadReply);
      return done(std::nullopt, "none", "error", shards_[i].port);
    }
    for (size_t k = 0; ready > 0 && k < live.size(); ++k) {
      if (fds[k].revents == 0) continue;
      // ponytail: reads the whole frame from the ready socket, so a half-sent reply holds up
      // the other copy until the deadline. Fine for small loopback replies; assemble frames
      // non-blocking if shards move off-host.
      AttemptOutcome fail_reason = AttemptOutcome::BadReply;
      if (auto response =
              read_ok_reply(live[k].fd.get(), req_id, deadline, trace ? &fail_reason : nullptr)) {
        const bool is_replica = live[k].is_replica;
        finish_live(AttemptOutcome::Cancelled, static_cast<int>(k));
        return done(std::move(response), is_replica ? "replica" : "primary", "ok",
                    is_replica ? replicas_[i].port : shards_[i].port);
      }
      if (trace) {
        auto* attempt = attempt_trace(live[k].is_replica);
        attempt->end_us = elapsed_us(trace_origin, Clock::now());
        attempt->outcome = fail_reason;
      }
      live[k].fd = Fd();  // bad reply or closed: this copy is out
    }
  }
}

std::optional<Frame> Coordinator::handle(const Frame& request, Clock::time_point received) {
  using std::chrono::microseconds;
  // Take one timestamp at handler entry before decode when tracing is enabled.
  const auto handler_entry = trace_every_ != 0 ? Clock::now() : Clock::time_point{};
  if (request.type != MsgType::QueryRequest) return std::nullopt;
  auto query = decode_request(request.body);
  if (!query) return reply(request.req_id, {ResponseStatus::BadRequest, {}, {}});

  const auto budget = query->budget_us == 0
                          ? kDefaultBudget
                          : microseconds(std::min<uint64_t>(query->budget_us, kMaxBudget.count()));
  const auto deadline = received + budget;

  // No budget left means the request waited it out in our queue: shed it.
  if (Clock::now() >= deadline) return reply(request.req_id, {ResponseStatus::Overloaded, {}, {}});

  // Our own id on every shard request; replies carrying another id are rejected.
  const uint64_t req_id = next_req_id_.fetch_add(1, std::memory_order_relaxed);
  const bool trace = should_trace(req_id, trace_every_);
  const auto trace_origin = handler_entry;
  const int64_t queue_us = trace ? elapsed_us(received, handler_entry) : 0;

  std::vector<ShardRpcTrace> shard_traces;
  if (trace) shard_traces.resize(shards_.size());

  std::vector<std::future<std::optional<QueryResponse>>> pending;
  pending.reserve(shards_.size());
  for (size_t i = 0; i < shards_.size(); ++i) {
    ShardRpcTrace* shard_trace = trace ? &shard_traces[i] : nullptr;
    if (shard_trace) {
      shard_trace->port = shards_[i].port;
      shard_trace->submit_us = elapsed_us(trace_origin, Clock::now());
    }
    pending.push_back(pool_.submit([this, i, req_id, &query, deadline, trace_origin, shard_trace] {
      if (shard_trace) {
        shard_trace->start_us = elapsed_us(trace_origin, Clock::now());
        shard_trace->pool_wait_us = shard_trace->start_us - shard_trace->submit_us;
      }
      auto response = ask_shard(i, req_id, *query, deadline, trace_origin, shard_trace);
      if (shard_trace) {
        shard_trace->end_us = elapsed_us(trace_origin, Clock::now());
        shard_trace->rpc_us = shard_trace->end_us - shard_trace->start_us;
      }
      return response;
    }));
  }

  // Every task returns by the deadline, so waiting on all of them is bounded.
  // It is also required: the tasks reference query.
  std::vector<std::vector<SearchHit>> shard_hits;
  QueryResponse out;
  for (size_t i = 0; i < pending.size(); ++i) {
    auto response = pending[i].get();
    if (!response) {
      out.missing_shards.push_back(static_cast<uint32_t>(i));
    } else {
      shard_hits.push_back(std::move(response->hits));
    }
  }
  const auto merge_start = trace ? Clock::now() : Clock::time_point{};
  out.hits = merge_top_k(shard_hits, query->k);
  const auto merge_end = trace ? Clock::now() : Clock::time_point{};
  auto response_frame = reply(request.req_id, out);
  if (trace) {
    const int64_t merge_us = elapsed_us(merge_start, merge_end);
    // total_us spans from receipt through response encoding (including queue_us).
    const int64_t total_us = elapsed_us(received, Clock::now());
    std::string lines;
    lines.reserve(256 + shards_.size() * 256);
    append_line(lines,
                "trace=coord req_id=%llu client_id=%llu queue_us=%lld shards=%zu missing=%zu "
                "hits=%zu merge_us=%lld total_us=%lld status=ok\n",
                static_cast<unsigned long long>(req_id),
                static_cast<unsigned long long>(request.req_id), static_cast<long long>(queue_us),
                shards_.size(), out.missing_shards.size(), out.hits.size(),
                static_cast<long long>(merge_us), static_cast<long long>(total_us));
    for (size_t i = 0; i < shard_traces.size(); ++i) {
      const auto& s = shard_traces[i];
      append_line(lines,
                  "trace=coord_shard req_id=%llu client_id=%llu shard=%zu port=%u submit_us=%lld "
                  "start_us=%lld pool_wait_us=%lld end_us=%lld rpc_us=%lld mode=%s winner=%s "
                  "outcome=%s primary_port=%u primary_start_us=%lld primary_end_us=%lld "
                  "primary_outcome=%s",
                  static_cast<unsigned long long>(req_id),
                  static_cast<unsigned long long>(request.req_id), i, unsigned{s.port},
                  static_cast<long long>(s.submit_us), static_cast<long long>(s.start_us),
                  static_cast<long long>(s.pool_wait_us), static_cast<long long>(s.end_us),
                  static_cast<long long>(s.rpc_us), s.mode, s.winner, s.outcome,
                  unsigned{s.primary.port}, static_cast<long long>(s.primary.start_us),
                  static_cast<long long>(s.primary.end_us), outcome_name(s.primary.outcome));
      if (s.has_replica) {
        append_line(lines,
                    " replica_port=%u replica_start_us=%lld replica_end_us=%lld replica_outcome=%s",
                    unsigned{s.replica.port}, static_cast<long long>(s.replica.start_us),
                    static_cast<long long>(s.replica.end_us), outcome_name(s.replica.outcome));
      }
      lines.push_back('\n');
    }
    emit_trace_line(lines);
  }
  return response_frame;
}

}  // namespace kretrieve
