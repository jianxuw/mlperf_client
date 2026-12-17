"""Read-only preflight of the exact x64 OGA package and client C API inventory."""
import argparse
import hashlib
from pathlib import Path
import re
import zipfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('package', type=Path)
    args = parser.parse_args()
    assert hashlib.sha256(args.package.read_bytes()).hexdigest() == '429f13b81f0add73172ea87671e33e24a6289832fa1cd8682e95173f17192709'
    root = Path(__file__).resolve().parents[1]
    source = (root / 'src/CIL/IHV/WindowsML/src/LLM/llm_inference.cpp').read_text(encoding='utf-8')
    source += (root / 'src/CIL/IHV/WindowsML/src/base_inference.cpp').read_text(encoding='utf-8')
    with zipfile.ZipFile(args.package) as package:
        header = package.read('build/native/include/ort_genai_c.h').decode()
        for suffix in ('onnxruntime-genai.dll', 'onnxruntime-genai.lib',
                       'onnxruntime-genai-cuda.dll', 'onnxruntime-genai-cuda.lib'):
            assert len(package.read('runtimes/win-x64/native/' + suffix)) > 0
        symbols = set(re.findall(r'\b(Oga[A-Z]\w*)\s*\(', source))
        missing = sorted(name for name in symbols if not re.search(r'\b' + name + r'\s*\(', header))
        assert not missing, missing
    print(f'PASS fixed OGA0.20 package identity, bundled sidecar and {len(symbols)} static client API names (not a native ABI/build test)')


if __name__ == '__main__':
    main()
