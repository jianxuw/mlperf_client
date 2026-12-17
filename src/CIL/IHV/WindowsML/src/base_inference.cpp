#include "base_inference.h"
#include "vendor_id.h"
#include "direct_ep_paths.h"

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Management.Deployment.h>
#include <winrt/Windows.Networking.Connectivity.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include "ep_selection.h"
#include "ort_genai_c.h"
#include "winrt/Microsoft.Windows.AI.MachineLearning.h"

#define NOMINMAX
// clang-format off
#include <windows.h>
// clang-format on

#define SHOW_DEBUG_ENUMERATION 0

namespace fs = std::filesystem;
namespace winml = winrt::Microsoft::Windows::AI::MachineLearning;
namespace connectivity = winrt::Windows::Networking::Connectivity;

static std::string LowerCase(const std::string& input) {
  std::string out;
  std::transform(input.begin(), input.end(), std::back_inserter(out),
                 [](unsigned char c) { return std::tolower(c); });
  return out;
}

static bool HasInternetAccess() noexcept {
  try {
    const auto profile =
        connectivity::NetworkInformation::GetInternetConnectionProfile();
    return profile &&
           profile.GetNetworkConnectivityLevel() ==
               connectivity::NetworkConnectivityLevel::InternetAccess;
  } catch (...) {
    return true;
  }
}

static std::string ConvertWideToUtf8(const std::wstring& wstr) {
  int count = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), wstr.length(), NULL,
                                  0, NULL, NULL);
  std::string str(count, 0);
  WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, &str[0], count, NULL, NULL);
  return str;
}


void LogInstalledWinMLEPVersions(cil::Logger& logger_cb) {
  static const auto runHiddenCommandCapture =
      [](const std::string& cmd, std::string& stdout_text) -> DWORD {
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
      return (DWORD)-1;
    }
    if (!SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0)) {
      CloseHandle(read_pipe);
      CloseHandle(write_pipe);
      return (DWORD)-1;
    }

    STARTUPINFOA si = {sizeof(si)};
    PROCESS_INFORMATION pi{};
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;

    std::string cmd_copy = "cmd.exe /C " + cmd;

    BOOL success = CreateProcessA(nullptr, &cmd_copy[0], nullptr, nullptr, TRUE,
                                  CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);

    CloseHandle(write_pipe);

    if (!success) {
      CloseHandle(read_pipe);
      return (DWORD)-1;
    }

    std::string buffer;
    char chunk[4096];
    DWORD bytes_read = 0;
    while (ReadFile(read_pipe, chunk, sizeof(chunk), &bytes_read, nullptr) &&
           bytes_read) {
      buffer.append(chunk, chunk + bytes_read);
    }
    CloseHandle(read_pipe);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    size_t l = 0;
    size_t r = buffer.size();
    auto is_ws = [&](char c) {
      return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\0';
    };
    while (l < r && is_ws(buffer[l])) ++l;
    while (r > l && is_ws(buffer[r - 1])) --r;
    stdout_text.assign(buffer.data() + l, r - l);

    return exitCode;
  };

  std::string cmd =
      std::string("powershell.exe -ExecutionPolicy Bypass -NoProfile ") +
      "-Command \"$ErrorActionPreference='SilentlyContinue'; "
      "$isAdmin = ([Security.Principal.WindowsPrincipal] "
      "[Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security."
      "Principal.WindowsBuiltInRole]::Administrator); "
      "$pkgs = if ($isAdmin) { Get-AppxPackage -AllUsers } else { "
      "Get-AppxPackage }; "
      "$pkgs = $pkgs | Where-Object { $_.Name -like "
      "'MicrosoftCorporationII.WinML.*' -or $_.Name -like 'Microsoft.WinML.*' "
      "} | Sort-Object Name; "
      "foreach($p in $pkgs){ Write-Output ($p.Name + '|' + $p.Version) }\"";

  std::string out;
  runHiddenCommandCapture(cmd, out);

  if (out.empty()) {
    logger_cb(cil::LogLevel::kWarning,
              "No WindowsML EP MSIX packages detected via Get-AppxPackage.");
    return;
  }

  size_t start = 0;
  while (start < out.size()) {
    size_t end = out.find_first_of("\r\n", start);
    if (end == std::string::npos) end = out.size();
    if (end > start) {
      std::string line = out.substr(start, end - start);

      size_t i = 0, j = line.size();
      auto is_ws2 = [&](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\0';
      };
      while (i < j && is_ws2(line[i])) ++i;
      while (j > i && is_ws2(line[j - 1])) --j;
      if (j > i) {
        std::string trimmed = line.substr(i, j - i);
        auto bar = trimmed.find('|');
        if (bar != std::string::npos) {
          std::string name = trimmed.substr(0, bar);
          std::string version = trimmed.substr(bar + 1);
          logger_cb(cil::LogLevel::kInfo,
                    std::string("WindowsML EP package: ") + name +
                        ", version=" + version);
        } else {
          logger_cb(cil::LogLevel::kInfo,
                    std::string("WindowsML EP package: ") + trimmed);
        }
      }
    }
    start = end + 1;
    if (start < out.size() && (out[start] == '\n' || out[start] == '\r'))
      ++start;
  }
}

using cil::IHV::WindowsMLProviderCandidate;
using cil::IHV::WindowsMLProviderMap;

