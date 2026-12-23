#include "model_cache/cache.hpp"
#include "model_cache/detail/platform.hpp"
#include "model_cache/digest.hpp"
#include "model_cache/error.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mc = model_cache;
using mc::ArtifactId;
using mc::ArtifactNamespace;
using mc::IngestSpec;
using mc::ModelCache;

namespace {

// Exit codes: 0 done, 1 not found, refused or failed, 2 wrong usage.
struct UsageError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

std::string quote(std::string_view s) {
  std::string out = "\"";
  for (const char ch : s) {
    const auto c = static_cast<unsigned char>(ch);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); out += b; }
        else out += ch;
    }
  }
  return out + "\"";
}

std::string quote(const std::optional<std::string>& s) { return s ? quote(std::string_view(*s)) : "null"; }

std::string array(const std::vector<std::string>& items) {
  std::string out = "[";
  for (std::size_t i = 0; i < items.size(); ++i) { if (i) out += ","; out += quote(std::string_view(items[i])); }
  return out + "]";
}

const char* boolean(bool b) { return b ? "true" : "false"; }

void print(const std::string& s) { std::printf("%s\n", s.c_str()); }
void print(const std::vector<std::string>& lines) { for (const auto& l : lines) print(l); }

using Options = std::map<std::string, std::string>;

struct Call {
  bool json = false;
  std::string root = ".model-cache";
  Options options;
  std::unique_ptr<ModelCache> opened;

  ModelCache& cache() {
    if (!opened) opened = std::make_unique<ModelCache>(root);
    return *opened;
  }
  std::optional<std::string> get(const std::string& name) const {
    auto it = options.find(name);
    if (it == options.end()) return std::nullopt;
    return it->second;
  }
  std::string get(const std::string& name, const std::string& otherwise) const {
    auto v = get(name);
    return v ? *v : otherwise;
  }
};

struct Command {
  std::vector<std::string> required;
  std::vector<std::string> optional;
  std::function<int(Call&)> run;
};

std::uint64_t number(const std::string& name, const std::string& text) {
  std::uint64_t v = 0;
  const auto r = std::from_chars(text.data(), text.data() + text.size(), v);
  if (text.empty() || r.ec != std::errc() || r.ptr != text.data() + text.size())
    throw UsageError(name + " needs a whole number, not '" + text + "'");
  return v;
}

/// "ns/name", "name" (in the namespace "default"), either with "#<digest>".
ArtifactId parse_key(const std::string& key) {
  const std::string base = mc::detail::without_pin(key);
  const auto slash = base.find('/');
  const ArtifactNamespace ns(slash == std::string::npos ? "default" : base.substr(0, slash));
  const std::string name = slash == std::string::npos ? base : base.substr(slash + 1);
  if (base.size() == key.size()) return ArtifactId(ns, name);
  return ArtifactId(ns, name, mc::Digest::from_hex(key.substr(base.size() + 1)));
}
ArtifactId key_of(const Call& c) { return parse_key(*c.get("--key")); }

std::vector<std::string> split(const std::string& text) {
  std::vector<std::string> out;
  for (std::size_t at = 0; at <= text.size();) {
    const auto comma = std::min(text.find(',', at), text.size());
    if (comma > at) out.push_back(text.substr(at, comma - at));
    at = comma + 1;
  }
  return out;
}

std::map<std::string, std::string> pairs(const std::string& name, const std::string& text) {
  std::map<std::string, std::string> out;
  for (const auto& item : split(text)) {
    const auto eq = item.find('=');
    if (eq == 0 || eq == std::string::npos || eq + 1 == item.size())
      throw UsageError(name + " needs name=value[,name=value...], not '" + item + "'");
    if (!out.insert({item.substr(0, eq), item.substr(eq + 1)}).second)
      throw UsageError(name + " gives '" + item.substr(0, eq) + "' twice");
  }
  return out;
}

/// The keys an option lists, in the full form the cache knows them by.
std::vector<std::string> key_list(const std::string& text) {
  std::vector<std::string> out;
  for (const auto& k : split(text)) out.push_back(parse_key(k).canonical());
  return out;
}

mc::ArtifactType type_of(const std::string& text) {
  try { return mc::parse_artifact_type(text); }
  catch (const mc::Error& e) { throw UsageError(e.what()); }
}

