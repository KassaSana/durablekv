// Thin RAII layer over POSIX file descriptors.
//
// std::ofstream cannot fsync, so durability-critical I/O goes through raw fds. A File
// owns exactly one descriptor, closes it in the destructor, and is move-only.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "durablekv/status.h"

namespace durablekv {

namespace fs = std::filesystem;

class File {
 public:
  enum class Mode {
    kRead,       // O_RDONLY
    kAppend,     // O_WRONLY | O_CREAT | O_APPEND
    kTruncate,   // O_WRONLY | O_CREAT | O_TRUNC
    kReadWrite,  // O_RDWR (existing file)
  };

  File() = default;
  ~File();
  File(File&& other) noexcept;
  File& operator=(File&& other) noexcept;
  File(const File&) = delete;
  File& operator=(const File&) = delete;

  static Status open(const fs::path& path, Mode mode, File* out);

  // Writes all of data, retrying on short writes and EINTR.
  Status append(std::string_view data);

  // Reads exactly n bytes at offset; a short read (EOF) is reported as Corruption.
  Status read_at(uint64_t offset, size_t n, std::string* out) const;

  // fdatasync: flushes data and the metadata needed to read it back (e.g. size).
  Status sync();
  // fsync: flushes data and all metadata.
  Status sync_all();

  Status truncate(uint64_t size);
  Status size(uint64_t* out) const;
  Status close();

  bool is_open() const { return fd_ >= 0; }
  const fs::path& path() const { return path_; }

 private:
  File(int fd, fs::path path) : fd_(fd), path_(std::move(path)) {}

  int fd_ = -1;
  fs::path path_;
};

// fsync on a directory makes the creation, rename or removal of its entries durable.
Status sync_dir(const fs::path& dir);

// Replaces path with data atomically: write path.tmp, fsync it, rename over path, fsync
// the parent directory. Readers see either the old or the new contents, never a mix.
Status write_file_atomic(const fs::path& path, std::string_view data);

Status read_file(const fs::path& path, std::string* out);

Status remove_file(const fs::path& path);

// Holds an exclusive flock(2) on a file for the lifetime of the object. The kernel
// drops the lock when the process dies, so a crashed owner never leaves it stuck.
class FileLock {
 public:
  FileLock() = default;
  ~FileLock();
  FileLock(FileLock&& other) noexcept;
  FileLock& operator=(FileLock&& other) noexcept;
  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

  static Status acquire(const fs::path& path, FileLock* out);

 private:
  int fd_ = -1;
};

Status errno_status(const std::string& context, int err);

}  // namespace durablekv
