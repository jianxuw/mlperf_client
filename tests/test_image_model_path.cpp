#include "../src/CIL/image/image_model_path.h"
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <vector>

int main() {
  namespace fs = std::filesystem;
  using cil::infer::IsSupportedImageModelPath;
  const auto root = fs::temp_directory_path() / ("mlperf-image-path-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root);
  const auto check = [](bool value) { if (!value) throw std::runtime_error("Image model path contract failed"); };
  check(!IsSupportedImageModelPath(root, "Diffusers", "AMDGPU"));
  const std::vector<fs::path> paths = {"text_encoder/model.onnx", "transformer/model.onnx", "vae_decoder/model.onnx",
      "text_encoder/qwen3_text_encoder_prompt_embeds_matmulnbits_v2.onnx.data", "transformer/model.onnx.data", "vae_decoder/bn.running_x.safetensors"};
  for (const auto& path : paths) { fs::create_directories((root / path).parent_path()); std::ofstream(root / path) << "fixture"; }
  fs::create_directory(root / "tokenizer");
  check(IsSupportedImageModelPath(root, "Diffusers", "AMDGPU"));
  check(!IsSupportedImageModelPath(root, "Diffusers", "RYZENAI"));
  check(!IsSupportedImageModelPath(root, "Unknown", "AMDGPU"));
  check(IsSupportedImageModelPath(root / paths[0], "Diffusers", "AMDGPU"));
  check(IsSupportedImageModelPath(root / paths[0], "Diffusers", ""));
  fs::remove(root / paths[1]);
  check(!IsSupportedImageModelPath(root, "Diffusers", "AMDGPU"));
  for (const auto& path : paths) fs::remove(root / path);
  for (const auto* directory : {"text_encoder", "transformer", "vae_decoder", "tokenizer"}) fs::remove(root / directory);
  fs::remove(root);
}