mc::CompatibilityKey compatibility(const Call& c) {
  mc::CompatibilityKey k(pairs("--compat", c.get("--compat", "")));
  if (auto p = c.get("--precision")) k.set(mc::dim::precision, *p);
  return k;
}

const std::vector<std::string> kAttributes = {"--type", "--role", "--version", "--variant", "--format", "--arch",
                                              "--model", "--revision", "--precision", "--compat"};

/// The attributes ingest gives to an artifact and lookup asks for.
template <typename T>
void attributes(const Call& c, T& t) {
  if (auto v = c.get("--type")) t.type = type_of(*v);
  if (auto v = c.get("--role")) t.role = mc::ArtifactRole(*v);
  if (auto v = c.get("--version")) t.version = mc::ArtifactVersion(*v);
  if (auto v = c.get("--variant")) t.variant = mc::ArtifactVariant(*v);
  if (auto v = c.get("--format")) t.format = mc::ArtifactFormat(*v);
  if (auto v = c.get("--arch")) t.architecture = mc::ArtifactArchitecture(*v);
  if (auto v = c.get("--model")) t.model = mc::ModelIdentity(*v);
  if (auto v = c.get("--revision")) t.revision = mc::ModelRevision(*v);
  t.compatibility = compatibility(c);
}

mc::LookupRequest request(const Call& c) {
  mc::LookupRequest req;
  if (c.get("--key")) req.id = key_of(c);
  attributes(c, req);
  return req;
}

int show(const Call& c, const char* name, const std::vector<std::string>& items) {
  if (c.json) print("{" + quote(std::string_view(name)) + ":" + array(items) + "}");
  else print(items);
  return 0;
}

int done(const Call& c, const std::string& what, const std::string& key) {
  if (c.json) print("{\"done\":" + quote(std::string_view(what)) + ",\"key\":" + quote(std::string_view(key)) + "}");
  else print(what + " ok: " + key);
  return 0;
}

int counted(const Call& c, const char* text, const char* field, std::uint64_t n) {
  if (c.json) print("{" + quote(std::string_view(field)) + ":" + std::to_string(n) + "}");
  else print(std::string(text) + ": " + std::to_string(n));
  return 0;
}

// --- commands ----------------------------------------------------------------
int info(Call& c) {
  const auto s = c.cache().snapshot();
  const std::vector<std::pair<const char*, std::uint64_t>> n = {
      {"logical", s.logical_artifact_count}, {"physical", s.physical_backing_count},
      {"physical_bytes", s.total_physical_bytes}, {"logical_bytes", s.total_logical_bytes},
      {"dedup_saved", s.dedup_bytes_saved}, {"capacity", s.capacity_bytes}};
  const char* const names[] = {"logical artifacts", "physical backings", "physical bytes", "logical bytes", "dedup saved", "capacity"};
  if (c.json) {
    std::string out = "{\"version\":\"1.0.0\",\"root\":" + quote(std::string_view(c.root));
    for (const auto& [k, v] : n) out += "," + quote(std::string_view(k)) + ":" + std::to_string(v);
    print(out + "}");
    return 0;
  }
  print("model-cache 1.0.0\nroot: " + c.root);
  for (std::size_t i = 0; i < n.size(); ++i) print(std::string(names[i]) + ": " + std::to_string(n[i].second));
  return 0;
}

int ingest(Call& c) {
  IngestSpec s;
  s.type = mc::ArtifactType::MODEL_WEIGHTS;
  s.role = mc::ArtifactRole("weights");
  s.version = mc::ArtifactVersion("1");
  attributes(c, s);
  s.dependencies = key_list(c.get("--dependencies", ""));
  s.source_uri = c.get("--source");
  if (auto d = c.get("--digest")) s.expected_digest = mc::Digest::from_hex(*d);
  const auto r = c.cache().ingest_file(key_of(c), s, *c.get("--file"));
  if (c.json)
    print(std::string("{\"admitted\":") + boolean(r.admitted) + ",\"key\":" + quote(std::string_view(r.artifact_key)) +
          ",\"digest\":" + quote(std::string_view(r.digest.hex())) + ",\"generation\":" + std::to_string(r.generation) +
          ",\"size\":" + std::to_string(r.size) + ",\"dedup\":" + boolean(r.dedup) +
          ",\"reason\":" + (r.admitted ? "null" : quote(std::string_view(r.rejection_reason))) + "}");
  else
    print(std::string("admitted=") + boolean(r.admitted) + " key=" + r.artifact_key + " digest=" + r.digest.hex() +
          " generation=" + std::to_string(r.generation) + " size=" + std::to_string(r.size) + " dedup=" + boolean(r.dedup) +
          (r.admitted ? "" : " reason=" + r.rejection_reason));
  return r.admitted ? 0 : 1;
}

