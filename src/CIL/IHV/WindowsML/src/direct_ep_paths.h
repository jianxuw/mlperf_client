#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <filesystem>
#include <stdexcept>

namespace cil::IHV::infer {

inline std::filesystem::path ValidateDirectEpPath(
    const std::filesystem::path& requested) {
  namespace fs = std::filesystem;
  if (!requested.is_absolute() || !fs::is_regular_file(requested))
    throw std::runtime_error("MLPERF_EP_LIBRARY_PATH must name an existing absolute DLL path.");
  for (auto part = requested; !part.empty(); part = part.parent_path()) {
    const auto attributes = GetFileAttributesW(part.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
      throw std::runtime_error("MLPERF_EP_LIBRARY_PATH contains an inaccessible path or reparse point.");
    if (part == part.root_path()) break;
  }
  return fs::canonical(requested);
}

}  // namespace cil::IHV::infer
