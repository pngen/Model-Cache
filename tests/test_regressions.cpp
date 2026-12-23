// Cases for corrected defects, and for what those corrections had to keep.
#include "test_helpers.hpp"

#include <atomic>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace {

ArtifactId art(const std::string& name) { return ArtifactId(ArtifactNamespace("n"), name); }
IngestSpec shard() { return spec(ArtifactType::MODEL_SHARD, "shard", "1"); }
ArtifactId content_of(const std::string& name, const std::string& content) {
  return ArtifactId(ArtifactNamespace("n"), name, sha256(content));
}
IngestSpec shard_with(std::vector<std::string> deps) { auto s = shard(); s.dependencies = std::move(deps); return s; }

LookupResult find(ModelCache& c, const ArtifactId& id) {
  LookupRequest req;
  req.id = id;
  return c.lookup(req);
}

std::string stored_text(const LookupResult& r) {
  if (!r.backing_location) return "<no location>";
  const auto data = platform::read_file(*r.backing_location, 1 << 20);
  return std::string(data.begin(), data.end());
}

std::vector<fs::path> files_under(const fs::path& dir, const std::string& ending) {
  std::vector<fs::path> out;
  if (!fs::exists(dir)) return out;
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    const std::string name = e.path().filename().string();
    if (e.is_regular_file() && name.size() >= ending.size() && name.compare(name.size() - ending.size(), ending.size(), ending) == 0)
      out.push_back(e.path());
  }
  return out;
}
// The one record file whose name ends like this.
fs::path record_file(const std::string& root, const std::string& ending) {
  const auto found = files_under(fs::path(root) / "meta" / "artifacts", ending);
  CHECK_EQ(found.size(), 1u);
  return found.empty() ? fs::path() : found[0];
}

void write_text(const fs::path& p, const std::string& text) {
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f << text;
}

bool throws(const std::function<void()>& fn) {
  try { fn(); } catch (const Error&) { return true; }
  return false;
}

std::size_t events_of(ModelCache& c, EventType t) {
  std::size_t n = 0;
  for (const auto& e : c.events().recent(100000)) n += e.type == t;
  return n;
}

#ifdef _WIN32
// Keeps a file open so that nobody else can open, replace or delete it.
class Held {
 public:
  explicit Held(const fs::path& p) : h_(CreateFileW(p.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr)) {
    CHECK(h_ != INVALID_HANDLE_VALUE);
  }
  ~Held() { release(); }
  void release() { if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); h_ = INVALID_HANDLE_VALUE; }
 private:
  HANDLE h_;
};

// A file that can be opened and whose content cannot be read.
class Locked {
 public:
  explicit Locked(const fs::path& p)
      : h_(CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr)) {
    OVERLAPPED at{};
    CHECK(LockFileEx(h_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1 << 20, 0, &at) != 0);
  }
  ~Locked() { CloseHandle(h_); }
 private:
  HANDLE h_;
};

// A file that can be read and not replaced.
class ReadOnly {
 public:
  explicit ReadOnly(fs::path p) : p_(std::move(p)) { SetFileAttributesW(p_.c_str(), FILE_ATTRIBUTE_READONLY); }
  ~ReadOnly() { SetFileAttributesW(p_.c_str(), FILE_ATTRIBUTE_NORMAL); }
 private:
  fs::path p_;
};
#endif

}  // namespace

// --- what is stored can be read back -----------------------------------------

TEST(an_unreadable_record_does_not_close_the_cache) {
  TempDir td;
  const std::string root = td.join("root");
  {
    ModelCache cache(root);
    CHECK(ingest_bytes(cache, art("first"), shard(), "one").admitted);
    CHECK(ingest_bytes(cache, art("second"), shard(), "two").admitted);
  }
  write_text(record_file(root, "first.mc"), "this is no record");
  ModelCache cache(root);
  CHECK(!cache.exists(art("first")));
  CHECK(find(cache, art("second")).valid);
  // Neither the file nor the content it stood for is thrown away.
  CHECK_EQ(files_under(fs::path(root) / "quarantine", "").size(), 3u);
}

TEST(an_open_that_stops_half_way_keeps_the_content_of_an_unreadable_record) {
  TempDir td;
  const std::string root = td.join("root");
  Config cfg;
  cfg.limits.max_metadata_bytes = 64 * 1024;
  {
    ModelCache cache(root, cfg);
    CHECK(ingest_bytes(cache, art("first"), shard(), "one").admitted);
    CHECK(ingest_bytes(cache, art("second"), shard(), "two").admitted);
  }
  const fs::path first = record_file(root, "first.mc");
  const fs::path big = first.parent_path() / "zz.mc";
  write_text(first, "this is no record");
  write_text(big, std::string(100 * 1024, 'x'));
  CHECK(throws([&] { ModelCache(root, cfg).list(); }));
  fs::remove(big);
  ModelCache cache(root, cfg);
  CHECK(find(cache, art("second")).valid);
  // The record, the object it stood for and the note on that.
  CHECK_EQ(files_under(fs::path(root) / "quarantine", "").size(), 3u);
}