static std::vector<WindowsMLProviderCandidate> ReadProviderManifest(
    const winrt::Windows::ApplicationModel::Package& package,
    const std::string& requested) {
  const auto identity = package.Id();
  using Architecture = winrt::Windows::System::ProcessorArchitecture;
#if defined(_M_ARM64)
  constexpr auto architecture = Architecture::Arm64;
#else
  constexpr auto architecture = Architecture::X64;
#endif
  if (identity.Architecture() != architecture &&
      identity.Architecture() != Architecture::Neutral) {
    return {};
  }

  const fs::path root(package.InstalledLocation().Path().c_str());
  const auto manifest_file =
      winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(
          (root / L"AppxManifest.xml").wstring())
          .get();
  winrt::Windows::Data::Xml::Dom::XmlLoadSettings settings;
  settings.ProhibitDtd(true);
  settings.ResolveExternals(false);
  const auto document =
      winrt::Windows::Data::Xml::Dom::XmlDocument::LoadFromFileAsync(
          manifest_file, settings)
          .get();
  const auto extensions =
      document.SelectNodes(L"//*[local-name()='PackageExtension']");
  const auto version = identity.Version();
  const uint64_t number = (uint64_t{version.Major} << 48) |
                          (uint64_t{version.Minor} << 32) |
                          (uint64_t{version.Build} << 16) | version.Revision;
  std::vector<WindowsMLProviderCandidate> candidates;
  for (const auto& extension : extensions) {
    const auto provider_name = extension.SelectSingleNode(
        L"*[local-name()='Properties']/*[local-name()='ProviderName']");
    const auto provider_path = extension.SelectSingleNode(
        L"*[local-name()='Properties']/*[local-name()='ProviderPath']");
    const auto public_folder =
        extension.Attributes().GetNamedItem(L"PublicFolder");
    const auto contract = extension.Attributes().GetNamedItem(L"Name");
    if (!provider_name || !provider_path || !public_folder || !contract) {
      continue;
    }
    WindowsMLProviderCandidate candidate{provider_name.InnerText().c_str(),
                                         {},
                                         winrt::to_string(identity.FullName()),
                                         number,
                                         contract.InnerText().c_str()};
    if (!cil::IHV::MatchesRequestedWindowsMLProvider(candidate.name,
                              requested) ||
        !cil::IHV::IsCompatibleWindowsMLProvider(candidate)) {
      continue;
    }
    candidate.library = (root / public_folder.InnerText().c_str() /
                         provider_path.InnerText().c_str())
                            .lexically_normal();
    const auto relative = candidate.library.lexically_relative(root);
    if (relative.empty() || relative.is_absolute() ||
        *relative.begin() == L"..") {
      throw std::runtime_error("Installed EP path escapes its package");
    }
    candidates.push_back(std::move(candidate));
  }
  return candidates;
}

static std::vector<WindowsMLProviderCandidate> DiscoverInstalledProviders(
    const std::string& requested, cil::Logger& logger) {
  std::vector<WindowsMLProviderCandidate> candidates;
  winrt::Windows::Management::Deployment::PackageManager packages;
  for (const auto& package : packages.FindPackagesForUser(L"")) {
    const auto identity = package.Id();
    const auto package_name = winrt::to_string(identity.Name());
    if (!package_name.starts_with("Microsoft.WinML.") &&
        !package_name.starts_with("MicrosoftCorporationII.WinML.")) {
      continue;
    }
    try {
      auto installed = ReadProviderManifest(package, requested);
      candidates.insert(candidates.end(), installed.begin(), installed.end());
    } catch (const winrt::hresult_error& error) {
      logger(cil::LogLevel::kWarning, "Cannot inspect installed EP package " +
                                          package_name + ": " +
                                          winrt::to_string(error.message()));
    }
  }
  return candidates;
}

static std::vector<WindowsMLProviderCandidate> RefreshCatalogProvidersImpl(
    const std::string& requested, cil::Logger& logger) {
  std::vector<WindowsMLProviderCandidate> candidates;
  if (requested == "directml" || requested == "cpu") return candidates;
  const auto catalog = winml::ExecutionProviderCatalog::GetDefault();
  const auto providers = catalog.FindAllProviders();
  const bool has_ryzenai_catalog_provider =
      std::any_of(providers.begin(), providers.end(), [](const auto& provider) {
        return provider.Name() == cil::IHV::ryzenai::kProviderName;
      });
  const bool has_amdgpu_catalog_provider = std::any_of(
      providers.begin(), providers.end(), [](const auto& provider) {
        return provider.Name() == cil::IHV::amdgpu::kProviderName;
      });
  winrt::Windows::Management::Deployment::PackageManager packages;
  bool matched_provider = false;
  for (const auto& provider : providers) {
    const std::wstring name(provider.Name().c_str());
    const bool ryzenai_acquisition =
        cil::IHV::ryzenai::IsAcquisitionOnlyProvider(
            name, requested, has_ryzenai_catalog_provider);
    const bool amdgpu_acquisition =
        cil::IHV::amdgpu::IsAcquisitionOnlyProvider(
            name, requested, has_amdgpu_catalog_provider);
    const bool acquisition_only = ryzenai_acquisition || amdgpu_acquisition;
    if (!acquisition_only &&
        !cil::IHV::MatchesRequestedWindowsMLProvider(name, requested)) {
      continue;
    }
    matched_provider = true;
    logger(cil::LogLevel::kInfo,
           std::string(
               ryzenai_acquisition
                   ? "Preparing AMD package for RyzenAI with EnsureReadyAsync "
                     "(acquisition only): "
                   : amdgpu_acquisition
                       ? "Preparing AMD GPU package with EnsureReadyAsync "
                         "(MIGraphX acquisition only): "
                       : "Preparing catalog EP with EnsureReadyAsync: ") +
               winrt::to_string(name));
    try {
      const auto result = provider.EnsureReadyAsync().get();
      if (result.Status() !=
              winml::ExecutionProviderReadyResultState::Success ||
          provider.ReadyState() != winml::ExecutionProviderReadyState::Ready) {
        const auto extended_error = result.ExtendedError();
        std::ostringstream message;
        message << "Catalog EP acquisition failed: "
                << winrt::to_string(result.DiagnosticText())
                << " (extended error=0x" << std::hex << std::uppercase
                << std::setw(8) << std::setfill('0')
                << static_cast<uint32_t>(extended_error.value) << ')';
        if (cil::IHV::ShouldFallbackFromCatalogReadyFailure(
                HasInternetAccess(), extended_error.value)) {
          throw cil::IHV::WindowsMLCatalogUnavailableError(message.str());
        }
        throw std::runtime_error(message.str());
      }
    } catch (const winrt::hresult_error& error) {
      throw cil::IHV::WindowsMLCatalogUnavailableError(
          "WindowsML catalog call failed while preparing " +
          winrt::to_string(name) + ": " + winrt::to_string(error.message()));
    }
    if (acquisition_only) {
      if (ryzenai_acquisition) {
        logger(cil::LogLevel::kInfo,
               "AMD package prepared; VitisAI will not be registered. "
               "Rescanning installed packages for RyzenAILight.");
      } else {
        logger(cil::LogLevel::kInfo,
               "AMD GPU package prepared; MIGraphX will not be registered. "
               "Rescanning installed packages for AMDGPU.");
      }
      continue;
    }
    try {
      const auto identity = provider.PackageId();
      const fs::path library(provider.LibraryPath().c_str());
      if (!identity || library.empty()) continue;
      logger(cil::LogLevel::kInfo,
             "Catalog EP candidate: " + winrt::to_string(name) + " from " +
                 winrt::to_string(identity.FullName()) + " at " +
                 winrt::to_string(library.wstring()));
      const auto package =
          packages.FindPackageForUser(L"", identity.FullName());
      if (!package) continue;
      for (auto& candidate : ReadProviderManifest(package, requested)) {
        if (candidate.name == name &&
            fs::equivalent(candidate.library, library)) {
          candidates.push_back(std::move(candidate));
        }
      }
    } catch (const winrt::hresult_error& error) {
      throw std::runtime_error(
          "Catalog EP candidate unavailable for " + winrt::to_string(name) +
          ": " + winrt::to_string(error.message()) +
          "; set WindowsML skip_catalog=true to use installed packages "
          "without acquisition");
    } catch (const std::exception& error) {
      throw std::runtime_error(
          "Catalog EP candidate unavailable for " + winrt::to_string(name) +
          ": " + error.what() +
          "; set WindowsML skip_catalog=true to use installed packages "
          "without acquisition");
    }
  }
  if (!requested.empty() && !matched_provider) {
    throw std::runtime_error(
        "The WindowsML catalog has no matching provider; set WindowsML "
        "skip_catalog=true to use installed packages without acquisition");
  }
  return candidates;
}

