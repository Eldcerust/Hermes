/**
 * @file file_handler.cpp
 * @brief Definitions for file handling functions.
 */

// standard includes
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>

// platform includes
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// local includes
#include "file_handler.h"
#include "logging.h"

namespace file_handler {
  std::string get_parent_directory(const std::string &path) {
    // remove any trailing path separators
    std::string trimmed_path = path;
    while (!trimmed_path.empty() && trimmed_path.back() == '/') {
      trimmed_path.pop_back();
    }

    std::filesystem::path p(trimmed_path);
    return p.parent_path().string();
  }

  bool make_directory(const std::string &path) {
    // first, check if the directory already exists
    if (std::filesystem::exists(path)) {
      return true;
    }

    return std::filesystem::create_directories(path);
  }

  std::string read_file(const char *path) {
    if (!std::filesystem::exists(path)) {
      BOOST_LOG(debug) << "Missing file: " << path;
      return {};
    }

    std::ifstream in(path);
    return std::string {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
  }

  int write_file(const char *path, const std::string_view &contents) {
    std::ofstream out(path);

    if (!out.is_open()) {
      return -1;
    }

    out << contents;

    return 0;
  }

  bool write_file_atomic(const std::string &path, std::string_view contents, mode_t mode) {
    const std::filesystem::path destination {path};
    auto directory = destination.parent_path();
    if (directory.empty()) {
      directory = ".";
    }

    // mkostemp creates the file with mode 0600, so the contents are never readable by
    // others, even before the final permissions are applied. O_CLOEXEC keeps the
    // descriptor out of applications launched meanwhile.
    std::string temporary = (directory / ("." + destination.filename().string() + ".XXXXXX")).string();
    int fd = ::mkostemp(temporary.data(), O_CLOEXEC);
    if (fd < 0) {
      BOOST_LOG(error) << "Couldn't create a temporary file for " << path << ": " << std::strerror(errno);
      return false;
    }

    const auto fail = [&](const char *step) {
      const int err = errno;
      if (fd >= 0) {
        ::close(fd);
      }
      ::unlink(temporary.c_str());
      BOOST_LOG(error) << "Couldn't " << step << ' ' << path << ": " << std::strerror(err);
      return false;
    };

    if (::fchmod(fd, mode) != 0) {
      return fail("set permissions of");
    }

    const char *data = contents.data();
    std::size_t remaining = contents.size();
    while (remaining > 0) {
      const auto written = ::write(fd, data, remaining);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        return fail("write");
      }
      data += written;
      remaining -= static_cast<std::size_t>(written);
    }

    if (::fsync(fd) != 0) {
      return fail("sync");
    }

    const int closed = ::close(fd);
    fd = -1;
    if (closed != 0) {
      return fail("finish writing");
    }

    if (::rename(temporary.c_str(), path.c_str()) != 0) {
      return fail("replace");
    }

    // Persist the rename itself. The new contents are already in place at this point,
    // so a failure here is reported but doesn't undo the write.
    const int dir_fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0 || ::fsync(dir_fd) != 0) {
      BOOST_LOG(warning) << "Couldn't sync the directory of " << path << ": " << std::strerror(errno);
    }
    if (dir_fd >= 0) {
      ::close(dir_fd);
    }

    return true;
  }
}  // namespace file_handler
