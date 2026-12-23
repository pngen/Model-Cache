// Behaviour of the interfaces added after 1.0.0.
#include "test_helpers.hpp"

namespace {
ArtifactId art(const std::string& name) { return ArtifactId(ArtifactNamespace("n"), name); }
}  // namespace

TEST(a_root_belongs_to_one_cache_at_a_time) {
  TempDir td;
  const std::string root = td.join("root");
  Config cfg;
  cfg.root_wait_ms = 50;
  ModelCache first(root, cfg);
  CHECK(ingest_bytes(first, art("a"), IngestSpec{}, "one").admitted);
  CHECK_THROWS(ModelCache(root, cfg).list(), ErrorCode::concurrent_modification);
  first.close();
  ModelCache second(root, cfg);
  CHECK(second.exists(art("a")));
}

TEST(aliases_can_be_removed_and_are_bounded) {
  TempDir td;
  const std::string root = td.join("root");
  Config cfg;
  cfg.limits.max_alias_count = 2;
  {
    ModelCache cache(root, cfg);
    cache.alias_set("a", art("x"));
    cache.alias_set("b", art("x"));
    CHECK_THROWS(cache.alias_set("c", art("x")), ErrorCode::capacity_exceeded);
    cache.alias_set("b", art("y"));   // a new target needs no new place
    CHECK(cache.alias_remove("a"));
    CHECK(!cache.alias_remove("a"));
    cache.alias_set("c", art("x"));
  }
  ModelCache cache(root, cfg);
  CHECK_EQ(cache.alias_list().size(), 2u);
  CHECK(!cache.alias_get("a"));
  CHECK_EQ(cache.alias_get("b").value_or(""), std::string("n/y"));
}