static std::vector<WindowsMLProviderCandidate> RefreshCatalogProviders(
    const std::string& requested, cil::Logger& logger) {
  try {
    return RefreshCatalogProvidersImpl(requested, logger);
  } catch (const winrt::hresult_error& error) {
    throw cil::IHV::WindowsMLCatalogUnavailableError(
        "WindowsML catalog is unavailable: " +
        winrt::to_string(error.message()));
  }
}

static void PreloadLegacyAmdGpuRuntime(const fs::path& library,
                                       cil::Logger& logger,
                                       std::vector<HMODULE>& dlls) {
  static constexpr const wchar_t* backends[] = {
      L"hipgpu.dll", L"directx-backend.dll", L"hip-backend.dll",
      L"migraphx-backend.dll"};

  const auto directory = library.parent_path();
  // HIP 7.14 loads these siblings by name, which bypasses AddDllDirectory
  // under the hardened process search policy. Newer runtimes do not need it.
  if (!fs::is_regular_file(directory / L"amd_comgr0714.dll")) return;
  logger(cil::LogLevel::kInfo,
         "Preloading legacy HIP 7.14 AMDGPU backends from " +
             winrt::to_string(directory.wstring()));
  constexpr DWORD load_flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                               LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
  const auto first = dlls.size();
  for (const auto* backend : backends) {
    const auto path = directory / backend;
    if (!fs::is_regular_file(path)) continue;
    const auto dll = LoadLibraryExW(path.c_str(), nullptr, load_flags);
    if (!dll) {
      const auto error = GetLastError();
      while (dlls.size() > first) {
        FreeLibrary(dlls.back());
        dlls.pop_back();
      }
      throw std::runtime_error(
          std::format("Cannot preload AMDGPU dependency {}: 0x{:08X}",
                      winrt::to_string(path.wstring()), error));
    }
    dlls.push_back(dll);
  }
}

static std::vector<std::pair<std::wstring, std::wstring>> RegisterSelectedEPs(
    const WindowsMLProviderMap& selected, const std::string& requested,
    bool installed_only, cil::Logger& logger,
    std::vector<DLL_DIRECTORY_COOKIE>& search_directories,
    std::vector<HMODULE>& preloaded_dlls) {
  static std::mutex registration_mutex;
  static std::map<std::wstring, std::wstring> registered_paths;
  std::lock_guard registration_lock(registration_mutex);
  std::vector<std::pair<std::wstring, std::wstring>> paths;
  for (const auto& [name, provider] : selected) {
    try {
      if (!fs::is_regular_file(provider.library)) {
        throw std::runtime_error("Selected EP library is missing: " +
                                 provider.library.string());
      }
      const auto path = provider.library.wstring();
      const auto registered = registered_paths.find(name);
      if (registered != registered_paths.end() && registered->second != path) {
        throw std::runtime_error(
            "A different EP library is already registered; restart the "
            "process to change providers");
      }
      const auto cookie =
          AddDllDirectory(provider.library.parent_path().c_str());
      if (!cookie) {
        throw std::runtime_error("Cannot add selected EP DLL directory");
      }
      search_directories.push_back(cookie);
      if (name == cil::IHV::amdgpu::kProviderName) {
        PreloadLegacyAmdGpuRuntime(provider.library, logger,
                                   preloaded_dlls);
      }
      logger(cil::LogLevel::kInfo,
             std::string(installed_only
                             ? "Installed-only mode: using installed EP "
                             : "Using newest compatible EP ") +
                 winrt::to_string(name) + " from " + provider.package + " at " +
                 winrt::to_string(path));
      if (registered == registered_paths.end()) {
        logger(cil::LogLevel::kInfo,
               "Registering EP library with OrtEnv: " + winrt::to_string(name) +
                   " at " + winrt::to_string(path));
        OgaRegisterExecutionProviderLibrary(winrt::to_string(name).c_str(),
                                            winrt::to_string(path).c_str());
        registered_paths.emplace(name, path);
      }
      paths.emplace_back(name, path);
    } catch (const std::exception& error) {
      const auto message = "Selected EP " + provider.package +
                           " failed: " + error.what() +
                           "; an older EP will not be substituted";
      if (!requested.empty()) throw std::runtime_error(message);
      logger(cil::LogLevel::kWarning, message);
    }
  }
  if (paths.empty() && !requested.empty() && requested != "directml" &&
      requested != "cpu") {
    throw std::runtime_error(
        "No compatible installed WindowsML EP matches the requested provider");
  }
  return paths;
}

namespace cil {
namespace IHV {
namespace infer {

static std::mutex g_epModeMutex;
static bool g_catalogUsed = false;
static bool g_directUsed = false;

struct DirectEpRegistration {
  fs::path path;
  Ort::Env env{ORT_LOGGING_LEVEL_ERROR, "MLPerfDirectEP"};
  std::vector<DLL_DIRECTORY_COOKIE> directories;
  HMODULE module = nullptr;
  bool oga_registration_attempted = false;
  bool oga_registered = false;
  std::map<std::string, fs::path> dependency_files;
  cil::Logger logger;
  static constexpr const char* kRegistrationName = "AMDGPUExecutionProvider";

  explicit DirectEpRegistration(const fs::path& library, cil::Logger log)
      : path(library), logger(log) {}

  void VerifyLoadedDependencies() const {
    for (const auto& [name, expected] : dependency_files) {
      if (const auto loaded = ::GetModuleHandleW(expected.filename().c_str())) {
        wchar_t actual[32768];
        if (!::GetModuleFileNameW(loaded, actual, std::size(actual)) ||
            !fs::equivalent(expected, actual)) {
          throw std::runtime_error(
              "A different payload DLL is already loaded: " + name);
        }
      }
    }
  }

