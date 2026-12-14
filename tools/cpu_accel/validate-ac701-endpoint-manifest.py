#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only

import argparse
import json
import sys

from jsonschema import Draft202012Validator


def load_json(path):
    with open(path, "r", encoding="utf-8") as stream:
        return json.load(stream)


def main():
    parser = argparse.ArgumentParser(
        description="Validate an AC701 endpoint manifest against its schema"
    )
    parser.add_argument("--schema", required=True)
    parser.add_argument("--manifest", required=True)
    args = parser.parse_args()

    schema = load_json(args.schema)
    manifest = load_json(args.manifest)
    Draft202012Validator.check_schema(schema)
    validator = Draft202012Validator(schema)
    errors = sorted(validator.iter_errors(manifest), key=lambda error: list(error.path))
    if errors:
        for error in errors:
            location = ".".join(str(item) for item in error.path) or "<root>"
            print(f"{location}: {error.message}", file=sys.stderr)
        return 1

    print("AC701_MANIFEST_VALIDATION=PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
