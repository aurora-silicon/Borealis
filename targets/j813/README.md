# J813 MacBook Air M5 target

This target integrates the T8142 work imported from `OtherResources/Windows On
Silicon` with Aurora's existing build and boot supervisor.

The current gate is intentionally narrow:

- hardware: MacBook Air M5, `Mac17,3`, board `J813`;
- m1n1 source: sibling `m1n1-windows`;
- Mu platform: `Platform/MacBookAir2026Pkg`;
- profile: `uefi-shell-aic`; and
- expected result: visible UEFI shell or a useful m1n1/Mu trace.

It does not yet accept a WinPE image and does not claim Windows boots. Build and
validate without touching hardware:

```sh
export AURORADBG_TARGET=j813
abg m1n1 build
abg mu build --profile uefi-shell-aic
abg boot validate --profile uefi-shell-aic
```

When the Air is already at the resident m1n1 proxy, `abg boot start --profile
uefi-shell-aic` validates both manifests, RAM-chainloads the merged m1n1 image,
and launches the J813 Mu firmware while retaining the primary trace.
