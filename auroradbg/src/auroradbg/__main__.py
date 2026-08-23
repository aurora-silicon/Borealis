# Copyright (c) 2026 Aurora Silicon

AURORADBG_NOT_IMPORTABLE = (
    "python -m auroradbg entry point: importing this module is defined to run "
    "the CLI and raise SystemExit, so the reload sweep compiles it instead"
)

from .cli import main  # noqa: E402

raise SystemExit(main())
