#include "storage/file.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <utility>

namespace durablekv {

Status errno_status(const std::string& context, int err) {
  std::string msg = context + ": " + std::strerror(err);
  if (err == ENOENT) return Status::NotFound(msg);
  return Status::IOError(msg);
}

File::~File() {
  if (fd_ >= 0) ::close(fd_);
}

File::File(File&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)), path_(std::move(other.path_)) {}

File& File::operator=(File&& other) noexcept {
  if (this != &other) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = std::exchange(other.fd_, -1);
    path_ = std::move(other.path_);
  }
  return *this;
}

Status File::open(const fs::path& path, Mode mode, File* out) {
  int flags = O_CLOEXEC;
  switch (mode) {
    case Mode::kRead: flags |= O_RDONLY; break;
    case Mode::kAppend: flags |= O_WRONLY | O_CREAT | O_APPEND; break;
    case Mode::kTruncate: flags |= O_WRONLY | O_CREAT | O_TRUNC; break;
    case Mode::kReadWrite: flags |= O_RDWR; break;
  }
  int fd;
  do {
    fd = ::open(path.c_str(), flags, 0644);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return errno_status("open " + path.string(), errno);
  *out = File(fd, path);
  return Status::OK();
}

Status File::append(std::string_view data) {
  const char* p = data.data();
  size_t left = data.size();
  while (left > 0) {
    const ssize_t n = ::write(fd_, p, left);
    if (n < 0) {
      if (errno == EINTR) continue;
      return errno_status("write " + path_.string(), errno);
    }
    p += n;
    left -= static_cast<size_t>(n);
  }
  return Status::OK();
}

Status File::read_at(uint64_t offset, size_t n, std::string* out) const {
  out->resize(n);
  size_t done = 0;
  while (done < n) {
    const ssize_t r =
        ::pread(fd_, out->data() + done, n - done, static_cast<off_t>(offset + done));
    if (r < 0) {
      if (errno == EINTR) continue;
      return errno_status("pread " + path_.string(), errno);
    }
    if (r == 0) {
      out->resize(done);
      return Status::Corruption("short read in " + path_.string());
    }
    done += static_cast<size_t>(r);
  }
  return Status::OK();
}

Status File::sync() {
  if (::fdatasync(fd_) != 0) return errno_status("fdatasync " + path_.string(), errno);
  return Status::OK();
}

Status File::sync_all() {
  if (::fsync(fd_) != 0) return errno_status("fsync " + path_.string(), errno);
  return Status::OK();
}

Status File::truncate(uint64_t size) {
  if (::ftruncate(fd_, static_cast<off_t>(size)) != 0) {
    return errno_status("ftruncate " + path_.string(), errno);
  }
  return Status::OK();
}

Status File::size(uint64_t* out) const {
  struct stat st {};
  if (::fstat(fd_, &st) != 0) return errno_status("fstat " + path_.string(), errno);
  *out = static_cast<uint64_t>(st.st_size);
  return Status::OK();
}

Status File::close() {
  if (fd_ < 0) return Status::OK();
  const int fd = std::exchange(fd_, -1);
  // Do not retry close on EINTR: on Linux the descriptor is already released.
  if (::close(fd) != 0 && errno != EINTR) return errno_status("close " + path_.string(), errno);
  return Status::OK();
}

Status sync_dir(const fs::path& dir) {
  const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return errno_status("open dir " + dir.string(), errno);
  Status s;
  if (::fsync(fd) != 0) s = errno_status("fsync dir " + dir.string(), errno);
  ::close(fd);
  return s;
}

Status write_file_atomic(const fs::path& path, std::string_view data) {
  fs::path tmp = path;
  tmp += ".tmp";
  File f;
  Status s = File::open(tmp, File::Mode::kTruncate, &f);
  if (s.ok()) s = f.append(data);
  if (s.ok()) s = f.sync_all();
  if (s.ok()) s = f.close();
  if (s.ok() && ::rename(tmp.c_str(), path.c_str()) != 0) {
    s = errno_status("rename " + tmp.string(), errno);
  }
  if (s.ok()) s = sync_dir(path.parent_path().empty() ? fs::path(".") : path.parent_path());
  if (!s.ok()) ::unlink(tmp.c_str());
  return s;
}

Status read_file(const fs::path& path, std::string* out) {
  File f;
  Status s = File::open(path, File::Mode::kRead, &f);
  uint64_t size = 0;
  if (s.ok()) s = f.size(&size);
  if (s.ok()) s = f.read_at(0, static_cast<size_t>(size), out);
  return s;
}

Status remove_file(const fs::path& path) {
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    return errno_status("unlink " + path.string(), errno);
  }
  return Status::OK();
}

FileLock::~FileLock() {
  if (fd_ >= 0) ::close(fd_);  // closing the fd releases the flock
}

FileLock::FileLock(FileLock&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

FileLock& FileLock::operator=(FileLock&& other) noexcept {
  if (this != &other) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = std::exchange(other.fd_, -1);
  }
  return *this;
}

Status FileLock::acquire(const fs::path& path, FileLock* out) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) return errno_status("open lock " + path.string(), errno);
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int err = errno;
    ::close(fd);
    if (err == EWOULDBLOCK) return Status::Busy("database is locked: " + path.string());
    return errno_status("flock " + path.string(), err);
  }
  FileLock lock;
  lock.fd_ = fd;
  *out = std::move(lock);
  return Status::OK();
}

}  // namespace durablekv
