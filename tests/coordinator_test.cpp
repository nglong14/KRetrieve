#include "coordinator.hpp"
#include "net.hpp"
#include "server.hpp"

#include <gtest/gtest.h>

#include <sys/socket.h>

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace kretrieve;

namespace {

const std::vector<Document> kCorpus = {{1, "cat sat on the mat"}, {2, "dog chased the cat"},
                                       {3, "bird sang"},          {4, "cat cat cat"},
                                       {5, "dog dog bird"},       {6, "the quick brown fox"},
                                       {7, "fox and dog"},        {8, "cat and bird friends"},
                                       {9, "lazy dog sleeps"},    {10, "cat dog bird fox"}};

// One shard server on an ephemeral port, serving a slice of a shared-stats corpus.
class RunningShard {
 public:
  RunningShard(std::vector<Document> documents, const GlobalStats& stats)
      : index_(documents, stats) {
    auto listener = listen_tcp("127.0.0.1", 0);
    port = local_port(listener.get());
    server_ = std::make_unique<FrameServer>(index_, std::move(listener), 64, 2);
    thread_ = std::thread([this] { server_->run(); });
  }
  ~RunningShard() {
    server_->stop();
    thread_.join();
  }

  uint16_t port = 0;

 private:
  const InvertedIndex index_;
  std::unique_ptr<FrameServer> server_;
  std::thread thread_;
};

// Three shards partitioned by id % 3, the same as prepare_corpus.
struct Cluster {
  Cluster() {
    for (size_t s = 0; s < 3; ++s) {
      std::vector<Document> part;
      for (const auto& doc : kCorpus) {
        if (doc.id % 3 == s) part.push_back(doc);
      }
      shards.push_back(std::make_unique<RunningShard>(part, stats));
      addresses.push_back({"127.0.0.1", shards.back()->port});
    }
  }
  GlobalStats stats = compute_global_stats(kCorpus);
  std::vector<std::unique_ptr<RunningShard>> shards;
  std::vector<ShardAddress> addresses;
};

std::optional<QueryResponse> ask(Coordinator& coordinator, const std::string& query, uint32_t k,
                                 uint64_t budget_us = 0, uint64_t client_id = 42) {
  const auto reply =
      coordinator.handle({MsgType::QueryRequest, client_id, encode_request({k, budget_us, query})});
  if (!reply) return std::nullopt;
  EXPECT_EQ(reply->type, MsgType::QueryResponse);
  EXPECT_EQ(reply->req_id, client_id);  // the client's id is echoed, not the internal one
  return decode_response(reply->body);
}

void expect_same_hits(const std::vector<SearchHit>& actual,
                      const std::vector<SearchHit>& expected) {
  ASSERT_EQ(actual.size(), expected.size());
  for (size_t i = 0; i < actual.size(); ++i) {
    EXPECT_EQ(actual[i].document_id, expected[i].document_id) << "rank " << i;
    EXPECT_DOUBLE_EQ(actual[i].score, expected[i].score) << "rank " << i;
  }
}

// Fake shard: accept one connection, read one request, send `response` for its id.
// Returns the request id, or 0 if no request arrived.
uint64_t answer_once(const Fd& listener, const QueryResponse& response) {
  const Fd client(accept(listener.get(), nullptr, nullptr));
  const auto request = read_frame(client.get());
  if (!request) return 0;
  send_all(client.get(),
           encode_frame({MsgType::QueryResponse, request->req_id, encode_response(response)}));
  return request->req_id;
}

}  // namespace

TEST(MergeTopK, OrdersByScoreThenDocIdAndKeepsK) {
  const std::vector<std::vector<SearchHit>> shards = {
      {{5, 2.0}, {1, 1.0}}, {}, {{3, 2.0}, {2, 1.0}, {9, 0.5}}};
  expect_same_hits(merge_top_k(shards, 10), {{3, 2.0}, {5, 2.0}, {1, 1.0}, {2, 1.0}, {9, 0.5}});
  expect_same_hits(merge_top_k(shards, 3), {{3, 2.0}, {5, 2.0}, {1, 1.0}});
  EXPECT_TRUE(merge_top_k(shards, 0).empty());
  EXPECT_TRUE(merge_top_k({}, 5).empty());
}

