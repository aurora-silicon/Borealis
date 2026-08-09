# Aurora targets

Each target lives in `targets/<target>/target.json`. `AURORADBG_TARGET` selects
one target; there is no implicit board fallback in `abg`.

Workspace-local development may set the selection in the ignored root `.env`:

```text
AURORADBG_TARGET=j414s
```

`aurora.target.v2` keeps board data out of reusable orchestration code. A
target manifest owns:

- boot runner and artifact roots;
- generic m1n1 and Mu builder paths;
- default Mu profile and required features;
- USB port numbers and Windows MMIO aliases;
- MTP staging alias geometry;
- USB4 router adapter topology; and
- optional hash-pinned acceptance candidates.

Builders receive the selected target explicitly. Artifacts must record it in
their manifest. Readers continue to accept the old J414s-only schemas during
the migration, but new targets must emit the generic schemas.

Target names are allowed in target directories, measured fixtures, hardware
support tables, and compatibility entry points. Generic APIs, feature flags,
and manifest schemas should describe capability rather than a board name.
