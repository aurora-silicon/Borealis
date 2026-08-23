/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Apple USB4 Native Host Interface -- ring geometry and descriptor codec.
 *
 * Pure, allocation-free, MMIO-free. Every function converts numbers into
 * numbers: offsets, register values, descriptor words. The driver shell does
 * the actual reads and writes. That split is what lets the whole ring layer be
 * tested on a development Mac against a fake register file, on a project where
 * hardware time is scarce and a wrong offset costs a reboot.
 *
 * WHY THIS IS NOT `drivers/thunderbolt/nhi.c`
 * ------------------------------------------
 * The USB4 specification defines a host interface register layout, and Intel
 * NHIs implement it. Apple's does not. Linux needed a whole `tb_nhi_ops`
 * indirection layer -- `ring_desc_base`, `ring_options_base`,
 * `ring_request_irq`, `ring_interrupt_active`, `ring_interrupt_mask` -- plus
 * two new quirks (`QUIRK_RING_START_APPLE`, `QUIRK_NO_DMA_PORT`) before its
 * generic core could drive Apple silicon at all. Nothing that assumes the
 * spec layout can talk to this hardware.
 *
 * AND IT IS NOT T8103's EITHER -- the measured divergence that matters
 * -------------------------------------------------------------------
 * Linux's `drivers/thunderbolt/apple.c` targets `apple,t8103-usb4-nhi` (M1)
 * and uses a **0x20-byte** per-ring MMIO stride with the interrupt registers
 * inside the NHI window at 0xD0000/0xD0010.
 *
 * T6020 (M2 Pro, J414s) differs on both counts, and the ADT proves it rather
 * than suggesting it:
 *
 *   - Stride is **0x4000**, not 0x20. m1n1 carries the same value from an
 *     independent source (the J414s BootKC RE corpus) with an explicit note
 *     that these "are not the packed 0x20-stride t8103 NHI registers"
 *     (`m1n1 src/acio.h:22-25`).
 *   - The ring interrupt/PDF registers are a **separate `reg` window**, not an
 *     offset inside the NHI window. `/arm-io/acio1` reg[1] = 0xb01db0000 with
 *     size **0x30004**, and 0x30004 == 12 rings * 0x4000 + 4. That size is
 *     not a coincidence anyone chose; it is the ring count times this stride
 *     plus one trailing dword, which is only consistent with one reading.
 *
 * Using Linux's 0x20 here would land every ring but ring 0 on the wrong
 * registers -- and ring 0 would appear to work, which is the worst possible
 * failure shape. Hence `NTASI_USB4_RING_STRIDE` is asserted against the PDF
 * window size at runtime (`ntasi_usb4_nhi_validate_geometry`) instead of being
 * trusted.
 *
 * Sources, all cross-checked against each other:
 *   Linux  drivers/thunderbolt/apple.c:88-95, 321-339 (t8103 layout)
 *   m1n1   src/acio.h:17-39, src/acio_type5.c (T6020 layout, BootKC-derived)
 *   ADT    /arm-io/acio1 reg[0..5], SHA-256
 *          93d96b4a3ea736288278606b723f263361c6ae6c3d5c4f24f08f6f7a73f4b66e
 */

#ifndef NTASI_APPLE_USB4_NHI_CORE_H
#define NTASI_APPLE_USB4_NHI_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* MEASURED from `/arm-io/acio1 interrupts`: 24 entries, 0x58c..0x597 then
 * 0x580..0x58b -- twelve TX followed by twelve RX, matching Linux's
 * "txring0..11, rxring0..11" interrupt-names on t8103. */
#define NTASI_USB4_RING_COUNT 12u
#define NTASI_USB4_IRQ_COUNT (NTASI_USB4_RING_COUNT * 2u)

/* Ring register block bases, relative to the NHI window. Identical to t8103;
 * only the stride between rings differs. */
#define NTASI_USB4_TX_RING_BASE 0x10000u
#define NTASI_USB4_RX_RING_BASE 0x80000u

/* T6020, NOT t8103's 0x20. See the file comment. */
#define NTASI_USB4_RING_STRIDE 0x4000u

/* Offsets within one ring's register block. */
#define NTASI_USB4_RING_BASE_LO 0x00u
#define NTASI_USB4_RING_BASE_HI 0x04u
#define NTASI_USB4_RING_SIZE 0x0cu
#define NTASI_USB4_RING_CONTROL 0x10u
#define NTASI_USB4_RING_PDF 0x14u
#define NTASI_USB4_RX_DISABLE_DONE 0x18u
#define NTASI_USB4_TX_DISABLE_DONE 0x1cu

/* Ring control bits. */
#define NTASI_USB4_RING_ENABLE 0x80000000u
#define NTASI_USB4_RX_RAW_MODE 0x40000000u

/* Descriptor metadata bits. */
#define NTASI_USB4_DESC_COMPLETE 0x00200000u
#define NTASI_USB4_DESC_SW_SEED 0x00400000u

/* Protocol Defined Field values carried in a frame's EOF nibble. */
#define NTASI_USB4_PDF_CONFIG_READ 1u
#define NTASI_USB4_PDF_CONFIG_WRITE 2u
#define NTASI_USB4_PDF_CONFIG_ERROR 3u
#define NTASI_USB4_PDF_EVENT 5u
#define NTASI_USB4_PDF_XDOMAIN_REQUEST 6u
#define NTASI_USB4_PDF_XDOMAIN_RESPONSE 7u

