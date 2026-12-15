/**
 * @file file_handler.h
 * @brief Declarations for file handling functions.
 */
#pragma once

// standard includes
#include <string>
#include <string_view>
#include <sys/types.h>

/**
 * @brief Responsible for file handling functions.
 */
namespace file_handler {
  /**
   * @brief Get the parent directory of a file or directory.
   * @param path The path of the file or directory.
   * @return The parent directory.
   * @examples
   * std::string parent_dir = get_parent_directory("path/to/file");
   * @examples_end
   */
  std::string get_parent_directory(const std::string &path);

  /**
   * @brief Make a directory.
   * @param path The path of the directory.
   * @return `true` on success, `false` on failure.
   * @examples
   * bool dir_created = make_directory("path/to/directory");
   * @examples_end
   */
  bool make_directory(const std::string &path);

  /**
   * @brief Read a file to string.
   * @param path The path of the file.
   * @return The contents of the file.
   * @examples
   * std::string contents = read_file("path/to/file");
   * @examples_end
   */
  std::string read_file(const char *path);

  /**
   * @brief Writes a file.
   * @param path The path of the file.
   * @param contents The contents to write.
   * @return ``0`` on success, ``-1`` on failure.
   * @examples
   * int write_status = write_file("path/to/file", "file contents");
   * @examples_end
   */
  int write_file(const char *path, const std::string_view &contents);

  /**
   * @brief Replace a file atomically.
   *
   * The contents are written to a temporary file in the same directory, synced to
   * disk and renamed over the destination, so readers and a crash at any point see
   * either the complete old file or the complete new one.
   * @param path The path of the file.
   * @param contents The contents to write.
   * @param mode Permission bits of the new file (default: owner read/write only).
   * @return `true` on success. On failure the destination is left untouched.
   * @examples
   * bool saved = write_file_atomic("path/to/file", "file contents");
   * @examples_end
   */
  bool write_file_atomic(const std::string &path, std::string_view contents, mode_t mode = 0600);
}  // namespace file_handler
