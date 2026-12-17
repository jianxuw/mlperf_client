#pragma once
#include <Windows.h>
#include <TlHelp32.h>
#include <bcrypt.h>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace cil::IHV::infer {

// Inspect only this process. Snapshot enumeration does not load modules or
// increase DLL reference counts; reject ambiguous same-basename payloads.
inline std::filesystem::path LoadedAmdGpuRuntimePath() {
  struct Snapshot {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~Snapshot() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
  } snapshot;
  snapshot.handle = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                            GetCurrentProcessId());
  if (snapshot.handle == INVALID_HANDLE_VALUE)
    throw std::runtime_error("Cannot snapshot the loaded AMDGPU runtime modules");
  MODULEENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (!Module32FirstW(snapshot.handle, &entry))
    throw std::runtime_error("Cannot enumerate the loaded AMDGPU runtime modules");
  std::filesystem::path result;
  unsigned matches = 0;
  do {
    if (_wcsicmp(entry.szModule, L"amdgpu-ep.dll") != 0) continue;
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(entry.hModule, path.data(),
                                          static_cast<DWORD>(path.size()));
    if (!length || length >= path.size())
      throw std::runtime_error("Cannot resolve the loaded AMDGPU module path");
    result = std::filesystem::path(std::wstring(path.data(), length));
    ++matches;
  } while (Module32NextW(snapshot.handle, &entry));
  if (GetLastError() != ERROR_NO_MORE_FILES)
    throw std::runtime_error("Loaded AMDGPU module enumeration was incomplete");
  if (matches != 1 || !result.is_absolute())
    throw std::runtime_error("Expected exactly one loaded absolute AMDGPU EP module");
  return result;
}

inline std::string HashOgaRuntime(const std::filesystem::path& path) {
  struct HashHandles {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<unsigned char> object;
    ~HashHandles() {
      if (hash) BCryptDestroyHash(hash);
      if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    }
  } handles;
  const auto check = [](NTSTATUS status) {
    if (status < 0) throw std::runtime_error("Cannot compute OGA module SHA256");
  };
  check(BCryptOpenAlgorithmProvider(&handles.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0));
  DWORD object_size = 0, received = 0;
  check(BCryptGetProperty(handles.algorithm, BCRYPT_OBJECT_LENGTH,
                         reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size), &received, 0));
  handles.object.resize(object_size);
  check(BCryptCreateHash(handles.algorithm, &handles.hash, handles.object.data(), object_size, nullptr, 0, 0));
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("Cannot open loaded OGA module for SHA256 verification");
  std::array<char, 65536> buffer;
  while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
    check(BCryptHashData(handles.hash, reinterpret_cast<PUCHAR>(buffer.data()),
                         static_cast<ULONG>(input.gcount()), 0));
  }
  if (!input.eof()) throw std::runtime_error("Cannot finish reading loaded OGA module");
  std::array<unsigned char, 32> digest;
  check(BCryptFinishHash(handles.hash, digest.data(), static_cast<ULONG>(digest.size()), 0));
  std::ostringstream output;
  output << std::hex << std::setfill('0');
  for (unsigned char byte : digest) output << std::setw(2) << static_cast<unsigned int>(byte);
  return output.str();
}

}  // namespace cil::IHV::infer
