#include "model_cache/detail/platform.hpp"

#include "model_cache/digest.hpp"
#include "model_cache/error.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace model_cache {
namespace platform {

namespace {

// How long an operation goes on trying while another program (a virus scanner, a
// reader) has the file open.
constexpr auto kBusyWait = std::chrono::seconds(2);

#ifdef _WIN32
std::wstring to_wide(const std::string& s) {
  if (s.empty()) return {};
  const int len = static_cast<int>(s.size());
  UINT page = CP_UTF8;
  int n = MultiByteToWideChar(page, MB_ERR_INVALID_CHARS, s.data(), len, nullptr, 0);
  if (n <= 0) {
    page = CP_ACP;
    n = MultiByteToWideChar(page, 0, s.data(), len, nullptr, 0);
  }
  std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
  if (n > 0) MultiByteToWideChar(page, 0, s.data(), len, w.data(), n);
  return w;
}

std::string to_utf8(const std::wstring& w) {
  if (w.empty()) return {};
  const int len = static_cast<int>(w.size());
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), len, nullptr, 0, nullptr, nullptr);
  std::string s(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
  if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), len, s.data(), n, nullptr, nullptr);
  return s;
}

bool busy(DWORD error) {
  return error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION || error == ERROR_ACCESS_DENIED;
}

bool replaceable(const fs::path& target) {
  const DWORD a = GetFileAttributesW(target.c_str());
  return a == INVALID_FILE_ATTRIBUTES || (a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)) == 0;
}
#endif

/// A file open for reading that tells a read error from the end of the file.
class InputFile {
 public:
  explicit InputFile(const std::string& path) : path_(path) {
#ifdef _WIN32
    const fs::path p = to_path(path);
    const auto deadline = std::chrono::steady_clock::now() + kBusyWait;
    for (;;) {
      h_ = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
      if (h_ != INVALID_HANDLE_VALUE) return;
      const DWORD e = GetLastError();
      if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
        fail(ErrorCode::not_found, "no such file '" + path + "'");
      if ((e != ERROR_SHARING_VIOLATION && e != ERROR_LOCK_VIOLATION) ||
          std::chrono::steady_clock::now() >= deadline)
        fail(ErrorCode::io_failure, "cannot open '" + path + "' (error " + std::to_string(e) + ")");
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#else
    do { fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC); } while (fd_ < 0 && errno == EINTR);
    if (fd_ < 0) {
      const int e = errno;
      fail(e == ENOENT || e == ENOTDIR ? ErrorCode::not_found : ErrorCode::io_failure,
           "cannot open '" + path + "' (error " + std::to_string(e) + ")");
    }
#endif
  }
  ~InputFile() {
#ifdef _WIN32
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
#else
    if (fd_ >= 0) ::close(fd_);
#endif
  }
  InputFile(const InputFile&) = delete;
  InputFile& operator=(const InputFile&) = delete;

  std::uint64_t size() const {
#ifdef _WIN32
    LARGE_INTEGER n{};
    if (!GetFileSizeEx(h_, &n)) broken();
    return static_cast<std::uint64_t>(n.QuadPart);
#else
    struct stat st {};
    if (::fstat(fd_, &st) != 0) broken();
    return static_cast<std::uint64_t>(st.st_size);
#endif
  }

  /// The number of bytes read; 0 only at the end of the file.
  std::size_t read(void* out, std::size_t want) {
    want = std::min<std::size_t>(want, 16u * 1024 * 1024);
#ifdef _WIN32
    DWORD got = 0;
    if (!ReadFile(h_, out, static_cast<DWORD>(want), &got, nullptr)) broken();
    return got;
#else
    ssize_t got;
    do { got = ::read(fd_, out, want); } while (got < 0 && errno == EINTR);
    if (got < 0) broken();
    return static_cast<std::size_t>(got);
#endif
  }

 private:
  [[noreturn]] void broken() const { fail(ErrorCode::io_failure, "cannot read '" + path_ + "'"); }

  std::string path_;
#ifdef _WIN32
  HANDLE h_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
};

}  // namespace

fs::path to_path(const std::string& s) {
#ifdef _WIN32
  fs::path p(to_wide(s));
  const std::wstring& w = p.native();
  if (w.rfind(L"\\\\?\\", 0) == 0 || w.rfind(L"\\\\.\\", 0) == 0) return p;
  const std::size_t before = p.is_absolute() ? 0 : GetCurrentDirectoryW(0, nullptr);
  if (w.size() + before < 240) return p;
  std::error_code ec;
  fs::path full = fs::absolute(p, ec).lexically_normal();
  if (ec) return p;
  full.make_preferred();
  const std::wstring& f = full.native();
  if (f.rfind(L"\\\\", 0) == 0) return fs::path(L"\\\\?\\UNC\\" + f.substr(2));
  return fs::path(L"\\\\?\\" + f);
#else
  return fs::path(s);
#endif
}

