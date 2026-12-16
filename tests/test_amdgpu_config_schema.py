"""Validate rendered CI scenarios against the client's complete JSON schema.

Pass generated artifacts from NewScenarioConfig, not templates whose FilePath
and prompt inputs have intentionally not been populated yet.
"""
import argparse
import copy
import json
from pathlib import Path

import jsonschema


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--generated-flux', type=Path, required=True)
    parser.add_argument('--ci-scenarios', type=Path, nargs='+', required=True,
                        help='Rendered LLM scenarios from the production CI generator')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    schema = json.loads((root / 'data/ConfigSchema.json').read_text(encoding='utf-8-sig'))
    cls = jsonschema.validators.validator_for(schema)
    cls.check_schema(schema)
    validator = cls(schema)
    flux = json.loads(args.generated_flux.read_text(encoding='utf-8-sig'))
    validator.validate(flux)
    config = flux['Scenarios'][0]['ExecutionProviders'][0]['Config']
    assert config['backend'] == 'AMDGPU', 'The supplied artifact is not an AMDGPU scenario'
    print('PASS archived generated AMDGPU FLUX scenario against full client schema')
    for path in args.ci_scenarios:
        value = json.loads(path.read_text(encoding='utf-8-sig'))
        validator.validate(value)
        assert value['Scenarios'][0]['Name'] == 'txt2txt'
        print('PASS custom LLM scenario:', path.name)
    invalid = copy.deepcopy(flux)
    invalid['Scenarios'][0]['ExecutionProviders'][0]['Config']['backend'] = 'UNREGISTERED_BACKEND'
    try:
        validator.validate(invalid)
    except jsonschema.ValidationError:
        print('PASS unknown Diffusers backend remains rejected')
    else:
        raise AssertionError('Unknown backend unexpectedly passed the full schema')
    for backend in ('CUDA', 'MPS', 'RYZENAI'):
        legacy = copy.deepcopy(flux)
        legacy['Scenarios'][0]['ExecutionProviders'][0]['Config']['backend'] = backend
        validator.validate(legacy)
    print('PASS existing Diffusers backend schema compatibility')


if __name__ == '__main__':
    main()
