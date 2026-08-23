#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
python=${PYTHON:-python3}

test -x "$root/.venv/bin/python" || "$python" -m venv "$root/.venv"
"$root/.venv/bin/python" -m pip install --disable-pip-version-check -e "$root"
echo "abg ready: $root/.venv/bin/abg"
