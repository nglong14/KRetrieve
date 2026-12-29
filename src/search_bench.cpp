// In-process BM25 search microbenchmark.
//
// Builds one unsharded index from a corpus file, warms up, then replays a fixed
// rare, common and mixed query and reports per-class throughput and p50/p99
// latency. Construction and search are timed separately; the returned hit IDs are
// folded into a deterministic checksum outside the timed search loop, so consuming
// results never pollutes the search latency figures.
//
// scripts/search_perf.sh selects one class and gates perf around a separate
// loop without per-query timers or checksums.
#include "corpus.hpp"
#include "index.hpp"
#include "loadgen.hpp"
#include "net.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

// FNV-1a 64-bit: cheap, deterministic, and depends on every byte of every ID.
constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

uint64_t fnv1a(uint64_t seed, uint64_t id) {
  uint64_t hash = seed;
  for (unsigned shift = 0; shift < 64; shift += 8) {
    hash ^= static_cast<uint8_t>(id >> shift);
    hash *= kFnvPrime;
  }
  return hash;
}

struct Config {
  std::filesystem::path input;
  size_t k = 10;
  size_t iterations = 10000;
  std::string query_class;
  std::filesystem::path perf_control;
};

template <typename T>
T parse_number(std::string_view value, std::string_view name, T min) {
  T out{};
  const auto result = std::from_chars(value.data(), value.data() + value.size(), out);
  if (result.ec != std::errc{} || result.ptr != value.data() + value.size() || out < min) {
    throw std::invalid_argument(std::string(name) + " is out of range");
  }
  return out;
}

Config parse_args(int argc, char** argv) {
  Config config;
  for (int i = 1; i < argc; i += 2) {
    const std::string option = argv[i];
    if (i + 1 >= argc) throw std::invalid_argument("missing value for " + option);
    const std::string_view value = argv[i + 1];
    if (value.empty()) throw std::invalid_argument("empty value for " + option);
    if (option == "--input") {
      config.input = std::string(value);
    } else if (option == "--k") {
      config.k = parse_number<size_t>(value, "--k", 1);
    } else if (option == "--iterations") {
      config.iterations = parse_number<size_t>(value, "--iterations", 1);
    } else if (option == "--class") {
      if (value != "rare" && value != "common" && value != "mixed") {
        throw std::invalid_argument("--class must be rare, common, or mixed");
      }
      config.query_class = value;
    } else if (option == "--perf-control") {
      config.perf_control = std::string(value);
    } else {
      throw std::invalid_argument("unknown option: " + option);
    }
  }
  if (config.input.empty()) throw std::invalid_argument("--input is required");
  if (!config.perf_control.empty() && config.query_class.empty()) {
    throw std::invalid_argument("--perf-control requires --class");
  }
  return config;
}

// Rare = smallest document frequency, common = largest; ties break lexicographically.
// Throws when every term shares one document frequency, leaving rare and common
// indistinguishable.
std::pair<std::string, std::string> pick_terms(const kretrieve::GlobalStats& stats) {
  const auto by_df_then_term = [](const auto& a, const auto& b) {
    if (a.second != b.second) return a.second < b.second;
    return a.first < b.first;
  };
  const auto [rare, common] = std::minmax_element(stats.document_frequency.begin(),
                                                  stats.document_frequency.end(), by_df_then_term);
  if (rare->second == common->second) {
    throw std::runtime_error(
        "corpus terms share one document frequency; rare and common "
        "queries are indistinguishable");
  }
  return {rare->first, common->first};
}

struct QueryClass {
  QueryClass(std::string class_name, std::string class_query)
      : name(std::move(class_name)), query(std::move(class_query)) {}
  std::string name;
  std::string query;
  std::vector<int64_t> latencies_ns;
  uint64_t checksum = kFnvOffset;
};

