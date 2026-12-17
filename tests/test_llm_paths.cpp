// Standalone C++17 contract test: no ORT, tokenizer, model weights or network.
#include "../src/CIL/llm/llm_paths.h"
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>

int main() {
  namespace fs = std::filesystem;
  const auto root = fs::temp_directory_path() /
      ("mlperf-llm-paths-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root / "decoder");
  std::ofstream(root / "genai_config.json") << "{}";
  std::ofstream(root / "decoder" / "model.onnx") << "synthetic fixture";
  std::ofstream(root / "tokenizer.json") << "{}";
  const auto require = [](bool condition) {
    if (!condition) throw std::runtime_error("LLM path contract failed");
  };
  require(cil::infer::ResolveLlmModelAnchor(root) == root / "genai_config.json");
  require(fs::is_regular_file(cil::infer::ResolveLlmModelAnchor(root)));
  require(cil::infer::ResolveLlmModelAnchor(root).parent_path() == root);
  require(cil::infer::ResolveLlmModelAnchor(root / "decoder" / "model.onnx") == root / "decoder" / "model.onnx");
  require(cil::infer::ResolveLlmTokenizerDirectory(root) == root);
  require(cil::infer::ResolveLlmTokenizerDirectory(root / "tokenizer.json") == root);
  require(!fs::is_regular_file(cil::infer::ResolveLlmModelAnchor(root / "decoder")));
  // This unique test-owned directory contains only the four fixture entries.
  fs::remove(root / "tokenizer.json");
  fs::remove(root / "genai_config.json");
  fs::remove(root / "decoder" / "model.onnx");
  fs::remove(root / "decoder");
  fs::remove(root);
  std::cout << "PASS native LLM model/tokenizer directory and legacy file contracts\n";
}