TEST(an_unreadable_manifest_or_alias_does_not_close_the_cache) {
  TempDir td;
  const std::string root = td.join("root");
  {
    ModelCache cache(root);
    CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
    Manifest m;
    m.model = ModelIdentity("m"); m.revision = ModelRevision("r"); m.artifacts = {"n/a"};
    cache.manifest_add(m);
    cache.alias_set("latest", art("a"));
  }
  for (const auto& f : files_under(fs::path(root) / "meta" / "manifests", "")) write_text(f, "nonsense");
  for (const auto& f : files_under(fs::path(root) / "meta" / "aliases", "")) write_text(f, "");
  ModelCache cache(root);
  CHECK(find(cache, art("a")).valid);
  CHECK(cache.manifest_list().empty());
  CHECK(cache.alias_list().empty());
}

TEST(provenance_and_roles_survive_a_restart) {
  TempDir td;
  const std::string root = td.join("root");
  {
    ModelCache cache(root);
    auto s = shard();
    s.model = ModelIdentity("org/llama"); s.revision = ModelRevision("v1");
    CHECK(ingest_bytes(cache, art("a"), s, "one").admitted);
    Manifest m;
    m.model = ModelIdentity("org/llama"); m.revision = ModelRevision("v1");
    m.artifacts = {"n/a"}; m.roles = {{"weights", "n/a"}};
    cache.manifest_add(m);
  }
  ModelCache cache(root);
  LookupRequest req;
  req.model = ModelIdentity("org/llama"); req.revision = ModelRevision("v1");
  CHECK(cache.lookup(req).found);
  const auto m = cache.manifest_get(ModelIdentity("org/llama"), ModelRevision("v1"));
  CHECK(m && m->roles.count("weights") == 1 && m->roles.at("weights") == "n/a");
  CHECK(m && m->validation == ValidationState::VALID);
}

TEST(an_ingest_without_role_and_version_can_be_read_back) {
  TempDir td;
  const std::string root = td.join("root");
  { ModelCache cache(root); CHECK(ingest_bytes(cache, art("a"), IngestSpec{}, "one").admitted); }
  ModelCache cache(root);
  CHECK(find(cache, art("a")).valid);
}

TEST(text_that_could_not_be_read_back_is_refused) {
  TempDir td;
  const std::string root = td.join("root");
  {
    ModelCache cache(root);
    auto s = shard();
    s.source_uri = "\xff\xfe";
    CHECK(throws([&] { ingest_bytes(cache, art("a"), s, "one"); }));
    CHECK(throws([&] { (void)art("\xc3"); }));
    CHECK(!cache.exists(art("a")));
    CHECK_EQ(cache.gc(), 0u);
  }
  CHECK_NO_THROW(ModelCache(root).list());
}

TEST(names_that_differ_only_in_case_are_two_artifacts) {
  TempDir td;
  const std::string root = td.join("root");
  const ArtifactId ids[] = {art("Model"), art("model"), ArtifactId(ArtifactNamespace("N"), "model")};
  {
    ModelCache cache(root);
    for (int i = 0; i < 3; ++i) CHECK(ingest_bytes(cache, ids[i], shard(), "content " + std::to_string(i)).admitted);
    cache.alias_set("Latest", ids[0]);
    cache.alias_set("latest", ids[1]);
  }
  ModelCache cache(root);
  for (int i = 0; i < 3; ++i) CHECK_EQ(stored_text(find(cache, ids[i])), "content " + std::to_string(i));
  CHECK_EQ(cache.alias_get("Latest").value_or(""), std::string("n/Model"));
  CHECK_EQ(cache.alias_get("latest").value_or(""), std::string("n/model"));
}

TEST(names_windows_treats_specially_can_be_stored) {
  TempDir td;
  const std::string root = td.join("root");
  const std::vector<std::string> names = {"con", "nul", "aux.bin", "com1", "LPT1.x", "weights", "weights.", "weights..", "~"};
  {
    ModelCache cache(root);
    for (const auto& n : names) {
      CHECK(ingest_bytes(cache, art(n), shard(), "of " + n).admitted);
      CHECK(ingest_bytes(cache, ArtifactId(ArtifactNamespace(n), "x"), shard(), "in " + n).admitted);
    }
  }
  ModelCache cache(root);
  for (const auto& n : names) {
    CHECK_EQ(stored_text(find(cache, art(n))), "of " + n);
    CHECK_EQ(stored_text(find(cache, ArtifactId(ArtifactNamespace(n), "x"))), "in " + n);
  }
}

TEST(files_stored_under_an_earlier_name_are_found) {
  TempDir td;
  const std::string root = td.join("root");
  { ModelCache cache(root); CHECK(ingest_bytes(cache, art("Model"), shard(), "one").admitted); }
  const fs::path stored = record_file(root, "odel.mc");
  fs::rename(stored, stored.parent_path() / "Model.mc");
  {
    ModelCache cache(root);
    CHECK(find(cache, art("Model")).valid);
    cache.purge(art("Model"));
  }
  ModelCache cache(root);
  CHECK(!cache.exists(art("Model")));
}

