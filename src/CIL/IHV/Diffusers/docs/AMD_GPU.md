# FLUX.2 klein through the AMDGPU HIP EP

This Diffusers IHV backend runs the prepared FLUX.2-klein-4B ONNX package using
`AMDGPUExecutionProvider` with `profile=hip`. CPU Torch is the host runtime;
all three model components execute in ORT with CPU EP fallback disabled.

Build Windows x64 with `MLPERF_IHV_DIFFUSERS_AMD=ON`. The existing AMD Python
environment (`tools/install_python_deps.py --vendor amd`) supplies CPU Torch,
ONNX Runtime (main currently pins 1.30.0), NumPy and Transformers. A compatible plugin EP DLL and its
complete prepared runtime dependencies must be available. This backend does
not install system components or substitute the RyzenAI NPU backend.

Use EP `Name: Diffusers`, `backend: AMDGPU`, `device_vendor: AMD`,
`device_type: GPU`, and canonical model base name `flux_2_klein_4b`. Set these string
entries in the EP's `components` object:

| Key | Value |
| --- | --- |
| `ep_library` | Absolute path to the prepared AMDGPU plugin library |
| `ep_library_sha256` | SHA256 of that library from the verified package receipt |

The model directory must contain `tokenizer/`, `text_encoder/model.onnx`,
`text_encoder/qwen3_text_encoder_prompt_embeds_matmulnbits_v2.onnx.data`,
`transformer/model.onnx`, `transformer/model.onnx.data`,
`vae_decoder/model.onnx` and `vae_decoder/bn.running_x.safetensors`.
Any other external data referenced by these graphs must also be present.
The tokenizer loads locally with remote code disabled.

Only 1024x1024, four steps, guidance scale 1 and no negative prompt are
supported. Each ORT session loads, executes all requested seeds and is released
before the next component loads. Session creation time is included in the
real generation call and emitted separately as `model_load.<component>` timing;
it is not represented as steady-state inference performance.

Harness device enumeration provides a selection slot before the plugin library
is available. Actual device availability and library identity are checked at
model load. A successful component run emits
`MLPERF_AMDGPU_FLUX2_SESSION component=... provider=AMDGPUExecutionProvider library=...`.
Completion emits `MLPERF_AMDGPU_FLUX2_COMPLETE images=... steps=4 ...`.
Registration alone does not establish successful inference.

On main, the facade's setup warm-up uses four steps for this fixed export;
other backends retain their existing one-step setup warm-up. This setup work
is separate from the harness's configured warm-up/measurement iterations.
The AMDGPU addition preserves main's dependency pins, model registry and image
save pipeline; it does not replace the main runtime with the older client.
