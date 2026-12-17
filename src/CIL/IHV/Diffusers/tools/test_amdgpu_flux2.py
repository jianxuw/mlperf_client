"""CPU-only contract checks. Mocks do not establish real HIP execution."""
import gc
import hashlib
import io
import os
import json
import struct
import re
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import weakref
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'src' / 'scripts' / 'models'))
import flux2_klein_amdgpu as flux


class Algorithms(unittest.TestCase):
    def test_batchnorm_statistics(self):
        header = json.dumps({'bn.running_mean': {'dtype': 'F32', 'data_offsets': [0, 512]},
                             'bn.running_var': {'dtype': 'F32', 'data_offsets': [512, 1024]}}).encode()
        binary = struct.pack('<Q', len(header)) + header + np.zeros(128, np.float32).tobytes() + np.ones(128, np.float32).tobytes()
        with patch('builtins.open', return_value=io.BytesIO(binary)):
            mean, std = flux.read_bn_stats('fixture')
        np.testing.assert_array_equal(mean, np.zeros((1, 128, 1, 1)))
        np.testing.assert_allclose(std, np.sqrt(1 + 1e-4))

    def test_seed_positions_and_scheduler(self):
        value = flux.initial_latents(7, 2, 3)
        reference = np.random.default_rng(7).standard_normal((1, 128, 2, 3)).astype(np.float32)
        np.testing.assert_array_equal(value, reference.reshape(1, 128, 6).transpose(0, 2, 1))
        image, text = flux.position_ids(2, 3)
        np.testing.assert_array_equal(image[0, :, 1:3], [[0, 0], [0, 1], [0, 2], [1, 0], [1, 1], [1, 2]])
        np.testing.assert_array_equal(text[0, :, 3], np.arange(512))
        sigmas = flux.flux_sigmas(4, 4096)
        self.assertEqual(sigmas.dtype, np.float32)
        self.assertEqual((sigmas[0], sigmas[-1]), (1, 0))
        self.assertTrue(np.all(np.diff(sigmas) < 0))

    def test_denoise_callback_and_decode(self):
        class Transformer:
            def get_inputs(self):
                return [SimpleNamespace(name=name, type='tensor(float)') for name in ('hidden_states', 'encoder_hidden_states', 'timestep')]
            def run(self, outputs, feeds): return [np.ones_like(feeds['hidden_states'])]
        steps = []
        result = flux.denoise(Transformer(), np.zeros((1, 512, 3)), 7, 4, 2, 3,
                              lambda step, total: steps.append((step, total)))
        np.testing.assert_allclose(result, flux.initial_latents(7, 2, 3) - 1, atol=5e-7)
        self.assertEqual(steps, [(1, 4), (2, 4), (3, 4), (4, 4)])
        class Vae:
            def get_inputs(self): return [SimpleNamespace(name='latents', type='tensor(float16)')]
            def run(self, outputs, feeds):
                self.feeds = feeds
                return [np.zeros((1, 3, 16, 16), np.float32)]
        session = Vae()
        image = flux.decode(session, np.zeros((1, 1, 128)), 1, 1, np.zeros((1, 128, 1, 1)), np.ones((1, 128, 1, 1)))
        self.assertEqual((image.shape, image.dtype), ((16, 16, 3), np.uint8))
        self.assertTrue(np.all(image == 128))
        self.assertEqual(session.feeds['latents'].shape, (1, 32, 2, 2))
        with self.assertRaisesRegex(RuntimeError, 'Non-finite'):
            flux.finite('fixture', np.array([np.nan]))