TEST(manifests_do_not_share_a_key_or_a_file) {
  TempDir td;
  const std::string root = td.join("root");
  const std::pair<const char*, const char*> names[] = {{"a/b", "c"}, {"a", "b/c"}, {"a.b", "c"}, {"a", "b.c"}, {"a", "b%2Fc"}};
  {
    ModelCache cache(root);
    CHECK(ingest_bytes(cache, art("x"), shard(), "one").admitted);
    for (const auto& [model, revision] : names) {
      Manifest m;
      m.model = ModelIdentity(model); m.revision = ModelRevision(revision);
      m.artifacts = {"n/x"}; m.roles = {{std::string(model) + "+" + revision, "n/x"}};
      cache.manifest_add(m);
    }
    CHECK_EQ(cache.manifest_list().size(), 5u);
  }
  ModelCache cache(root);
  CHECK_EQ(cache.manifest_list().size(), 5u);
  for (const auto& [model, revision] : names) {
    const auto m = cache.manifest_get(ModelIdentity(model), ModelRevision(revision));
    CHECK(m && m->roles.count(std::string(model) + "+" + revision) == 1);
  }
}

TEST(a_root_with_non_ascii_letters_is_one_directory) {
  TempDir td;
  const fs::path dir = fs::path(td.path) / fs::path(u8"w\u00f6rk-\u4fdd\u5b58");
  const std::u8string name = dir.u8string();
  const std::string root(name.begin(), name.end());
  { ModelCache cache(root); CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted); }
  CHECK_EQ(files_under(dir / "meta" / "artifacts", "a.mc").size(), 1u);
  CHECK_EQ(files_under(dir / "objects", "").size(), 1u);
  std::size_t entries = 0;
  for (const auto& e : fs::directory_iterator(td.path)) { (void)e; ++entries; }
  CHECK_EQ(entries, 1u);
  ModelCache cache(root);
  CHECK_EQ(stored_text(find(cache, art("a"))), std::string("one"));
}

TEST(recovery_cleans_only_the_directories_of_the_cache) {
  TempDir td;
  const std::string root = td.join("root");
  { ModelCache cache(root); }
  fs::create_directories(fs::path(root) / "notes");
  write_text(fs::path(root) / "notes" / "draft.tmp1", "mine");
  write_text(fs::path(root) / "tmp" / "x.tmp1", "stale");
  ModelCache cache(root);
  CHECK(fs::exists(fs::path(root) / "notes" / "draft.tmp1"));
  CHECK(!fs::exists(fs::path(root) / "tmp" / "x.tmp1"));
}

TEST(a_restore_that_fails_keeps_the_state) {
  TempDir td;
  const std::string root = td.join("root");
  Config cfg;
  cfg.limits.max_metadata_bytes = 64 * 1024;
  ModelCache cache(root, cfg);
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  write_text(record_file(root, "a.mc").parent_path() / "big.mc", std::string(100 * 1024, 'x'));
  CHECK(throws([&] { cache.restore(); }));
  CHECK(find(cache, art("a")).valid);
  CHECK_EQ(cache.snapshot().total_physical_bytes, 3u);
}

// --- configuration -----------------------------------------------------------

TEST(verify_on_lookup_finds_corruption) {
  TempDir td;
  Config cfg;
  cfg.verify_on_lookup = true;
  ModelCache cache(td.join("root"), cfg);
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  CHECK(ingest_bytes(cache, art("b"), shard(), "two").admitted);
  const auto r = find(cache, art("b"));
  CHECK(r.valid);
  write_text(*r.backing_location, "tw0");
  CHECK(!find(cache, art("b")).valid);
  LookupRequest any;
  any.type = ArtifactType::MODEL_SHARD;
  CHECK_EQ(cache.lookup(any).artifact_key, std::string("n/a"));
}

TEST(compatibility_is_enforced_only_when_configured) {
  TempDir td;
  Config cfg;
  cfg.enforce_compatibility = false;
  ModelCache cache(td.join("root"), cfg);
  auto s = shard();
  s.compatibility.set(dim::precision, "fp16");
  CHECK(ingest_bytes(cache, art("a"), s, "one").admitted);
  ReuseRequest req;
  req.type = ArtifactType::MODEL_SHARD; req.role = ArtifactRole("shard");
  req.compatibility.set(dim::precision, "int8");
  CHECK(cache.reuse_plan(req).action == ReuseAction::REUSE_LOCAL);
}

TEST(limits_that_were_only_written_down_apply) {
  TempDir td;
  Config cfg;
  cfg.deduplicate = false;
  CHECK(throws([&] { ModelCache(td.join("r1"), cfg).list(); }));
  CHECK(!fs::exists(td.join("r1")));   // refused before anything was made
  {
    Config c;
    c.limits.max_metadata_field_bytes = 100;
    ModelCache cache(td.join("r2"), c);
    auto s = shard();
    s.source_uri = std::string(200, 'u');
    CHECK(throws([&] { ingest_bytes(cache, art("a"), s, "one"); }));
  }
  {
    Config c;
    c.limits.max_serialized_message_bytes = 600;
    ModelCache cache(td.join("r3"), c);
    auto s = shard();
    s.source_uri = std::string(700, 'u');
    CHECK(throws([&] { ingest_bytes(cache, art("a"), s, "one"); }));
  }
  {
    Config c;
    c.limits.max_path_length = 20;
    ModelCache cache(td.join("r4"), c);
    CHECK(throws([&] { ingest_bytes(cache, art("a"), shard(), "one"); }));
  }
  {
    Config c;
    c.limits.max_staging_bytes = 10;
    ModelCache cache(td.join("r5"), c);
    CHECK(throws([&] { ingest_bytes(cache, art("a"), shard(), std::string(11, 'x')); }));
    CHECK(ingest_bytes(cache, art("a"), shard(), std::string(10, 'x')).admitted);
  }
}

