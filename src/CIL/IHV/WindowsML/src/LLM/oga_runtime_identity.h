#pragma once
#include <Windows.h>
#include <bcrypt.h>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace cil::IHV::infer {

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
