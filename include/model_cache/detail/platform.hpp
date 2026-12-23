#pragma once
// Model Cache — platform abstraction for durable filesystem persistence.
//
// Everything persists through this layer so there is exactly one place where
// atomic write, fsync (FlushFileBuffers on Windows), path safety, and streaming
// hash are implemented. All functions throw model_cache::Error on failure; they
// never silently fabricate success.
//
// Paths are UTF-8 strings. On Windows a string that is not valid UTF-8 is taken
// to be in the ANSI code page, and paths too long for the classic limit are
// opened in their extended form.

#include "model_cache/digest.hpp"
#include "model_cache/error.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace model_cache {
namespace platform {

/// The path a UTF-8 string names, and the UTF-8 string of a path.
std::filesystem::path to_path(const std::string& path);
std::string from_path(const std::filesystem::path& path);

/// Epoch milliseconds (UTC), for record timestamps.
std::uint64_t now_millis() noexcept;

/// True if a path exists (file or directory).
bool path_exists(const std::string& path) noexcept;

/// True if path is a directory.
bool is_directory(const std::string& path) noexcept;

/// Create a directory and all required parents. No-op if it already exists.
void ensure_directory(const std::string& path);

/// Remove a single file if present. True when no such file is left. `wait` keeps
/// trying for a moment while another program has the file open.
bool remove_file_if_exists(const std::string& path, bool wait = false) noexcept;

/// Recursively remove a directory tree. Does not error if missing.
void remove_directory_recursive(const std::string& path) noexcept;

/// Move a file, replacing the target. Waits a moment for a target that another
/// program has open. False when it could not be moved.
bool replace_file(const std::string& from, const std::string& to) noexcept;

/// Size of a file in bytes; throws ErrorCode::not_found if missing.
std::uint64_t file_size(const std::string& path);

/// Read an entire file into a byte vector (bounded by size). Throws
/// ErrorCode::not_found if missing and ErrorCode::io_failure if unreadable.
std::vector<std::uint8_t> read_file(const std::string& path,
                                    std::size_t max_bytes = std::size_t(-1));

/// Stream hash a file with SHA-256 without loading it fully into memory. A read
/// error throws; it is never taken for the end of the file.
Digest hash_file(const std::string& path);

/// Durable atomic write: temp-file staging + flush + atomic rename/commit.
/// On failure the prior file content is left untouched.
void write_file_atomic(const std::string& path, const void* data, std::size_t bytes);
void write_file_atomic(const std::string& path, const std::vector<std::uint8_t>& data);

/// Best-effort fsync of a file's contents to durable storage.
void fsync_file(const std::string& path);

/// The names of the entries of a directory. Throws if it cannot be listed.
std::vector<std::string> list_directory(const std::string& path);

/// Validate that a relative path does not escape a root (no "..", no absolute
/// path, no drive/ UNC). Uses the platform separator.
bool is_safe_relative_path(std::string_view rel);

/// A number that differs for every call in this process and most likely from
/// those of other processes.
std::uint32_t unique_tag() noexcept;

/// An exclusive lock on a file, held until release() or destruction. It excludes
/// other processes and other FileLock objects in this one.
class FileLock {
 public:
  FileLock() = default;
  ~FileLock() { release(); }
  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

  /// False when somebody else still held the lock after `wait_ms`.
  bool acquire(const std::string& path, std::uint32_t wait_ms);
  void release() noexcept;

 private:
#ifdef _WIN32
  void* handle_ = nullptr;
#else
  int fd_ = -1;
#endif
};

}  // namespace platform
}  // namespace model_cache