class RuntimeContract(unittest.TestCase):
    def test_main_facade_warmup_respects_fixed_export_steps(self):
        scripts = Path(__file__).resolve().parents[1] / 'src' / 'scripts'
        sys.path.insert(0, str(scripts))
        from diffusers_inference import ImageInference
        facade = ImageInference()
        calls = []
        facade.generate = lambda *args, **kwargs: calls.append(kwargs)
        for backend, steps in [('amdgpu', 4), ('cuda', 1)]:
            facade._vendor = SimpleNamespace(backend=backend)
            info = facade._warm_up({'width': 1024, 'height': 1024, 'guidance_scale': 1})
            self.assertNotIn('error', info)
            self.assertEqual(calls[-1]['num_inference_steps'], steps)

    def test_runtime_accepts_real_runner_canonical_model(self):
        scripts = Path(__file__).resolve().parents[1] / 'src' / 'scripts'
        runner = Path(__file__).resolve().parents[3] / 'benchmark' / 'runner.cpp'
        canonical = re.search(r'\{"flux2klein",\s*"([^"]+)"\}', runner.read_text()).group(1)
        self.assertEqual(canonical, 'flux_2_klein_4b')
        sys.path.insert(0, str(scripts / 'runtimes'))
        registry = SimpleNamespace(register_runtime=lambda **kwargs: lambda cls: cls)
        with patch.dict(sys.modules, {'runtime': SimpleNamespace(Runtime=object), 'registry': registry,
                                      'models.flux2_klein_amdgpu': flux}):
            import amdgpu
        runtime = amdgpu.AmdGpuRuntime()
        runtime.gpu_mode = runtime.quantization = ''
        runtime.model_path, runtime.component_files = 'fixture', {}
        with patch.object(amdgpu, 'HipPipeline', return_value='loaded'):
            for name in (canonical, 'flux_2_klein'):
                runtime.model_base_name = name
                runtime.load()
                self.assertEqual(runtime.pipe, 'loaded')
            runtime.model_base_name = 'different_model'
            with self.assertRaisesRegex(ValueError, 'model family'):
                runtime.load()

    def test_strict_session_options(self):
        calls = {}
        class Options:
            def add_session_config_entry(self, key, value): calls[key] = value
            def add_provider_for_devices(self, devices, opts): calls['devices'], calls['opts'] = devices, opts
        class Session:
            def __init__(self, path, opts, providers): calls['providers'] = providers
            def disable_fallback(self): calls['fallback'] = False
            def get_providers(self): return [flux.EP]
        pipeline = flux.HipPipeline.__new__(flux.HipPipeline)
        pipeline.paths, pipeline.device = {'transformer': 'fixture.onnx'}, object()
        with patch.dict(sys.modules, {'onnxruntime': SimpleNamespace(SessionOptions=Options, InferenceSession=Session)}):
            pipeline.session('transformer')
        self.assertEqual(calls['session.disable_cpu_ep_fallback'], '1')
        self.assertEqual(calls['opts'], {'profile': 'hip'})
        self.assertIsNone(calls['providers'])
        self.assertFalse(calls['fallback'])

    def test_library_identity_and_registration(self):
        with tempfile.TemporaryDirectory(dir=os.environ.get('MLPERF_TEST_OUTPUT_ROOT')) as directory:
            root = Path(directory)
            for name in ('text_encoder/model.onnx', 'text_encoder/qwen3_text_encoder_prompt_embeds_matmulnbits_v2.onnx.data',
                         'transformer/model.onnx', 'transformer/model.onnx.data', 'vae_decoder/model.onnx', 'vae_decoder/bn.running_x.safetensors'):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b'unit test fixture')
            (root / 'tokenizer').mkdir()
            library = root / 'plugin.dll'
            library.write_bytes(b'not executable; registration mocked')
            digest = hashlib.sha256(library.read_bytes()).hexdigest()
            components = {'ep_library': str(library), 'ep_library_sha256': digest}
            devices, registrations = [], []
            def register(name, path):
                registrations.append((name, path))
                devices.append(SimpleNamespace(ep_name=flux.EP))
            ort = SimpleNamespace(get_ep_devices=lambda: devices, register_execution_provider_library=register)
            with patch.dict(sys.modules, {'onnxruntime': ort}), patch.object(flux, '_registered_library', None), \
                    patch.object(flux.os, 'add_dll_directory', return_value=object(), create=True):
                flux.HipPipeline(str(root), components)
                flux.HipPipeline(str(root), components)
                self.assertEqual(len(registrations), 1)
                with self.assertRaisesRegex(ValueError, 'sha256'):
                    flux.HipPipeline(str(root), {**components, 'ep_library_sha256': 'bad'})
                with self.assertRaisesRegex(RuntimeError, 'device 9 unavailable'):
                    flux.HipPipeline(str(root), components, device_id=9)

    def test_sequential_lifetimes_callbacks_images_and_evidence(self):
        pipeline = flux.HipPipeline.__new__(flux.HipPipeline)
        pipeline.paths = {'tokenizer': 'fixture-tokenizer', 'vae_stats': 'fixture-stats'}
        pipeline.library = Path('verified-plugin.dll')
        active, order, timings, steps = [], [], [], []
        class Session: pass
        def session(name):
            gc.collect()
            self.assertFalse(any(ref() is not None for ref in active), 'Overlapping ORT session lifetimes')
            result = Session()
            active.append(weakref.ref(result))
            order.append(name)
            return result
        pipeline.session = session
        def denoise(session, embeds, seed, count, height, width, callback):
            for step in range(count): callback(step + 1, count)
            return np.array([seed])
        run = SimpleNamespace(width=1024, height=1024, steps=4, guidance_scale=1.0,
                              negative_prompt=None, num_images_per_prompt=2, seeds=(7, 9), seed=-1, prompt='fixture')
        tokenizer = SimpleNamespace(from_pretrained=lambda *args, **kwargs: object())
        output = io.StringIO()
        with patch.dict(sys.modules, {'transformers': SimpleNamespace(AutoTokenizer=tokenizer)}), \
                patch.object(flux, 'chat_tokens', new=lambda *args: {}), patch.object(flux, 'encode', new=lambda *args: np.zeros(1)), \
                patch.object(flux, 'denoise', new=denoise), patch.object(flux, 'read_bn_stats', new=lambda *args: (0, 1)), \
                patch.object(flux, 'decode', new=lambda *args: np.zeros((1024, 1024, 3), np.uint8)), patch('sys.stdout', output):
            result = pipeline.generate(run, lambda *pair: steps.append(pair), lambda name, ms: timings.append((name, ms)))
        self.assertEqual(order, ['text_encoder', 'transformer', 'vae_decoder'])
        self.assertEqual(len(result['images']), 2)
        self.assertEqual(steps, [(1, 4), (2, 4), (3, 4), (4, 4)] * 2)
        self.assertTrue(all(ms >= 0 for name, ms in timings))
        for name in order:
            self.assertIn(f'MLPERF_AMDGPU_FLUX2_SESSION component={name} provider={flux.EP}', output.getvalue())
        self.assertIn('MLPERF_AMDGPU_FLUX2_COMPLETE images=2 steps=4', output.getvalue())
        run.width = 512
        with self.assertRaisesRegex(ValueError, '1024x1024'):
            pipeline.generate(run)

    def test_failed_component_does_not_emit_success_evidence(self):
        pipeline = flux.HipPipeline.__new__(flux.HipPipeline)
        pipeline.paths = {'tokenizer': 'fixture-tokenizer'}
        pipeline.library = Path('verified-plugin.dll')
        pipeline.session = lambda name: object()
        run = SimpleNamespace(width=1024, height=1024, steps=4, guidance_scale=1.0,
                              negative_prompt=None, num_images_per_prompt=1, seeds=(), seed=7, prompt='fixture')
        output = io.StringIO()
        tokenizer = SimpleNamespace(from_pretrained=lambda *args, **kwargs: object())
        def fail(*args): raise RuntimeError('simulated ORT run failure')
        with patch.dict(sys.modules, {'transformers': SimpleNamespace(AutoTokenizer=tokenizer)}), \
                patch.object(flux, 'chat_tokens', new=lambda *args: {}), patch.object(flux, 'encode', new=fail), \
                patch('sys.stdout', output), self.assertRaisesRegex(RuntimeError, 'simulated ORT'):
            pipeline.generate(run)
        self.assertNotIn('MLPERF_AMDGPU_FLUX2_SESSION', output.getvalue())
        self.assertNotIn('MLPERF_AMDGPU_FLUX2_COMPLETE', output.getvalue())


if __name__ == '__main__':
    unittest.main()