TEST(ParseShardList, AcceptsHostPortListsAndRejectsJunk) {
  const auto shards = parse_shard_list("127.0.0.1:9000,localhost:9001");
  ASSERT_EQ(shards.size(), 2u);
  EXPECT_EQ(shards[1].host, "localhost");
  EXPECT_EQ(shards[1].port, 9001);
  for (const char* bad : {"", "host", ":9000", "host:", "host:0", "host:70000", "a:1,", "a:1x"}) {
    EXPECT_THROW(parse_shard_list(bad), std::invalid_argument) << bad;
  }
}

TEST(Coordinator, ThreeShardsMatchUnshardedSearch) {
  Cluster cluster;
  Coordinator coordinator(cluster.addresses, 6);
  const InvertedIndex full(kCorpus, cluster.stats);
  for (const std::string query : {"cat", "dog bird", "fox cat dog", "missing"}) {
    for (const uint32_t k : {0u, 1u, 3u, 100u}) {
      const auto response = ask(coordinator, query, k);
      ASSERT_TRUE(response) << query;
      EXPECT_EQ(response->status, ResponseStatus::Ok);
      EXPECT_TRUE(response->missing_shards.empty());
      expect_same_hits(response->hits, full.search(query, k));
    }
  }
}

TEST(Coordinator, BadRequestBodyAndWrongFrameType) {
  Cluster cluster;
  Coordinator coordinator(cluster.addresses, 3);
  const auto bad = coordinator.handle({MsgType::QueryRequest, 7, {1, 2, 3}});
  ASSERT_TRUE(bad);
  EXPECT_EQ(decode_response(bad->body)->status, ResponseStatus::BadRequest);
  EXPECT_FALSE(coordinator.handle({MsgType::QueryResponse, 7, {}}));
}

TEST(Coordinator, DeadShardYieldsPartialResult) {
  Cluster cluster;
  auto addresses = cluster.addresses;
  {
    auto closed = listen_tcp("127.0.0.1", 0);  // grab a free port, then close it
    addresses.push_back({"127.0.0.1", local_port(closed.get())});
  }
  Coordinator coordinator(addresses, 4);
  const auto response = ask(coordinator, "cat", 10);
  ASSERT_TRUE(response);
  EXPECT_EQ(response->status, ResponseStatus::Ok);
  EXPECT_EQ(response->missing_shards, (std::vector<uint32_t>{3}));
  expect_same_hits(response->hits, InvertedIndex(kCorpus, cluster.stats).search("cat", 10));
}

TEST(Coordinator, RequestThatExpiredInTheQueueIsShed) {
  ShardAddress nowhere{"127.0.0.1", 0};
  {
    auto closed = listen_tcp("127.0.0.1", 0);  // no shard may be contacted
    nowhere.port = local_port(closed.get());
  }
  Coordinator coordinator({nowhere}, 1);
  const Frame request{MsgType::QueryRequest, 9, encode_request({10, 1'000'000, "cat"})};
  const auto reply = coordinator.handle(request, Clock::now() - std::chrono::seconds(2));
  ASSERT_TRUE(reply);
  EXPECT_EQ(reply->req_id, 9u);
  const auto response = decode_response(reply->body);
  ASSERT_TRUE(response);
  EXPECT_EQ(response->status, ResponseStatus::Overloaded);
  EXPECT_TRUE(response->missing_shards.empty());  // shed before fan-out
}

