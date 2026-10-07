# M5 Windows NVMe DMA integration failure matrix

Recorded before implementation, 2026-10-05. The current target remains the
working stagev36 WinPE baseline. No SSD write validation is authorized here.

The existing sptm2mmio NVMe ABI accepts guest IPA queue/TCB addresses but
native physical PRPs. Linux's identity banks satisfy that contract. Windows'
low bank does not. Windows must resolve its owned common-buffer IPA range to
native DMA physical addresses before constructing hardware-visible SQEs.

Extension: advertise native-address support separately. A resolve operation
returns the native address only for a nonempty range wholly inside one owned
guest RAM bank. An explicit native-address flag allows queue and TCB fields
to name the resolved physical range; all are revalidated against guest RAM.
Legacy zero-flag behavior remains unchanged. This does not grant new memory,
change ownership, alter protection, or map firmware-private allocations.

Failure cases to cover before deployment:
- Feature absent: M5 driver refuses binding before touching protected MMIO.
- Empty, wrapping, cross-bank, or non-owned resolution: no native call.
- Native queue/TCB outside owned RAM: no native call.
- Unknown flags, wrong operation, invalid queue/tag/depth: no native call.
- Valid low and high/identity bank: exact translation, no alias ambiguity.
- Queue register order matches working Linux INIT/CG/admin/IOQA/IOCQ/IOSQ.
- Payload PRPs and PRP list must remain entirely inside owned RAM; native TCB
  copy may be prepared, but the guest original stays unchanged.
- Busy UNMAP must retain DMA storage and tag; no reuse or free on failure.
- Existing Linux zero-flag requests retain their original addresses/results.
- Driver pool retains guest physical address separately from device DMA
  address; batches always name guest IPA, not device address.
- StorPort ISR and submission share queue synchronization, without a new
  permanent polling core or reduced queue depth/concurrency workaround.

Validation artifact: replay actual mediated queue/map/unmap batches against
owned-bank translation and captured native-call arguments, followed by ARM64
stage build. Driver start/Identify/GPT read on the real M5 is required before
claiming storage support. Host replay and a build are not hardware evidence.
