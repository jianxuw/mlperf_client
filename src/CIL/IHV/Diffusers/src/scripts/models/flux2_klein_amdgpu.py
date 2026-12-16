# Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
# Licensed under the MIT License.
"""FLUX.2 klein ORT HIP kernels for the embedded Diffusers IHV.

Numerical algorithm adapted from Ryzen-AI-CI rocm/ci/sd/txt2img_flux2.py,
baseline 4960e0cd. This module has no CLI and executes through Runtime.generate.
Only the verified static 1024x1024, batch-one, four-step export is supported.
"""
from __future__ import annotations

import gc
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import time

import numpy as np

EP = "AMDGPUExecutionProvider"
FLOAT_TYPES = {"tensor(float16)": np.float16, "tensor(float)": np.float32}
_registered_library = None
_dll_handles = []


def finite(name, values):
    if not np.isfinite(values).all():
        raise RuntimeError(f"Non-finite {name}")


def flux_sigmas(steps, image_seq_len):
    a1, b1, a2, b2 = 8.73809524e-05, 1.89833333, 0.00016927, 0.45666666
    if image_seq_len > 4300:
        mu = a2 * image_seq_len + b2
    else:
        m_200, m_10 = a2 * image_seq_len + b2, a1 * image_seq_len + b1
        a = (m_200 - m_10) / 190.0
        mu = a * steps + m_200 - 200.0 * a
    sigmas = np.linspace(1.0, 1.0 / steps, steps).astype(np.float32)
    return np.append((math.exp(mu) / (math.exp(mu) + (1.0 / sigmas - 1.0))).astype(np.float32), np.float32(0))


def position_ids(height, width, text_len=512):
    img = np.zeros((1, height * width, 4), dtype=np.int64)
    img[0, :, 1], img[0, :, 2] = np.divmod(np.arange(height * width), width)
    txt = np.zeros((1, text_len, 4), dtype=np.int64)
    txt[0, :, 3] = np.arange(text_len)
    return img, txt


def initial_latents(seed, height, width):
    noise = np.random.default_rng(seed).standard_normal((1, 128, height, width)).astype(np.float32)
    return noise.reshape(1, 128, height * width).transpose(0, 2, 1)


def read_bn_stats(path):
    with open(path, "rb") as stream:
        (size,) = struct.unpack("<Q", stream.read(8))
        header, blob = json.loads(stream.read(size)), stream.read()
    def tensor(name):
        entry = header[name]
        start, end = entry["data_offsets"]
        if entry["dtype"] == "BF16":
            value = (np.frombuffer(blob[start:end], np.uint16).astype(np.uint32) << 16).view(np.float32)
        elif entry["dtype"] == "F32":
            value = np.frombuffer(blob[start:end], np.float32)
        else:
            raise ValueError(f"Unsupported BatchNorm statistics dtype: {entry['dtype']}")
        return value.reshape(1, -1, 1, 1)
    return tensor("bn.running_mean"), np.sqrt(tensor("bn.running_var") + 1e-4)


def chat_tokens(tokenizer, prompt):
    text = tokenizer.apply_chat_template([{"role": "user", "content": prompt}], tokenize=False,
                                         add_generation_prompt=True, enable_thinking=False)
    encoded = tokenizer(text, return_tensors="np", padding="max_length", truncation=True, max_length=512)
    return {"input_ids": encoded["input_ids"].astype(np.int64),
            "attention_mask": encoded["attention_mask"].astype(np.int64),
            "position_ids": np.arange(512, dtype=np.int64)[None]}


def encode(session, feeds):
    names = {item.name for item in session.get_inputs()}
    embeds = session.run(["prompt_embeds"], {k: v for k, v in feeds.items() if k in names})[0]
    finite("prompt embeddings", embeds)
    return embeds


def denoise(session, embeds, seed, steps, height, width, callback=None):
    sigmas = flux_sigmas(steps, height * width)
    img_ids, txt_ids = position_ids(height, width)
    dtypes = {item.name: FLOAT_TYPES[item.type] for item in session.get_inputs() if item.type in FLOAT_TYPES}
    embeds = embeds.astype(dtypes["encoder_hidden_states"])
    latents = initial_latents(seed, height, width)
    for index in range(steps):
        velocity = session.run(None, {"hidden_states": latents.astype(dtypes["hidden_states"]),
            "encoder_hidden_states": embeds, "timestep": np.array([sigmas[index]], dtype=dtypes["timestep"]),
            "img_ids": img_ids, "txt_ids": txt_ids})[0].astype(np.float32)
        latents = latents + (sigmas[index + 1] - sigmas[index]) * velocity
        finite("latents", latents)
        if callback is not None:
            callback(index + 1, steps)
    return latents


def decode(session, latents, height, width, mean, std):
    z = latents.transpose(0, 2, 1).reshape(1, 128, height, width)
    z = z * std + mean
    z = z.reshape(1, 32, 2, 2, height, width).transpose(0, 1, 4, 2, 5, 3).reshape(1, 32, 2 * height, 2 * width)
    item = session.get_inputs()[0]
    image = session.run(None, {item.name: z.astype(FLOAT_TYPES[item.type])})[0][0].astype(np.float32)
    finite("decoded image", image)
    return np.round(np.clip(image / 2 + 0.5, 0, 1).transpose(1, 2, 0) * 255).astype(np.uint8)


