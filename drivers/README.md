# Windows drivers

Each directory contains one Windows driver or one shared driver component.
Use `tools/driver list` to see the supported build names and `tools/driver
build <name>` to build a driver with the repository toolchain.

Driver READMEs are intentionally short. They describe the Windows-visible
contract, current status, supported hardware, safety constraints, and exact
build/test entry points. Stable implementation details belong beside the code;
hardware observations belong in target-specific integration documentation.
Investigation history is available from Git and should not be repeated here.

Status terms used by driver READMEs:

- **Built:** the Windows binary links with the supported ARM64 toolchain.
- **Host-tested:** portable logic passes the driver's host test suite.
- **Hardware-verified:** the stated behavior was observed on named hardware.
- **Planned:** the interface or code may exist, but the end-to-end path has not
  been demonstrated.

Target names such as `j414s` identify measured hardware. They belong in support
tables, target manifests, and target-specific tests—not in generic driver APIs
or implicit defaults.
