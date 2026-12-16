#pragma once
#include <filesystem>
#include <string_view>

namespace cil::infer {
inline bool IsSupportedImageModelPath(const std::filesystem::path& path,
                                     std::string_view ep, std::string_view backend) {
  if (std::filesystem::is_regular_file(path)) return true;
  if (ep != "Diffusers" || backend != "AMDGPU" || !std::filesystem::is_directory(path)) return false;
  for (const auto* file : {"text_encoder/model.onnx", "transformer/model.onnx", "vae_decoder/model.onnx",
                           "text_encoder/qwen3_text_encoder_prompt_embeds_matmulnbits_v2.onnx.data",
                           "transformer/model.onnx.data", "vae_decoder/bn.running_x.safetensors"}) {
    if (!std::filesystem::is_regular_file(path / file)) return false;
  }
  return std::filesystem::is_directory(path / "tokenizer");
}
}  // namespace cil::infer