  void Register() {
    auto is_amd_gpu = [](const Ort::ConstEpDevice& device) {
      const std::string name = device.EpName();
      return name == "AMDGPUExecutionProvider" ||
             name == "MIGraphXExecutionProvider";
    };
    const auto existing = env.GetEpDevices();
    if (std::any_of(existing.begin(), existing.end(), is_amd_gpu)) {
      throw std::runtime_error(
          "An AMD GPU EP is already registered in this process. Start a fresh "
          "process with MLPERF_EP_LIBRARY_PATH set before enumeration.");
    }
    std::set<fs::path> dependency_directories{path.parent_path()};
    for (const auto& entry :
         fs::recursive_directory_iterator(path.parent_path())) {
      if (::GetFileAttributesW(entry.path().c_str()) &
          FILE_ATTRIBUTE_REPARSE_POINT) {
        throw std::runtime_error("Direct EP payload contains a reparse point.");
      }
      if (entry.is_regular_file() &&
          LowerCase(entry.path().extension().string()) == ".dll") {
        if (!dependency_files
                 .emplace(LowerCase(entry.path().filename().string()),
                          entry.path())
                 .second) {
          throw std::runtime_error(
              "Ambiguous DLL dependency basename in direct EP payload.");
        }
        dependency_directories.insert(entry.path().parent_path());
      }
    }
    VerifyLoadedDependencies();
    for (const auto& directory : dependency_directories) {
      const auto cookie = ::AddDllDirectory(directory.c_str());
      if (!cookie)
        throw std::runtime_error("Cannot add direct EP dependency directory.");
      directories.push_back(cookie);
    }
    module = ::LoadLibraryExW(
        path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) {
      throw std::runtime_error(
          "Cannot load direct EP DLL or its dependencies, Win32 error " +
          std::to_string(::GetLastError()));
    }
    VerifyLoadedDependencies();
    wchar_t loaded_path[32768];
    if (!::GetModuleFileNameW(module, loaded_path, std::size(loaded_path)) ||
        !fs::equivalent(path, loaded_path)) {
      throw std::runtime_error(
          "Loaded direct EP DLL identity differs from requested path.");
    }
    logger(LogLevel::kInfo, "MLPERF direct EP loaded: " + path.string());
    oga_registration_attempted = true;
    OgaRegisterExecutionProviderLibrary(kRegistrationName,
                                        path.string().c_str());
    oga_registered = true;

    // The bundled IHV and GenAI import the same onnxruntime.dll. CreateEnv
    // returns that runtime's shared environment, so the OGA call above also
    // registers our enumeration environment. Device absence does not imply
    // registration absence and must never trigger a second registration.
    const auto registered = env.GetEpDevices();
    for (const auto& device : registered) {
      logger(LogLevel::kInfo,
             "MLPERF direct EP device after registration: EP=" +
                 std::string(device.EpName()));
    }
    VerifyLoadedDependencies();
    logger(LogLevel::kInfo,
           "MLPERF direct EP registered with ORT and OGA: " + path.string());
    if (!std::any_of(registered.begin(), registered.end(), is_amd_gpu)) {
      throw std::runtime_error(
          "Direct EP registration succeeded as AMDGPUExecutionProvider, but "
          "ORT reported no AMD GPU devices. Check the GPU and driver, and "
          "that IHV and GenAI load the same onnxruntime.dll.");
    }
  }

