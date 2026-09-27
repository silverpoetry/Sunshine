#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace platf::windows {
  enum class file_clipboard_read_result {
    files,
    no_files,
    unavailable,
  };

  enum class user_virtual_clipboard_result {
    not_required,
    success,
    failure,
  };

  file_clipboard_read_result read_file_clipboard_paths_with_helper(
    std::vector<std::filesystem::path> &paths
  );
  user_virtual_clipboard_result set_user_virtual_file_clipboard(
    const std::string &transfer_id,
    std::uint64_t origin_id,
    std::uint64_t item_id
  );
}  // namespace platf::windows
