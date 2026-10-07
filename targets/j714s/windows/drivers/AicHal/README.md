# AIC HAL extension

Windows ARM64 HAL extension for Apple Interrupt Controller targets. Portable
AIC1/AIC2/AIC3 logic lives in [`../AppleAic`](../AppleAic); this directory is
the loadable Windows adapter and packaging project.

The produced binary remains `HalExtAppleInterruptController.dll` for Windows
installation compatibility. The repository component is named `AicHal`.

Build from macOS with:

```sh
tools/driver build aic-hal
```
