// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "file_io.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <system_error>

#if defined(_WIN32)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
  #include <io.h>
#else
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

namespace hgm {
namespace {

#if defined(_WIN32)
std::FILE* open_binary(const std::filesystem::path& path, const wchar_t* mode) {
  // Another program (a backup, a scanner) can hold the file for a moment in a
  // way that shuts others out; wait for it like atomic_replace does.
  for (int attempt = 0;; ++attempt) {
    std::FILE* file = ::_wfopen(path.c_str(), mode);
    if (file != nullptr) return file;
    const unsigned long code = _doserrno;
    if ((code != ERROR_SHARING_VIOLATION && code != ERROR_LOCK_VIOLATION) || attempt >= 100) {
      return nullptr;
    }
    ::Sleep(20);
  }
}
#else
std::FILE* open_binary(const std::filesystem::path& path, const char* mode) {
  return std::fopen(path.c_str(), mode);
}
#endif

}  // namespace

Status ensure_directory(const std::filesystem::path& directory) {
  std::error_code error;
  if (std::filesystem::exists(directory, error)) {
    if (std::filesystem::is_directory(directory, error)) return Status::success();
    return Status::failure(ErrorCode::PersistenceIoError, "path exists and is not a directory");
  }
  if (!std::filesystem::create_directories(directory, error) && error) {
    return Status::failure(ErrorCode::PersistenceIoError,
                           "could not create directory: " + error.message());
  }
  return Status::success();
}

Result<bool> file_exists(const std::filesystem::path& path) {
#if defined(_WIN32)
  if (::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
  const DWORD code = ::GetLastError();
  if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return false;
#else
  struct stat info {};
  if (::stat(path.c_str(), &info) == 0) return true;
  if (errno == ENOENT) return false;
#endif
  return Status::failure(ErrorCode::PersistenceIoError, "durable file cannot be examined");
}

Result<std::uint64_t> file_size(const std::filesystem::path& path) {
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error) {
    return Status::failure(ErrorCode::PersistenceIoError, "could not read the size of a durable file");
  }
  return static_cast<std::uint64_t>(size);
}

Status write_file_all(const std::filesystem::path& path, std::span<const std::byte> bytes) {
#if defined(_WIN32)
  std::FILE* file = open_binary(path, L"wb");
#else
  std::FILE* file = open_binary(path, "wb");
#endif
  if (file == nullptr) {
    return Status::failure(ErrorCode::PersistenceIoError, "could not open file for writing");
  }
  if (!bytes.empty()) {
    const std::size_t written = std::fwrite(bytes.data(), 1, bytes.size(), file);
    if (written != bytes.size()) {
      std::fclose(file);
      return Status::failure(ErrorCode::PersistenceIoError, "short write");
    }
  }
  if (std::fflush(file) != 0) {
    std::fclose(file);
    return Status::failure(ErrorCode::PersistenceIoError, "flush failed");
  }
#if defined(_WIN32)
  const int descriptor = ::_fileno(file);
  const int barrier = descriptor >= 0 ? ::_commit(descriptor) : -1;
#else
  const int descriptor = ::fileno(file);
  const int barrier = descriptor >= 0 ? ::fsync(descriptor) : -1;
#endif
  if (barrier != 0) {
    std::fclose(file);
    return Status::failure(ErrorCode::PersistenceIoError, "durability barrier failed");
  }
  if (std::fclose(file) != 0) {
    return Status::failure(ErrorCode::PersistenceIoError, "close failed");
  }
  return Status::success();
}

Status append_file_all(const std::filesystem::path& path, std::span<const std::byte> bytes) {
#if defined(_WIN32)
  std::FILE* file = open_binary(path, L"ab");
#else
  std::FILE* file = open_binary(path, "ab");
#endif
  if (file == nullptr) {
    return Status::failure(ErrorCode::PersistenceIoError, "could not open file for appending");
  }
  if (!bytes.empty()) {
    const std::size_t written = std::fwrite(bytes.data(), 1, bytes.size(), file);
    if (written != bytes.size()) {
      std::fclose(file);
      return Status::failure(ErrorCode::PersistenceIoError, "short append");
    }
  }
  if (std::fflush(file) != 0) {
    std::fclose(file);
    return Status::failure(ErrorCode::PersistenceIoError, "flush failed");
  }
  if (std::fclose(file) != 0) {
    return Status::failure(ErrorCode::PersistenceIoError, "close failed");
  }
  return Status::success();
}

Status sync_directory(const std::filesystem::path& directory) {
#if defined(_WIN32)
  static_cast<void>(directory);
#else
  const int descriptor = ::open(directory.empty() ? "." : directory.c_str(), O_RDONLY);
  const int result = descriptor >= 0 ? ::fsync(descriptor) : -1;
  if (descriptor >= 0) static_cast<void>(::close(descriptor));
  if (result != 0) {
    return Status::failure(ErrorCode::PersistenceIoError, "durability barrier of the directory failed");
  }
#endif
  return Status::success();
}

Status fsync_file(const std::filesystem::path& path) {
#if defined(_WIN32)
  std::FILE* file = open_binary(path, L"rb+");
#else
  std::FILE* file = open_binary(path, "rb+");
#endif
  if (file == nullptr) {
    return Status::failure(ErrorCode::PersistenceIoError, "could not open file for the durability barrier");
  }
#if defined(_WIN32)
  const int descriptor = ::_fileno(file);
  const int result = descriptor >= 0 ? ::_commit(descriptor) : -1;
#else
  const int descriptor = ::fileno(file);
  const int result = descriptor >= 0 ? ::fsync(descriptor) : -1;
#endif
  std::fclose(file);
  if (result != 0) {
    return Status::failure(ErrorCode::PersistenceIoError, "durability barrier failed");
  }
  return Status::success();
}

Status atomic_replace(const std::filesystem::path& from, const std::filesystem::path& to) {
#if defined(_WIN32)
  // While a reader has the destination open (an inspection, an antivirus or
  // indexing scan) the replacement fails until the reader closes the file, so
  // it is retried for a bounded time (about 2 s) instead of failing the write.
  // A directory in the way is not transient and fails at once.
  for (int attempt = 0;; ++attempt) {
    if (::MoveFileExW(from.c_str(), to.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
      break;
    }
    const DWORD code = ::GetLastError();
    const DWORD attributes = ::GetFileAttributesW(to.c_str());
    const bool directory =
        attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool transient = (code == ERROR_ACCESS_DENIED || code == ERROR_SHARING_VIOLATION ||
                            code == ERROR_LOCK_VIOLATION) &&
                           !directory;
    if (!transient || attempt >= 100) {
      return Status::failure(ErrorCode::PersistenceIoError, "atomic replace failed");
    }
    ::Sleep(20);
  }
#else
  if (::rename(from.c_str(), to.c_str()) != 0) {
    return Status::failure(ErrorCode::PersistenceIoError, "atomic replace failed");
  }
#endif
  // Durability of the rename itself.
  return sync_directory(to.parent_path());
}

Result<std::vector<std::byte>> read_file_all(const std::filesystem::path& path, std::uint64_t max_bytes) {
  const Result<std::uint64_t> measured = hgm::file_size(path);
  if (!measured.ok()) return measured.status();
  const std::uint64_t size = measured.value();
  if (size > max_bytes) {
    return Status::failure(ErrorCode::DurableGrowthExceeded, "durable file exceeds the configured bound");
  }
#if defined(_WIN32)
  std::FILE* file = open_binary(path, L"rb");
#else
  std::FILE* file = open_binary(path, "rb");
#endif
  if (file == nullptr) {
    return Status::failure(ErrorCode::PersistenceIoError, "could not open file for reading");
  }
  std::vector<std::byte> bytes(static_cast<std::size_t>(size));
  if (size > 0) {
    const std::size_t read = std::fread(bytes.data(), 1, bytes.size(), file);
    if (read != bytes.size()) {
      const bool unreadable = std::ferror(file) != 0;
      std::fclose(file);
      if (unreadable) return Status::failure(ErrorCode::PersistenceIoError, "could not read durable file");
      return Status::failure(ErrorCode::PersistenceTruncated, "short read");
    }
  }
  std::fclose(file);
  return bytes;
}

Status truncate_file(const std::filesystem::path& path, std::uint64_t size) {
  std::error_code error;
  std::filesystem::resize_file(path, static_cast<std::uintmax_t>(size), error);
  if (error) {
    return Status::failure(ErrorCode::PersistenceIoError, "could not truncate file");
  }
  return Status::success();
}

Status remove_file(const std::filesystem::path& path) {
  std::error_code error;
  static_cast<void>(std::filesystem::remove(path, error));
  if (error) {
    return Status::failure(ErrorCode::PersistenceIoError, "could not remove file");
  }
  return Status::success();
}

}  // namespace hgm