int lookup(Call& c) {
  const auto req = request(c);
  const auto r = c.cache().lookup(req);
  if (c.json)
    print(std::string("{\"found\":") + boolean(r.found) + ",\"valid\":" + boolean(r.valid) + ",\"key\":" + quote(std::string_view(r.artifact_key)) +
          ",\"validation\":" + quote(std::string_view(mc::to_string(r.validation))) + ",\"generation\":" + std::to_string(r.generation) +
          ",\"size\":" + std::to_string(r.size) + ",\"digest\":" + (r.content_digest ? quote(std::string_view(r.content_digest->hex())) : "null") +
          ",\"path\":" + quote(r.backing_location) + "}");
  else if (!r.found)
    print("found=0 reason=" + r.compatibility_reasoning);
  else {
    print("found=1 key=" + r.artifact_key + " validation=" + mc::to_string(r.validation) + " generation=" +
          std::to_string(r.generation) + " size=" + std::to_string(r.size));
    print("digest=" + r.content_digest->hex());
    if (r.backing_location) print("path=" + *r.backing_location);
  }
  return r.found ? 0 : 1;
}

int list(Call& c) {
  std::optional<mc::ArtifactType> type;
  if (auto t = c.get("--type")) type = type_of(*t);
  return show(c, "artifacts", c.cache().list(type));
}

int require_known(Call& c, const ArtifactId& id) {
  if (c.cache().exists(id)) return 0;
  std::fprintf(stderr, "error: artifact not found: %s\n", id.canonical().c_str());
  return 1;
}

int manifest_add(Call& c) {
  mc::Manifest m;
  m.model = mc::ModelIdentity(*c.get("--model"));
  m.revision = mc::ModelRevision(*c.get("--revision"));
  m.roles = pairs("--roles", c.get("--roles", ""));
  for (auto& role : m.roles) role.second = parse_key(role.second).canonical();
  m.artifacts = key_list(*c.get("--artifacts"));
  c.cache().manifest_add(m);
  const std::string state = mc::to_string(c.cache().manifest_get(m.model, m.revision)->validation);
  if (c.json) print("{\"manifest\":" + quote(std::string_view(m.canonical_key())) + ",\"validation\":" + quote(std::string_view(state)) + "}");
  else print("manifest added: " + m.canonical_key() + " validation=" + state);
  return 0;
}

int manifest_get(Call& c) {
  const auto m = c.cache().manifest_get(mc::ModelIdentity(*c.get("--model")), mc::ModelRevision(*c.get("--revision")));
  if (!m) { std::fprintf(stderr, "error: manifest not found\n"); return 1; }
  if (c.json) {
    std::string roles;
    for (const auto& [k, v] : m->roles) roles += (roles.empty() ? "" : ",") + quote(std::string_view(k)) + ":" + quote(std::string_view(v));
    print("{\"model\":" + quote(std::string_view(m->model.str())) + ",\"revision\":" + quote(std::string_view(m->revision.str())) +
          ",\"validation\":" + quote(std::string_view(mc::to_string(m->validation))) + ",\"artifacts\":" + array(m->artifacts) +
          ",\"roles\":{" + roles + "}}");
  } else {
    print("model=" + m->model.str() + " revision=" + m->revision.str() + " validation=" + mc::to_string(m->validation));
    for (const auto& a : m->artifacts) print("  " + a);
    for (const auto& [k, v] : m->roles) print("  " + k + "=" + v);
  }
  return 0;
}

int validate(Call& c) {
  const auto id = key_of(c);
  c.cache().validate(id);
  mc::LookupRequest req;
  req.id = id;
  const auto r = c.cache().lookup(req);
  const std::string state = mc::to_string(r.validation);
  if (c.json) print("{\"key\":" + quote(std::string_view(id.canonical())) + ",\"validation\":" + quote(std::string_view(state)) + "}");
  else print("validation of " + id.canonical() + ": " + state);
  return r.valid ? 0 : 1;
}