class HipPipeline:
    """One live ORT session at a time; no hidden CPU EP fallback."""
    def __init__(self, model_path, components, device_id=0):
        self.root = Path(model_path).resolve()
        if self.root.is_file():
            self.root = self.root.parent
        self.device_id = device_id
        self.paths = {name: self.root / name / "model.onnx" for name in ("text_encoder", "transformer", "vae_decoder")}
        self.paths["tokenizer"] = self.root / "tokenizer"
        self.paths["vae_stats"] = self.root / "vae_decoder" / "bn.running_x.safetensors"
        for name, path in self.paths.items():
            if not path.exists():
                raise FileNotFoundError(f"Missing FLUX.2 {name}: {path}")
        for relative in ("text_encoder/qwen3_text_encoder_prompt_embeds_matmulnbits_v2.onnx.data", "transformer/model.onnx.data"):
            path = self.root / relative
            if not path.is_file() or not path.stat().st_size:
                raise FileNotFoundError(f"Missing FLUX.2 external weights: {path}")
        value = components.get("ep_library", "")
        library = Path(value)
        if not value or not library.is_absolute() or not library.is_file():
            raise ValueError("components.ep_library must be an existing absolute plugin library path")
        self.library = library.resolve()
        self.library_hash = hashlib.sha256(self.library.read_bytes()).hexdigest()
        expected = components.get("ep_library_sha256", "")
        if not expected or self.library_hash.lower() != expected.lower():
            raise ValueError("components.ep_library_sha256 must match the prepared EP library")
        self._register()

    def _register(self):
        import onnxruntime as ort
        global _registered_library
        identity = (str(self.library), self.library_hash)
        if _registered_library is not None and _registered_library != identity:
            raise RuntimeError("A different AMDGPU library is already registered in this process")
        if _registered_library is None:
            if any(device.ep_name == EP for device in ort.get_ep_devices()):
                raise RuntimeError("AMDGPU was registered without a verifiable library identity")
            if hasattr(os, "add_dll_directory"):
                _dll_handles.append(os.add_dll_directory(str(self.library.parent)))
            ort.register_execution_provider_library(EP, str(self.library))
            _registered_library = identity
        devices = [device for device in ort.get_ep_devices() if device.ep_name == EP]
        if self.device_id < 0 or self.device_id >= len(devices):
            raise RuntimeError(f"AMDGPU device {self.device_id} unavailable after plugin registration")
        self.device = devices[self.device_id]
        print(f"MLPERF FLUX EP registered: {self.library}; sha256={self.library_hash}; device={self.device_id}", flush=True)

    def session(self, name):
        import onnxruntime as ort
        so = ort.SessionOptions()
        so.add_session_config_entry("session.disable_cpu_ep_fallback", "1")
        so.add_provider_for_devices([self.device], {"profile": "hip"})
        session = ort.InferenceSession(str(self.paths[name]), so, providers=None)
        session.disable_fallback()
        if EP not in session.get_providers():
            raise RuntimeError(f"{name} did not load the requested AMDGPU EP")
        print(f"MLPERF FLUX EP session: {name}; EP={EP}; profile=hip; cpu_fallback=false", flush=True)
        return session

    def evidence(self, name):
        # Called only after the component's synchronous ORT runs have succeeded.
        print(f"MLPERF_AMDGPU_FLUX2_SESSION component={name} provider={EP} library={self.library}", flush=True)

    def generate(self, run, step_callback=None, submodule_callback=None):
        if (run.width, run.height, run.steps, run.guidance_scale) != (1024, 1024, 4, 1.0):
            raise ValueError("This FLUX.2 HIP export requires 1024x1024, four steps, guidance_scale=1")
        if run.negative_prompt:
            raise ValueError("The distilled FLUX.2 HIP export does not use a negative prompt")
        if run.num_images_per_prompt < 1:
            raise ValueError("num_images_per_prompt must be positive")
        from transformers import AutoTokenizer
        def timed(name, fn):
            start = time.perf_counter()
            result = fn()
            if submodule_callback is not None:
                submodule_callback(name, (time.perf_counter() - start) * 1000)
            return result
        def loaded(name):
            return timed("model_load." + name, lambda: self.session(name))
        tokenizer = AutoTokenizer.from_pretrained(str(self.paths["tokenizer"]), local_files_only=True, trust_remote_code=False)
        session = loaded("text_encoder")
        try:
            feeds = timed("tokenizer", lambda: chat_tokens(tokenizer, run.prompt))
            embeds = timed("text_encoder", lambda: encode(session, feeds))
            self.evidence("text_encoder")
        finally:
            del session, tokenizer
            gc.collect()
        seeds = [run.seeds[i % len(run.seeds)] if run.seeds else run.seed for i in range(run.num_images_per_prompt)]
        seeds = [seed if seed >= 0 else int.from_bytes(os.urandom(8), "little") for seed in seeds]
        session = loaded("transformer")
        try:
            latents = [timed("transformer", lambda seed=seed: denoise(session, embeds, seed, 4, 64, 64, step_callback)) for seed in seeds]
            self.evidence("transformer")
        finally:
            del session, embeds
            gc.collect()
        mean, std = read_bn_stats(self.paths["vae_stats"])
        session = loaded("vae_decoder")
        try:
            images = [timed("vae_decoder", lambda latent=latent: decode(session, latent, 64, 64, mean, std)) for latent in latents]
            self.evidence("vae_decoder")
        finally:
            del session
            gc.collect()
        if any(image.shape != (1024, 1024, 3) for image in images):
            raise RuntimeError("FLUX.2 returned an unexpected image shape")
        print(f"MLPERF_AMDGPU_FLUX2_COMPLETE images={len(images)} steps=4 provider={EP}", flush=True)
        return {"images": images}