TEST(ingests_wait_for_their_place) {
  TempDir td;
  Config cfg;
  cfg.limits.max_concurrent_ingests = 1;
  cfg.limits.max_staging_bytes = 8;
  ModelCache cache(td.join("root"), cfg);
  std::atomic<int> admitted{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t)
    threads.emplace_back([&, t] {
      for (int i = 0; i < 5; ++i)
        admitted += ingest_bytes(cache, art(std::to_string(t)), shard(), std::to_string(t * 10 + i)).admitted;
    });
  for (auto& t : threads) t.join();
  CHECK_EQ(admitted.load(), 40);
}

TEST(a_closed_cache_refuses_every_operation) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  cache.close();
  cache.close();
  const std::pair<const char*, std::function<void()>> calls[] = {
      {"ingest", [&] { ingest_bytes(cache, art("b"), shard(), "two"); }},
      {"lookup", [&] { find(cache, art("a")); }},
      {"exists", [&] { cache.exists(art("a")); }},
      {"record", [&] { cache.record(art("a")); }},
      {"list", [&] { cache.list(); }},
      {"reuse_plan", [&] { cache.reuse_plan(ReuseRequest{}); }},
      {"explain", [&] { cache.explain(LookupRequest{}); }},
      {"purge", [&] { cache.purge(art("a")); }},
      {"pin", [&] { cache.pin(art("a")); }},
      {"supersede", [&] { cache.supersede(art("a"), ""); }},
      {"quarantine", [&] { cache.quarantine(art("a"), "x"); }},
      {"alias_set", [&] { cache.alias_set("x", art("a")); }},
      {"evict", [&] { cache.evict(); }},
      {"gc", [&] { cache.gc(); }},
      {"save", [&] { cache.save(); }},
      {"restore", [&] { cache.restore(); }},
  };
  for (const auto& [name, call] : calls)
    if (!throws(call)) { std::printf("    not refused: %s\n", name); CHECK(false); }
  ModelCache again(td.join("root"));
  CHECK(find(again, art("a")).valid);
}

// --- ingest ------------------------------------------------------------------

TEST(content_that_is_not_the_pinned_one_is_refused) {
  TempDir td;
  ModelCache cache(td.join("root"));
  const ArtifactId wanted(ArtifactNamespace("n"), "a", sha256(std::string("the right bytes")));
  CHECK(!ingest_bytes(cache, wanted, shard(), "other bytes").admitted);
  CHECK(!cache.exists(art("a")));
  CHECK(ingest_bytes(cache, wanted, shard(), "the right bytes").admitted);
}

TEST(a_name_cannot_look_like_a_pinned_key) {
  const std::string pin = "#" + sha256(std::string("x")).hex();
  expect_invalid_identity("a" + pin);
  CHECK_NO_THROW(art("a#b"));
}

TEST(external_validation_needs_a_validator) {
  TempDir td;
  ModelCache cache(td.join("root"));
  auto s = shard();
  s.validation_mode = ValidationMode::External;
  CHECK(!ingest_bytes(cache, art("a"), s, "one").admitted);
  CHECK(!cache.exists(art("a")));
}

TEST(a_validator_that_throws_leaves_nothing_behind) {
  TempDir td;
  ModelCache cache(td.join("root"));
  auto s = shard();
  s.validation_mode = ValidationMode::External;
  s.external_validator = [](const Digest&, std::uint64_t) -> bool { throw Error(ErrorCode::validation_failed, "no"); };
  CHECK(throws([&] { ingest_bytes(cache, art("a"), s, "one"); }));
  CHECK_EQ(cache.gc(), 0u);
}

TEST(a_refused_ingest_does_not_bring_quarantined_bytes_back) {
  TempDir td;
  const std::string root = td.join("root");
  ModelCache cache(root);
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  cache.quarantine(art("a"), "test");
  auto s = shard();
  s.validation_mode = ValidationMode::External;
  s.external_validator = [](const Digest&, std::uint64_t) { return false; };
  CHECK(!ingest_bytes(cache, art("b"), s, "one").admitted);
  CHECK(files_under(fs::path(root) / "objects", "").empty());
  cache.validate(art("a"));
  CHECK(!find(cache, art("a")).valid);
}

TEST(the_same_content_again_updates_the_description) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  auto s = spec(ArtifactType::QUANTIZED_WEIGHTS, "weights", "2");
  s.variant = ArtifactVariant("v"); s.format = ArtifactFormat("gguf");
  s.architecture = ArtifactArchitecture("llama"); s.source_uri = "file://x";
  const auto r = ingest_bytes(cache, art("a"), s, "one");
  CHECK(r.admitted);
  CHECK_EQ(r.generation, 1u);
  const auto rec = cache.record(art("a"));
  CHECK(rec && rec->type == ArtifactType::QUANTIZED_WEIGHTS);
  CHECK(rec && rec->format && rec->format->str() == "gguf");
  CHECK(rec && rec->variant && rec->architecture && rec->source_uri);
}

