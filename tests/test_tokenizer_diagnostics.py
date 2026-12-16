"""Exercise the built tokenizer C ABI without model weights or inference.

Run: python tests/test_tokenizer_diagnostics.py path/to/tokenizer.dll
"""

import ctypes
import json
from pathlib import Path
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor


def check(library):
    dll = ctypes.CDLL(str(Path(library).resolve()))
    dll.create_tokenizer.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_int)]
    dll.create_tokenizer.restype = ctypes.c_void_p
    dll.get_tokenizer_last_error.argtypes = []
    dll.get_tokenizer_last_error.restype = ctypes.c_char_p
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
    print("PASS tokenizer null input, malformed JSON, status, and thread isolation")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    check(sys.argv[1])