  ~DirectEpRegistration() noexcept {
    // Every session/model has been destroyed before BaseInference releases the
    // final registration reference. Never let teardown exceptions escape.
    const auto log_cleanup = [this](const char* step,
                                    const char* phase) noexcept {
      try {
        logger(LogLevel::kInfo, std::string(step) + phase);
      } catch (...) {
        // Logging must not change resource cleanup.
      }
    };
    const auto cleanup = [this, &log_cleanup](const char* step,
                                              auto&& operation) noexcept {
      log_cleanup(step, " starting");
      try {
        operation();
        log_cleanup(step, " complete");
      } catch (const std::exception& error) {
        try {
          logger(LogLevel::kError,
                 std::string(step) + " failed: " + error.what());
        } catch (...) {
          // A logging callback must not prevent the remaining cleanup.
        }
      } catch (...) {
        try {
          logger(LogLevel::kError, std::string(step) + " failed.");
        } catch (...) {
        }
      }
    };
    // GetOrtEnv() may already have created GenAI globals when registration
    // throws. Shutdown must destroy its cached sessions and allocators before
    // unregistering their EP. Our shared Env reference keeps the EP registered
    // through that teardown. Do not call OgaUnregister after Shutdown: its
    // GetOrtEnv() call would lazily create new GenAI globals.
    if (oga_registration_attempted) {
      cleanup("Direct EP OGA shutdown", [] { OgaShutdown(); });
    }
    if (oga_registered) {
      cleanup("Direct EP ORT unregister", [this] {
        env.UnregisterExecutionProviderLibrary(kRegistrationName);
      });
    }
    cleanup("Direct EP environment release",
            [this] { env = Ort::Env(nullptr); });
    if (module) {
      cleanup("Direct EP module release", [this] {
        if (!::FreeLibrary(module)) throw std::runtime_error("FreeLibrary failed");
        module = nullptr;
      });
    }
    for (const auto cookie : directories) {
      cleanup("Direct EP dependency directory release",
              [cookie] {
                if (!::RemoveDllDirectory(cookie)) throw std::runtime_error("RemoveDllDirectory failed");
              });
    }
  }
};

static std::shared_ptr<DirectEpRegistration> g_directEp;

static std::shared_ptr<DirectEpRegistration> AcquireDirectEp(
    const fs::path& requested, cil::Logger logger) {
  std::lock_guard lock(g_epModeMutex);
  if (g_catalogUsed) {
    throw std::runtime_error(
        "Catalog EP discovery already ran. Direct EP requires a fresh "
        "process.");
  }
  const auto path = ValidateDirectEpPath(requested);
  if (g_directEp && !fs::equivalent(g_directEp->path, path)) {
    throw std::runtime_error(
        "Another direct EP payload is active in this process.");
  }
  if (!g_directEp) {
    g_directUsed = true;
    auto registration = std::make_shared<DirectEpRegistration>(path, logger);
    registration->Register();
    g_directEp = std::move(registration);
  }
  return g_directEp;
}

BaseInference::BaseInference(
    const std::string& model_path, const std::string& model_name,
    const std::string& ep_name, const std::string& deps_dir,
    const WindowsMLExecutionProviderSettings& ep_settings, cil::Logger logger,
    bool image_mode)
    : BaseInferenceCommon(model_path, model_name, logger),
      ep_settings_(ep_settings),
      ep_name_(ep_name),
      deps_dir_(deps_dir),
      image_mode_(image_mode) {
  SetDeviceType(ep_settings.GetDeviceType());

  // The GenAI CUDA sidecar is needed only for NvTensorRtRtx. Keep it in a
  // `tensorrtrtx/` subfolder outside the default loader search path so non-NV
  // scenarios cannot initialize it. NvTensorRtRtx scenarios add the folder
  // here, and the destructor releases the cookie before another scenario can
  // run in the same process. AddDllDirectory does not recurse into
  // subdirectories, which provides the isolation.
  {
    const auto device_ep = LowerCase(ep_settings_.GetDeviceEP());
    if (device_ep == "nvtensorrtrtx") {
      fs::path tensorrtrtx_dir = fs::path(deps_dir_) / "tensorrtrtx";
      if (fs::exists(tensorrtrtx_dir)) {
        ep_dll_dir_cookie_ =
            ::AddDllDirectory(tensorrtrtx_dir.wstring().c_str());
        if (!ep_dll_dir_cookie_) {
          logger_(LogLevel::kWarning,
                  std::string("AddDllDirectory failed for ") +
                      tensorrtrtx_dir.string() +
                      " (GetLastError=" + std::to_string(::GetLastError()) +
                      "); OGA CUDA probe may fail.");
        }
      } else {
        logger_(LogLevel::kWarning,
                std::string("tensorrtrtx/ subfolder missing under ") +
                    deps_dir_ + " - NV deps download may have failed.");
      }
    }
  }

  if (ep_name_.find("WindowsML") != std::string::npos) {
    try {
      const auto direct_path = _wgetenv(L"MLPERF_EP_LIBRARY_PATH");
      if (direct_path && *direct_path) {
        direct_ep_registration_ = AcquireDirectEp(direct_path, logger_);
        DetectWindowsMLDevices(direct_ep_registration_->env, {});
        if (!winml_devices_.has_value() || winml_devices_->empty())
          SetErrorMessage("The direct EP reported no matching WindowsML device.");
        return;
      }
      {
        std::lock_guard lock(g_epModeMutex);
        if (g_directUsed)
          throw std::runtime_error("A direct EP has been used. Installed/catalog mode requires a fresh process.");
        g_catalogUsed = true;
      }
      winrt::init_apartment();
      // Images run their own ORT sessions, so they keep the environment alive.
      Ort::Env local_env{nullptr};
      if (image_mode_)
        image_env_ = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "WindowsML");
      else
        local_env = Ort::Env(ORT_LOGGING_LEVEL_ERROR, "OGA");
      Ort::Env& env = image_mode_ ? *image_env_ : local_env;
      const bool installed_only = ep_settings_.SkipCatalog();
      const auto requested = LowerCase(ep_settings_.GetDeviceEP());
      logger_(LogLevel::kInfo,
              installed_only
                  ? "Installed-only mode: catalog EP installation disabled."
                  : "Refreshing catalog EPs before selecting the newest "
                    "compatible packages.");
      const auto selected = cil::IHV::SelectWindowsMLProviders(
          installed_only,
          [&] { return DiscoverInstalledProviders(requested, logger_); },
          [&] { return RefreshCatalogProviders(requested, logger_); },
          [&](const std::string& error) {
            logger_(LogLevel::kWarning,
                    "WindowsML catalog refresh is unavailable; using the "
                    "highest compatible installed EP, which may not be the "
                    "newest published version. Catalog error: " +
                        error);
          });
      const auto execution_provider_paths = RegisterSelectedEPs(
          selected, requested, installed_only, logger_, installed_ep_dll_dirs_,
          preloaded_ep_dlls_);
      LogInstalledWinMLEPVersions(logger_);
      ryzenai_ep_library_path_ =
          ryzenai::GetLibraryPath(execution_provider_paths);

      DetectWindowsMLDevices(env, execution_provider_paths);
      if (!winml_devices_.has_value() || winml_devices_->empty()) {
        const std::string& requested_ep = ep_settings_.GetDeviceEP();
        const std::string& requested_type = ep_settings_.GetDeviceType();
        const std::string& requested_vendor = ep_settings_.GetDeviceVendor();
        std::string msg = "No WindowsML device matches the requested scenario";
        if (!requested_ep.empty() || !requested_type.empty() ||
            !requested_vendor.empty()) {
          msg += " (";
          bool first = true;
          auto add = [&](const char* key, const std::string& value) {
            if (value.empty()) return;
            if (!first) msg += ", ";
            msg += key;
            msg += "='";
            msg += value;
            msg += "'";
            first = false;
          };
          add("EP", requested_ep);
          add("type", requested_type);
          add("vendor", requested_vendor);
          msg += ")";
        }
        msg +=
            ". The corresponding hardware or vendor EP is not available on "
            "this system. Skip this scenario or run it on a machine with the "
            "required EP/hardware.";
        SetErrorMessage(msg);
      }
    } catch (const winrt::hresult_error& error) {
      SetErrorMessage("WindowsML EP initialization failed: " +
                      winrt::to_string(error.message()));
    } catch (const std::exception& error) {
      SetErrorMessage("WindowsML EP initialization failed: " +
                      std::string(error.what()));
    }
    // A failed image setup must not hand out a half-initialized environment.
    if (image_mode_ && !GetErrorMessage().empty()) {
      winml_devices_ = std::vector<WinMLDevice>{};
      image_env_.reset();
    }
  }
}

BaseInference::~BaseInference() {
  // Derived inference destructors have released all sessions and models.
  winml_devices_.reset();
  image_env_.reset();
  {
    std::lock_guard lock(g_epModeMutex);
    direct_ep_registration_.reset();
    if (g_directEp && g_directEp.use_count() == 1) {
      // The first enumeration owner's callback may already be gone.
      // Use the final owner's still-live callback for normal RAII cleanup.
      g_directEp->logger.swap(logger_);
      g_directEp.reset();
    }
  }
  for (auto it = preloaded_ep_dlls_.rbegin();
       it != preloaded_ep_dlls_.rend(); ++it) {
    ::FreeLibrary(*it);
  }
  for (const auto cookie : installed_ep_dll_dirs_) {
    ::RemoveDllDirectory(cookie);
  }
  if (ep_dll_dir_cookie_) {
    ::RemoveDllDirectory(ep_dll_dir_cookie_);
    ep_dll_dir_cookie_ = nullptr;
  }
  // Intentionally not calling winrt::uninit_apartment() to keep apartment
  // alive across multiple BaseInference lifetimes and avoid teardown races.
}

const API_IHV_DeviceList_t* const BaseInference::EnumerateDevices() {
  if (device_enum_ == nullptr) {
    if (ep_name_.find("WindowsML") != std::string::npos &&
        winml_devices_.has_value()) {
      auto& devices_ = winml_devices_.value();
      API_IHV_DeviceList_t* dev = AllocateDeviceList(devices_.size());
      dev->count = devices_.size();
      for (size_t i = 0; i < devices_.size(); ++i) {
        dev->device_info_data[i].device_id = i;
        auto device_name = devices_[i].ep + " " + devices_[i].type + " \"" +
                           devices_[i].name + "\"";

        std::strncpy(dev->device_info_data[i].device_name, device_name.c_str(),
                     API_IHV_MAX_DEVICE_NAME_LENGTH - 1);
        dev->device_info_data[i]
            .device_name[API_IHV_MAX_DEVICE_NAME_LENGTH - 1] = '\0';
      }
      device_enum_ = DeviceListPtr(dev);
      default_device_name_ = devices_.empty() ? "" : devices_[0].name;
    } else {
      // Initialize list of devices with single device and default name
      // if it was never previously initialized
      default_device_name_ =
          std::format("{}.{}", ep_name_, ep_settings_.GetDeviceType());
      device_enum_ = [&]() -> DeviceListPtr {
        API_IHV_DeviceList_t* dev = AllocateDeviceList(1);

        dev->count = 1;
        dev->device_info_data[0].device_id = 0;
        std::strncpy(dev->device_info_data[0].device_name,
                     default_device_name_.c_str(),
                     API_IHV_MAX_DEVICE_NAME_LENGTH - 1);
        dev->device_info_data[0]
            .device_name[API_IHV_MAX_DEVICE_NAME_LENGTH - 1] = '\0';

        // Wrap raw pointer into unique ptr
        DeviceListPtr p(dev);
        return p;
      }();
    }
  }

  return device_enum_.get();
}

Ort::Env& BaseInference::GetOrtEnv() {
  if (direct_ep_registration_) {
    VerifyDirectEpDependencies();
    return direct_ep_registration_->env;
  }
  if (!image_env_)
    throw std::runtime_error(GetErrorMessage().empty()
                                 ? "WindowsML environment is unavailable."
                                 : GetErrorMessage());
  return *image_env_;
}

void BaseInference::ShutdownGenAiIfUnowned() {
  std::lock_guard lock(g_epModeMutex);
  if (!g_directEp) OgaShutdown();
}

void BaseInference::VerifyDirectEpDependencies() {
  if (direct_ep_registration_) direct_ep_registration_->VerifyLoadedDependencies();
}

void BaseInference::DetectWindowsMLDevices(
    Ort::Env& env, const std::vector<std::pair<std::wstring, std::wstring>>&
                       execution_provider_paths) {
#if SHOW_WINML_DEVICES_DEBUG || SHOW_DEBUG_ENUMERATION || 0
#define LOGGER_(level, msg) logger_(level, "[WinMLDevices] " + std::string(msg))
#else
#define LOGGER_(level, msg)
#endif

  auto device_vendor = LowerCase(ep_settings_.GetDeviceVendor());
  auto device_ep = cil::IHV::CanonicalWindowsMLProviderName(
      ep_settings_.GetDeviceEP());

  static const std::map<std::string, std::string> ep_aliases = {
      {"CPUExecutionProvider", "CPU"},
      {"OpenVINOExecutionProvider", "OpenVINO"},
      {"QNNExecutionProvider", "QNN"},
      {"RyzenAILightExecutionProvider", "RyzenAI"},
      {"NvTensorRTRTXExecutionProvider", "NvTensorRtRtx"},
      {"AMDGPUExecutionProvider", "AMDGPU"},
      {"DmlExecutionProvider", "DirectML"}};

  static const std::set<std::string> supported_eps = {
      "CPU", "DirectML", "OpenVINO", "QNN", "RyzenAI", "NvTensorRtRtx",
      "AMDGPU"};

  std::vector<Ort::ConstEpDevice> ep_devices = env.GetEpDevices();
  logger_(cil::LogLevel::kInfo,
          "MLPERF_WINML_ENUM devices=" + std::to_string(ep_devices.size()) +
              " requested_ep=" + device_ep + " requested_type=" + device_type_ +
              " requested_vendor=" + device_vendor);

  std::unordered_map<std::string, std::vector<Ort::ConstEpDevice>>
      ep_device_map;
  for (const auto& device : ep_devices) {
    ep_device_map[device.EpName()].push_back(device);
  }

  static const std::vector<std::string> device_types = {"CPU", "GPU", "NPU"};

  struct DirectMLDevice {
    std::string name;
    std::string type;
    std::string perf;
    uint32_t id;
    Ort::ConstEpDevice ort_device{nullptr};
    uint32_t vendor_id = 0;
  };

  std::vector<DirectMLDevice> directml_devices;

  std::vector<WinMLDevice> winml_devices;

  for (const auto& [ep_name, devices] : ep_device_map) {
    auto ep = ep_aliases.contains(ep_name) ? ep_aliases.at(ep_name) : ep_name;

    LOGGER_(cil::LogLevel::kInfo, "Execution Provider: " + ep);

    for (const auto& device : devices) {
      auto type = device.Device().Type() >= 0 &&
                          device.Device().Type() < device_types.size()
                      ? device_types[device.Device().Type()]
                      : "Unknown";
      const auto log_decision = [&](const char* decision) {
        std::ostringstream record;
        record << "MLPERF_WINML_DEVICE ep=" << device.EpName() << " type=" << type
               << " vendor_id=0x" << std::hex << device.Device().VendorId()
               << " decision=" << decision;
        logger_(cil::LogLevel::kInfo, record.str());
      };

      LOGGER_(cil::LogLevel::kInfo,
              " | Vendor: " + std::string(device.EpVendor()) +
                  " | Device Type: " + type +
                  " | DeviceId: " + std::to_string(device.Device().DeviceId()));

#if SHOW_DEVICE_METADATA || SHOW_DEBUG_ENUMERATION || 0
      for (const auto& metadata :
           device.Device().Metadata().GetKeyValuePairs()) {
        LOGGER_(cil::LogLevel::kInfo,
                "            | Metadata: " + metadata.first + " = " +
                    metadata.second);
      }
#endif

      if (type == "unknown" ||
          !device_type_.empty() && (type.empty() || type != device_type_)) {
        log_decision("reject_type");
        continue;
      }

      if (!supported_eps.contains(ep)) {
        log_decision("unsupported_ep");
        continue;
      }
      // An explicitly requested direct GPU payload must never expose CPU or
      // unrelated registered providers as candidates for inference.
      if (direct_ep_registration_ && ep != "AMDGPU") {
        log_decision("reject_direct_ep");
        continue;
      }

      if (!device_ep.empty() &&
          device_ep != cil::IHV::CanonicalWindowsMLProviderName(ep)) {
        log_decision("reject_ep");
        continue;
      }
      log_decision("candidate");

      if (ep == "DirectML") {
        try {
          DirectMLDevice directml_device;

          directml_device.name =
              device.Device().Metadata().GetValue("Description");
          std::string perf =
              device.Device().Metadata().GetValue("DxgiHighPerformanceIndex");
          directml_device.perf = std::stoi(perf);
          directml_device.type = type;
          directml_device.id = device.Device().DeviceId();
          directml_device.ort_device = device;
          directml_device.vendor_id = device.Device().VendorId();

          directml_devices.emplace_back(directml_device);
        } catch (const std::exception& e) {
          LOGGER_(cil::LogLevel::kWarning,
                  "Failed to parse DML device: " + std::string(e.what()));
        }

      } else {
        auto device_name =
            device.Device().Metadata().GetKeyValuePairs().contains(
                "Description")
                ? device.Device().Metadata().GetValue("Description")
                : std::string(device.Device().Vendor());
        if (device_name.empty()) device_name = std::string(device.EpVendor());

        winml_devices.emplace_back(WinMLDevice{
            ep, type, device_name, device.Device().DeviceId(), "", std::nullopt,
            device.Device().Metadata().GetKeyValuePairs().contains("Discrete")
                ? std::optional<bool>{std::string{device.Device().Metadata().GetValue(
                                          "Discrete")} == "1"}
                : std::nullopt, device, device.Device().VendorId()});
      }
    }
  }

  LOGGER_(cil::LogLevel::kInfo, "Execution Providers and their paths:");
  for (auto& [wname, wpath] : execution_provider_paths) {
    auto ep = ConvertWideToUtf8(wname);
    if (ep_aliases.contains(ep)) {
      ep = ep_aliases.at(ep);
    }

    auto path = ConvertWideToUtf8(wpath);

    LOGGER_(cil::LogLevel::kInfo, "   " + ep + " | " + path);

    // Workaround when EP does not report devices, but was registered.
    auto it = std::find_if(winml_devices.begin(), winml_devices.end(),
                           [&ep](const WinMLDevice& d) { return d.ep == ep; });

    if (it != winml_devices.end()) continue;

    if (!device_ep.empty() &&
        device_ep != cil::IHV::CanonicalWindowsMLProviderName(ep))
      continue;

    if (ep == "NvTensorRtRtx") {
      if (device_type_.empty() || device_type_ == "GPU")
        winml_devices.emplace_back(WinMLDevice{ep, "GPU", "Nvidia", 1, "", std::nullopt, std::nullopt, std::nullopt, 0x10de});
    } else if (ep == "OpenVINO") {
      if (device_type_.empty() || device_type_ == "NPU")
        winml_devices.emplace_back(WinMLDevice{ep, "NPU", "Intel", 0, "", std::nullopt, std::nullopt, std::nullopt, 0x8086});
      if (device_type_.empty() || device_type_ == "GPU")
        winml_devices.emplace_back(WinMLDevice{ep, "GPU", "Intel", 1, "", std::nullopt, std::nullopt, std::nullopt, 0x8086});
    } else if (ep == "QNN") {
      if (device_type_.empty() || device_type_ == "NPU")
        winml_devices.emplace_back(WinMLDevice{ep, "NPU", "Qualcomm", 0, "", std::nullopt, std::nullopt, std::nullopt, 0x17cb});
      if (device_type_.empty() || device_type_ == "GPU")
        winml_devices.emplace_back(WinMLDevice{ep, "GPU", "Qualcomm", 1, "", std::nullopt, std::nullopt, std::nullopt, 0x17cb});
    } else if (ep == "RyzenAI") {
      if (device_type_.empty() || device_type_ == "NPU") {
        winml_devices.emplace_back(WinMLDevice{ep, "NPU", "AMD", 0, "", std::nullopt, std::nullopt, std::nullopt, 0x1002});
      }
    }
  }

  // sort directml devices by performance
  std::sort(directml_devices.begin(), directml_devices.end(),
            [](const DirectMLDevice& a, const DirectMLDevice& b) {
              return a.perf < b.perf;  // Higher performance first
            });

  for (const auto& dml_device : directml_devices) {
    auto& device = winml_devices.emplace_back(WinMLDevice{"DirectML", dml_device.type,
                                           dml_device.name, dml_device.id});
    device.ort_device = dml_device.ort_device;
    device.vendor_id = dml_device.vendor_id;
  }

  // Remove duplicates
  for (size_t i = 0; i < winml_devices.size(); ++i) {
    for (size_t j = i + 1; j < winml_devices.size();) {
      if (winml_devices[i].ep == winml_devices[j].ep &&
          winml_devices[i].type == winml_devices[j].type &&
          winml_devices[i].name == winml_devices[j].name &&
          winml_devices[i].id == winml_devices[j].id) {
        winml_devices.erase(winml_devices.begin() + j);
      } else {
        ++j;
      }
    }
  }

  if (!winml_devices.empty() && !device_vendor.empty()) {
    winml_devices.erase(
        std::remove_if(winml_devices.begin(), winml_devices.end(),
                       [this, &device_vendor](const WinMLDevice& device) {
                         const bool rejected = !MatchesVendorId(device_vendor, device.vendor_id);
                         if (rejected) {
                           std::ostringstream record;
                           record << "MLPERF_WINML_DEVICE ep=" << device.ep << " type=" << device.type
                                  << " vendor_id=0x" << std::hex << device.vendor_id
                                  << " decision=reject_vendor";
                           logger_(cil::LogLevel::kInfo, record.str());
                         }
                         return rejected;
                       }),
        winml_devices.end());
  }

  if (!winml_devices.empty() && directml_devices.size()) {
    cil::common::DirectML::DeviceEnumeration directml_device_enumeration;

    // Enumerate devices using CLI
    auto directml_devices_enumerated =
        directml_device_enumeration.EnumerateDevices(deps_dir_, device_type_,
                                                     device_vendor);

    bool has_directml = false;
    for (auto it = winml_devices.begin(); it != winml_devices.end();) {
      auto& device = *it;
      if (device.ep != "DirectML") {
        ++it;
        continue;
      }

      if (directml_devices_enumerated.empty()) {
        LOGGER_(LogLevel::kError,
                "No DirectML devices found for: " + device.name);
        it = winml_devices.erase(it);
        continue;
      }

      auto directml_device_it = std::find_if(
          directml_devices_enumerated.begin(),
          directml_devices_enumerated.end(),
          [&device](
              const cil::common::DirectML::DeviceEnumeration::DeviceInfo& d) {
            return d.name == device.name;
          });
      if (directml_device_it == directml_devices_enumerated.end()) {
        LOGGER_(LogLevel::kWarning, "DirectML LUID not found: " + device.name);
        it = winml_devices.erase(it);
        continue;
      }
      // Assign the DirectML device entry
      device.directml_device_entry = (int)std::distance(
          directml_devices_enumerated.begin(), directml_device_it);
      ++it;

      has_directml = true;
    }

    if (has_directml)
      directml_devices_ = std::move(directml_devices_enumerated);
  }

  // Log final device ids
  LOGGER_(cil::LogLevel::kInfo, "Available devices:");
  for (const auto& device : winml_devices) {
    if (direct_ep_registration_ && device.ort_device.has_value()) {
      logger_(cil::LogLevel::kInfo,
              "WindowsML device: EP=" + std::string(device.ort_device->EpName()) +
                  " | Type=" + device.type + " | VendorId=" + std::to_string(device.vendor_id));
    }
    LOGGER_(cil::LogLevel::kInfo, "   " + device.ep + " | " + device.type +
                                      " | " + device.name +
                                      " | ID: " + std::to_string(device.id));
  }

  winml_devices_ = winml_devices;
}

void BaseInference::AssignModelForDevices() {
  if (!winml_devices_.has_value() || winml_devices_->empty()) {
    logger_(LogLevel::kError, "No WinML devices found");
    error_message_ = "No WinML devices found";
    return;
  }
  // Get the directory of model_file_path
  const auto model_parent_path = fs::path(model_path_).parent_path();
  auto model_folder = fs::current_path().append(model_parent_path.string());

  // Based on initial device enumeration, let's find if the the model folder
  // contains the model for each EP/Type Initially let's check current model
  // directory, whether it already contains genai_config.json file.

  struct AvailableModel {
    std::string path;
    std::set<std::string> eps;
    std::optional<std::string> type;  // Optional type, if needed
  };

  std::vector<AvailableModel> available_models;
  std::set<std::string> available_providers;
  available_providers.insert("NvTensorRtRtx");

  auto get_available_providers = [&available_models, &available_providers,
                                  this](const fs::path& model_folder) {
    auto genai_config_path = model_folder / "genai_config.json";
    if (std::filesystem::exists(genai_config_path)) {
      try {
        std::ifstream genai_config_in{genai_config_path};
        nlohmann::json genai_config_json;
        genai_config_in >> genai_config_json;
        genai_config_in.close();

        auto full_path = model_folder;
        std::set<std::string> execution_providers;
        std::optional<std::string> type;

        auto find_provider_options = [&available_models, &available_providers,
                                      &execution_providers,
                                      &type](auto& session_options) {
          if (session_options.contains("provider_options")) {
            for (auto& option : session_options["provider_options"]) {
              if (option.contains("dml")) {
                available_providers.insert("DirectML");
                execution_providers.insert("DirectML");
              } else if (option.contains("OpenVINO")) {
                if (option["OpenVINO"].contains("device_type"))
                  type = option["OpenVINO"]["device_type"];

                available_providers.insert("OpenVINO");
                execution_providers.insert("OpenVINO");
              } else if (option.contains("qnn")) {
                if (option["qnn"].contains("backend_path"))
                  type = option["qnn"]["backend_path"] == "QnnHtp.dll" ? "NPU"
                                                                       : "CPU";
                available_providers.insert("QNN");
                execution_providers.insert("QNN");
              } else if (option.contains("RyzenAI")) {
                available_providers.insert("RyzenAI");
                execution_providers.insert("RyzenAI");
              } else if (option.contains("NvTensorRtRtx")) {
                available_providers.insert("NvTensorRtRtx");
                execution_providers.insert("NvTensorRtRtx");
              } else if (amdgpu::IsRuntimeProviderOption(option)) {
                available_providers.insert("AMDGPU");
                execution_providers.insert("AMDGPU");
              }
            }
          }
        };

        // Recursive function to find all session_options in the config
        std::function<void(const nlohmann::json&)> find_all_session_options;
        find_all_session_options = [&](const nlohmann::json& node) {
          if (node.is_object()) {
            if (node.contains("session_options")) {
              auto& session_options = node["session_options"];
              find_provider_options(session_options);
            }
            for (auto& item : node.items()) {
              find_all_session_options(item.value());
            }
          } else if (node.is_array()) {
            for (auto& item : node) {
              find_all_session_options(item);
            }
          }
        };

        // Call the recursive function on the model section
        find_all_session_options(genai_config_json["model"]);

        available_models.push_back(
            AvailableModel{full_path.string(), execution_providers, type});
      } catch (const std::exception& e) {
        logger_(LogLevel::kFatal,
                "Failed to read genai_config.json: " + std::string(e.what()));
      }
    }
  };

  std::set<std::string> seen_paths;

  get_available_providers(model_folder);
  for (const auto& device : winml_devices_.value()) {
    auto subfolder = model_folder / device.type / device.ep;
    if (seen_paths.find(subfolder.string()) == seen_paths.end()) {
      seen_paths.insert(subfolder.string());
      get_available_providers(subfolder);
    }
  }

  // Assign a model to device id
  for (auto& device : winml_devices_.value()) {
    if (std::find(available_providers.begin(), available_providers.end(),
                  device.ep) == available_providers.end())
      continue;

    std::vector<std::pair<std::string, std::string>> model_paths;
    for (const auto& model : available_models) {
      if (model.eps.find(device.ep) != model.eps.end()) {
        model_paths.push_back({model.path, model.type.value_or("")});
      }
    }
    // We might have multiple models for the EP, we need to filter by type, if
    // the type is part of the path or type was specified in the
    // genai_config.json. Otherwise, we just take the first one.
    bool foundByType = false;
    bool foundByTypeInPath = false;
    for (const auto& [path, type] : model_paths) {
      if (type == device.type) {
        device.model_path = path;
        foundByType = true;
        break;
      }
      if (path.find(device.type) != std::string::npos) {
        device.model_path = path;
        foundByTypeInPath = true;
        break;
      }
    }
    // if not found by type, just take the first one
    if (!foundByType && !foundByTypeInPath && !model_paths.empty()) {
      device.model_path = model_paths[0].first;
    } else if (model_paths.empty()) {
      logger_(LogLevel::kError, "No model found for device: " + device.name);
      return;
    }
  }

#if SHOW_FILTERED_DEVICES || SHOW_DEBUG_ENUMERATION || 0
  logger_(LogLevel::kInfo, "Filtered devices by available models:");
  for (const auto& device : winml_devices_.value()) {
    if (device.model_path.empty()) continue;
    logger_(LogLevel::kInfo, "   " + device.ep + " | " + device.type + " | " +
                                 device.name +
                                 " | ID: " + std::to_string(device.id) +
                                 " | Model Path: " + device.model_path);
  }
#endif
}

}  // namespace infer
}  // namespace IHV
}  // namespace cil
