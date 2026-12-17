// Standalone contract test; include the existing nlohmann-json dependency.
#include "../src/CIL/IHV/WindowsML/src/LLM/graph_capture_compat.h"
#include <stdexcept>
#ifdef _WIN32
#include "../src/CIL/IHV/WindowsML/src/LLM/oga_runtime_identity.h"
#include <chrono>
#endif

int main() {
  using cil::IHV::infer::DisableIncompatibleAmdGraphCapture;
  const auto require = [](bool condition) {
    if (!condition) throw std::runtime_error("Graph capture compatibility contract failed");
  };
  auto make_config = [] {
    return nlohmann::json::parse(R"({"search":{"past_present_share_buffer":false},"model":{"decoder":{"filename":"decoder/model.onnx","session_options":{"provider_options":[{"AMDGPUExecutionProvider":{"profile":"hip","other":"keep"}}]}},"embedding":{"session_options":{"provider_options":[{"AMDGPU":{"profile":"hip"}}]}}}})");
  };
  auto config = make_config();
  require(DisableIncompatibleAmdGraphCapture(config));
  require(config["search"]["past_present_share_buffer"] == false);
  const auto& provider = config["model"]["decoder"]["session_options"]["provider_options"][0]["AMDGPUExecutionProvider"];
  require(provider["enable_graph_capture"] == "0");
  require(provider["profile"] == "hip" && provider["other"] == "keep");
  require(config["model"]["decoder"]["filename"] == "decoder/model.onnx");
  require(config["model"]["embedding"]["session_options"]["provider_options"][0]["AMDGPU"]["enable_graph_capture"] == "0");
  require(!DisableIncompatibleAmdGraphCapture(config));
  config = make_config();
  config["search"]["past_present_share_buffer"] = true;
  const auto original = config;
  require(!DisableIncompatibleAmdGraphCapture(config) && config == original);
  config = make_config();
  config.erase("search");
  const auto missing_search = config;
  require(!DisableIncompatibleAmdGraphCapture(config) && config == missing_search);
  config = nlohmann::json::parse(R"({"search":{"past_present_share_buffer":false},"model":{"decoder":{"session_options":{"provider_options":[{"OpenVINO":{"device_type":"GPU"}}]}}}})");
  const auto other_ep = config;
  require(!DisableIncompatibleAmdGraphCapture(config) && config == other_ep);
#ifdef _WIN32
  // Known SHA256 vector; Windows standalone test links bcrypt.lib.
  const auto file = std::filesystem::temp_directory_path() /
      ("mlperf-oga-sha-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".txt");
  { std::ofstream output(file, std::ios::binary); output << "abc"; }
  require(cil::IHV::infer::HashOgaRuntime(file) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  std::filesystem::remove(file);
#endif
}
