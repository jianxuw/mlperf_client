// Windows C++17 path contract only; never loads a DLL or needs an EP/model.
#include "../src/CIL/IHV/WindowsML/src/direct_ep_paths.h"
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>

int main() {
  namespace fs = std::filesystem;
  using cil::IHV::infer::ValidateDirectEpPath;
  wchar_t configured_root[32768]{};
  const auto root_length = GetEnvironmentVariableW(
      L"MLPERF_TEST_OUTPUT_ROOT", configured_root, 32768);
  if (!root_length || root_length >= 32768)
    throw std::runtime_error("Set MLPERF_TEST_OUTPUT_ROOT to the task build directory");
  const fs::path base(configured_root);
  if (!base.is_absolute() || !fs::is_directory(base))
    throw std::runtime_error("Contract test root must be an existing absolute task directory");
  for (auto part = base; !part.empty(); part = part.parent_path()) {
    const auto attributes = GetFileAttributesW(part.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
      throw std::runtime_error("Contract test root contains an inaccessible path or reparse point");
    if (part == part.root_path()) break;
  }
  const auto root = base / ("mlperf-direct-path-" + std::to_string(GetCurrentProcessId()) + "-" +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  if (!fs::create_directory(root))
    throw std::runtime_error("Refusing to reuse an existing contract test directory");
  const auto file = root / "fixture.dll";
  std::ofstream(file) << "synthetic path fixture, never loaded";
  if (ValidateDirectEpPath(file) != fs::canonical(file))
    throw std::runtime_error("Valid absolute file path rejected");
  for (const auto& invalid : {fs::path("fixture.dll"), root, root / "missing.dll"}) {
    bool rejected = false;
    try { ValidateDirectEpPath(invalid); } catch (const std::exception&) { rejected = true; }
    if (!rejected) throw std::runtime_error("Unsafe direct path accepted");
  }
  // Recheck the boundary and links before removing just these owned entries.
  // Never recurse or follow a symlink/junction; unexpected entries remain.
  if (ValidateDirectEpPath(file) != fs::canonical(root) / "fixture.dll" ||
      fs::canonical(root).parent_path() != fs::canonical(base))
    throw std::runtime_error("Contract test cleanup boundary changed");
  fs::remove(file);
  fs::remove(root);
  std::cout << "PASS direct path admission; removed owned fixture directory " << root << '\n';
}