TEST(an_ingest_reports_what_it_did) {
  TempDir td;
  ModelCache cache(td.join("root"));
  const auto first = ingest_bytes(cache, art("a"), shard(), "12345");
  CHECK_EQ(first.bytes_ingested, 5u);
  CHECK_EQ(first.bytes_deduplicated, 0u);
  CHECK(platform::path_exists(first.backing_location));
  const auto second = ingest_bytes(cache, art("b"), shard(), "12345");
  CHECK_EQ(second.bytes_deduplicated, 5u);
  CHECK_EQ(cache.stats().bytes_deduplicated.load(), 5u);
  CHECK_EQ(cache.stats().ingest_count.load(), 2u);
}

// --- lookup and planning -----------------------------------------------------

TEST(the_newest_match_is_preferred) {
  TempDir td;
  ModelCache cache(td.join("root"));
  for (const char* n : {"a", "b", "c"}) {
    CHECK(ingest_bytes(cache, art(n), shard(), n).admitted);
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
  }
  LookupRequest req;
  req.type = ArtifactType::MODEL_SHARD;
  ReuseRequest plan;
  plan.type = ArtifactType::MODEL_SHARD; plan.role = ArtifactRole("shard");
  CHECK_EQ(cache.lookup(req).artifact_key, std::string("n/c"));
  CHECK_EQ(cache.reuse_plan(plan).artifact_key.value_or(""), std::string("n/c"));
  CHECK_EQ(cache.explain(req).selected_artifact.value_or(""), std::string("n/c"));
  cache.pin(art("a"));
  CHECK_EQ(cache.lookup(req).artifact_key, std::string("n/a"));
}

TEST(a_lookup_by_id_honours_the_other_attributes) {
  TempDir td;
  ModelCache cache(td.join("root"));
  auto s = shard();
  s.compatibility.set(dim::precision, "fp16");
  CHECK(ingest_bytes(cache, art("a"), s, "one").admitted);
  LookupRequest req;
  req.id = art("a");
  req.compatibility.set(dim::precision, "fp16");
  CHECK(cache.lookup(req).found);
  req.compatibility.set(dim::precision, "int8");
  const auto r = cache.lookup(req);
  CHECK(!r.found);
  CHECK_EQ(r.rejected.size(), 1u);
  CHECK_EQ(cache.stats().incompatible_candidates.load(), 1u);
}

TEST(a_lookup_fills_every_field) {
  TempDir td;
  ModelCache cache(td.join("root"));
  auto s = shard();
  s.model = ModelIdentity("m");
  CHECK(ingest_bytes(cache, art("a"), s, "one").admitted);
  auto r = find(cache, art("a"));
  CHECK_EQ(r.provenance.value_or(""), std::string("model=m"));
  CHECK(!r.compatibility_reasoning.empty());
  CHECK_EQ(r.hit_count, 1u);
  LookupRequest req;
  req.id = art("a");
  req.resolve_content = false;
  r = cache.lookup(req);
  CHECK_EQ(r.hit_count, 2u);
  CHECK(!r.backing_location);
}

TEST(explain_answers_for_the_artifact_asked_for) {
  TempDir td;
  ModelCache cache(td.join("root"));
  for (const char* n : {"a", "b", "c"}) CHECK(ingest_bytes(cache, art(n), shard(), n).admitted);
  LookupRequest req;
  req.id = art("b");
  auto e = cache.explain(req);
  CHECK_EQ(e.selected_artifact.value_or(""), std::string("n/b"));
  CHECK_EQ(e.candidates_evaluated.size(), 1u);
  req.id = art("nothing");
  CHECK(cache.explain(req).selected_action == ReuseAction::FETCH_REQUIRED);
  ReuseRequest plan;
  plan.type = ArtifactType::MODEL_SHARD; plan.role = ArtifactRole("shard"); plan.logical_key = "n/a";
  CHECK_EQ(cache.explain_reuse(plan).selected_artifact.value_or(""), std::string("n/a"));
  cache.retire(art("a"));
  CHECK(cache.explain_reuse(plan).selected_action == ReuseAction::REJECT_POLICY);
}

TEST(a_plan_counts_only_what_can_be_reused) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  cache.retire(art("a"));
  ReuseRequest plan;
  plan.type = ArtifactType::MODEL_SHARD; plan.role = ArtifactRole("shard");
  const auto p = cache.reuse_plan(plan);
  CHECK(p.action == ReuseAction::REJECT_POLICY);
  CHECK_EQ(p.bytes_reusable, 0u);
  CHECK(!p.backing_location);
}

TEST(variants_have_the_same_type) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("a"), spec(ArtifactType::MODEL_WEIGHTS, "w", "1"), "one").admitted);
  CHECK(ingest_bytes(cache, art("b"), spec(ArtifactType::MODEL_WEIGHTS, "w", "2"), "two").admitted);
  CHECK(ingest_bytes(cache, art("c"), spec(ArtifactType::TOKENIZER, "w", "1"), "three").admitted);
  const auto v = cache.variants(art("a"));
  CHECK_EQ(v.size(), 1u);
  CHECK(!v.empty() && v[0] == "n/b");
}

// --- quarantine, validation, supersession ------------------------------------

TEST(quarantined_bytes_are_not_in_the_cache) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("a"), shard(), "12345").admitted);
  cache.quarantine(art("a"), "test");
  CHECK_EQ(cache.snapshot().total_physical_bytes, 0u);
  CHECK_EQ(cache.snapshot().physical_backing_count, 0u);
  CHECK(!find(cache, art("a")).backing_location);
  // The same content delivered again is good again.
  CHECK(ingest_bytes(cache, art("a"), shard(), "12345").admitted);
  CHECK(find(cache, art("a")).valid);
  CHECK_EQ(cache.snapshot().total_physical_bytes, 5u);
  CHECK_EQ(cache.verify(), 0u);
}