/* Apple's control path uses a 17-entry receive ring with 256-byte frames. */
#define NTASI_USB4_CONTROL_RING 0u
#define NTASI_USB4_CONTROL_RING_SIZE 17u
#define NTASI_USB4_CONTROL_FRAME_SIZE 0x100u

enum ntasi_usb4_ring_direction {
    NTASI_USB4_RING_TX = 0,
    NTASI_USB4_RING_RX = 1,
};

enum ntasi_usb4_nhi_result {
    NTASI_USB4_NHI_OK = 0,
    NTASI_USB4_NHI_ERR_ARGUMENT = -1,
    NTASI_USB4_NHI_ERR_GEOMETRY = -2,
    NTASI_USB4_NHI_ERR_RANGE = -3,
};

/* One 16-byte NHI ring descriptor, in hardware layout. */
struct ntasi_usb4_descriptor {
    uint64_t address;
    uint32_t metadata;
    uint32_t reserved;
};

/*
 * Refuse a geometry that does not agree with the ADT.
 *
 * `pdf_window_size` is the size of `/arm-io/acioN` reg[1]. The relationship
 * `size == ring_count * stride + 4` is what identifies the stride, so it is
 * checked rather than assumed: if a future SoC moves to the packed t8103
 * layout, this refuses at probe instead of writing ring 3's enable bit into
 * whatever occupies ring 0 + 0x60.
 */
int ntasi_usb4_nhi_validate_geometry(uint64_t nhi_window_size, uint64_t pdf_window_size,
                                     uint32_t ring_count);

/* Byte offset of a ring's register block within the NHI window. */
int ntasi_usb4_nhi_ring_offset(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                               uint32_t *offset);

/*
 * Byte offset of a ring's block within the PDF/interrupt window.
 *
 * Deliberately a separate entry point from `ntasi_usb4_nhi_ring_offset` even
 * though the arithmetic currently coincides: they index two different `reg`
 * windows, and collapsing them would make a future divergence silent.
 */
int ntasi_usb4_nhi_pdf_offset(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                              uint32_t *offset);

/*
 * The interrupt index a ring occupies in the ADT `interrupts` array.
 * TX rings come first, then RX -- MEASURED from the ADT ordering, and the
 * same convention Linux uses (`apple_cio_ring_index`, apple.c:234-242).
 */
int ntasi_usb4_nhi_irq_index(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                             uint32_t ring_count, uint32_t *index);

/* Ring size register value. */
int ntasi_usb4_nhi_size_value(uint32_t entries, uint32_t *value);

/*
 * Ring control register value for an enable.
 *
 * RX rings are enabled in RAW mode: the control transport wants whole frames
 * with their PDF intact, not the hardware's cooked interpretation.
 */
int ntasi_usb4_nhi_control_value(enum ntasi_usb4_ring_direction direction, bool raw,
                                 uint32_t *value);

/*
 * RX PDF filter register value.
 *
 * `+0x14` on an RX ring is {[31:16] SOF mask, [15:0] EOF mask}, each a bitmap
 * over the sixteen possible PDF values. `+0x14` on a TX ring is the shared
 * buffer credit allocation and means something else entirely, so this refuses
 * a TX direction rather than writing a filter into a credit register.
 */
int ntasi_usb4_nhi_rx_pdf_value(enum ntasi_usb4_ring_direction direction, uint16_t sof_mask,
                                uint16_t eof_mask, uint32_t *value);

/* Seed a TX descriptor for a frame the AP is submitting. */
int ntasi_usb4_nhi_seed_tx(struct ntasi_usb4_descriptor *descriptor, uint64_t iova,
                           uint32_t length, uint8_t pdf);

/* Seed an RX descriptor for a buffer the AP is posting. */
int ntasi_usb4_nhi_seed_rx(struct ntasi_usb4_descriptor *descriptor, uint64_t iova,
                           uint32_t capacity);

/*
 * Decode a completed RX descriptor.
 *
 * Returns NTASI_USB4_NHI_ERR_RANGE -- not OK with a zero length -- when the
 * hardware reports a frame longer than the buffer that was posted for it. A
 * silently truncated frame is a memory-safety question, not a length question.
 */
int ntasi_usb4_nhi_parse_rx(const struct ntasi_usb4_descriptor *descriptor, uint32_t capacity,
                            uint32_t *length, uint8_t *pdf, bool *complete);

/* True once the hardware has written back completion for this descriptor. */
bool ntasi_usb4_nhi_descriptor_complete(const struct ntasi_usb4_descriptor *descriptor);

/*
 * Doorbell value announcing that the producer index has advanced to `index`.
 * The caller owns the release barrier that must precede the store.
 */
int ntasi_usb4_nhi_doorbell(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                            uint32_t index, uint32_t ring_entries, uint32_t *offset,
                            uint32_t *value);

/*
 * Interrupt enable/status are a single 32-bit register pair on t8103
 * (0xD0000 status, 0xD0010 enable, bit == ring index). On T6020 the same two
 * registers live in the separate PDF window. Both are expressed as
 * "which bit, in which window" so the shell can bind them per SoC.
 */
int ntasi_usb4_nhi_irq_bit(enum ntasi_usb4_ring_direction direction, uint32_t ring,
                           uint32_t ring_count, uint32_t *mask);

#endif /* NTASI_APPLE_USB4_NHI_CORE_H */
