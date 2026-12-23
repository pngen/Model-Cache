// model-cache benchmark — measures completed work (not submission).
#include "model_cache/cache.hpp"
#include "model_cache/detail/platform.hpp"
#include "model_cache/digest.hpp"
#include "model_cache/record.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace model_cache;

static double now_s() {
  using namespace std::chrono;
  return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
}
template <typename F>
double time_us(F&& f, int reps) {
  const double t0 = now_s();
  for (int i = 0; i < reps; ++i) f();
  return (now_s() - t0) * 1e6 / reps;
}

static IngestSpec spec(ArtifactType t, const std::string& role) {
  IngestSpec s; s.type = t; s.role = ArtifactRole(role); s.version = ArtifactVersion("1"); return s;
}

// Stops the program when what is timed did not happen.
static void require(bool ok, const char* what) {
  if (ok) return;
  std::fprintf(stderr, "benchmark failed: %s\n", what);
  std::exit(1);
}

// A new cache directory for each scale, removed afterwards.
struct Root {
  fs::path dir = fs::temp_directory_path() / ("mc_bench_" + std::to_string(platform::unique_tag()));
  std::string path() const { return platform::from_path(dir); }
  ~Root() { std::error_code ec; fs::remove_all(dir, ec); }
};

int main() {

  // SHA-256 throughput
  {
    std::string buf(1 << 20, 'x');
    const std::uint64_t reps = 200;
    const double t0 = now_s();
    Digest d;
    for (std::uint64_t i = 0; i < reps; ++i) d = sha256(buf.data(), buf.size());
    const double dt = now_s() - t0;
    std::printf("sha256 throughput: %.2f MiB/s (%.2f us/op)\n", static_cast<double>(reps * buf.size()) / (1024.0 * 1024.0) / dt, dt * 1e6 / reps);
    (void)d;
  }

  std::printf("\nscale,ingest_us,ingest_ops_s,lookup_us,dup_ingest_us,manifest_us\n");
  for (int n : {1, 10, 100, 1000}) {
    Root root;
    ModelCache cache(root.path());
    std::vector<std::string> keys;
    // populate
    for (int i = 0; i < n; ++i) {
      const ArtifactId id(ArtifactNamespace("bench"), "a" + std::to_string(i));
      const std::string payload = "payload-" + std::to_string(i) + std::string(4096, 'x');
      cache.ingest(id, spec(ArtifactType::MODEL_WEIGHTS, "weights"), reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
      keys.push_back(id.canonical());
    }
    // ingest throughput: new content for a new artifact each time
    int next = n;
    const double ingest_us = time_us([&]() {
      const ArtifactId id(ArtifactNamespace("bench"), "a" + std::to_string(next));
      const std::string p = "new-" + std::to_string(next++) + std::string(4096, 'z');
      const auto r = cache.ingest(id, spec(ArtifactType::MODEL_WEIGHTS, "weights"), reinterpret_cast<const std::uint8_t*>(p.data()), p.size());
      require(r.admitted && r.new_backing, "ingest");
    }, 50);
    // exact lookup throughput
    const double lookup_us = time_us([&]() {
      LookupRequest r; r.id = ArtifactId(ArtifactNamespace("bench"), "a0");
      require(cache.lookup(r).valid, "lookup");
    }, 5000);
    // duplicate ingest (dedup hit)
    const double dup_us = time_us([&]() {
      const std::string p = "payload-0" + std::string(4096, 'x');
      const ArtifactId id(ArtifactNamespace("bench"), "copy");
      require(cache.ingest(id, spec(ArtifactType::MODEL_WEIGHTS, "weights"), reinterpret_cast<const std::uint8_t*>(p.data()), p.size()).dedup, "duplicate ingest");
    }, 100);
    // manifest serialization
    const double man_us = time_us([&]() {
      Manifest m; m.model = ModelIdentity("bench/m"); m.revision = ModelRevision("r");
      m.artifacts = keys;
      canon::Writer w; m.to_canonical(w); (void)w.digest();
    }, 200);
    const double ingest_ops_s = 1.0 / (ingest_us / 1e6);
    std::printf("%d,%.2f,%.1f,%.2f,%.2f,%.2f\n", n, ingest_us, ingest_ops_s, lookup_us, dup_us, man_us);
  }

  // snapshot + eviction selection at a fixed scale
  {
    Root root;
    ModelCache cache(root.path());
    for (int i = 0; i < 5000; ++i) {
      const ArtifactId id(ArtifactNamespace("snap"), "a" + std::to_string(i));
      const std::string p = "snap-" + std::to_string(i);
      cache.ingest(id, spec(ArtifactType::MODEL_WEIGHTS, "weights"), reinterpret_cast<const std::uint8_t*>(p.data()), p.size());
    }
    const double snap_us = time_us([&]() { (void)cache.snapshot(); }, 200);
    const double evict_us = time_us([&]() {
      require(cache.evict().size() == 5000u, "evict");
    }, 1);
    std::printf("\nsnapshot_us=%.2f  evict_us=%.2f (5000 artifacts)\n", snap_us, evict_us);
  }

  // persistence save / recovery load
  {
    const Root s;
    double save_us = 0, recover_us = 0;
    {
      ModelCache cache(s.path());
      for (int i = 0; i < 2000; ++i) {
        const ArtifactId id(ArtifactNamespace("p"), "a" + std::to_string(i));
        const std::string c = "p" + std::to_string(i);
        cache.ingest(id, spec(ArtifactType::MODEL_SHARD, "shard"), reinterpret_cast<const std::uint8_t*>(c.data()), c.size());
      }
      const double t0 = now_s();
      cache.save();
      save_us = (now_s() - t0) * 1e6;
    }
    {
      const double t0 = now_s();
      ModelCache cache(s.path());   // recovery + reload
      recover_us = (now_s() - t0) * 1e6;
      require(cache.list().size() == 2000u, "recovery");
      std::printf("save_us=%.2f  recover_us=%.2f (2000 artifacts)\n", save_us, recover_us);
    }
  }

  std::printf("benchmark complete\n");
  return 0;
}
