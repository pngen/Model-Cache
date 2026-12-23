#pragma once
// Model Cache — durable storage engine.
//
// Storage owns the cache root layout and provides two responsibilities:
//   * content-addressable byte storage (dedup by SHA-256), and
//   * persisted metadata files (artifact records, manifest blobs, aliases).
//
// All file writes are atomic (temp + fsync + rename). Recovery removes stale
// temp files, detects and re-quarantines corrupted backing objects, and sets
// metadata files that cannot be read aside in quarantine/ instead of refusing
// to open the cache.
//
// One Storage at a time works on a root: lock_root() excludes other processes
// and other caches in this one.

#include "model_cache/config.hpp"
#include "model_cache/detail/platform.hpp"
#include "model_cache/record.hpp"

#include <cstdint>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace model_cache {

/// What a look at the bytes of a backing object found.
enum class ObjectState {
  intact,      // the bytes hash to the digest
  corrupt,     // they do not
  missing,     // there is no such object
  unreadable,  // the file is there and could not be read just now
};

/// Everything the metadata files of a root say.
struct StoredState {
  std::vector<ArtifactRecord> records;
  std::vector<Manifest> manifests;
  std::map<std::string, std::string> aliases;
  std::vector<std::string> set_aside;   // files that could not be understood
  std::set<Digest> unreadable;          // referenced objects recovery could not check
  std::uint64_t corrupt_objects = 0;    // objects recovery moved to quarantine
  std::uint64_t orphans_removed = 0;
};

class Storage {
 public:
  Storage(std::string root, Config config);
  ~Storage();

  Storage(const Storage&) = delete;
  Storage& operator=(const Storage&) = delete;

  const std::string& root() const noexcept { return root_; }
  const Config& config() const noexcept { return config_; }

  /// Take the root for this object alone. Throws concurrent_modification when it
  /// is still in use after `wait_ms`.
  void lock_root(std::uint32_t wait_ms);
  void unlock_root() noexcept;

  // --- content-addressable byte store -------------------------------------
  bool object_exists(const Digest& d) const noexcept;
  std::string object_path(const Digest& d) const;
  std::string object_meta_path(const Digest& d) const;
  /// Write a backing object at its digest path, deduping (verify-before-reuse).
  /// Returns true if new, false if it already existed and matched.
  bool write_object(const Digest& d, const void* data, std::size_t bytes);
  std::uint64_t object_size(const Digest& d) const;
  /// Streaming re-hash of an object.
  ObjectState check_object(const Digest& d) const;
  /// True iff the object exists and matches its digest. Throws when it cannot be read.
  bool verify_object(const Digest& d) const;
  /// True when the object is gone.
  bool remove_object(const Digest& d) noexcept;
  /// Move a backing object into quarantine (keeps bytes and reason for diagnosis).
  void quarantine_object(const Digest& d, const std::string& reason);
  void list_object_digests(std::vector<Digest>& out) const;

  // --- metadata files ------------------------------------------------------
  std::string record_file(const std::string& ns, const std::string& name) const;
  std::optional<ArtifactRecord> load_record(const std::string& ns,
                                            const std::string& name) const;
  void save_record(const ArtifactRecord& rec) const;
  void remove_record(const std::string& ns, const std::string& name) const;
  std::vector<std::string> list_record_keys() const;

  std::string manifest_file(const std::string& model, const std::string& revision) const;
  std::optional<Manifest> load_manifest(const std::string& model,
                                        const std::string& revision) const;
  void save_manifest(const Manifest& m) const;
  void remove_manifest(const std::string& model, const std::string& revision) const;
  std::vector<std::string> list_manifest_keys() const;

  // aliases: name -> target canonical id (text file).
  std::string alias_file(const std::string& alias) const;
  std::optional<std::string> load_alias(const std::string& alias) const;
  void save_alias(const std::string& alias, const std::string& target) const;
  void remove_alias(const std::string& alias) const;
  std::vector<std::string> list_aliases() const;

  // --- staging / temp -------------------------------------------------------
  std::string new_temp_path(const std::string& hint) const;

  // --- reading everything back ----------------------------------------------
  /// Read all metadata. A file that cannot be understood is left out and listed in
  /// set_aside; one that cannot be read, or that a newer version wrote, throws. Files
  /// stored under a name an earlier version used get their present name.
  StoredState scan();
  /// Clean up what an interrupted run left behind, scan(), check every object, and
  /// move the files that cannot be understood to quarantine/.
  StoredState recover();

 private:
  void ensure_layout();
  std::string join(std::initializer_list<std::string> parts) const;
  void check_path_length(const std::string& path) const;
  canon::Limits reader_limits() const;
  ArtifactRecord read_record(const std::string& path) const;
  Manifest read_manifest(const std::string& path) const;
  std::pair<std::string, std::string> read_alias(const std::string& path) const;
  std::string quarantine_name(const std::string& prefix) const;
  std::string set_aside(const std::string& path) const;
  bool give_present_name(const std::string& path, const std::string& wanted) const;
  template <typename Fn>
  void each_file(const std::string& dir, const std::string& suffix, Fn&& fn) const;

  std::string root_;
  Config config_;
  platform::FileLock lock_;
};

}  // namespace model_cache
