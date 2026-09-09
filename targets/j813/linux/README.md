# J813 Linux and N1 Wi-Fi

The Linux driver and workbench are maintained on
[linux-aurora/j813](https://github.com/aurora-silicon/linux-aurora/tree/j813):

- [N1 driver](https://github.com/aurora-silicon/linux-aurora/tree/j813/drivers/net/wireless/apple/centauri)
- [Build, boot and tracing workbench](https://github.com/aurora-silicon/linux-aurora/tree/j813/tools/aurora/j813)
- [DHCP and bidirectional traffic evidence](https://github.com/aurora-silicon/linux-aurora/blob/j813/tools/aurora/j813/N1-DATA-RINGS.md)

All companion repositories use the single `j813` branch:
[m1n1-aurora](https://github.com/aurora-silicon/m1n1-aurora/tree/j813) and
[U-Boot](https://github.com/aurora-silicon/u-boot/tree/j813).

The earlier source checkpoint remains in this repository's commit history;
there is no duplicate driver source in its current tree. Firmware, generated
images, credentials and private captures remain local inputs.
