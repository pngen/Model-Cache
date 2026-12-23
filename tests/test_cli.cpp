// The command line program (Windows).
#include "framework.hpp"
#include "process.hpp"
#include "test_util.hpp"

#include <fstream>
#include <memory>

namespace {

struct Ran { long code; std::string out; };

std::string command(const std::string& args) { return std::string("\"") + MODEL_CACHE_CLI + "\" " + args; }
Ran cli(const std::string& args) {
  testfw::Process p(command(args));
  const long code = p.Wait();
  return {code, p.output()};
}
bool has(const Ran& r, const std::string& text) { return r.out.find(text) != std::string::npos; }

struct Folder {
  testfw::TempDir dir;
  std::string root(const std::string& name = "root") const { return "--root \"" + dir.path + "/" + name + "\" "; }
  std::string file(const std::string& name, const std::string& text) const {
    std::ofstream(dir.join(name), std::ios::binary) << text;
    return "\"" + dir.join(name) + "\"";
  }
};

}  // namespace

TEST(cli_wrong_usage_is_refused) {
  Folder f;
  for (const char* args : {"", "nonsense", "get", "get --key", "ingest --key n/a", "list extra", "list --nothing x", "get --key a --key b",
                           "evict --bytes 12x", "evict --bytes -1", "list --type NOTHING", "benchmark --n 0", "manifest-add --model m",
                           "lookup --compat precision", "manifest-add --model m --revision r --artifacts n/a --roles weights"}) {
    const Ran r = cli(f.root() + args);
    if (r.code != 2 || r.out.empty()) std::printf("    arguments: %s -> %ld\n", args, r.code);
    CHECK_EQ(r.code, 2);
    CHECK(!r.out.empty());
  }
  CHECK_EQ(cli("--root").code, 2);
  CHECK_EQ(cli("help").code, 0);
  CHECK_EQ(cli("--help").code, 0);
}

TEST(cli_a_file_that_is_missing_is_an_error) {
  Folder f;
  const Ran r = cli(f.root() + "ingest --key n/a --file \"" + f.dir.join("nothing.bin") + "\"");
  CHECK_EQ(r.code, 1);
  CHECK(has(r, "nothing.bin"));
  CHECK_EQ(cli(f.root() + "get --key n/a").code, 1);
}

TEST(cli_attributes_reach_the_cache) {
  Folder f;
  const std::string file = f.file("w.bin", "weights");
  CHECK_EQ(cli(f.root() + "ingest --key n/a --precision fp16 --arch llama --compat quantization=none --file " + file).code, 0);
  CHECK_EQ(cli(f.root() + "lookup --precision fp16 --arch llama").code, 0);
  CHECK_EQ(cli(f.root() + "lookup --precision int8").code, 1);
  CHECK_EQ(cli(f.root() + "get --key n/a --compat quantization=q4").code, 1);
  CHECK_EQ(cli(f.root() + "manifest-add --model m --revision r --artifacts n/a --roles weights=n/a").code, 0);
  const Ran m = cli(f.root() + "--json manifest-get --model m --revision r");
  CHECK_EQ(m.code, 0);
  CHECK(has(m, "\"roles\":{\"weights\":\"n/a\"}"));
  CHECK(has(m, "\"validation\":\"VALID\""));
}

TEST(cli_a_key_with_a_digest_names_one_content) {
  Folder f;
  CHECK_EQ(cli(f.root() + "ingest --key n/a --file " + f.file("1", "one")).code, 0);
  const Ran two = cli(f.root() + "--json ingest --key n/a --file " + f.file("2", "two"));
  CHECK(has(two, "\"generation\":2"));
  const std::string one = "7692c3ad3540bb803c020b3aee66cd8887123234ea0c6e7143c0add73ff431ed";
  const Ran r = cli(f.root() + "get --key n/a#" + one);
  CHECK_EQ(r.code, 0);
  CHECK(has(r, "generation=1"));
  CHECK_EQ(cli(f.root() + "ingest --key n/a#" + one + " --file " + f.file("3", "three")).code, 1);
}

TEST(cli_keys_without_a_namespace_mean_the_same_everywhere) {
  Folder f;
  CHECK_EQ(cli(f.root() + "ingest --key base --file " + f.file("1", "one")).code, 0);
  CHECK_EQ(cli(f.root() + "ingest --key lora --dependencies base --file " + f.file("2", "two")).code, 0);
  CHECK(has(cli(f.root() + "dependents --key base"), "default/lora"));
  CHECK(has(cli(f.root() + "manifest-add --model m --revision r --artifacts base,lora --roles weights=base"), "validation=VALID"));
}

TEST(cli_names_in_any_language) {
  Folder f;
  const std::string name = "w\xc3\xb6rk-\xe4\xbf\x9d\xe5\xad\x98";
  const std::filesystem::path file = std::filesystem::path(f.dir.path) / testfw::Wide(name + ".bin");
  std::ofstream(file, std::ios::binary) << "content";
  const std::string root = f.root(name);
  const Ran r = cli(root + "ingest --key n/" + name + " --file \"" + f.dir.path + "/" + name + ".bin\"");
  CHECK_EQ(r.code, 0);
  if (r.code != 0) std::printf("    %s\n", r.out.c_str());
  CHECK(has(cli(root + "--json list"), "{\"artifacts\":[\"n/" + name + "\"]}"));
  CHECK(std::filesystem::exists(std::filesystem::path(f.dir.path) / testfw::Wide(name) / "objects"));
}

TEST(cli_corruption_is_a_failure) {
  Folder f;
  CHECK_EQ(cli(f.root() + "ingest --key n/a --file " + f.file("1", "one")).code, 0);
  CHECK_EQ(cli(f.root() + "verify").code, 0);
  CHECK_EQ(cli(f.root() + "validate --key n/a").code, 0);
  CHECK_EQ(cli(f.root() + "quarantine --key n/a").code, 0);
  const Ran r = cli(f.root() + "--json get --key n/a");
  CHECK(has(r, "\"validation\":\"QUARANTINED\""));
  CHECK(has(r, "\"path\":null"));
  CHECK_EQ(cli(f.root() + "validate --key n/a").code, 1);
  CHECK_EQ(cli(f.root() + "purge --key n/nothing").code, 1);
}

TEST(cli_the_benchmark_leaves_the_cache_alone) {
  Folder f;
  CHECK_EQ(cli(f.root() + "benchmark --n 5").code, 0);
  CHECK(has(cli(f.root() + "info"), "logical artifacts: 0"));
}

TEST(cli_several_programs_share_a_root) {
  Folder f;
  std::vector<std::unique_ptr<testfw::Process>> running;
  for (int i = 0; i < 6; ++i) {
    const std::string n = std::to_string(i);
    running.push_back(std::make_unique<testfw::Process>(command(f.root() + "ingest --key n/a" + n + " --file " + f.file(n, "content " + n))));
  }
  for (auto& p : running) {
    const long code = p->Wait();
    CHECK_EQ(code, 0);
    if (code != 0) std::printf("    %s\n", p->output().c_str());
  }
  const Ran r = cli(f.root() + "info");
  CHECK(has(r, "logical artifacts: 6"));
  CHECK_EQ(cli(f.root() + "verify").code, 0);
}
