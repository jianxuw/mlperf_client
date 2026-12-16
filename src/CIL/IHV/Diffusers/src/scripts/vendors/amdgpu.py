"""ORT AMDGPU plugin EP with CPU torch host tensors, never torch CUDA/NPU."""
from vendors.amd import AmdVendor


class AmdGpuVendor(AmdVendor):
    display_name = "AMD GPU (ORT HIP)"
    backend = "amdgpu"

    def validate(self, deps_dir=None):
        import os
        import onnxruntime as ort
        if os.name != "nt":
            raise RuntimeError("AMDGPU FLUX.2 currently requires Windows x64")
        required = ("register_execution_provider_library", "get_ep_devices")
        if any(not hasattr(ort, name) for name in required):
            raise RuntimeError("AMDGPU requires ONNX Runtime plugin EP Python APIs")

    def configure_globals(self):
        return {"ep": "AMDGPUExecutionProvider", "profile": "hip"}
