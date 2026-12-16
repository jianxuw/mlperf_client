#pragma once
#include <nlohmann/json.hpp>

namespace cil::IHV::infer {

// OGA 0.20.0 config.cpp honors this AMDGPU opt-out. Keep the model's required
// non-shared KV layout; changing it to enable capture changes model semantics.
inline bool DisableIncompatibleAmdGraphCapture(nlohmann::json& config) {
  if (!config.contains("search") || !config["search"].is_object() ||
      config["search"].value("past_present_share_buffer", true)) return false;
  if (!config.contains("model") || !config["model"].is_object()) return false;
  bool changed = false;
  for (auto& model : config["model"]) {
    if (!model.is_object() || !model.contains("session_options")) continue;
    auto& session = model["session_options"];
    if (!session.is_object() || !session.contains("provider_options")) continue;
    for (auto& option : session["provider_options"]) {
      if (!option.is_object()) continue;
      for (const auto* name : {"AMDGPUExecutionProvider", "AMDGPU", "amdgpu"}) {
        if (option.contains(name) && option[name].is_object() &&
            option[name].value("enable_graph_capture", "") != "0") {
          option[name]["enable_graph_capture"] = "0";
          changed = true;
        }
      }
    }
  }
  return changed;
}

}  // namespace cil::IHV::infer
