#pragma once

#include <filesystem>

namespace cil::infer {

inline std::filesystem::path ResolveLlmModelAnchor(std::filesystem::path path) {
  if (std::filesystem::is_directory(path)) return path / "genai_config.json";
  return path;
}

inline std::filesystem::path ResolveLlmTokenizerDirectory(
    const std::filesystem::path& path) {
  return std::filesystem::is_directory(path) ? path : path.parent_path();
}

}  // namespace cil::infer
