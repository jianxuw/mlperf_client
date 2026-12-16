// Link this API contract test with the existing CIL target and its dependencies.
#include "../src/CIL/benchmark/runner.h"
#include "../src/CIL/execution_provider.h"
#include "../src/CIL/utils.h"
#include <stdexcept>
#include <string>

int main() {
  using Runner = cil::BenchmarkRunner;
  using Type = Runner::ModelInfo::Type;
  using Category = Runner::ModelInfo::Category;
  const auto require = [](bool condition) {
    if (!condition) throw std::runtime_error("Supported-model registry contract failed");
  };
  for (const std::string name : {"gemma_4_e4b_it", "qwen_3_8_27b", "qwen_3_6_35b_a3b"}) {
    const auto parsed = Runner::ParseSupportedModel(name);
    require(parsed.has_value());
    require(Runner::IsSupportedModel(name));
    const auto& info = Runner::GetSupportedModelsInfo().at(parsed.value());
    require(info.base_name == name);
    require(info.type == Type::kLLM);
    require(info.category == Category::kCustom);
    require(Runner::ClassifyModelBaseName(name) == Category::kCustom);
    require(!info.pretty_name.empty());
  }
  require(Runner::IsLLMScenario("txt2txt"));
  require(!Runner::IsImageScenario("txt2txt"));
  require(cil::NameToEP("Diffusers") == cil::EP::kIHVDiffusers);
  require(cil::IsValidEP("Diffusers"));
  require(!Runner::IsEpSupportedOnThisPlatform("txt2img", "Diffusers-UNREGISTERED"));
#if WITH_IHV_DIFFUSERS && WITH_IHV_DIFFUSERS_AMD
  const bool amd_host = cil::utils::SupportsVendorID(cil::utils::VendorID::kAMD);
  require(Runner::IsEpSupportedOnThisPlatform("txt2img", "Diffusers-AMDGPU") == amd_host);
  require(Runner::IsEpSupportedOnThisPlatform("txt2img", "Diffusers-RYZENAI") == amd_host);
#else
  require(!Runner::IsEpSupportedOnThisPlatform("txt2img", "Diffusers-AMDGPU"));
#endif
  require(Runner::IsSupportedModel("qwen_3_8b"));
  require(Runner::ClassifyModelBaseName("qwen_3_8b") == Category::kBase);
  const auto flux = Runner::ParseSupportedModel("flux_2_klein_4b");
  require(flux.has_value());
  require(Runner::GetSupportedModelsInfo().at(flux.value()).type == Type::kImage);
  for (const std::string unknown : {"", "unregistered_model", "gemma_4_e4b_it_typo", "qwen_3_8_8b"}) {
    require(!Runner::ParseSupportedModel(unknown).has_value());
    require(!Runner::IsSupportedModel(unknown));
  }
}
