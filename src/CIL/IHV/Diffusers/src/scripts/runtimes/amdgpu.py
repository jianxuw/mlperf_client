"""FLUX.2 klein via ONNX Runtime's AMDGPU HIP plugin EP."""
from registry import register_runtime
from runtime import Runtime
from models.flux2_klein_amdgpu import HipPipeline


@register_runtime(backend="amdgpu")
class AmdGpuRuntime(Runtime):
    family = "onnx-hip"

    def load(self):
        if not self.model_base_name.startswith("flux_2_klein"):
            raise ValueError("AMDGPU currently supports only the flux_2_klein model family")
        if self.gpu_mode or self.quantization:
            raise ValueError("AMDGPU uses the prepared ONNX package; gpu_mode/quantization overrides are unsupported")
        self.pipe = HipPipeline(self.model_path, self.component_files,
                                int(self.component_files.get("__device_id__", "0")))

    def generate(self, run, *, generator=None, step_callback=None, submodule_callback=None):
        if self.pipe is None:
            raise RuntimeError("AMDGPU runtime is not loaded")
        return self.pipe.generate(run, step_callback, submodule_callback)

    def apply_optimizations(self, opts):
        if opts:
            raise ValueError("AMDGPU does not apply Torch/Diffusers graph optimizations")
        return []
