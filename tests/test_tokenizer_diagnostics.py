"""Exercise the built tokenizer C ABI without model weights or inference.

Run: python tests/test_tokenizer_diagnostics.py path/to/tokenizer.dll
"""

import ctypes
import json
from pathlib import Path
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor


def check(library):
    dll = ctypes.CDLL(str(Path(library).resolve()))
    dll.create_tokenizer.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_int)]
    dll.create_tokenizer.restype = ctypes.c_void_p
    dll.get_tokenizer_last_error.argtypes = []
    dll.get_tokenizer_last_error.restype = ctypes.c_char_p
    dll.destroy_tokenizer.argtypes = [ctypes.c_void_p]
    dll.destroy_tokenizer.restype = None
    status = ctypes.c_int(123)
    assert not dll.create_tokenizer(None, ctypes.byref(status))
    assert status.value == -1
    assert dll.get_tokenizer_last_error() == b"Tokenizer directory is null"
    with tempfile.TemporaryDirectory(prefix="tokenizer-diagnostics-") as temporary:
        directory = Path(temporary)
        (directory / "tokenizer_config.json").write_text(
            json.dumps({"tokenizer_class": "Qwen2Tokenizer"}), encoding="utf-8"
        )
        (directory / "tokenizer.json").write_text("{ invalid JSON", encoding="utf-8")

        def invalid_json():
            status = ctypes.c_int(123)
            assert not dll.create_tokenizer(str(directory).encode(), ctypes.byref(status))
            assert status.value == -1
            detail = dll.get_tokenizer_last_error()
            assert detail and detail != b"create_tokenizer returned null"
            assert detail != b"Tokenizer directory is null"
            return detail.decode(errors="replace")

        with ThreadPoolExecutor(max_workers=1) as executor:
            print("Invalid JSON diagnostic:", executor.submit(invalid_json).result())
        # Another thread's failure must not replace the caller's diagnostic.
        assert dll.get_tokenizer_last_error() == b"Tokenizer directory is null"
        # Exact rejected production subpattern; retain Unicode Mark classes.
        pattern = r"[^\r\n\p{L}\p{N}]?[\p{L}\p{M}]+|\p{N}| ?[^\s\p{L}\p{M}\p{N}]+[\r\n]*"
        visible = list(range(33, 127)) + list(range(161, 173)) + list(range(174, 256))
        alphabet = dict(zip(visible, visible))
        extra = 0
        for byte in range(256):
            if byte not in alphabet:
                alphabet[byte] = 256 + extra
                extra += 1
        vocab = {chr(codepoint): byte for byte, codepoint in alphabet.items()}
        vocab['<|endoftext|>'] = 256
        value = {'version': '1.0', 'added_tokens': [], 'normalizer': None,
                 'pre_tokenizer': {'type': 'Split', 'pattern': {'Regex': pattern}, 'behavior': 'Isolated', 'invert': False},
                 'decoder': {'type': 'ByteLevel', 'add_prefix_space': False, 'trim_offsets': True, 'use_regex': True},
                 'model': {'type': 'BPE', 'vocab': vocab, 'merges': [], 'unk_token': None}}
        (directory / 'tokenizer_config.json').write_text(json.dumps({
            'tokenizer_class': 'Qwen2Tokenizer', 'bos_token': '<|endoftext|>',
            'eos_token': '<|endoftext|>', 'unk_token': '<|endoftext|>', 'add_prefix_space': False}), encoding='utf-8')
        # This tiny fixture is an exact metadata-only copy from the pinned HF
        # tokenizer: entire Sequence plus its real ByteLevel decoder settings.
        metadata = json.loads(Path(__file__).with_name('qwen35_tokenizer_metadata.json').read_text(encoding='utf-8'))
        for label, pre_tokenizer, decoder in (
                ('rejected-subpattern', value['pre_tokenizer'], value['decoder']),
                ('full-production-sequence', metadata['pre_tokenizer'], metadata['decoder'])):
            value['pre_tokenizer'] = pre_tokenizer
            value['decoder'] = decoder
            (directory / 'tokenizer.json').write_text(json.dumps(value), encoding='utf-8')
            status = ctypes.c_int(123)
            started = time.perf_counter()
            handle = dll.create_tokenizer(str(directory).encode(), ctypes.byref(status))
            detail = dll.get_tokenizer_last_error()
            assert handle and status.value == 0, (detail or b'').decode(errors='replace')
            dll.destroy_tokenizer(handle)
            print(f'PASS Qwen regex {label} C ABI create/destroy elapsed_ms={(time.perf_counter() - started) * 1000:.3f}')
    print("PASS tokenizer null input, malformed JSON, status, and thread isolation")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    check(sys.argv[1])