TEST(verify_counts_missing_objects) {
  TempDir td;
  ModelCache cache(td.join("root"));
  const auto r = ingest_bytes(cache, art("a"), shard(), "one");
  CHECK(r.admitted);
  CHECK_EQ(cache.verify(), 0u);
  fs::remove(*find(cache, art("a")).backing_location);
  CHECK_EQ(cache.verify(), 1u);
}

TEST(an_earlier_content_can_be_made_current_again) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("a"), shard(), "old").admitted);
  CHECK(ingest_bytes(cache, art("a"), shard(), "new").admitted);
  cache.supersede(ArtifactId(ArtifactNamespace("n"), "a", sha256(std::string("old"))), "");
  const auto r = find(cache, art("a"));
  CHECK_EQ(r.generation, 3u);
  CHECK_EQ(stored_text(r), std::string("old"));
}

TEST(a_content_pin_names_the_newest_generation_with_that_content) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("a"), shard(), "old").admitted);
  CHECK(ingest_bytes(cache, art("a"), shard(), "new").admitted);
  cache.supersede(content_of("a", "old"), "");
  cache.retire(content_of("a", "old"));
  CHECK(find(cache, art("a")).validation == ValidationState::RETIRED);   // it is the current one
  CHECK(find(cache, content_of("a", "old")).validation == ValidationState::RETIRED);
  // Delivered again after other content, it is good again under its own key too.
  CHECK(ingest_bytes(cache, art("a"), shard(), "newer").admitted);
  CHECK(ingest_bytes(cache, art("a"), shard(), "old").admitted);
  CHECK(find(cache, art("a")).valid);
  CHECK(find(cache, content_of("a", "old")).valid);
}

TEST(purging_one_content_keeps_the_others) {
  TempDir td;
  const std::string root = td.join("root");
  {
    ModelCache cache(root);
    CHECK(ingest_bytes(cache, art("a"), shard(), "old").admitted);
    CHECK(ingest_bytes(cache, art("a"), shard(), "newer").admitted);
    Manifest m;
    m.model = ModelIdentity("m"); m.revision = ModelRevision("r");
    m.artifacts = {content_of("a", "old").canonical()};
    cache.manifest_add(m);
    CHECK(throws([&] { cache.purge(content_of("a", "never stored")); }));
    CHECK_EQ(cache.generations(art("a")), 2u);
    cache.purge(content_of("a", "old"));
    CHECK(!cache.exists(content_of("a", "old")));
    CHECK(cache.manifest_get(m.model, m.revision)->validation == ValidationState::INVALID);
    CHECK_EQ(cache.snapshot().total_physical_bytes, 5u);
  }
  ModelCache cache(root);
  CHECK_EQ(cache.generations(art("a")), 1u);
  CHECK_EQ(stored_text(find(cache, art("a"))), std::string("newer"));
  cache.purge(content_of("a", "newer"));
  CHECK(cache.list().empty());
}

TEST(a_validation_does_not_undo_a_quarantine_made_meanwhile) {
  TempDir td;
  ModelCache cache(td.join("root"));
  const std::string content(24 * 1024 * 1024, 'x');
  for (int round = 0; round < 5; ++round) {
    CHECK(ingest_bytes(cache, art("a"), shard(), content).admitted);
    std::atomic<bool> started{false};
    std::thread checker([&] { started = true; (void)throws([&] { cache.validate(art("a")); }); });
    while (!started.load()) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));   // it is hashing now
    cache.quarantine(art("a"), "suspicious");
    checker.join();
    CHECK(!find(cache, art("a")).valid);
  }
}

#ifdef _WIN32
TEST(a_quarantine_that_cannot_be_stored_still_holds) {
  TempDir td;
  const std::string root = td.join("root");
  ModelCache cache(root);
  CHECK(ingest_bytes(cache, art("a"), shard(), "same").admitted);
  CHECK(ingest_bytes(cache, art("b"), shard(), "same").admitted);
  ReadOnly keep(record_file(root, "b.mc"));
  CHECK(throws([&] { cache.quarantine(art("a"), "test"); }));
  // The bytes are gone from the store: b must not be called valid.
  CHECK(!find(cache, art("a")).valid);
  CHECK(!find(cache, art("b")).valid);
}

TEST(a_supersede_that_fails_changes_nothing) {
  TempDir td;
  const std::string root = td.join("root");
  {
    ModelCache cache(root);
    CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
    ReadOnly keep(record_file(root, "a.mc"));
    CHECK(throws([&] { cache.supersede(art("a"), "-v2"); }));
    CHECK(!cache.exists(art("a-v2")));
    CHECK(find(cache, art("a")).valid);
  }
  ModelCache cache(root);
  CHECK_EQ(cache.list().size(), 1u);
}

TEST(an_object_that_cannot_be_read_is_not_corrupt) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  {
    Held busy(*find(cache, art("a")).backing_location);
    CHECK(throws([&] { cache.validate(art("a")); }));
  }
  CHECK(find(cache, art("a")).valid);
  {
    Locked busy(*find(cache, art("a")).backing_location);
    CHECK(throws([&] { cache.validate(art("a")); }));
  }
  CHECK(find(cache, art("a")).valid);
  cache.validate(art("a"));
  CHECK(find(cache, art("a")).valid);
}

