# Apple AOP bus design

Portable routing core and design for a future Windows bus driver that owns the
Apple Always-On Processor once and enumerates its EPIC services as children.
There is currently no `AppleAopBus.sys`, INF, or hardware path.

## Why a bus is required

Multiple standalone drivers cannot safely share one AOP mailbox and AFK ring.
The deeper problem is not locking: a consumer that drains and filters the ring
advances its read pointer and permanently discards messages intended for other
services. Exactly one component must drain inbound traffic and route it by
endpoint, channel, category, subtype, and call tag.

The intended topology is:

```text
ACPI AOP device
  AppleAopBus (ASC, SRAM, DART, RTKit, AFK, one ring drain)
    AOP service: aop-audio
    AOP service: las
    AOP service: als
```

Service identity is stable by announced name; endpoint/channel addresses may
change after a coprocessor restart. Children must never map the parent mailbox,
rings, or DART directly.

## Implemented core

`AppleAopBusCore.c/.h` provides host-tested service registration, stable child
identity, address refresh across scan generations, inbound routing decisions,
call-tag ownership, and hardware-ID construction. It performs no MMIO,
allocation, or WDF operation.

## Landing gate

The bus refactor should land only after a standalone hardware session records
the AOP boot mode, announced service names, endpoint/channel assignments, and a
successful EPIC call. Until then, publish at most one standalone AOP function
driver per firmware build. The bus must preserve that first-light diagnostic
quality rather than converting a measurable function driver into an opaque
parent failure.

When implemented, the migration includes rebinding audio/lid drivers to child
IDs, moving all RTKit/AFK/DART ownership into the parent, and replacing direct
ring drains with pended child requests.

## Test

```sh
drivers/AppleAopBus/tests/run-host-tests.sh
```

The routing design follows Asahi's AOP platform-driver model; no Rust source is
copied.
