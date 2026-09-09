# Qualified companion source revisions

| Component | Repository branch | Commit |
| --- | --- | --- |
| Linux | [j813](https://github.com/aurora-silicon/linux-aurora/tree/j813) | [c8f85bcfb039](https://github.com/aurora-silicon/linux-aurora/commit/c8f85bcfb03925179bfa6c19c4d28c44efae39ac) |
| Native Linux m1n1 | [j813-linux](https://github.com/aurora-silicon/m1n1-aurora/tree/j813-linux) | [be543d9e16e5](https://github.com/aurora-silicon/m1n1-aurora/commit/be543d9e16e56890efe24e43dc965cacd1dce98d) |
| macOS trace m1n1 | [j813-macos-n1](https://github.com/aurora-silicon/m1n1-aurora/tree/j813-macos-n1) | [dc702bf600dc](https://github.com/aurora-silicon/m1n1-aurora/commit/dc702bf600dcc60d0652a2b5090af66d465db061) |
| U-Boot | [j813-linux](https://github.com/aurora-silicon/u-boot/tree/j813-linux) | [49b1cdbb911c](https://github.com/aurora-silicon/u-boot/commit/49b1cdbb911ceeec99125fdb9f7826f279cd0d20) |

The native Linux and macOS tracing carriers have different bases and remain
separate branches. These revisions preserve the hardware-tested code paths;
no default branch was merged or force-pushed.

Validation before publication: source copies are byte-identical to the lab
workbench except this publication documentation; Python and shell syntax
checks, PTE accounting, N1 runtime attachment, and native boot-policy
regressions pass. The boot-policy test uses the captured resident stub for
its negative path case, so a later valid guest capture cannot invalidate
the fixture. Firmware and other private inputs remain on the lab host.