TEST(gc_counts_what_is_gone) {
  TempDir td;
  const std::string root = td.join("root");
  ModelCache cache(root);
  const std::string hex = sha256(std::string("stray")).hex();
  const fs::path dir = fs::path(root) / "objects" / hex.substr(0, 2);
  fs::create_directories(dir);
  write_text(dir / hex, "stray");
  {
    Held busy(dir / hex);
    CHECK_EQ(cache.gc(), 0u);
  }
  CHECK_EQ(cache.gc(), 1u);
}

TEST(a_write_waits_for_a_short_reader) {
  TempDir td;
  const std::string root = td.join("root");
  ModelCache cache(root);
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  Held busy(record_file(root, "a.mc"));
  std::thread reader([&] { std::this_thread::sleep_for(std::chrono::milliseconds(200)); busy.release(); });
  CHECK_NO_THROW(cache.pin(art("a")));
  reader.join();
  CHECK(cache.is_pinned(art("a")));
}
#endif

// --- capacity ----------------------------------------------------------------

TEST(old_contents_go_before_artifacts) {
  TempDir td;
  Config cfg;
  cfg.limits.max_total_bytes = 2000;
  ModelCache cache(td.join("root"), cfg);
  CHECK(ingest_bytes(cache, art("a"), shard(), std::string(900, '1')).admitted);
  CHECK(ingest_bytes(cache, art("a"), shard(), std::string(900, '2')).admitted);
  CHECK(ingest_bytes(cache, art("b"), shard(), std::string(900, '3')).admitted);
  CHECK(cache.exists(art("a")));
  CHECK_EQ(cache.generations(art("a")), 1u);
  CHECK(find(cache, art("a")).valid);
  CHECK_EQ(cache.stats().artifacts_evicted.load(), 0u);
}

TEST(new_content_may_replace_the_old_one_when_both_do_not_fit) {
  TempDir td;
  Config cfg;
  cfg.limits.max_total_bytes = 1000;
  ModelCache cache(td.join("root"), cfg);
  CHECK(ingest_bytes(cache, art("a"), shard(), std::string(900, '1')).admitted);
  CHECK(ingest_bytes(cache, art("a"), shard(), std::string(900, '2')).admitted);
  CHECK_EQ(stored_text(find(cache, art("a"))), std::string(900, '2'));
  CHECK_EQ(cache.snapshot().total_physical_bytes, 900u);
}

TEST(room_is_not_made_by_removing_a_dependency) {
  TempDir td;
  Config cfg;
  cfg.limits.max_total_bytes = 1000;
  ModelCache cache(td.join("root"), cfg);
  CHECK(ingest_bytes(cache, art("base"), shard(), std::string(600, '1')).admitted);
  CHECK(!ingest_bytes(cache, art("adapter"), shard_with({"n/base"}), std::string(600, '2')).admitted);
  CHECK(cache.exists(art("base")));
}

TEST(room_is_not_made_by_removing_the_content_a_dependency_names) {
  TempDir td;
  Config cfg;
  cfg.limits.max_total_bytes = 1000;
  ModelCache cache(td.join("root"), cfg);
  const std::string old(300, '1');
  CHECK(ingest_bytes(cache, art("base"), shard(), old).admitted);
  CHECK(ingest_bytes(cache, art("base"), shard(), std::string(300, '2')).admitted);
  const std::string key = content_of("base", old).canonical();
  CHECK(!ingest_bytes(cache, art("adapter"), shard_with({key}), std::string(500, '3')).admitted);
  CHECK(cache.exists(content_of("base", old)));
  // One that depends on the artifact and not on that content may take its place.
  CHECK(ingest_bytes(cache, art("adapter"), shard_with({"n/base"}), std::string(500, '3')).admitted);
}

TEST(the_artifact_bound_holds_for_supersede) {
  TempDir td;
  Config cfg;
  cfg.limits.max_object_count = 2;
  ModelCache cache(td.join("root"), cfg);
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  cache.supersede(art("a"), "2");
  CHECK(throws([&] { cache.supersede(art("a2"), "3"); }));
  CHECK_EQ(cache.snapshot().logical_artifact_count, 2u);
  CHECK(find(cache, art("a2")).valid);
  // An ingest makes room, with the artifact that was superseded.
  CHECK(ingest_bytes(cache, art("b"), shard(), "two").admitted);
  CHECK_EQ(cache.snapshot().logical_artifact_count, 2u);
  CHECK(!cache.exists(art("a")));
}

TEST(evicting_no_bytes_evicts_nothing) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  CHECK(cache.evict(0).empty());
  CHECK(cache.exists(art("a")));
}

TEST(an_eviction_that_frees_nothing_is_not_made) {
  TempDir td;
  Config cfg;
  cfg.limits.max_total_bytes = 1000;
  ModelCache cache(td.join("root"), cfg);
  CHECK(ingest_bytes(cache, art("keep"), shard(), std::string(600, 's')).admitted);
  cache.pin(art("keep"));
  CHECK(ingest_bytes(cache, art("same"), shard(), std::string(600, 's')).admitted);
  CHECK(ingest_bytes(cache, art("other"), shard(), std::string(300, 'o')).admitted);
  CHECK(ingest_bytes(cache, art("new"), shard(), std::string(350, 'n')).admitted);
  CHECK(cache.exists(art("same")));
  CHECK(!cache.exists(art("other")));
}