int explain(Call& c) {
  const auto req = request(c);
  const auto e = c.cache().explain(req);
  if (c.json) {
    std::string rejected;
    for (const auto& [k, why] : e.candidates_rejected)
      rejected += (rejected.empty() ? "" : ",") + ("{\"key\":" + quote(std::string_view(k)) + ",\"reason\":" + quote(std::string_view(why)) + "}");
    print("{\"requested\":" + quote(std::string_view(e.requested_identity)) + ",\"selected\":" + quote(e.selected_artifact) +
          ",\"validation\":" + quote(std::string_view(mc::to_string(e.validation))) + ",\"generation\":" + std::to_string(e.generation) +
          ",\"action\":" + quote(std::string_view(mc::to_string(e.selected_action))) + ",\"candidates\":" + std::to_string(e.candidates_evaluated.size()) +
          ",\"rejected\":[" + rejected + "]}");
    return 0;
  }
  print("requested=" + e.requested_identity + "\nselected_action=" + mc::to_string(e.selected_action) + "\nvalidation=" +
        mc::to_string(e.validation) + "\ngeneration=" + std::to_string(e.generation) + "\ncandidates=" +
        std::to_string(e.candidates_evaluated.size()));
  if (e.selected_artifact) print("selected=" + *e.selected_artifact);
  for (const auto& [k, why] : e.candidates_rejected) print("  rejected: " + k + " (" + why + ")");
  return 0;
}

int snapshot(Call& c) {
  const auto s = c.cache().snapshot();
  const std::vector<std::pair<const char*, std::uint64_t>> n = {
      {"logical", s.logical_artifact_count}, {"physical", s.physical_backing_count}, {"logical_bytes", s.total_logical_bytes},
      {"physical_bytes", s.total_physical_bytes}, {"dedup_saved", s.dedup_bytes_saved}, {"valid", s.valid_count},
      {"quarantined", s.quarantined_count}, {"pinned", s.pinned_count}, {"manifests", s.manifest_count},
      {"aliases", s.alias_count}, {"edges", s.dependency_edge_count}, {"hits", s.hits}, {"misses", s.misses}, {"evicted", s.evicted}};
  std::string out;
  for (const auto& [k, v] : n) {
    if (!out.empty()) out += c.json ? "," : " ";
    out += c.json ? quote(std::string_view(k)) + ":" + std::to_string(v) : std::string(k) + "=" + std::to_string(v);
  }
  print(c.json ? "{" + out + "}" : out);
  return 0;
}

int verify(Call& c) {
  const auto bad = c.cache().verify();
  counted(c, "corrupt objects", "corrupt", bad);
  return bad == 0 ? 0 : 1;
}

int evict(Call& c) {
  std::optional<std::uint64_t> bytes;
  if (auto b = c.get("--bytes")) bytes = number("--bytes", *b);
  std::vector<std::string> keys;
  for (const auto& e : c.cache().evict(bytes)) keys.push_back(e.artifact_key);
  return show(c, "evicted", keys);
}

// Works in a directory of its own, which it removes: the user's cache stays as it is.
int benchmark(Call& c) {
  const std::uint64_t n = number("--n", c.get("--n", "1000"));
  if (n == 0 || n > 10'000'000) throw UsageError("--n needs a number from 1 to 10000000");
  const std::string root = mc::platform::from_path(std::filesystem::temp_directory_path()) + "/model-cache-bench-" +
                           std::to_string(mc::platform::now_millis()) + "-" + std::to_string(mc::platform::unique_tag());
  struct Remover {
    std::string dir;
    ~Remover() { mc::platform::remove_directory_recursive(dir); }
  } remover{root};
  using clock = std::chrono::steady_clock;
  double ingest_ms = 0, lookup_ms = 0;
  {
    ModelCache cache(root);
    std::string payload(4096, 'x');
    IngestSpec s;
    s.type = mc::ArtifactType::MODEL_WEIGHTS; s.role = mc::ArtifactRole("w"); s.version = mc::ArtifactVersion("1");
    const auto name = [](std::uint64_t i) { return ArtifactId(ArtifactNamespace("bench"), "a" + std::to_string(i)); };
    const auto t0 = clock::now();
    for (std::uint64_t i = 0; i < n; ++i) {
      const std::string head = std::to_string(i);
      payload.replace(0, head.size(), head);
      if (!cache.ingest(name(i), s, reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()).admitted)
        throw std::runtime_error("the benchmark's ingest was refused");
    }
    const auto t1 = clock::now();
    for (std::uint64_t i = 0; i < n; ++i) {
      mc::LookupRequest req;
      req.id = name(i);
      if (!cache.lookup(req).valid) throw std::runtime_error("the benchmark's lookup found nothing");
    }
    ingest_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    lookup_ms = std::chrono::duration<double, std::milli>(clock::now() - t1).count();
  }
  char line[256];
  const double count = static_cast<double>(n);
  std::snprintf(line, sizeof line,
                c.json ? "{\"n\":%llu,\"payload_bytes\":4096,\"ingest_us\":%.2f,\"lookup_us\":%.2f}"
                       : "%llu artifacts of 4096 bytes: ingest %.2f us/op, lookup %.2f us/op",
                static_cast<unsigned long long>(n), ingest_ms * 1000.0 / count, lookup_ms * 1000.0 / count);
  print(line);
  return 0;
}

