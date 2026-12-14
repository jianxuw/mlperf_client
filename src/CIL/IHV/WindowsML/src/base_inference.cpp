#include "base_inference.h"
#include "vendor_id.h"
#include "ort_genai_c.h"

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include "winrt/Microsoft.Windows.AI.MachineLearning.h"
#include <winrt/Windows.Foundation.Collections.h>

#define NOMINMAX
// clang-format off
#include <windows.h>
// clang-format on

#define SHOW_DEBUG_ENUMERATION 0

namespace fs = std::filesystem;
namespace winml = winrt::Microsoft::Windows::AI::MachineLearning;

static std::string LowerCase(const std::string& input) {
  std::string out;
  std::transform(input.begin(), input.end(), std::back_inserter(out),
                 [](unsigned char c) { return std::tolower(c); });
  return out;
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
      "$isAdmin = ([Security.Principal.WindowsPrincipal] [Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator); "
      "$pkgs = if ($isAdmin) { Get-AppxPackage -AllUsers } else { Get-AppxPackage }; "
      "$pkgs = $pkgs | Where-Object { $_.Name -like 'MicrosoftCorporationII.WinML.*' } | Sort-Object Name; "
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

// Outcome of the one-shot WinML runtime-activation + EP-registration phase;
// the caller switches on it for a specific diagnostic.
enum class EpInitOutcome {
  kSuccess,          // Runtime activated and at least one EP registered.
  kActivationFailed, // Self-contained WinML runtime failed to activate.
  kNoEpRegistered,   // Runtime OK, but the catalog yielded no usable EPs.
};

static std::once_flag g_epRegistrationFlag;
static EpInitOutcome g_epInitOutcome = EpInitOutcome::kActivationFailed;
static std::mutex g_epModeMutex;
static bool g_catalogUsed = false;

static EpInitOutcome EnsureAndRegisterEPs(Ort::Env& env, cil::Logger& logger) {
  std::call_once(g_epRegistrationFlag, [&env, &logger]() {
    // Self-contained WinML: the runtime is bundled and activated via RegFree
    // WinRT — deliberately no MddBootstrap / WindowsAppRuntimeInstall.exe /
    // containment workaround (those are WASDK framework APIs).
    winrt::init_apartment();

    // Enumerate all certified EP packages; don't pre-filter on the name suffix.
    // The trailing `.x.y` (e.g. ...WinML.AMD.NPU.EP.1.8) is the EP package
    // version, not a WinML version.
    auto catalog = winml::ExecutionProviderCatalog::GetDefault();
    logger(cil::LogLevel::kInfo,
           "Initializing and registering certified EPs.");

    auto get_package_name =
        [](const winml::ExecutionProvider& p) -> std::wstring {
      // Some providers (e.g. in-box ones not backed by an Appx framework)
      // expose a default-constructed (null) PackageId. Dereferencing it would
      // raise an SEH access violation in the WinRT consume template, which
      // /EHsc does NOT translate into a C++ exception. Guard explicitly.
      try {
        auto pkg_id = p.PackageId();
        if (!pkg_id) return {};
        auto name = pkg_id.Name();
        return std::wstring(name.c_str());
      } catch (...) {
        return {};
      }
    };

    auto ready_state_str =
        [](winml::ExecutionProviderReadyState s) -> const char* {
      switch (s) {
        case winml::ExecutionProviderReadyState::NotPresent:
          return "NotPresent";
        case winml::ExecutionProviderReadyState::NotReady:
          return "NotReady";
        case winml::ExecutionProviderReadyState::Ready:
          return "Ready";
      }
      return "Unknown";
    };

    auto get_safe_name = [](const winml::ExecutionProvider& p) -> std::wstring {
      try {
        auto n = p.Name();
        return std::wstring(n.c_str());
      } catch (...) {
        return {};
      }
    };

    auto get_safe_path = [](const winml::ExecutionProvider& p) -> std::wstring {
      try {
        auto p_str = p.LibraryPath();
        return std::wstring(p_str.c_str());
      } catch (...) {
        return {};
      }
    };

    // First pass — enumerate everything the catalog reports so we have a
    // ground-truth log to triage from when registration produces zero ready
    // EPs.
    auto all_providers = catalog.FindAllProviders();
    logger(cil::LogLevel::kInfo, std::string("Catalog reports ") +
                                     std::to_string(all_providers.size()) +
                                     " provider(s).");
    for (auto const& p : all_providers) {
      std::wstring pkg = get_package_name(p);
      std::wstring nm = get_safe_name(p);
      std::wstring pth = get_safe_path(p);
      winml::ExecutionProviderReadyState rs =
          winml::ExecutionProviderReadyState::NotPresent;
      try {
        rs = p.ReadyState();
      } catch (...) {
      }
      logger(cil::LogLevel::kInfo,
             std::string("  EP: name='") + ConvertWideToUtf8(nm) + "' pkg='" +
                 ConvertWideToUtf8(pkg) + "' state=" + ready_state_str(rs) +
                 " path='" + ConvertWideToUtf8(pth) + "'");
    }

    // Single registration loop: EnsureReady → TryRegister → capture path →
    // register library with the temp OrtEnv, all on the same provider
    // object. `found_ready_ep` is driven by the *actual* TryRegister result
    // so the outcome reported to the caller matches reality. Each EP is
    // registered inline because `ReadyState()` / `LibraryPath()` are not
    // guaranteed stable across separate `FindAllProviders()` snapshots.
    bool found_ready_ep = false;
    for (auto const& p : all_providers) {
      std::wstring nm = get_safe_name(p);
      const std::string nm_utf8 = ConvertWideToUtf8(nm);
#if !MLPERF_WINDOWSML_ENABLE_MIGRAPHX
      // MIGraphX EP is non-functional in the certified WinML EP catalog
      // though the catalog surfaces it on AMD; skip it. Re-enable via
      // MLPERF_WINDOWSML_ENABLE_MIGRAPHX.
      if (nm == L"MIGraphXExecutionProvider") {
        logger(cil::LogLevel::kInfo,
               std::string("Skipping MIGraphX EP (disabled at build time; "
                           "set MLPERF_WINDOWSML_ENABLE_MIGRAPHX=ON to "
                           "enable): ") +
                   nm_utf8);
        continue;
      }
#endif
      try {
        auto rs_before = p.ReadyState();
        // EnsureReadyAsync is needed for both NotPresent (package missing) and
        // NotReady (package installed but EP not activated). The catalog
        // returns NotReady when the EP needs activation/preparation before
        // it can be registered.
        if (rs_before != winml::ExecutionProviderReadyState::Ready) {
          logger(cil::LogLevel::kInfo,
                 std::string("EnsureReadyAsync starting for EP '") + nm_utf8 +
                     "' (current state=" + ready_state_str(rs_before) + ")");
          p.EnsureReadyAsync().get();
          logger(cil::LogLevel::kInfo,
                 std::string("EnsureReadyAsync completed for EP '") + nm_utf8 +
                     "' new state=" + ready_state_str(p.ReadyState()));
        }
        const bool try_register_ok = p.TryRegister();
        logger(cil::LogLevel::kInfo,
               std::string("TryRegister for EP '") + nm_utf8 + "' returned " +
                   (try_register_ok ? "true" : "false") +
                   " state=" + ready_state_str(p.ReadyState()));
        if (!try_register_ok) continue;

        // EP is registered system-wide. Now make it available to the temp
        // OrtEnv so device enumeration via GetEpDevices() works for this
        // constructor's scope. This step is best-effort — failure here does
        // NOT invalidate the EP for other parts of the runtime.
        std::wstring path = get_safe_path(p);
        if (nm.empty() || path.empty()) {
          logger(cil::LogLevel::kWarning,
                 std::string("EP registered but name/path empty after "
                             "TryRegister: name='") +
                     nm_utf8 + "' path='" + ConvertWideToUtf8(path) + "'");
          found_ready_ep = true;  // TryRegister succeeded — still counts.
          continue;
        }
        try {
          const std::string utf8_path = ConvertWideToUtf8(path);
          logger(cil::LogLevel::kInfo, "Registering EP library with OrtEnv: " +
                                           nm_utf8 + " at " + utf8_path);
          env.RegisterExecutionProviderLibrary(nm_utf8.c_str(), path);
        } catch (const std::exception& e) {
          logger(cil::LogLevel::kWarning,
                 std::string(
                     "RegisterExecutionProviderLibrary failed (best effort) "
                     "for '") +
                     nm_utf8 + "': " + e.what());
        }
        // The AMD GPU package is one plugin under two catalog names, and
        // models reference either. Register the other name only after
        // TryRegister succeeded. ORT keys registrations by name.
        static const std::map<std::string, std::string> kAmdGpuAliases = {
            {"AMDGPUExecutionProvider", "MIGraphXExecutionProvider"},
            {"MIGraphXExecutionProvider", "AMDGPUExecutionProvider"}};
        if (auto alias = kAmdGpuAliases.find(nm_utf8);
            alias != kAmdGpuAliases.end()) {
          try {
            env.RegisterExecutionProviderLibrary(alias->second.c_str(), path);
            logger(cil::LogLevel::kInfo,
                   "Also registered the same library as " + alias->second);
          } catch (const std::exception& e) {
            logger(cil::LogLevel::kInfo,
                   "Alias registration for " + alias->second +
                       " skipped: " + e.what());
          }
        }
        found_ready_ep = true;
      } catch (const std::exception& e) {
        logger(cil::LogLevel::kWarning,
               std::string("EP registration failed for '") + nm_utf8 +
                   "': " + e.what());
      }
    }

    logger(cil::LogLevel::kInfo,
           std::string("WinML EP registration complete. Any EP registered: ") +
               (found_ready_ep ? "yes" : "no"));

    LogInstalledWinMLEPVersions(logger);

    g_epInitOutcome = found_ready_ep ? EpInitOutcome::kSuccess
                                     : EpInitOutcome::kNoEpRegistered;
  });

  return g_epInitOutcome;
}

namespace cil {
namespace IHV {
namespace infer {

// OGA 0.16.0 exposes registration on Generators::GetOrtEnv(). Keep that
// registration, our enumeration environment, and dependency directories alive
// until the final model/session using this payload has been destroyed.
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
#if MLPERF_WINDOWSML_DIRECT_EP_SUPPORTED
    oga_registration_attempted = true;
    OgaRegisterExecutionProviderLibrary(kRegistrationName,
                                        path.string().c_str());
    oga_registered = true;
#else
    throw std::runtime_error(
        "This GenAI package lacks the direct EP registration API. Use the "
        "supported x64 GenAI 0.16.0 runtime.");
#endif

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
      cleanup("Direct EP module release", [this] { ::FreeLibrary(module); });
    }
    for (const auto cookie : directories) {
      cleanup("Direct EP dependency directory release",
              [cookie] { ::RemoveDllDirectory(cookie); });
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
  if (!requested.is_absolute() || !fs::is_regular_file(requested)) {
    throw std::runtime_error(
        "MLPERF_EP_LIBRARY_PATH must name an existing absolute DLL path.");
  }
  for (auto part = requested; !part.empty(); part = part.parent_path()) {
    if (::GetFileAttributesW(part.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) {
      throw std::runtime_error(
          "MLPERF_EP_LIBRARY_PATH contains a reparse point.");
    }
    if (part == part.root_path()) break;
  }
  const auto path = fs::canonical(requested);
  if (g_directEp && !fs::equivalent(g_directEp->path, path)) {
    throw std::runtime_error(
        "Another direct EP payload is active in this process.");
  }
  if (!g_directEp) {
    auto registration = std::make_shared<DirectEpRegistration>(path, logger);
    registration->Register();
    g_directEp = std::move(registration);
  }
  return g_directEp;
}

BaseInference::BaseInference(
    const std::string& model_path, const std::string& model_name,
    const std::string& ep_name, const std::string& deps_dir,
    const WindowsMLExecutionProviderSettings& ep_settings, cil::Logger logger)
    : BaseInferenceCommon(model_path, model_name, logger),
      ep_settings_(ep_settings),
      ep_name_(ep_name),
      deps_dir_(deps_dir) {
  SetDeviceType(ep_settings.GetDeviceType());

  // OGA 0.14.0's `onnxruntime-genai-cuda.dll` runs an unconditional CUDA
  // probe at OgaCreateModel time regardless of which EP the model targets.
  // On dual-GPU systems (e.g. Intel iGPU + NVIDIA dGPU) this probe finding
  // a usable `cudart64_12.dll` flips OGA into CUDA mode and breaks
  // OpenVINO execution. To prevent that, the CUDA DLLs are staged into a
  // `tensorrtrtx/` subfolder which is NOT on the loader search path by
  // default — only NvTensorRtRtx scenarios add this subfolder here, and
  // the cookie is released in the destructor so any subsequent non-NV
  // scenario in the same process starts clean. AddDllDirectory does NOT
  // recurse into subdirectories — that is the lever this isolation
  // depends on.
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
                    deps_dir_ + " — NV deps download may have failed.");
      }
    }
  }

  if (ep_name_.find("WindowsML") != std::string::npos) {
    const auto direct_path = _wgetenv(L"MLPERF_EP_LIBRARY_PATH");
    if (direct_path && *direct_path) {
      try {
        direct_ep_registration_ = AcquireDirectEp(direct_path, logger_);
        DetectWindowsMLDevices(direct_ep_registration_->env, {});
        if (!winml_devices_.has_value() || winml_devices_->empty()) {
          SetErrorMessage(
              "The direct EP reported no matching WindowsML device.");
        }
      } catch (const std::exception& error) {
        SetErrorMessage("Direct EP initialization failed: " +
                        std::string(error.what()));
      }
      return;
    }
    {
      std::lock_guard lock(g_epModeMutex);
      if (g_directEp) {
        SetErrorMessage(
            "A direct EP is active. Catalog mode requires a fresh process.");
        return;
      }
      g_catalogUsed = true;
    }
    Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "OGA");

    switch (EnsureAndRegisterEPs(env, logger_)) {
      case EpInitOutcome::kSuccess:
        logger_(LogLevel::kInfo, "Execution Providers are ready.");
        break;
      case EpInitOutcome::kActivationFailed:
        // Self-contained WinML activation failed (RegFree WinRT, or OS
        // predates the minimum).
        logger_(LogLevel::kError,
                "WindowsML runtime failed to activate (self-contained).");
        SetErrorMessage(
            "WindowsML failed to initialize: the self-contained Windows ML "
            "runtime could not be activated.\n"
            "Minimum required OS: Windows 10 build 18362 (19H1) or later.\n"
            "Ensure the Windows ML runtime DLLs "
            "(Microsoft.Windows.AI.MachineLearning.dll, onnxruntime.dll, "
            "DirectML.dll) were downloaded next to IHV_WindowsML.dll and "
            "were not blocked.\n"
            "Also install: Microsoft Visual C++ Redistributable (x64).");
        return;
      case EpInitOutcome::kNoEpRegistered: {
        // Windows App Runtime is fine; the catalog just yielded no certified
        // vendor EP. The in-box DirectML EP needs no catalog package, so a
        // DirectML scenario can still run — fall through to device detection.
        // Any other EP genuinely cannot run without its vendor package.
        const std::string device_ep = LowerCase(ep_settings_.GetDeviceEP());
        if (device_ep == "directml") {
          logger_(LogLevel::kWarning,
                  "No certified WindowsML EP registered; falling back to the "
                  "in-box DirectML EP.");
          break;
        }
        logger_(LogLevel::kError,
                "No certified WindowsML execution providers were registered.");
        SetErrorMessage(
            "No certified WindowsML execution providers were registered on "
            "this system.\n"
            "Install a WinML execution provider package matching your "
            "hardware vendor (AMD / Intel / Qualcomm / NVIDIA) via the "
            "Microsoft Store, then retry.");
        return;
      }
    }

    auto allProviders =
        winml::ExecutionProviderCatalog::GetDefault().FindAllProviders();

    std::vector<std::pair<std::wstring, std::wstring>> execution_provider_paths;
    execution_provider_paths.reserve(allProviders.size());
    for (auto const& p : allProviders) {
      if (p.ReadyState() == winml::ExecutionProviderReadyState::Ready) {
        std::wstring name = p.Name().c_str();
        std::wstring path = p.LibraryPath().c_str();
        if (!name.empty() && !path.empty()) {
#if !MLPERF_WINDOWSML_ENABLE_MIGRAPHX
          // Suppress MIGraphX even if another process left it Ready system-
          // wide, so DetectWindowsMLDevices never sees it. Matches the gate
          // in EnsureAndRegisterEPs above.
          if (name == L"MIGraphXExecutionProvider") continue;
#endif
          execution_provider_paths.emplace_back(std::move(name),
                                                std::move(path));
        }
      }
    }

    DetectWindowsMLDevices(env, execution_provider_paths);
    if (!winml_devices_.has_value() || winml_devices_.value().empty()) {
      // EPs are registered fine; we just couldn't find a device matching
      // the requested EP/type/vendor. Name them explicitly so the failure
      // doesn't masquerade as a system-wide WinML problem. (E.g. an
      // NvTensorRtRtx request on a system with no NVIDIA hardware lands
      // here.)
      const std::string& requested_ep = ep_settings_.GetDeviceEP();
      const std::string& requested_type = ep_settings_.GetDeviceType();
      const std::string& requested_vendor = ep_settings_.GetDeviceVendor();
      std::string msg = "No WindowsML device matches the requested scenario";
      if (!requested_ep.empty() || !requested_type.empty() ||
          !requested_vendor.empty()) {
        msg += " (";
        bool first = true;
        auto add = [&](const char* key, const std::string& val) {
          if (val.empty()) return;
          if (!first) msg += ", ";
          msg += key;
          msg += "='";
          msg += val;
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
  }
}

BaseInference::~BaseInference() {
  {
    std::lock_guard lock(g_epModeMutex);
    direct_ep_registration_.reset();
    if (g_directEp && g_directEp.use_count() == 1) g_directEp.reset();
  }
  if (ep_dll_dir_cookie_) {
    ::RemoveDllDirectory(ep_dll_dir_cookie_);
    ep_dll_dir_cookie_ = nullptr;
  }
  // Intentionally not calling winrt::uninit_apartment() to keep apartment
  // alive across multiple BaseInference lifetimes and avoid teardown races.
}

void BaseInference::ShutdownGenAiIfUnowned() {
  std::lock_guard lock(g_epModeMutex);
  if (!g_directEp) OgaShutdown();
}

void BaseInference::VerifyDirectEpDependencies() {
  if (direct_ep_registration_)
    direct_ep_registration_->VerifyLoadedDependencies();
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

void BaseInference::DetectWindowsMLDevices(
    Ort::Env& env, const std::vector<std::pair<std::wstring, std::wstring>>&
                       execution_provider_paths) {
#if SHOW_WINML_DEVICES_DEBUG || SHOW_DEBUG_ENUMERATION || 0
#define LOGGER_(level, msg) logger_(level, "[WinMLDevices] " + std::string(msg))
#else
#define LOGGER_(level, msg)
#endif

  auto device_vendor = LowerCase(ep_settings_.GetDeviceVendor());
  auto device_ep = LowerCase(ep_settings_.GetDeviceEP());

  static const std::map<std::string, std::string> ep_aliases = {
      {"CPUExecutionProvider", "CPU"},
      {"OpenVINOExecutionProvider", "OpenVINO"},
      {"QNNExecutionProvider", "QNN"},
      {"VitisAIExecutionProvider", "VitisAI"},
      {"RyzenAILightExecutionProvider", "RyzenAI"},
      {"NvTensorRTRTXExecutionProvider", "NvTensorRtRtx"},
      {"DmlExecutionProvider", "DirectML"}};

  // The AMD GPU EP has no alias: its catalog name is what scenarios request,
  // and it reports real OrtEpDevices, so it needs no entry in the
  // "registered but reports no device" fallback below.
  static const std::set<std::string> supported_eps = {
      "CPU",     "DirectML", "OpenVINO",      "QNN",
      "VitisAI", "RyzenAI",  "NvTensorRtRtx", "AMDGPUExecutionProvider",
#if MLPERF_WINDOWSML_ENABLE_MIGRAPHX
      "MIGraphXExecutionProvider",
#endif
  };

  std::vector<Ort::ConstEpDevice> ep_devices = env.GetEpDevices();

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
    uint32_t vendor_id;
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
          !device_type_.empty() && (type.empty() || type != device_type_))
        continue;

      const bool direct_amd_gpu =
          direct_ep_registration_ && (ep == "AMDGPUExecutionProvider" ||
                                      ep == "MIGraphXExecutionProvider");
      if (!supported_eps.contains(ep) && !direct_amd_gpu) continue;

      if (direct_ep_registration_ && !direct_amd_gpu) continue;

      if (!device_ep.empty() && device_ep != LowerCase(ep)) continue;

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
                : std::nullopt, device.Device().VendorId()});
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

    if (!device_ep.empty() && device_ep != LowerCase(ep)) continue;

    if (ep == "NvTensorRtRtx") {
      if (device_type_.empty() || device_type_ == "GPU")
        winml_devices.emplace_back(WinMLDevice{ep, "GPU", "Nvidia", 1, "", std::nullopt, std::nullopt, 0x10de});
    } else if (ep == "OpenVINO") {
      if (device_type_.empty() || device_type_ == "NPU")
        winml_devices.emplace_back(WinMLDevice{ep, "NPU", "Intel", 0, "", std::nullopt, std::nullopt, 0x8086});
      if (device_type_.empty() || device_type_ == "GPU")
        winml_devices.emplace_back(WinMLDevice{ep, "GPU", "Intel", 1, "", std::nullopt, std::nullopt, 0x8086});
    } else if (ep == "QNN") {
      if (device_type_.empty() || device_type_ == "NPU")
        winml_devices.emplace_back(WinMLDevice{ep, "NPU", "Qualcomm", 0, "", std::nullopt, std::nullopt, 0x17cb});
      if (device_type_.empty() || device_type_ == "GPU")
        winml_devices.emplace_back(WinMLDevice{ep, "GPU", "Qualcomm", 1, "", std::nullopt, std::nullopt, 0x17cb});
    } else if (ep == "RyzenAI") {
      if (device_type_.empty() || device_type_ == "NPU")
        winml_devices.emplace_back(WinMLDevice{ep, "NPU", "AMD", 0, "", std::nullopt, std::nullopt, 0x1002});
    }
  }

  // sort directml devices by performance
  std::sort(directml_devices.begin(), directml_devices.end(),
            [](const DirectMLDevice& a, const DirectMLDevice& b) {
              return a.perf < b.perf;  // Higher performance first
            });

  for (const auto& dml_device : directml_devices) {
    winml_devices.emplace_back(WinMLDevice{"DirectML", dml_device.type,
                                           dml_device.name, dml_device.id, "",
                                           std::nullopt, std::nullopt,
                                           dml_device.vendor_id});
  }

  for (const auto& device : winml_devices) {
    std::ostringstream identity;
    identity << "WindowsML device: EP=" << device.ep << " name='" << device.name
             << "' vendor_id=0x" << std::hex << device.vendor_id;
    logger_(cil::LogLevel::kInfo, identity.str());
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
                       [&device_vendor](const WinMLDevice& device) {
                         return !MatchesVendorId(device_vendor, device.vendor_id);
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
              } else if (option.contains("VitisAI")) {
                available_providers.insert("VitisAI");
                execution_providers.insert("VitisAI");
              } else if (option.contains("RyzenAI")) {
                available_providers.insert("RyzenAI");
                execution_providers.insert("RyzenAI");
              } else if (option.contains("NvTensorRtRtx")) {
                available_providers.insert("NvTensorRtRtx");
                execution_providers.insert("NvTensorRtRtx");
              } else if (option.contains("AMDGPUExecutionProvider") ||
                         option.contains("MIGraphXExecutionProvider")) {
                // The AMD GPU package publishes one plugin under two catalog
                // names, and models in the wild use either. Claim both so the
                // model matches whichever name the device was enumerated with.
                for (const char* ep :
                     {"AMDGPUExecutionProvider", "MIGraphXExecutionProvider"}) {
                  available_providers.insert(ep);
                  execution_providers.insert(ep);
                }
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
