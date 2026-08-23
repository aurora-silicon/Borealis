#!/bin/sh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
set -eu

driver_dir=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
PYTHONDONTWRITEBYTECODE=1 \
    python3 -m unittest discover -s "$driver_dir/tests" -p 'test_*.py' -v
