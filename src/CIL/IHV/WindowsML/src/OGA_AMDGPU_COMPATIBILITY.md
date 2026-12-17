# OGA version and AMDGPU model compatibility

This integration retains main's WinML `2.6.74-rc`, model registry, VLM/text
scenarios and prompt datasets. Only x64 OGA moves from `0.17.0` to `0.20.0`.
ARM64 retains main's `0.17.0` pin.

OGA 0.17's fixed `src/config.cpp::IsGraphCaptureEnabled` unconditionally enables
capture for AMDGPU. The Gemma package requires
`search.past_present_share_buffer=false`, which cannot be changed to true.
OGA 0.20 source commit `68745efd083d0cb03b94e7c3f175a918abf428f6` explicitly
honors AMDGPU `enable_graph_capture=0`. The compatibility helper applies this
option only for non-shared KV models, retains the model's required KV layout,
logs the per-run config path and restores the original config on Deinit.
Shared-KV models retain their capture behavior.

The x64 package is official `Microsoft.ML.OnnxRuntimeGenAI.WinML 0.20.0`, SHA256
`429f13b81f0add73172ea87671e33e24a6289832fa1cd8682e95173f17192709`.
CMake validates this hash for local and network package inputs (TLS verified).
This package includes the core GenAI DLL/lib and CUDA sidecar DLL/lib. The
sidecar check remains mandatory; an optional selected sidecar must match the
same pinned package's sidecar hash. Do not supply an older CUDA package override
or fill missing files from an existing deployment.

At runtime the module containing `OgaCreateModel` is resolved, hashed and compared
with the DLL from the configured package. `MLPERF_OGA_RUNTIME` records package
version/hash, actual library path and actual library SHA. Partial initialization
is cleaned before Shutdown, including the multimodal processor introduced by
main. The controller and unpacker are released before Log4Cxx shutdown; this
removes a known ordering risk without claiming to resolve an unproven driver
exit-crash cause.

`tests/test_oga_package_identity.py` checks the exact archive, sidecar presence and
static C API inventory; it does not establish native ABI, inference or unload
success. Native build and the unchanged five-model benchmark matrix remain CI
acceptance requirements. The previously observed OGA0.20/WinML2.4 results do not
stand in for validation of this OGA0.20/WinML2.6 combination.
