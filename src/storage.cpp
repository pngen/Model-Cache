#include "model_cache/storage.hpp"

#include "model_cache/detail/platform.hpp"
#include "model_cache/error.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>

namespace model_cache {

using platform::path_exists;

namespace {

// A name of at most this many bytes always gets a file name the file system takes,
// however much escaping it needs.
constexpr std::size_t kLongComponent = 200;

/// The file name part for one identity string. Long escaped names are cut and told
/// apart by their digest; '~' never appears in the plain form.
std::string file_component(const std::string& s) {
  std::string e = detail::encode_for_path(s);
  if (e.size() <= kLongComponent || s.size() > kLongComponent) return e;
  return e.substr(0, 100) + "~" + sha256(s).hex();
}

bool is_long_form(const std::string& component) { return component.find('~') != std::string::npos; }

bool ends_with(const std::string& s, const std::string& suffix) {
  return s.size() > suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string base_name(const std::string& path) {
  const auto slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}
std::string parent_of(const std::string& path) { return path.substr(0, path.find_last_of("/\\")); }

/// Whether an error says that the content of a file makes no sense, as opposed to
/// a file that could not be read or that a newer version wrote.
bool not_understood(ErrorCode c) {
  return c == ErrorCode::malformed_metadata || c == ErrorCode::invalid_identity ||
         c == ErrorCode::invalid_argument || c == ErrorCode::invalid_digest;
}

// A staging file left behind by write_file_atomic is "<target>.tmp" followed only
// by digits and dots. A stored file whose own name merely contains ".tmp" (an
// artifact called "weights.tmp", say) is not one and must be kept.
bool is_stale_temp(const std::string& name) {
  const auto pos = name.rfind(".tmp");
  if (pos == std::string::npos) return false;
  const std::string rest = name.substr(pos + 4);
  if (rest.find_first_of("0123456789") == std::string::npos) return false;
  return rest.find_first_not_of("0123456789.") == std::string::npos;
}

bool is_digest_name(const std::string& name) {
  return name.size() == 64 && name.find_first_not_of("0123456789abcdef") == std::string::npos;
}

}  // namespace

Storage::Storage(std::string root, Config config)
    : root_(std::move(root)), config_(std::move(config)) {
  if (root_.empty()) fail(ErrorCode::invalid_argument, "storage root must not be empty");
  ensure_layout();
}

Storage::~Storage() = default;

std::string Storage::join(std::initializer_list<std::string> parts) const {
  std::string out = root_;
  for (const auto& p : parts) {
    if (!out.empty() && out.back() != '/' && out.back() != '\\') out.push_back('/');
    out += p;
  }
  return out;
}

void Storage::ensure_layout() {
  platform::ensure_directory(root_);
  platform::ensure_directory(join({"objects"}));
  platform::ensure_directory(join({"meta", "artifacts"}));
  platform::ensure_directory(join({"meta", "manifests"}));
  platform::ensure_directory(join({"meta", "aliases"}));
  platform::ensure_directory(join({"quarantine"}));
  platform::ensure_directory(join({"tmp"}));
}

void Storage::lock_root(std::uint32_t wait_ms) {
  if (!lock_.acquire(join({".lock"}), wait_ms))
    fail(ErrorCode::concurrent_modification, "the cache root '" + root_ + "' is in use by another cache");
}

void Storage::unlock_root() noexcept { lock_.release(); }

void Storage::check_path_length(const std::string& path) const {
  if (path.size() > config_.limits.max_path_length)
    fail(ErrorCode::invalid_argument, "the path '" + path + "' exceeds max_path_length");
}

canon::Limits Storage::reader_limits() const {
  canon::Limits lim;
  lim.max_string_bytes = config_.limits.max_metadata_field_bytes;
  return lim;
}

template <typename Fn>
void Storage::each_file(const std::string& dir, const std::string& suffix, Fn&& fn) const {
  for (const auto& name : platform::list_directory(dir)) {
    const std::string path = dir + "/" + name;
    if (ends_with(name, suffix) && !platform::is_directory(path)) fn(path, name.substr(0, name.size() - suffix.size()));
  }
}

// ---------------------------------------------------------------------------
// content-addressable store
// ---------------------------------------------------------------------------
std::string Storage::object_path(const Digest& d) const {
  const std::string hex = d.hex();
  return join({"objects", hex.substr(0, 2), hex});
}

std::string Storage::object_meta_path(const Digest& d) const {
  return object_path(d) + ".meta";
}

bool Storage::object_exists(const Digest& d) const noexcept {
  return path_exists(object_path(d));
}

ObjectState Storage::check_object(const Digest& d) const {
  try {
    return platform::hash_file(object_path(d)) == d ? ObjectState::intact : ObjectState::corrupt;
  } catch (const Error& e) {
    return e.code() == ErrorCode::not_found ? ObjectState::missing : ObjectState::unreadable;
  }
}

bool Storage::verify_object(const Digest& d) const {
  const ObjectState s = check_object(d);
  if (s == ObjectState::unreadable) fail(ErrorCode::io_failure, "cannot read the object " + d.hex());
  return s == ObjectState::intact;
}

std::uint64_t Storage::object_size(const Digest& d) const {
  if (!object_exists(d)) fail(ErrorCode::not_found, "object size: missing backing");
  return platform::file_size(object_path(d));
}

bool Storage::write_object(const Digest& d, const void* data, std::size_t bytes) {
  const std::string op = object_path(d);
  check_path_length(op);
  platform::ensure_directory(parent_of(op));
  // An object that is in place and right is shared. One that is not is moved aside
  // and written again.
  const ObjectState there = check_object(d);
  if (there == ObjectState::intact) return false;
  if (there != ObjectState::missing) quarantine_object(d, "dedup_mismatch");
  platform::write_file_atomic(op, data, bytes);
  return true;
}

bool Storage::remove_object(const Digest& d) noexcept {
  try {
    platform::remove_file_if_exists(object_meta_path(d));
    return platform::remove_file_if_exists(object_path(d));
  } catch (...) { return false; }
}

std::string Storage::quarantine_name(const std::string& prefix) const {
  return join({"quarantine", prefix + "." + std::to_string(platform::now_millis()) + "-" +
                                 std::to_string(platform::unique_tag())});
}

void Storage::quarantine_object(const Digest& d, const std::string& reason) {
  const std::string src = object_path(d);
  if (!path_exists(src)) return;
  const std::string dest = quarantine_name("o_" + d.hex());
  if (!platform::replace_file(src, dest))
    fail(ErrorCode::io_failure, "cannot move the object " + d.hex() + " to quarantine");
  try {
    platform::write_file_atomic(dest + ".reason", reason.data(), reason.size());
  } catch (const Error&) { /* the bytes are safe; only the note is missing */ }
}

void Storage::list_object_digests(std::vector<Digest>& out) const {
  const std::string base = join({"objects"});
  for (const auto& sub : platform::list_directory(base)) {
    const std::string dir = base + "/" + sub;
    if (!platform::is_directory(dir)) continue;
    for (const auto& name : platform::list_directory(dir))
      if (is_digest_name(name)) out.push_back(Digest::from_hex(name));
  }
}

// ---------------------------------------------------------------------------
// metadata: artifact records
// ---------------------------------------------------------------------------
std::string Storage::record_file(const std::string& ns, const std::string& name) const {
  return join({"meta", "artifacts", file_component(ns), file_component(name) + ".mc"});
}

ArtifactRecord Storage::read_record(const std::string& path) const {
  const auto data = platform::read_file(path, config_.limits.max_metadata_bytes);
  canon::Reader r(data.data(), data.size(), reader_limits());
  ArtifactRecord rec = ArtifactRecord::from_canonical(r);
  r.require_consumed();
  for (const auto& g : rec.generations)
    if (g.backing_key && *g.backing_key != g.content_digest.hex())
      fail(ErrorCode::malformed_metadata, "a generation names a backing that is not its content");
  return rec;
}

std::optional<ArtifactRecord> Storage::load_record(const std::string& ns,
                                                   const std::string& name) const {
  const std::string path = record_file(ns, name);
  if (!path_exists(path)) return std::nullopt;
  return read_record(path);
}

namespace {
/// Nothing is written that could not be read back under the same bounds.
template <typename T>
void check_storable(const canon::Writer& w, const Config& config, const canon::Limits& lim, const char* what) {
  if (w.size() > config.limits.max_metadata_bytes || w.size() > config.limits.max_serialized_message_bytes)
    fail(ErrorCode::capacity_exceeded, std::string(what) + " metadata exceeds bound");
  try {
    canon::Reader r(w.bytes().data(), w.size(), lim);
    (void)T::from_canonical(r);
    r.require_consumed();
  } catch (const Error& e) {
    fail(e.code() == ErrorCode::malformed_metadata ? ErrorCode::invalid_argument : e.code(),
         std::string(what) + " cannot be stored: " + e.what());
  }
}
}  // namespace

void Storage::save_record(const ArtifactRecord& rec) const {
  const std::string path = record_file(rec.ns, rec.name);
  check_path_length(path);
  canon::Writer w;
  rec.to_canonical(w);
  check_storable<ArtifactRecord>(w, config_, reader_limits(), "artifact record");
  platform::ensure_directory(parent_of(path));
  platform::write_file_atomic(path, w.bytes().data(), w.size());
}

void Storage::remove_record(const std::string& ns, const std::string& name) const {
  if (!platform::remove_file_if_exists(record_file(ns, name), true))
    fail(ErrorCode::io_failure, "cannot remove the record of " + ns + "/" + name);
}

std::vector<std::string> Storage::list_record_keys() const {
  std::vector<std::string> out;
  const std::string base = join({"meta", "artifacts"});
  for (const auto& ns : platform::list_directory(base)) {
    const std::string dir = base + "/" + ns;
    if (!platform::is_directory(dir)) continue;
    each_file(dir, ".mc", [&](const std::string& path, const std::string&) { out.push_back(read_record(path).logical_key()); });
  }
  std::sort(out.begin(), out.end());
  return out;
}

// ---------------------------------------------------------------------------
// metadata: manifest blobs
// ---------------------------------------------------------------------------
std::string Storage::manifest_file(const std::string& model, const std::string& revision) const {
  // '@' is escaped in both parts, so no two manifests share a file.
  return join({"meta", "manifests", file_component(model) + "@" + file_component(revision) + ".manifest"});
}

Manifest Storage::read_manifest(const std::string& path) const {
  const auto data = platform::read_file(path, config_.limits.max_metadata_bytes);
  canon::Reader r(data.data(), data.size(), reader_limits());
  Manifest m = Manifest::from_canonical(r);
  r.require_consumed();
  return m;
}

std::optional<Manifest> Storage::load_manifest(const std::string& model,
                                               const std::string& revision) const {
  const std::string path = manifest_file(model, revision);
  if (!path_exists(path)) return std::nullopt;
  return read_manifest(path);
}

void Storage::save_manifest(const Manifest& m) const {
  const std::string path = manifest_file(m.model.str(), m.revision.str());
  check_path_length(path);
  canon::Writer w;
  m.to_canonical(w);
  check_storable<Manifest>(w, config_, reader_limits(), "manifest");
  platform::write_file_atomic(path, w.bytes().data(), w.size());
}

void Storage::remove_manifest(const std::string& model, const std::string& revision) const {
  if (!platform::remove_file_if_exists(manifest_file(model, revision), true))
    fail(ErrorCode::io_failure, "cannot remove the manifest of " + model + " " + revision);
}

std::vector<std::string> Storage::list_manifest_keys() const {
  std::vector<std::string> out;
  each_file(join({"meta", "manifests"}), ".manifest",
            [&](const std::string& path, const std::string&) { out.push_back(read_manifest(path).canonical_key()); });
  std::sort(out.begin(), out.end());
  return out;
}

// ---------------------------------------------------------------------------
// metadata: aliases
// ---------------------------------------------------------------------------
std::string Storage::alias_file(const std::string& alias) const {
  return join({"meta", "aliases", file_component(alias) + ".alias"});
}

/// {alias, target}. The file holds the target; when the file name is too short for
/// the alias, a NUL and the alias follow it.
std::pair<std::string, std::string> Storage::read_alias(const std::string& path) const {
  const auto data = platform::read_file(path, config_.limits.max_metadata_bytes);
  if (data.empty()) fail(ErrorCode::malformed_metadata, "empty alias file");
  std::string text(reinterpret_cast<const char*>(data.data()), data.size());
  const std::string name = base_name(path);
  const std::string stem = name.substr(0, name.size() - 6);
  const auto nul = text.find('\0');
  if (nul != std::string::npos) return {text.substr(nul + 1), text.substr(0, nul)};
  if (is_long_form(stem)) fail(ErrorCode::malformed_metadata, "alias file without its name");
  return {detail::decode_for_path(stem), text};
}

std::optional<std::string> Storage::load_alias(const std::string& alias) const {
  const std::string path = alias_file(alias);
  if (!path_exists(path)) return std::nullopt;
  return read_alias(path).second;
}

void Storage::save_alias(const std::string& alias, const std::string& target) const {
  if (alias.empty() || alias.find('\n') != std::string::npos || alias.find('\0') != std::string::npos)
    fail(ErrorCode::invalid_identity, "alias is empty or contains a forbidden character");
  if (target.empty() || target.find('\0') != std::string::npos)
    fail(ErrorCode::invalid_identity, "alias target is empty or contains NUL");
  const std::string path = alias_file(alias);
  check_path_length(path);
  std::string text = target;
  if (is_long_form(file_component(alias))) { text.push_back('\0'); text += alias; }
  platform::write_file_atomic(path, text.data(), text.size());
}

void Storage::remove_alias(const std::string& alias) const {
  if (!platform::remove_file_if_exists(alias_file(alias), true))
    fail(ErrorCode::io_failure, "cannot remove the alias " + alias);
}

std::vector<std::string> Storage::list_aliases() const {
  std::vector<std::string> out;
  each_file(join({"meta", "aliases"}), ".alias",
            [&](const std::string& path, const std::string&) { out.push_back(read_alias(path).first); });
  std::sort(out.begin(), out.end());
  return out;
}

// ---------------------------------------------------------------------------
// staging / temp
// ---------------------------------------------------------------------------
std::string Storage::new_temp_path(const std::string& hint) const {
  return join({"tmp", "stg_" + std::to_string(platform::now_millis()) + "_" + std::to_string(platform::unique_tag()) + "_" + hint});
}

// ---------------------------------------------------------------------------
// reading everything back
// ---------------------------------------------------------------------------
std::string Storage::set_aside(const std::string& path) const {
  const std::string dest = quarantine_name("m_" + base_name(path).substr(0, 120));
  if (!platform::replace_file(path, dest))
    fail(ErrorCode::io_failure, "cannot move the unreadable file '" + path + "' to quarantine");
  return dest;
}

/// Files are found by name when they are written again, so one that an earlier
/// version stored under another name is renamed. False when a file with the present
/// name is there already: that one is newer.
bool Storage::give_present_name(const std::string& path, const std::string& wanted) const {
  if (base_name(path) == base_name(wanted) && base_name(parent_of(path)) == base_name(parent_of(wanted))) return true;
  if (path_exists(wanted)) return false;
  platform::ensure_directory(parent_of(wanted));
  if (!platform::replace_file(path, wanted))
    fail(ErrorCode::io_failure, "cannot rename '" + path + "' to '" + wanted + "'");
  return true;
}

StoredState Storage::scan() {
  StoredState out;
  // Reads one file; what makes no sense is noted and the rest goes on.
  auto take = [&](const std::string& path, auto&& read) {
    try { read(); }
    catch (const Error& e) {
      if (!not_understood(e.code())) throw;
      out.set_aside.push_back(path);
    }
  };
  const std::string base = join({"meta", "artifacts"});
  for (const auto& ns : platform::list_directory(base)) {
    const std::string dir = base + "/" + ns;
    if (!platform::is_directory(dir)) continue;
    each_file(dir, ".mc", [&](const std::string& path, const std::string&) {
      take(path, [&] {
        ArtifactRecord rec = read_record(path);
        if (give_present_name(path, record_file(rec.ns, rec.name))) out.records.push_back(std::move(rec));
        else out.set_aside.push_back(path);
      });
    });
    std::error_code ignored;   // empty once its records moved to the present name
    if (platform::list_directory(dir).empty()) std::filesystem::remove(platform::to_path(dir), ignored);
  }
  each_file(join({"meta", "manifests"}), ".manifest", [&](const std::string& path, const std::string&) {
    take(path, [&] {
      Manifest m = read_manifest(path);
      if (give_present_name(path, manifest_file(m.model.str(), m.revision.str()))) out.manifests.push_back(std::move(m));
      else out.set_aside.push_back(path);
    });
  });
  each_file(join({"meta", "aliases"}), ".alias", [&](const std::string& path, const std::string&) {
    take(path, [&] {
      auto [alias, target] = read_alias(path);
      if (give_present_name(path, alias_file(alias))) out.aliases[alias] = target;
      else out.set_aside.push_back(path);
    });
  });
  return out;
}

StoredState Storage::recover() {
  // 1. Remove stale temp files, only below the directories this cache made.
  auto purge = [](const auto& self, const std::string& dir) -> void {
    for (const auto& name : platform::list_directory(dir)) {
      const std::string path = dir + "/" + name;
      std::error_code ec;
      const auto st = std::filesystem::symlink_status(platform::to_path(path), ec);
      if (std::filesystem::is_directory(st)) self(self, path);
      else if (is_stale_temp(name)) platform::remove_file_if_exists(path);
    }
  };
  for (const char* dir : {"objects", "meta", "quarantine", "tmp"}) purge(purge, join({dir}));

  // 2. The authoritative records say which objects are referenced.
  StoredState out = scan();
  std::set<Digest> referenced;
  for (const auto& rec : out.records)
    for (const auto& g : rec.generations)
      if (g.backing_key) referenced.insert(g.content_digest);

  // 3. Check the objects: corrupt ones go to quarantine and orphans are deleted. When
  // a metadata file makes no sense, an orphan may belong to it and is kept as well.
  std::vector<Digest> objects;
  list_object_digests(objects);
  for (const auto& d : objects) {
    if (referenced.count(d) == 0) {
      if (!out.set_aside.empty()) quarantine_object(d, "its record could not be read");
      else if (remove_object(d)) ++out.orphans_removed;
      continue;
    }
    const ObjectState s = check_object(d);
    if (s == ObjectState::corrupt) {
      quarantine_object(d, "recovery_corruption");
      ++out.corrupt_objects;
    } else if (s == ObjectState::unreadable) {
      out.unreadable.insert(d);
    }
  }

  // 4. Set those files aside, last: when anything above is interrupted, the next
  // recovery finds them again and does not take their objects for plain orphans.
  for (auto& path : out.set_aside) path = set_aside(path);
  return out;
}

}  // namespace model_cache