std::vector<std::string> operator+(std::vector<std::string> a, const std::vector<std::string>& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

const std::map<std::string, Command>& commands() {
  using V = std::vector<std::string>;
  const auto simple = [](const char* what, void (*fn)(ModelCache&, const ArtifactId&)) {
    return Command{{"--key"}, {}, [=](Call& c) { const auto id = key_of(c); fn(c.cache(), id); return done(c, what, id.canonical()); }};
  };
  const auto nodes = [](std::vector<std::string> (ModelCache::*fn)(const ArtifactId&) const, const char* name) {
    return Command{{"--key"}, {}, [=](Call& c) {
      const auto id = key_of(c);
      if (const int missing = require_known(c, id)) return missing;
      return show(c, name, (c.cache().*fn)(id));
    }};
  };
  static const std::map<std::string, Command> table = {
      {"info", {{}, {}, info}},
      {"ingest", {{"--key", "--file"}, kAttributes + V{"--dependencies", "--source", "--digest"}, ingest}},
      {"get", {{"--key"}, kAttributes, lookup}},
      {"lookup", {{}, kAttributes + V{"--key"}, lookup}},
      {"list", {{}, {"--type"}, list}},
      {"variants", nodes(&ModelCache::variants, "variants")},
      {"manifest-add", {{"--model", "--revision", "--artifacts"}, {"--roles"}, manifest_add}},
      {"manifest-get", {{"--model", "--revision"}, {}, manifest_get}},
      {"manifest-list", {{}, {}, [](Call& c) { return show(c, "manifests", c.cache().manifest_list()); }}},
      {"validate", {{"--key"}, {}, validate}},
      {"quarantine", {{"--key"}, {"--reason"}, [](Call& c) {
         const auto id = key_of(c);
         c.cache().quarantine(id, c.get("--reason", "cli"));
         return done(c, "quarantine", id.canonical()); }}},
      {"purge", simple("purge", [](ModelCache& m, const ArtifactId& id) { m.purge(id); })},
      {"retire", simple("retire", [](ModelCache& m, const ArtifactId& id) { m.retire(id); })},
      {"pin", simple("pin", [](ModelCache& m, const ArtifactId& id) { m.pin(id); })},
      {"unpin", simple("unpin", [](ModelCache& m, const ArtifactId& id) { m.unpin(id); })},
      {"supersede", {{"--key"}, {"--suffix"}, [](Call& c) {
         const auto id = key_of(c);
         c.cache().supersede(id, c.get("--suffix", ""));
         return done(c, "supersede", id.canonical()); }}},
      {"alias-set", {{"--alias", "--key"}, {}, [](Call& c) {
         const auto id = key_of(c);
         c.cache().alias_set(*c.get("--alias"), id);
         return done(c, "alias-set", id.canonical()); }}},
      {"alias-get", {{"--alias"}, {}, [](Call& c) {
         const auto v = c.cache().alias_get(*c.get("--alias"));
         if (!v) { std::fprintf(stderr, "error: alias not found\n"); return 1; }
         print(c.json ? "{\"target\":" + quote(v) + "}" : *v);
         return 0; }}},
      {"alias-list", {{}, {}, [](Call& c) { return show(c, "aliases", c.cache().alias_list()); }}},
      {"alias-remove", {{"--alias"}, {}, [](Call& c) {
         const std::string alias = *c.get("--alias");
         if (!c.cache().alias_remove(alias)) { std::fprintf(stderr, "error: alias not found\n"); return 1; }
         return done(c, "alias-remove", alias); }}},
      {"dependencies", nodes(&ModelCache::dependencies, "nodes")},
      {"dependents", nodes(&ModelCache::dependents, "nodes")},
      {"ancestors", nodes(&ModelCache::ancestors, "nodes")},
      {"stats", {{}, {}, snapshot}},
      {"snapshot", {{}, {}, snapshot}},
      {"explain", {{}, kAttributes + V{"--key"}, explain}},
      {"verify", {{}, {}, verify}},
      {"gc", {{}, {}, [](Call& c) { return counted(c, "gc removed", "removed", c.cache().gc()); }}},
      {"evict", {{}, {"--bytes"}, evict}},
      {"save", {{}, {}, [](Call& c) { c.cache().save(); return done(c, "save", c.root); }}},
      {"restore", {{}, {}, [](Call& c) { c.cache().restore(); return done(c, "restore", c.root); }}},
      {"benchmark", {{}, {"--n"}, benchmark}},
  };
  return table;
}

void print_help() {
  std::printf("%s",
      "model-cache 1.0.0 - reuse reusable model artifacts explicitly.\n"
      "usage: model-cache [--root <dir>] [--json] <command> [options]\n\n"
      "A key is ns/name, or name in the namespace \"default\"; #<sha256> after it names one content.\n"
      "Attributes: --type T --role R --version V --variant V --format F --arch A --model M\n"
      "            --revision R --precision P --compat dim=value,dim=value\n\n"
      "commands:\n"
      "  info                        show runtime/config info\n"
      "  ingest --key k --file f [attributes] [--dependencies k,k] [--source uri] [--digest sha256]\n"
      "  get --key k [attributes]    exact artifact lookup\n"
      "  lookup [--key k] [attributes]\n"
      "  list [--type T]             list artifacts\n"
      "  variants --key k            valid artifacts of the same type, role and model\n"
      "  manifest-add --model M --revision R --artifacts k,k [--roles role=k,role=k]\n"
      "  manifest-get --model M --revision R | manifest-list\n"
      "  validate --key k            check the stored bytes again\n"
      "  quarantine --key k [--reason r]\n"
      "  purge --key k | retire --key k\n"
      "  supersede --key k [--suffix s]\n"
      "  alias-set --alias a --key k | alias-get --alias a | alias-list | alias-remove --alias a\n"
      "  pin --key k | unpin --key k\n"
      "  dependencies --key k | dependents --key k | ancestors --key k\n"
      "  stats | snapshot\n"
      "  explain [--key k] [attributes]\n"
      "  save | restore | verify | gc\n"
      "  evict [--bytes N]           evict least recently updated artifacts, N bytes or all\n"
      "  benchmark [--n N]           run a quick benchmark in a temporary cache\n"
      "  help                        this help\n\n"
      "exit codes: 0 done, 1 not found, refused, corrupt or failed, 2 wrong usage\n");
}

int run(int argc, char** argv) {
  Call call;
  std::string name;
  bool help = false;
  Options given;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") { help = true; continue; }
    if (arg == "--json") { call.json = true; continue; }
    if (arg.rfind("--", 0) != 0) {
      if (!name.empty()) throw UsageError("unexpected argument '" + arg + "'");
      name = arg;
      continue;
    }
    if (i + 1 >= argc) throw UsageError(arg + " needs a value");
    const std::string value = argv[++i];
    if (value.empty()) throw UsageError(arg + " needs a value");
    if (arg == "--root") { call.root = value; continue; }
    if (!given.insert({arg, value}).second) throw UsageError(arg + " is given twice");
  }
  if (help || name == "help") { print_help(); return 0; }
  if (name.empty()) { print_help(); return 2; }
  const auto it = commands().find(name);
  if (it == commands().end()) throw UsageError("unknown command '" + name + "'");
  const Command& cmd = it->second;
  const std::vector<std::string> allowed = cmd.required + cmd.optional;
  for (const auto& [option, value] : given)
    if (std::find(allowed.begin(), allowed.end(), option) == allowed.end())
      throw UsageError(name + " does not take " + option);
  for (const auto& option : cmd.required)
    if (given.count(option) == 0) throw UsageError(name + " needs " + option);
  call.options = std::move(given);
  const int code = cmd.run(call);
  call.opened.reset();
  if (std::fflush(stdout) != 0 || std::ferror(stdout)) throw std::runtime_error("cannot write the output");
  return code;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const UsageError& e) {
    std::fprintf(stderr, "error: %s (see model-cache help)\n", e.what());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
