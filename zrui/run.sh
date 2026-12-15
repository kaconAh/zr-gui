#!/usr/bin/env bash
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
PY="$(brew --prefix python@3.12)/bin/python3.12"
exec "$PY" -I "$DIR/server.py" "$@"