kretrieve::Fd open_perf_fifo(const std::filesystem::path& path) {
  // Opening both directions avoids a blocked open if perf exits early. The
  // acknowledgment has its own deadline so a missing perf process fails cleanly.
  kretrieve::Fd fd(open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
  struct stat status {};
  if (fd.get() < 0 || fstat(fd.get(), &status) < 0 || !S_ISFIFO(status.st_mode)) {
    throw std::runtime_error("cannot open perf FIFO: " + path.string());
  }
  return fd;
}

void set_perf_events(int control_fd, int ack_fd, std::string_view command) {
  if (write(control_fd, command.data(), command.size()) != static_cast<ssize_t>(command.size())) {
    throw std::runtime_error("cannot write perf control command");
  }
  pollfd ack_poll{ack_fd, POLLIN, 0};
  constexpr int kAckTimeoutMs = 5000;
  // A FIFO is a byte stream. A trailing NUL from the previous ack can arrive
  // separately, and a single read need not return the entire next line.
  std::string_view expected = "ack\n";
  bool allow_nul = true;
  while (!expected.empty()) {
    if (poll(&ack_poll, 1, kAckTimeoutMs) <= 0 || (ack_poll.revents & POLLIN) == 0) {
      throw std::runtime_error("no acknowledgment from perf");
    }
    char byte;
    if (read(ack_fd, &byte, 1) != 1) throw std::runtime_error("cannot read perf acknowledgment");
    if (byte == expected.front()) {
      expected.remove_prefix(1);
    } else if (byte != '\0' || !allow_nul) {
      throw std::runtime_error("unexpected acknowledgment from perf");
    }
    allow_nul = false;
  }
}

void profile_search(const kretrieve::InvertedIndex& index, const QueryClass& cls,
                    const Config& config) {
  const auto control = open_perf_fifo(config.perf_control / "ctl");
  const auto ack = open_perf_fifo(config.perf_control / "ack");
  size_t total_hits = 0;
  set_perf_events(control.get(), ack.get(), "enable\n");
  const auto start = Clock::now();
  for (size_t i = 0; i < config.iterations; ++i) {
    total_hits += index.search(cls.query, config.k).size();
  }
  const auto end = Clock::now();
  set_perf_events(control.get(), ack.get(), "disable\n");
  std::printf("class=%s iterations=%zu elapsed_us=%lld total_hits=%zu\n", cls.name.c_str(),
              config.iterations,
              static_cast<long long>(
                  std::chrono::duration_cast<std::chrono::microseconds>(end - start).count()),
              total_hits);
}

int run(const Config& config) {
  std::ifstream input(config.input, std::ios::binary);
  if (!input) throw std::runtime_error("cannot open corpus: " + config.input.string());

  const auto build_start = Clock::now();
  auto documents = kretrieve::load_corpus(input);
  auto stats = kretrieve::compute_global_stats(documents);
  const uint64_t docs = stats.document_count;
  const size_t vocab = stats.document_frequency.size();
  const double avgdl = stats.average_document_length;
  if (vocab == 0) throw std::runtime_error("corpus has no indexable terms");
  const auto [rare_term, common_term] = pick_terms(stats);
  const uint64_t rare_df = stats.document_frequency.at(rare_term);
  const uint64_t common_df = stats.document_frequency.at(common_term);
  const kretrieve::InvertedIndex index(std::move(documents), std::move(stats));
  const auto build_end = Clock::now();

  std::vector<QueryClass> classes = {
      {"rare", rare_term}, {"common", common_term}, {"mixed", rare_term + " " + common_term}};
  if (!config.query_class.empty()) {
    std::erase_if(classes, [&](const QueryClass& cls) { return cls.name != config.query_class; });
  }

  constexpr size_t kWarmupIterations = 100;
  for (auto& cls : classes) {
    for (size_t i = 0; i < kWarmupIterations; ++i) {
      static_cast<void>(index.search(cls.query, config.k));
    }
    if (!config.perf_control.empty()) {
      profile_search(index, cls, config);
      continue;
    }
    cls.latencies_ns.reserve(config.iterations);
    for (size_t i = 0; i < config.iterations; ++i) {
      const auto t0 = Clock::now();
      auto result = index.search(cls.query, config.k);
      const auto t1 = Clock::now();
      cls.latencies_ns.push_back(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
      // Fold the hit IDs outside the timed window so consuming results never
      // pollutes the search latency measurement.
      for (const auto& hit : result) cls.checksum = fnv1a(cls.checksum, hit.document_id);
    }
  }

  std::printf("build_ms=%.3f docs=%llu vocab=%zu avgdl=%.6f\n",
              std::chrono::duration<double, std::milli>(build_end - build_start).count(),
              static_cast<unsigned long long>(docs), vocab, avgdl);
  std::printf("rare_term=%s rare_df=%llu\n", rare_term.c_str(),
              static_cast<unsigned long long>(rare_df));
  std::printf("common_term=%s common_df=%llu\n", common_term.c_str(),
              static_cast<unsigned long long>(common_df));

  if (!config.perf_control.empty()) return 0;

  for (const auto& cls : classes) {
    auto latencies = cls.latencies_ns;
    std::sort(latencies.begin(), latencies.end());
    const int64_t p50_ns = kretrieve::percentile(latencies, 0.50);
    const int64_t p99_ns = kretrieve::percentile(latencies, 0.99);
    int64_t total_ns = 0;
    for (const int64_t ns : latencies) total_ns += ns;
    const double qps = total_ns > 0 ? static_cast<double>(config.iterations) /
                                          (static_cast<double>(total_ns) / 1e9)
                                    : 0.0;
    const std::string display = cls.name == "mixed" ? rare_term + "+" + common_term : cls.query;
    std::printf(
        "class=%s query=%s iterations=%zu qps=%.3f p50_us=%.3f p99_us=%.3f checksum=%016llx\n",
        cls.name.c_str(), display.c_str(), config.iterations, qps,
        static_cast<double>(p50_ns) / 1000.0, static_cast<double>(p99_ns) / 1000.0,
        static_cast<unsigned long long>(cls.checksum));
  }

  return 0;
}

int usage() {
  std::fprintf(stderr,
               "usage: search_bench --input <corpus.tsv> [--k <N>] [--iterations <N>]\n"
               "                    [--class <rare|common|mixed>] [--perf-control <fifo-dir>]\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(parse_args(argc, argv));
  } catch (const std::invalid_argument& error) {
    std::fprintf(stderr, "search_bench: %s\n", error.what());
    return usage();
  } catch (const std::exception& error) {
    std::fprintf(stderr, "search_bench: %s\n", error.what());
    return 1;
  }
}
