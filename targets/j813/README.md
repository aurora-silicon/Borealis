# J813 MacBook Air M5 target

This target integrates the T8142 work imported from `OtherResources/Windows On
Silicon` with Aurora's existing build and boot supervisor.

The `launch-uefi.sh` gate is intentionally narrow:

- hardware: MacBook Air M5, `Mac17,3`, board `J813`;
- m1n1 source: sibling `m1n1`;
- Mu platform: `Platform/MacBookAir2026Pkg`;
- profile: `uefi-shell-aic`; and
- expected result: visible UEFI shell or a useful m1n1/Mu trace.

This launcher's UEFI-only scope is not the overall Windows status. Later
hardware work demonstrated Windows installation/internal-SSD boot and built-in
keyboard/trackpad input (commits `c04f0ac` and `0b36f7b`). See the
[Windows continuation](../../docs/j813-windows-bringup.md) for remaining work
and current target ownership. Build and validate this UEFI profile without
touching hardware:

```sh
export AURORADBG_TARGET=j813
abg m1n1 build
abg mu build --profile uefi-shell-aic
abg boot validate --profile uefi-shell-aic
```

When the Air is already at the resident m1n1 proxy, `abg boot start --profile
uefi-shell-aic` validates both manifests, RAM-chainloads the merged m1n1 image,
and launches the J813 Mu firmware while retaining the primary trace.
