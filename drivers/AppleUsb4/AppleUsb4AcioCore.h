/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Apple ACIO (USB4 host router complex) bring-up and teardown.
 *
 * Ops-driven and pure: this file decides the ORDER of operations and the
 * register VALUES, and calls back into the shell for every side effect. It
 * performs no MMIO, no allocation and no waiting of its own. The whole
 * sequence is therefore executable against a fake register file on a
 * development Mac, which matters because getting the order wrong on real
 * hardware does not produce an error -- it produces a synchronous external
 * abort that reboots the machine before it can say why.
 *
 * THE SEQUENCE, AND WHY IT IS THIS ONE
 * ------------------------------------
 * The ACIO complex is a Cortex-M3 that owns the USB4 host router. Almost none
 * of its MMIO decodes until the core is running, so the order below is not a
 * preference:
 *
 *   1. power domains -> PWRGATE (state 5) on logical domains 0,1,2
 *   2. the Type-C PHY is driven into USB4/TBT routed mode         [task #18]
 *   3. power domains -> ACTIVE (state 7), including logical domain 4
 *   4. CIO block init handshake: request, then wait for done
 *   5. release the M3: read rc+0x0c, OR in bit 1, write it back
 *   6. RTKit boot over the M3 mailbox
 *   7. poll rc+0xa8 until (x & 0x7f000000) == 0x01000000
 *   8. apply the RC and NHI tunables
 *   9. DART / DMA protection, then the NHI rings
 *
 * Steps 5-7 are the ones a previous host-side implementation did not have.
 * MEASURED consequence: reading rc+0xa8 without them faulted at
 * FAR 0xb01ac00a8 / ESR 0x96000010 and rebooted the target, three times.
 *
 * Corroboration for 4-7, register for register, from two implementations that
 * were written independently of each other:
 *   Linux drivers/thunderbolt/apple.c:542-574 (`apple_cio_start`)
 *   Mu    AppleUsb4BringupDxe/AppleUsb4Core.c:352-366 (`as_usb4_start`)
 *
 * Step 5 is a read-modify-write rather than Linux's bare store because
 * Apple's own `enableEmbeddedCPU` reads the register, logs "Current LSTX
 * State" and RMWs it. The other fields of rc+0x0c are undocumented, and
 * unknown-and-preserved beats unknown-and-cleared.
 */

#ifndef NTASI_APPLE_USB4_ACIO_CORE_H
#define NTASI_APPLE_USB4_ACIO_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* CIO block control/status. Linux maps this as the `ctrl` reg on t8103
 * (apple.c:79-81); on T6020 it is reached through the PMGR reconfiguration
 * slot, so the shell supplies the accessor rather than an address. */
#define NTASI_ACIO_CTRL_STATUS 0x00u
#define NTASI_ACIO_CTRL_INIT_REQ 1u
#define NTASI_ACIO_CTRL_INIT_DONE 4u

/* Router-complex window. */
#define NTASI_ACIO_M3_CTRL 0x0cu
#define NTASI_ACIO_M3_CTRL_START (1u << 1)
#define NTASI_ACIO_M3_STAT 0xa8u
#define NTASI_ACIO_M3_STAT_MASK 0x7f000000u
#define NTASI_ACIO_M3_STAT_READY 0x01000000u

/* Apple's vendor-specific router capability and its cable-info register.
 * The host router will not carry a tunnel until the connection manager has
 * described the attached cable here (Linux apple.c:99-107, 438-444). */
#define NTASI_ACIO_VSE_APPLE 0x00u
#define NTASI_ACIO_VSE_APPLE_CABLE_INFO 0x01u
#define NTASI_ACIO_CABLE_PRESENT (1u << 0)
#define NTASI_ACIO_CABLE_ORIENTATION_REVERSE (1u << 1)
#define NTASI_ACIO_CABLE_ACTIVE (1u << 2)
#define NTASI_ACIO_CABLE_LINK_TRAINING (1u << 3)
#define NTASI_ACIO_CABLE_20_GBPS (1u << 4)
#define NTASI_ACIO_CABLE_LEGACY_ADAPTER (1u << 9)
#define NTASI_ACIO_CABLE_TBT2_3 (1u << 10)

/* Budgets. Linux allows the block-init handshake 100 ms and the firmware
 * readiness poll 500 ms (apple.c:543-544, 568-569). RTKit's boot is a
 * multi-message negotiation that precedes the readiness poll, so it gets its
 * own, larger budget rather than sharing one. */
#define NTASI_ACIO_INIT_POLL_US 100u
#define NTASI_ACIO_INIT_TIMEOUT_US 100000u
#define NTASI_ACIO_READY_POLL_US 100u
#define NTASI_ACIO_READY_TIMEOUT_US 500000u
#define NTASI_ACIO_RTKIT_TIMEOUT_US 1000000u

/* Apple's logical power-domain indices. NOT raw ADT `clock-gates` subscripts:
 * `NHIGenericACIO::setARMIODevicePowerState` remaps the caller's index before
 * dispatch when the gate count exceeds 3, which it does on this part. The
 * remap lives in ntasi_acio_power_domain_index() so it is decided by a host
 * test rather than by a boot. */
#define NTASI_ACIO_LOGICAL_DOMAIN_COUNT 4u

enum ntasi_acio_phase {
    NTASI_ACIO_PHASE_OFF = 0,
    NTASI_ACIO_PHASE_POWERED_INITIAL,
    NTASI_ACIO_PHASE_PHY_ROUTED,
    NTASI_ACIO_PHASE_POWERED_RUNNING,
    NTASI_ACIO_PHASE_BLOCK_READY,
    NTASI_ACIO_PHASE_M3_RUNNING,
    NTASI_ACIO_PHASE_FIRMWARE_READY,
    NTASI_ACIO_PHASE_NHI_READY,
    NTASI_ACIO_PHASE_FAILED,
};

/* One bounded code per failure path. The high byte is the phase, the low byte
 * the condition, matching the m1n1 host-side ABI so a guest failure and a
 * pre-boot failure are named the same way. */
enum ntasi_acio_error {
    NTASI_ACIO_OK = 0,
    NTASI_ACIO_ERR_ARGUMENT = 0x0101,
    NTASI_ACIO_ERR_PHASE = 0x0102,
    NTASI_ACIO_ERR_POWER_INITIAL = 0x0201,
    NTASI_ACIO_ERR_POWER_RUNNING = 0x0202,
    NTASI_ACIO_ERR_BLOCK_INIT = 0x0203,
    NTASI_ACIO_ERR_PHY = 0x0301,
    NTASI_ACIO_ERR_M3_START = 0x0407,
    NTASI_ACIO_ERR_M3_RTKIT = 0x040a,
    NTASI_ACIO_ERR_FW_READY = 0x0404,
    NTASI_ACIO_ERR_TUNABLES = 0x0501,
    NTASI_ACIO_ERR_DMA_PROTECTION = 0x0603,
    NTASI_ACIO_ERR_NHI = 0x0608,
    NTASI_ACIO_ERR_CABLE = 0x0901,
};

const char *ntasi_acio_error_name(uint32_t error);
const char *ntasi_acio_phase_name(enum ntasi_acio_phase phase);

struct ntasi_acio_resources {
    uint64_t nhi_base;
    uint64_t nhi_size;
    uint64_t pdf_base;
    uint64_t pdf_size;
    uint64_t rc_base;
    uint64_t rc_size;
    uint64_t hbw_base;
    uint64_t lbw_base;
    uint64_t pcie_adapter_base;
    uint64_t dart_base;
    uint64_t mailbox_base;
    uint64_t sram_iova_base;
    uint64_t sram_phys_base;
    uint64_t sram_size;
    uint32_t power_gate_count;
    uint32_t ring_count;
    uint32_t index;
};

/*
 * Every side effect the bring-up needs. A NULL entry is refused up front
 * rather than crashed on halfway through, because a half-started ACIO complex
 * has to be torn down in the right order and a NULL dereference does not do
 * that.
 *
 * `read32`/`write32` MUST be fault-tolerant on the RC window: an undecoded
 * Apple aperture raises a synchronous external abort rather than reading
 * all-ones. `read32` reports that through its `ok` out-parameter.
 */
struct ntasi_acio_ops {
    uint32_t (*read32)(void *context, uint64_t address, bool *ok);
    bool (*write32)(void *context, uint64_t address, uint32_t value);
    void (*delay_us)(void *context, uint32_t usec);
    uint64_t (*now_us)(void *context);

    /* `logical_mask` is a bitmap over LOGICAL domain indices, already
     * remapped by ntasi_acio_power_domain_index(). */
    bool (*set_power_state)(void *context, uint32_t state, uint32_t logical_mask);
    /* Drive the Type-C PHY into routed USB4/TBT mode. Owned by AppleTypeC. */
    bool (*set_phy_routed)(void *context, bool thunderbolt, bool flipped);
    void (*clear_phy_routed)(void *context);
    /* The CIO block init handshake. On t8103 this is a register in a dedicated
     * window; on T6020 it is a PMGR reconfiguration slot pulse. The shell owns
     * that difference. */
    bool (*block_init_request)(void *context);
    bool (*block_init_done)(void *context, bool *done);

    bool (*rtkit_boot)(void *context, uint32_t timeout_us);
    void (*rtkit_shutdown)(void *context);

    bool (*apply_tunables)(void *context, const struct ntasi_acio_resources *resources);
    bool (*dma_protection_start)(void *context);
    void (*dma_protection_stop)(void *context);
    bool (*nhi_start)(void *context, const struct ntasi_acio_resources *resources,
                      uint32_t cable_info);
    void (*nhi_stop)(void *context);
};

struct ntasi_acio_controller {
    struct ntasi_acio_resources resources;
    const struct ntasi_acio_ops *ops;
    void *context;
    enum ntasi_acio_phase phase;
    uint32_t last_error;
    uint32_t last_error_detail;
    uint32_t cable_info;
    uint32_t m3_control_before;
    uint32_t m3_control_after;
    /* Teardown must undo exactly what was done, in reverse. Each flag is set
     * BEFORE the operation it guards, so an operation that fails halfway is
     * still unwound. */
    bool power_initial_done;
    bool phy_routed_done;
    bool power_running_done;
    bool rtkit_attempted;
    bool dma_protection_attempted;
    bool nhi_attempted;
};

/*
 * Apple's LOGICAL -> ADT `clock-gates` subscript remap.
 *
 * `NHIGenericACIO::setARMIODevicePowerState` computes
 *     w9 = (logical == 4) ? 0 : logical + 1
 * and applies it only when the power-gate count is greater than 3. J414s
 * `acio1` has four gates, so the remap IS active here and logical {0,1,2,4}
 * become ADT {1,2,3,0}. Passing raw subscripts instead PWRGATEs the parent
 * domain, which Apple's own bring-up never touches.
 */
int ntasi_acio_power_domain_index(uint32_t gate_count, uint32_t logical, uint32_t *adt_index);

/* Translate a Type-C cable contract into Apple's VSE cable-info word. */
int ntasi_acio_cable_info(bool thunderbolt, bool active_cable, bool link_training,
                          bool twenty_gbps, bool legacy_adapter, bool flipped,
                          uint32_t *cable_info);

/* Decide the M3 release value from the value that was read. */
int ntasi_acio_m3_release_value(uint32_t current, uint32_t *next);

/* True once the firmware-state register reports ready. */
bool ntasi_acio_firmware_ready(uint32_t state);

int ntasi_acio_init(struct ntasi_acio_controller *controller,
                    const struct ntasi_acio_resources *resources,
                    const struct ntasi_acio_ops *ops, void *context);

/*
 * Run the whole bring-up. `cable_info` must be non-zero: an ACIO complex
 * brought up with no cable described has nothing to route, and Apple's
 * firmware crashes rather than idling if it is later told about a different
 * cable without an intervening shutdown.
 */
int ntasi_acio_start(struct ntasi_acio_controller *controller, uint32_t cable_info,
                     bool thunderbolt, bool flipped);

/* Reverse of whatever start() actually completed. Safe at any phase. */
void ntasi_acio_stop(struct ntasi_acio_controller *controller);

#endif /* NTASI_APPLE_USB4_ACIO_CORE_H */