TEST(evict_all_includes_dependencies) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("base"), shard(), "1").admitted);
  CHECK(ingest_bytes(cache, art("middle"), shard_with({"n/base"}), "22").admitted);
  CHECK(ingest_bytes(cache, art("top"), shard_with({"n/middle"}), "333").admitted);
  const auto gone = cache.evict();
  CHECK_EQ(gone.size(), 3u);
  for (const auto& e : gone) CHECK(e.freed_backing);
  CHECK_EQ(cache.snapshot().total_physical_bytes, 0u);
}

TEST(purging_a_dependency_keeps_what_depends_on_it) {
  TempDir td;
  ModelCache cache(td.join("root"));
  CHECK(ingest_bytes(cache, art("base"), shard(), "1").admitted);
  CHECK(ingest_bytes(cache, art("adapter"), shard_with({"n/base"}), "2").admitted);
  cache.purge(art("base"));
  CHECK_EQ(cache.dependencies(art("adapter")).size(), 1u);
  CHECK_EQ(events_of(cache, EventType::DEPENDENCY_INVALIDATED), 1u);
  // Back again, it is protected again.
  CHECK(ingest_bytes(cache, art("base"), shard(), "1").admitted);
  cache.pin(art("adapter"));
  CHECK(cache.evict().empty());
  CHECK(cache.exists(art("base")));
}

TEST(a_member_that_is_no_key_makes_a_manifest_incomplete) {
  TempDir td;
  ModelCache cache(td.join("root"));
  Manifest m;
  m.model = ModelIdentity("m"); m.revision = ModelRevision("r");
  m.artifacts = {"n/a#zz"};
  CHECK_NO_THROW(cache.manifest_add(m));
  const auto got = cache.manifest_get(m.model, m.revision);
  CHECK(got && got->validation == ValidationState::INVALID);
  CHECK(got && got->created_at != 0);
}

// --- events and statistics ---------------------------------------------------

TEST(every_kind_of_event_and_count_happens) {
  TempDir td;
  Config cfg;
  cfg.limits.max_total_bytes = 1000;
  ModelCache cache(td.join("root"), cfg);
  CHECK_EQ(events_of(cache, EventType::RECOVERY_COMPLETED), 1u);
  CHECK_EQ(cache.stats().recoveries.load(), 1u);
  CHECK(ingest_bytes(cache, art("a"), shard(), std::string(800, 'a')).admitted);
  CHECK(ingest_bytes(cache, art("b"), shard(), std::string(800, 'b')).admitted);
  CHECK_EQ(events_of(cache, EventType::CAPACITY_HIGH), 1u);
  write_text(*find(cache, art("b")).backing_location, "short");
  cache.validate(art("b"));
  CHECK_EQ(events_of(cache, EventType::ARTIFACT_INVALID), 1u);
  CHECK_EQ(cache.stats().validation_failures.load(), 1u);
  cache.restore();
  CHECK_EQ(cache.stats().restores.load(), 1u);
  for (const auto& e : cache.events().recent(1000)) CHECK(e.timestamp != 0);
}

TEST(a_subscriber_may_close_the_cache) {
  TempDir td;
  ModelCache cache(td.join("root"));
  std::future<void> closing;
  bool closed = false;
  Subscription sub = cache.events().subscribe([&](const Event& e) {
    if (e.type != EventType::ARTIFACT_ADMITTED) return;
    // From a thread of its own: a close() that waits for this very callback shows
    // up as a failure and does not stop the test for ever.
    closing = std::async(std::launch::async, [&] { cache.close(); });
    closed = closing.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
  });
  CHECK(ingest_bytes(cache, art("a"), shard(), "one").admitted);
  CHECK(closing.valid());
  if (closing.valid()) closing.get();
  CHECK(closed);
}

TEST(a_subscription_may_outlive_the_bus) {
  Subscription s;
  {
    EventBus bus(4, 4);
    s = bus.subscribe([](const Event&) {});
  }
  s.unsubscribe();
  CHECK(true);
}

TEST(unsubscribe_waits_for_a_running_callback) {
  EventBus bus(4, 4);
  std::mutex mu;
  std::condition_variable cv;
  bool inside = false;
  std::atomic<bool> finished{false};
  Subscription s = bus.subscribe([&](const Event&) {
    { std::lock_guard<std::mutex> g(mu); inside = true; }
    cv.notify_all();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    finished = true;
  });
  std::thread emitter([&] { bus.emit(EventType::CACHE_HIT); });
  { std::unique_lock<std::mutex> g(mu); cv.wait(g, [&] { return inside; }); }
  s.unsubscribe();
  CHECK(finished.load());
  emitter.join();
}

TEST(a_callback_may_end_its_own_subscription) {
  EventBus bus(4, 4);
  Subscription s;
  int calls = 0;
  s = bus.subscribe([&](const Event&) { ++calls; s.unsubscribe(); });
  bus.emit(EventType::CACHE_HIT);
  bus.emit(EventType::CACHE_HIT);
  CHECK_EQ(calls, 1);
  CHECK_EQ(bus.subscriber_count(), 0u);
}