std::string from_path(const fs::path& p) {
#ifdef _WIN32
  return to_utf8(p.native());
#else
  return p.string();
#endif
}

std::uint64_t now_millis() noexcept {
  using namespace std::chrono;
  return static_cast<std::uint64_t>(
      duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

std::uint32_t unique_tag() noexcept {
  static std::atomic<std::uint32_t> next{0};
#ifdef _WIN32
  const std::uint32_t process = static_cast<std::uint32_t>(GetCurrentProcessId());
#else
  const std::uint32_t process = static_cast<std::uint32_t>(::getpid());
#endif
  return (process * 2654435761u) ^ next.fetch_add(1, std::memory_order_relaxed);
}

bool path_exists(const std::string& p) noexcept {
  try {
    std::error_code ec;
    return fs::exists(to_path(p), ec);
  } catch (...) { return false; }
}

bool is_directory(const std::string& p) noexcept {
  try {
    std::error_code ec;
    return fs::is_directory(to_path(p), ec);
  } catch (...) { return false; }
}

void ensure_directory(const std::string& p) {
  if (p.empty()) fail(ErrorCode::invalid_argument, "ensure_directory: empty path");
  std::error_code ec;
  if (fs::create_directories(to_path(p), ec)) return;
  if (is_directory(p)) return;
  fail(ErrorCode::io_failure, "cannot create the directory '" + p + "' (error " + std::to_string(ec.value()) + ")");
}

bool remove_file_if_exists(const std::string& path, bool wait) noexcept {
  try {
    const fs::path p = to_path(path);
    const auto deadline = std::chrono::steady_clock::now() + kBusyWait;
    for (;;) {
      std::error_code ec;
      fs::remove(p, ec);
      std::error_code gone;
      if (!fs::exists(fs::symlink_status(p, gone))) return true;
      if (!wait || std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  } catch (...) { return false; }
}

void remove_directory_recursive(const std::string& p) noexcept {
  try {
    std::error_code ec;
    const fs::path dir = to_path(p);
    if (fs::exists(dir, ec)) fs::remove_all(dir, ec);
  } catch (...) {}
}

bool replace_file(const std::string& from, const std::string& to) noexcept {
  try {
    const fs::path source = to_path(from), target = to_path(to);
#ifdef _WIN32
    const auto deadline = std::chrono::steady_clock::now() + kBusyWait;
    for (;;) {
      if (MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
      if (!busy(GetLastError()) || !replaceable(target)) return false;
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#else
    if (::rename(source.c_str(), target.c_str()) != 0) return false;
    // The new name is durable only once its directory is.
    const fs::path dir = target.has_parent_path() ? target.parent_path() : fs::path(".");
    const int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { ::fsync(fd); ::close(fd); }
    return true;
#endif
  } catch (...) { return false; }
}

std::uint64_t file_size(const std::string& p) {
  std::error_code ec;
  const auto sz = fs::file_size(to_path(p), ec);
  if (ec) fail(path_exists(p) ? ErrorCode::io_failure : ErrorCode::not_found,
               "cannot tell the size of '" + p + "' (error " + std::to_string(ec.value()) + ")");
  return static_cast<std::uint64_t>(sz);
}

std::vector<std::uint8_t> read_file(const std::string& p, std::size_t max_bytes) {
  InputFile in(p);
  const std::uint64_t size = in.size();
  if (size > max_bytes)
    fail(ErrorCode::capacity_exceeded, "'" + p + "' is larger than the allowed " + std::to_string(max_bytes) + " bytes");
  std::vector<std::uint8_t> buf(static_cast<std::size_t>(size));
  std::size_t off = 0;
  while (off < buf.size()) {
    const std::size_t n = in.read(buf.data() + off, buf.size() - off);
    if (n == 0) fail(ErrorCode::io_failure, "'" + p + "' became shorter while it was read");
    off += n;
  }
  return buf;
}

Digest hash_file(const std::string& p) {
  InputFile in(p);
  DigestHasher h;
  std::vector<std::uint8_t> buf(1 << 20);
  while (const std::size_t n = in.read(buf.data(), buf.size())) h.update(buf.data(), n);
  return h.finish();
}

void write_file_atomic(const std::string& path, const void* data, std::size_t bytes) {
  if (path.empty()) fail(ErrorCode::invalid_argument, "write_file_atomic: empty path");
  // Unique per call within the process and spread across processes. Recovery
  // recognises what an interrupted write leaves behind by this form.
  const std::string tmp = path + ".tmp" + std::to_string(now_millis()) + "." + std::to_string(unique_tag());
  const auto* p = static_cast<const std::uint8_t*>(data);
  bool written = true;
#ifdef _WIN32
  const HANDLE h = CreateFileW(to_path(tmp).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
  if (h == INVALID_HANDLE_VALUE)
    fail(ErrorCode::io_failure, "cannot create a file for '" + path + "' (error " + std::to_string(GetLastError()) + ")");
  for (std::size_t off = 0; written && off < bytes;) {
    const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(bytes - off, 16 * 1024 * 1024));
    DWORD n = 0;
    written = WriteFile(h, p + off, chunk, &n, nullptr) && n == chunk;
    off += chunk;
  }
  if (written && !FlushFileBuffers(h)) written = false;
  if (!CloseHandle(h)) written = false;
#else
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0)
    fail(ErrorCode::io_failure, "cannot create a file for '" + path + "' (error " + std::to_string(errno) + ")");
  for (std::size_t off = 0; written && off < bytes;) {
    const ssize_t n = ::write(fd, p + off, bytes - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) { written = false; break; }
    off += static_cast<std::size_t>(n);
  }
  if (written && ::fsync(fd) != 0) written = false;
  if (::close(fd) != 0) written = false;
#endif
  if (!written) {
    remove_file_if_exists(tmp, true);
    fail(ErrorCode::io_failure, "cannot write '" + path + "'");
  }
  if (!replace_file(tmp, path)) {
    remove_file_if_exists(tmp, true);
    fail(ErrorCode::io_failure, "cannot put the new content of '" + path + "' in place");
  }
}

void write_file_atomic(const std::string& path, const std::vector<std::uint8_t>& data) {
  write_file_atomic(path, data.data(), data.size());
}

void fsync_file(const std::string& path) {
#ifdef _WIN32
  const HANDLE h = CreateFileW(to_path(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    FlushFileBuffers(h);
    CloseHandle(h);
  }
#else
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd >= 0) { ::fsync(fd); ::close(fd); }
#endif
}

std::vector<std::string> list_directory(const std::string& path) {
  std::vector<std::string> out;
  std::error_code ec;
  fs::directory_iterator it(to_path(path), ec);
  for (; !ec && it != fs::directory_iterator(); it.increment(ec)) out.push_back(from_path(it->path().filename()));
  // An incomplete list is never taken for a complete one.
  if (ec) fail(ErrorCode::io_failure, "cannot list '" + path + "' (error " + std::to_string(ec.value()) + ")");
  std::sort(out.begin(), out.end());
  return out;
}

bool is_safe_relative_path(std::string_view rel) {
  if (rel.empty()) return false;
  if (rel[0] == '/' || rel[0] == '\\') return false;
  if (rel.size() >= 2 && rel[1] == ':') return false;
  if (rel.find("..") != std::string_view::npos) return false;
  return rel.find('\0') == std::string_view::npos;
}

bool FileLock::acquire(const std::string& path, std::uint32_t wait_ms) {
  release();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
#ifdef _WIN32
  const fs::path p = to_path(path);
  for (;;) {
    // No sharing: the file is open once or not at all. Windows closes it when
    // the process ends, however it ends.
    const HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) { handle_ = h; return true; }
    const DWORD e = GetLastError();
    if (e != ERROR_SHARING_VIOLATION)
      fail(ErrorCode::io_failure, "cannot open the lock file '" + path + "' (error " + std::to_string(e) + ")");
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
#else
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) fail(ErrorCode::io_failure, "cannot open the lock file '" + path + "' (error " + std::to_string(errno) + ")");
  while (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int e = errno;
    if (e != EWOULDBLOCK && e != EINTR) {
      ::close(fd);
      fail(ErrorCode::io_failure, "cannot lock '" + path + "' (error " + std::to_string(e) + ")");
    }
    if (std::chrono::steady_clock::now() >= deadline) { ::close(fd); return false; }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  fd_ = fd;
  return true;
#endif
}

void FileLock::release() noexcept {
#ifdef _WIN32
  if (handle_) { CloseHandle(static_cast<HANDLE>(handle_)); handle_ = nullptr; }
#else
  if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
#endif
}

}  // namespace platform
}  // namespace model_cache
