#!/bin/bash
set -eu
cd "$(dirname "$0")"
cache="$HOME/Library/Caches/cli-supermotion-build"
python3.12 -m venv "$cache/venv"
python="$cache/venv/bin/python"
"$python" -m pip install --disable-pip-version-check --only-binary=:all: PyYAML==6.0.3 nlohmann_json==3.12.0
exec "$python" -B src/tools/build.py
