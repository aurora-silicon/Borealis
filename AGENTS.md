This project is bring-up of Windows on Arm on Apple Silicon Macs, based on previous work on Asahi Linux.

`AuroraSilicon` repo contains the drivers & the main AIC HAL extension that allows Windows to talk in terms of Apple's interrupt controller.

It depends on `m1n1` bootloader, forked from Asahi Linux, and Project Mu for UEFI on Apple Silicon. Both are placed adjacent, `../m1n1 ` and `../mu`.

Aurora Debug CLI i.e. `abg` is used to manage all the workflows, from building m1n1, mu to booting Windows and debugging it live on a Mac connected over USB-C (must have m1n1 proxy setup already as default boot object).

`abg` CLI is the entire toolchain for developing Windows drivers for Apple Silicon Macs through iteration & live hardware testing. 

Read `docs/REFERENCE.md` in `auroradbg` for CLI reference for full boot/debugging workflow.


## Testing and collaboration

- Use the Context Mode plugin when it reduces low-signal output.
- Fan independent reviews and implementation work out to isolated agents.
- Never write unit tests after you write code.
- Highly prefer E2E tests as the sole testing mechanism. Use them to verify complex features and produce a verifiable, repeatable artifact.
- If a system must be tested in isolation, first write down all the ways it could fail, then write the code.
- Remove unit tests that add no real failure coverage beyond the E2E tests. Preserve distinct failure coverage, including unsupported hardware generations.