// Day-4 exit criterion: a shard that never answers is cut off at the deadline,
// its socket is closed (cancellation), and the rest of the answer comes back flagged.
TEST(Coordinator, SlowShardExcludedAndFlaggedIncomplete) {
  Cluster cluster;
  auto listener = listen_tcp("127.0.0.1", 0);
  auto addresses = cluster.addresses;
  addresses.push_back({"127.0.0.1", local_port(listener.get())});
  bool cancelled = false;
  uint64_t forwarded_budget = 0;
  std::thread slow([&] {
    const Fd client(accept(listener.get(), nullptr, nullptr));
    const auto request = read_frame(client.get());
    ASSERT_TRUE(request);
    forwarded_budget = decode_request(request->body)->budget_us;
    // Never reply. The coordinator must close the socket; 5 s means it did not.
    const timeval limit{5, 0};
    setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    char byte;
    cancelled = recv(client.get(), &byte, 1, 0) == 0;
  });
  Coordinator coordinator(addresses, 4);
  const auto start = Clock::now();
  const auto response = ask(coordinator, "cat dog", 10, /*budget_us=*/100'000);
  const auto took = Clock::now() - start;
  slow.join();

  ASSERT_TRUE(response);
  EXPECT_EQ(response->status, ResponseStatus::Ok);
  EXPECT_EQ(response->missing_shards, (std::vector<uint32_t>{3}));
  expect_same_hits(response->hits, InvertedIndex(kCorpus, cluster.stats).search("cat dog", 10));
  EXPECT_GE(took, std::chrono::milliseconds(100));
  EXPECT_LT(took, std::chrono::seconds(1));
  EXPECT_TRUE(cancelled);
  EXPECT_GT(forwarded_budget, 0u);  // the shard gets what is left, not the full budget
  EXPECT_LE(forwarded_budget, 100'000u);
}

TEST(Coordinator, MismatchedShardReqIdCountsAsMissing) {
  // A fake shard that answers with the wrong request id.
  auto listener = listen_tcp("127.0.0.1", 0);
  const uint16_t port = local_port(listener.get());
  std::thread fake([&listener] {
    const Fd client(accept(listener.get(), nullptr, nullptr));
    const auto request = read_frame(client.get());
    ASSERT_TRUE(request);
    const Frame wrong{MsgType::QueryResponse, request->req_id + 1, encode_response({})};
    send_all(client.get(), encode_frame(wrong));
  });
  Coordinator coordinator({{"127.0.0.1", port}}, 1);
  const auto response = ask(coordinator, "cat", 10);
  fake.join();
  ASSERT_TRUE(response);
  EXPECT_EQ(response->status, ResponseStatus::Ok);
  EXPECT_EQ(response->missing_shards, (std::vector<uint32_t>{0}));
  EXPECT_TRUE(response->hits.empty());
}

TEST(Coordinator, BadPrimaryReplyRetriesReplicaWithSameRequestId) {
  auto primary_listener = listen_tcp("127.0.0.1", 0);
  auto replica_listener = listen_tcp("127.0.0.1", 0);
  const ShardAddress primary{"127.0.0.1", local_port(primary_listener.get())};
  const ShardAddress replica{"127.0.0.1", local_port(replica_listener.get())};
  uint64_t primary_id = 0;
  uint64_t replica_id = 0;
  uint64_t replica_budget = 0;
  std::thread bad_primary([&] {
    const Fd client(accept(primary_listener.get(), nullptr, nullptr));
    const auto request = read_frame(client.get());
    ASSERT_TRUE(request);
    primary_id = request->req_id;
    send_all(client.get(),
             encode_frame({MsgType::QueryResponse, primary_id + 1, encode_response({})}));
  });
  std::thread good_replica([&] {
    const Fd client(accept(replica_listener.get(), nullptr, nullptr));
    const auto request = read_frame(client.get());
    ASSERT_TRUE(request);
    replica_id = request->req_id;
    replica_budget = decode_request(request->body)->budget_us;
    send_all(client.get(), encode_frame({MsgType::QueryResponse, replica_id,
                                         encode_response({ResponseStatus::Ok, {{7, 1.0}}, {}})}));
  });
  Coordinator coordinator({primary}, 1, {replica});
  const auto response = ask(coordinator, "cat", 10);
  bad_primary.join();
  good_replica.join();
  ASSERT_TRUE(response);
  EXPECT_TRUE(response->missing_shards.empty());
  expect_same_hits(response->hits, {{7, 1.0}});
  EXPECT_NE(primary_id, 0u);
  EXPECT_EQ(replica_id, primary_id);
  EXPECT_GT(replica_budget, 0u);
  EXPECT_LT(replica_budget, 1'000'000u);
}

TEST(Coordinator, SlowPrimaryIsHedgedToReplicaAndLoserIsClosed) {
  auto primary_listener = listen_tcp("127.0.0.1", 0);
  auto replica_listener = listen_tcp("127.0.0.1", 0);
  const ShardAddress primary{"127.0.0.1", local_port(primary_listener.get())};
  const ShardAddress replica{"127.0.0.1", local_port(replica_listener.get())};
  uint64_t primary_id = 0;
  uint64_t replica_id = 0;
  std::thread silent_primary([&] {
    const Fd client(accept(primary_listener.get(), nullptr, nullptr));
    const auto request = read_frame(client.get());
    ASSERT_TRUE(request);
    primary_id = request->req_id;
    // Never reply: the coordinator must close this losing copy, which ends the read.
    EXPECT_FALSE(read_frame(client.get()));
  });
  std::thread replica_shard(
      [&] { replica_id = answer_once(replica_listener, {ResponseStatus::Ok, {{7, 1.0}}, {}}); });
  Coordinator coordinator({primary}, 1, {replica}, std::chrono::milliseconds(20));
  const auto start = Clock::now();
  const auto response = ask(coordinator, "cat", 10, 1'000'000);
  const auto elapsed = Clock::now() - start;
  silent_primary.join();
  replica_shard.join();
  ASSERT_TRUE(response);
  EXPECT_TRUE(response->missing_shards.empty());
  expect_same_hits(response->hits, {{7, 1.0}});
  EXPECT_NE(primary_id, 0u);
  EXPECT_EQ(replica_id, primary_id);
  EXPECT_LT(elapsed, std::chrono::milliseconds(500));  // hedged at 20 ms, not the 1 s deadline
}

TEST(Coordinator, OverloadedPrimaryFallsBackToReplica) {
  auto primary_listener = listen_tcp("127.0.0.1", 0);
  auto replica_listener = listen_tcp("127.0.0.1", 0);
  std::thread primary([&] { answer_once(primary_listener, {ResponseStatus::Overloaded, {}, {}}); });
  std::thread replica([&] { answer_once(replica_listener, {ResponseStatus::Ok, {{7, 1.0}}, {}}); });
  Coordinator coordinator({{"127.0.0.1", local_port(primary_listener.get())}}, 1,
                          {{"127.0.0.1", local_port(replica_listener.get())}});
  const auto response = ask(coordinator, "cat", 10);
  primary.join();
  replica.join();
  ASSERT_TRUE(response);
  EXPECT_TRUE(response->missing_shards.empty());
  expect_same_hits(response->hits, {{7, 1.0}});
}

TEST(Coordinator, HedgingNeedsReplicas) {
  EXPECT_THROW(Coordinator({{"127.0.0.1", 1}}, 1, {}, std::chrono::milliseconds(10)),
               std::invalid_argument);
}

TEST(Coordinator, ConcurrentQueriesThroughTheCoordinatorServer) {
  Cluster cluster;
  Coordinator coordinator(cluster.addresses, 3 * 4);
  auto listener = listen_tcp("127.0.0.1", 0);
  const uint16_t port = local_port(listener.get());
  FrameServer server(
      [&coordinator](const Frame& f, Clock::time_point t) { return coordinator.handle(f, t); },
      std::move(listener), 64, 4);
  std::thread serving([&server] { server.run(); });

  const InvertedIndex full(kCorpus, cluster.stats);
  const auto expected = full.search("cat dog", 5);
  std::vector<std::thread> clients;
  for (uint64_t c = 0; c < 8; ++c) {
    clients.emplace_back([&, c] {
      const auto fd = connect_tcp("127.0.0.1", port);
      for (uint64_t i = 0; i < 20; ++i) {
        const uint64_t id = c * 1000 + i;
        ASSERT_TRUE(send_all(fd.get(), encode_frame({MsgType::QueryRequest, id,
                                                     encode_request({5, 0, "cat dog"})})));
        const auto reply = read_frame(fd.get());
        ASSERT_TRUE(reply);
        EXPECT_EQ(reply->req_id, id);
        const auto response = decode_response(reply->body);
        ASSERT_TRUE(response);
        EXPECT_EQ(response->status, ResponseStatus::Ok);
        expect_same_hits(response->hits, expected);
      }
    });
  }
  for (auto& client : clients) client.join();
  server.stop();
  serving.join();
}

TEST(CoordinatorTrace, SamplingModuloNAndZeroOff) {
  Cluster cluster;
  {
    Coordinator off(cluster.addresses, 3, {}, {}, /*trace_every=*/0);
    testing::internal::CaptureStderr();
    ASSERT_TRUE(ask(off, "cat", 5, 0, 100));
    const std::string err = testing::internal::GetCapturedStderr();
    EXPECT_EQ(err.find("trace="), std::string::npos);
  }
  {
    Coordinator sampled(cluster.addresses, 3, {}, {}, /*trace_every=*/3);
    testing::internal::CaptureStderr();
    for (uint64_t cid = 1; cid <= 6; ++cid) {
      ASSERT_TRUE(ask(sampled, "secretword cat", 5, 0, 1000 + cid));
    }
    const std::string err = testing::internal::GetCapturedStderr();
    EXPECT_EQ(err.find("secretword"), std::string::npos);
    EXPECT_NE(err.find("trace=coord req_id=3 client_id=1003 "), std::string::npos);
    EXPECT_NE(err.find("trace=coord req_id=6 client_id=1006 "), std::string::npos);
    EXPECT_EQ(err.find("trace=coord req_id=1 "), std::string::npos);
    EXPECT_EQ(err.find("trace=coord req_id=2 "), std::string::npos);
    EXPECT_EQ(err.find("trace=coord req_id=4 "), std::string::npos);
    EXPECT_EQ(err.find("trace=coord req_id=5 "), std::string::npos);
  }
}

TEST(CoordinatorTrace, RecordsFieldsAndDeadAndSlowShards) {
  Cluster cluster;
  auto addresses = cluster.addresses;
  uint16_t dead_port = 0;
  {
    auto closed = listen_tcp("127.0.0.1", 0);
    dead_port = local_port(closed.get());
    addresses.push_back({"127.0.0.1", dead_port});
  }
  Coordinator coordinator(addresses, 4, {}, {}, /*trace_every=*/1);
  testing::internal::CaptureStderr();
  const auto response =
      coordinator.handle({MsgType::QueryRequest, 777, encode_request({10, 0, "secretcat cat"})},
                         Clock::now() - std::chrono::milliseconds(10));
  const std::string err = testing::internal::GetCapturedStderr();
  ASSERT_TRUE(response);
  EXPECT_EQ(response->req_id, 777u);
  const auto decoded = decode_response(response->body);
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->missing_shards, (std::vector<uint32_t>{3}));
  EXPECT_EQ(err.find("secretcat"), std::string::npos);
  EXPECT_NE(err.find("trace=coord req_id=1 client_id=777 queue_us="), std::string::npos);
  // Extract queue_us and total_us to verify total_us spans from receipt (includes queue_us).
  const auto qpos = err.find("queue_us=");
  const auto tpos = err.find("total_us=");
  ASSERT_NE(qpos, std::string::npos);
  ASSERT_NE(tpos, std::string::npos);
  const long long queue_us = std::stoll(err.substr(qpos + 9));
  const long long total_us = std::stoll(err.substr(tpos + 9));
  EXPECT_GE(queue_us, 9000);
  EXPECT_GE(total_us, queue_us);
  EXPECT_NE(err.find(" shards=4 missing=1 "), std::string::npos);
  EXPECT_NE(err.find(" merge_us="), std::string::npos);
  EXPECT_NE(err.find(" total_us="), std::string::npos);
  EXPECT_NE(err.find("trace=coord_shard req_id=1 client_id=777 shard=3 port=" +
                     std::to_string(dead_port)),
            std::string::npos);
  EXPECT_NE(err.find(" winner=none outcome=error primary_port=" + std::to_string(dead_port)),
            std::string::npos);
  EXPECT_NE(err.find(" primary_outcome=connect_err"), std::string::npos);

  auto slow_listener = listen_tcp("127.0.0.1", 0);
  const uint16_t slow_port = local_port(slow_listener.get());
  std::thread slow([&] {
    const Fd client(accept(slow_listener.get(), nullptr, nullptr));
    EXPECT_TRUE(read_frame(client.get()));
    EXPECT_FALSE(read_frame(client.get()));
  });
  Coordinator timeout_coord({{"127.0.0.1", slow_port}}, 1, {}, {}, /*trace_every=*/1);
  testing::internal::CaptureStderr();
  const auto timed_out = ask(timeout_coord, "cat", 10, /*budget_us=*/50'000, 888);
  const std::string timeout_err = testing::internal::GetCapturedStderr();
  slow.join();
  ASSERT_TRUE(timed_out);
  EXPECT_EQ(timed_out->missing_shards, (std::vector<uint32_t>{0}));
  EXPECT_NE(
      timeout_err.find("winner=none outcome=timeout primary_port=" + std::to_string(slow_port)),
      std::string::npos);
  EXPECT_NE(timeout_err.find("primary_outcome=timeout"), std::string::npos);
}

TEST(CoordinatorTrace, RecordsFailoverAndHedgeWinners) {
  // Failover: primary replies Overloaded, replica answers Ok.
  {
    auto p = listen_tcp("127.0.0.1", 0);
    auto r = listen_tcp("127.0.0.1", 0);
    const uint16_t pport = local_port(p.get());
    const uint16_t rport = local_port(r.get());
    std::thread primary([&] { answer_once(p, {ResponseStatus::Overloaded, {}, {}}); });
    std::thread replica([&] { answer_once(r, {ResponseStatus::Ok, {{7, 1.0}}, {}}); });
    Coordinator coord({{"127.0.0.1", pport}}, 1, {{"127.0.0.1", rport}}, {}, /*trace_every=*/1);
    testing::internal::CaptureStderr();
    ASSERT_TRUE(ask(coord, "cat", 10, 1'000'000, 11));
    const std::string err = testing::internal::GetCapturedStderr();
    primary.join();
    replica.join();
    EXPECT_NE(err.find("mode=failover winner=replica outcome=ok"), std::string::npos);
    EXPECT_NE(err.find("primary_port=" + std::to_string(pport)), std::string::npos);
    EXPECT_NE(err.find("primary_outcome=overloaded"), std::string::npos);
    EXPECT_NE(err.find("replica_port=" + std::to_string(rport)), std::string::npos);
    EXPECT_NE(err.find("replica_outcome=ok"), std::string::npos);
  }
  // Hedge where replica wins.
  {
    auto p = listen_tcp("127.0.0.1", 0);
    auto r = listen_tcp("127.0.0.1", 0);
    const uint16_t pport = local_port(p.get());
    const uint16_t rport = local_port(r.get());
    std::thread primary([&] {
      const Fd client(accept(p.get(), nullptr, nullptr));
      ASSERT_TRUE(read_frame(client.get()));
      EXPECT_FALSE(read_frame(client.get()));
    });
    std::thread replica([&] { answer_once(r, {ResponseStatus::Ok, {{7, 1.0}}, {}}); });
    Coordinator coord({{"127.0.0.1", pport}}, 1, {{"127.0.0.1", rport}},
                      std::chrono::milliseconds(20), /*trace_every=*/1);
    testing::internal::CaptureStderr();
    ASSERT_TRUE(ask(coord, "cat", 10, 1'000'000, 22));
    const std::string err = testing::internal::GetCapturedStderr();
    primary.join();
    replica.join();
    EXPECT_NE(err.find("mode=hedge winner=replica outcome=ok"), std::string::npos);
    EXPECT_NE(err.find("primary_outcome=cancelled"), std::string::npos);
    EXPECT_NE(err.find("replica_outcome=ok"), std::string::npos);
  }
  // Hedge where primary wins after replica was already launched.
  {
    auto p = listen_tcp("127.0.0.1", 0);
    auto r = listen_tcp("127.0.0.1", 0);
    const uint16_t pport = local_port(p.get());
    const uint16_t rport = local_port(r.get());
    std::promise<void> replica_arrived;
    std::thread primary([&] {
      const Fd client(accept(p.get(), nullptr, nullptr));
      const auto req = read_frame(client.get());
      ASSERT_TRUE(req);
      replica_arrived.get_future().wait();
      send_all(client.get(), encode_frame({MsgType::QueryResponse, req->req_id,
                                           encode_response({ResponseStatus::Ok, {{9, 2.0}}, {}})}));
    });
    std::thread replica([&] {
      const Fd client(accept(r.get(), nullptr, nullptr));
      ASSERT_TRUE(read_frame(client.get()));
      replica_arrived.set_value();
      EXPECT_FALSE(read_frame(client.get()));
    });
    Coordinator coord({{"127.0.0.1", pport}}, 1, {{"127.0.0.1", rport}},
                      std::chrono::milliseconds(20), /*trace_every=*/1);
    testing::internal::CaptureStderr();
    const auto response = ask(coord, "cat", 10, 1'000'000, 33);
    const std::string err = testing::internal::GetCapturedStderr();
    primary.join();
    replica.join();
    ASSERT_TRUE(response);
    expect_same_hits(response->hits, {{9, 2.0}});
    EXPECT_NE(err.find("mode=hedge winner=primary outcome=ok"), std::string::npos);
    EXPECT_NE(err.find("primary_outcome=ok"), std::string::npos);
    EXPECT_NE(err.find("replica_outcome=cancelled"), std::string::npos);
  }
}
