"""Validate a rendered image scenario against main's complete schema."""
import argparse
import copy
import json
from pathlib import Path

import jsonschema


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('scenario', type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    schema = json.loads((root / 'data/ConfigSchema.json').read_text(encoding='utf-8-sig'))
    cls = jsonschema.validators.validator_for(schema)
    cls.check_schema(schema)
    validator = cls(schema)
    scenario = json.loads(args.scenario.read_text(encoding='utf-8-sig'))
    validator.validate(scenario)
    for backend in ('AMDGPU', 'CUDA', 'MPS', 'RYZENAI'):
        candidate = copy.deepcopy(scenario)
        candidate['Scenarios'][0]['ExecutionProviders'][0]['Config']['backend'] = backend
        validator.validate(candidate)
    candidate['Scenarios'][0]['ExecutionProviders'][0]['Config']['backend'] = 'UNKNOWN'
    try:
        validator.validate(candidate)
    except jsonschema.ValidationError:
        print('PASS full schema: AMDGPU and existing backends accepted; unknown backend rejected')
    else:
        raise AssertionError('Unknown backend accepted')


if __name__ == '__main__':
    main()
