#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace kiseki::core {

// Write a private temporary file in the target directory, then publish it
// in one rename. Never follow a symlink at the destination.
bool write_file_atomically(const std::filesystem::path& target, std::string_view payload, std::string& error);

}
