/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SPMI_H
#define NTASI_APPLE_SPMI_H

/*
 * Apple SPMI (System Power Management Interface) command/reply codec,
 * host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/spmi.c, spmi.h).
 * SPMI is the bus the PMU and TPS6598x USB-PD/Type-C controller sit on;
 * driver #8 in the driver roadmap. spmi.c drives the peripheral
 * through three MMIO registers (a status word, a 32-bit command/TX-FIFO
 * word, and a 32-bit reply/RX-FIFO word) whose *offsets* differ by SPMI
 * generation, but whose command-word / reply-word *field layout* (spmi.c's
 * `cmd_extra_mask`/`cmd_active_mask`/`cmd_addr_mask`/`cmd_opcode_mask` and
 * `reply_*_mask`) is identical between the two generations spmi.c ships
 * (`regs_gen1`, `regs_gen4`, spmi.c:43-83) -- only the status-FIFO empty
 * bits (and the three register offsets) differ. This seam hoists the
 * generation-invariant CMD/REPLY field masks to shared constants below and
 * only parameterizes what spmi.c itself varies per generation: register
 * offsets and the status-word empty/count masks. No MMIO/UEFI/WDK deps --
 * see README.md for what is left to the runtime.
 *
 * Field layout, transcribed verbatim from spmi.c (m1n1's GENMASK(msb,lsb)
 * convention -- a contiguous bitfield spanning bits lsb..msb inclusive):
 *
 *   cmd_extra_mask           = GENMASK(31, 16)  (spmi.c:48, :69)
 *   cmd_active_mask          = BIT(15)          (spmi.c:49, :70)
 *   cmd_addr_mask            = GENMASK(14, 8)   (spmi.c:50, :71)
 *   cmd_opcode_mask          = GENMASK(7, 0)    (spmi.c:51, :72)
 *   reply_frame_parity_mask  = GENMASK(31, 16)  (spmi.c:53, :74)
 *   reply_ack_mask           = BIT(15)          (spmi.c:54, :75)
 *   reply_addr_mask          = GENMASK(14, 8)   (spmi.c:55, :76)
 *   reply_opcode_mask        = GENMASK(7, 0)    (spmi.c:56, :77)
 *
 *   gen1: status_offset=0x00, cmd_offset=0x04, reply_offset=0x08 (spmi.c:44-46)
 *         status_rx_empty_mask = BIT(24)         (spmi.c:58)
 *         status_rx_count_mask = GENMASK(23, 16) (spmi.c:59)
 *         status_tx_empty_mask = BIT(8)          (spmi.c:60)
 *         status_tx_count_mask = GENMASK(7, 0)   (spmi.c:61)
 *   gen4: status_offset=0x200, cmd_offset=0x210, reply_offset=0x220 (spmi.c:65-67)
 *         status_rx_empty_mask = BIT(30)         (spmi.c:79)
 *         status_rx_count_mask = GENMASK(23, 16) (spmi.c:80)
 *         status_tx_empty_mask = BIT(14)         (spmi.c:81)
 *         status_tx_count_mask = GENMASK(7, 0)   (spmi.c:82)
 *
 * Which generation T6050 uses is an ADT fact (the `gen` property spmi_init()
 * reads, spmi.c:106-120), NOT decided here -- callers pass in
 * ntasi_spmi_regs_gen1 / ntasi_spmi_regs_gen4. Per this project's own
 * research (public upstream implementations), T6050 uses "generation-4 SPMI" -- i.e.
 * ntasi_spmi_regs_gen4 -- but that selection is the caller's/ADT's job, not
 * this seam's.
 *
 * T600x (M1 Pro/Max/Ultra, T6000/T6001/T6002) GAP, audited and left
 * FAIL-CLOSED, not guessed: unlike AppleSartCore's chip->generation mapping
 * (sourced from the real Linux `apple_sart_of_match[]` of_device_id table),
 * no equivalent source exists for SPMI in this workspace. m1n1's own
 * `src/spmi.c` -- the file this header's citations above point at -- is
 * ABSENT from the checked-out m1n1 tree used for this audit (only the
 * Python `proxyclient/m1n1/hw/spmi.py` reference remains; `git log --all
 * --oneline -- '*spmi*'` shows a C driver existed at some past commit but
 * it is not present at the tree's current HEAD). The Asahi Linux tree used
 * for the rest of this audit's T600x sourcing has no SPMI bus driver under
 * drivers/soc/apple (unlike SART, which does -- see AppleSartCore.h), and
 * the T600x SPMI device-tree node
 * (arch/arm64/boot/dts/apple/t600x-die0.dtsi, `nub_spmi0`) carries no
 * `gen`-equivalent property to read the generation from statically -- it
 * falls back to the generic "apple,spmi" compatible, same as T8103's own
 * node (t8103.dtsi, `nub_spmi`), so compatible-string matching cannot
 * distinguish the generations either. Per this project's sourcing rules,
 * this is therefore left UNKNOWN rather than assumed: do not default T600x
 * to ntasi_spmi_regs_gen1 OR ntasi_spmi_regs_gen4 without a live ADT
 * capture of a real M1 Pro/Max/Ultra unit's SPMI node's `gen` property (the
 * same kind of capture the T6050 "generation-4" fact above ultimately rests
 * on).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* GENMASK(h,l): contiguous bit field, bits l..h inclusive (m1n1 types.h). */
#define NTASI_SPMI_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & \
     (((uint64_t)~0ull) >> (63 - (h))))

/* -- command-word field layout, generation-invariant (spmi.c:48-51, :69-72) - */

#define NTASI_SPMI_CMD_EXTRA_MASK  NTASI_SPMI_GENMASK(31, 16)
#define NTASI_SPMI_CMD_EXTRA_SHIFT 16u
#define NTASI_SPMI_CMD_ACTIVE_MASK ((uint64_t)1 << 15) /* spmi.c:49, :70 */
#define NTASI_SPMI_CMD_ADDR_MASK   NTASI_SPMI_GENMASK(14, 8)
#define NTASI_SPMI_CMD_ADDR_SHIFT  8u
#define NTASI_SPMI_CMD_OPCODE_MASK  NTASI_SPMI_GENMASK(7, 0)
#define NTASI_SPMI_CMD_OPCODE_SHIFT 0u

/* -- reply-word field layout, generation-invariant (spmi.c:53-56, :74-77) --- */

#define NTASI_SPMI_REPLY_FRAME_PARITY_MASK  NTASI_SPMI_GENMASK(31, 16)
#define NTASI_SPMI_REPLY_FRAME_PARITY_SHIFT 16u
#define NTASI_SPMI_REPLY_ACK_MASK ((uint64_t)1 << 15) /* spmi.c:54, :75 */
#define NTASI_SPMI_REPLY_ADDR_MASK  NTASI_SPMI_GENMASK(14, 8)
#define NTASI_SPMI_REPLY_ADDR_SHIFT 8u
#define NTASI_SPMI_REPLY_OPCODE_MASK  NTASI_SPMI_GENMASK(7, 0)
#define NTASI_SPMI_REPLY_OPCODE_SHIFT 0u

_Static_assert(NTASI_SPMI_CMD_EXTRA_MASK == 0xFFFF0000ull, "cmd_extra_mask must match spmi.c GENMASK(31,16)");
_Static_assert(NTASI_SPMI_CMD_ACTIVE_MASK == 0x8000ull, "cmd_active_mask must match spmi.c BIT(15)");
_Static_assert(NTASI_SPMI_CMD_ADDR_MASK == 0x7F00ull, "cmd_addr_mask must match spmi.c GENMASK(14,8)");
_Static_assert(NTASI_SPMI_CMD_OPCODE_MASK == 0x00FFull, "cmd_opcode_mask must match spmi.c GENMASK(7,0)");
_Static_assert(NTASI_SPMI_REPLY_FRAME_PARITY_MASK == 0xFFFF0000ull,
               "reply_frame_parity_mask must match spmi.c GENMASK(31,16)");
_Static_assert(NTASI_SPMI_REPLY_ACK_MASK == 0x8000ull, "reply_ack_mask must match spmi.c BIT(15)");
_Static_assert(NTASI_SPMI_REPLY_ADDR_MASK == 0x7F00ull, "reply_addr_mask must match spmi.c GENMASK(14,8)");
_Static_assert(NTASI_SPMI_REPLY_OPCODE_MASK == 0x00FFull, "reply_opcode_mask must match spmi.c GENMASK(7,0)");

/*
 * raw_command()'s own slave-address validation (spmi.c:145-148):
 *   if (addr != (addr & MASK(4))) return -SPMI_ERR_INVALID_PARAM;
 * i.e. only a 4-bit SID (0..15) is accepted, even though CMD_ADDR_MASK /
 * REPLY_ADDR_MASK are 7 bits wide (0..127) in hardware. Encoding rejects a
 * SID outside 0..15 rather than silently truncating it into the wider field.
 */
#define NTASI_SPMI_SID_VALID_MASK 0x0Fu

/* -- opcode/command-type constants, verbatim (spmi.c:7-20) ------------------ */

#define NTASI_SPMI_OPC_RESET      0x10u /* spmi.c:7  -- spmi_send_reset()    */
#define NTASI_SPMI_OPC_SLEEP      0x11u /* spmi.c:8  -- spmi_send_sleep()    */
#define NTASI_SPMI_OPC_SHUTDOWN   0x12u /* spmi.c:9  -- spmi_send_shutdown() */
#define NTASI_SPMI_OPC_WAKEUP     0x13u /* spmi.c:10 -- spmi_send_wakeup()   */
#define NTASI_SPMI_OPC_SLAVE_DESC 0x1Cu /* spmi.c:12 -- no builder in spmi.c */
#define NTASI_SPMI_OPC_EXT_WRITE  0x00u /* spmi.c:14 -- spmi_ext_write()      */
#define NTASI_SPMI_OPC_EXT_READ   0x20u /* spmi.c:15 -- spmi_ext_read()       */
#define NTASI_SPMI_OPC_EXT_WRITEL 0x30u /* spmi.c:16 -- spmi_ext_write_long() */
#define NTASI_SPMI_OPC_EXT_READL  0x38u /* spmi.c:17 -- spmi_ext_read_long()  */
#define NTASI_SPMI_OPC_WRITE      0x40u /* spmi.c:18 -- no builder in spmi.c */
#define NTASI_SPMI_OPC_READ       0x60u /* spmi.c:19 -- no builder in spmi.c */
#define NTASI_SPMI_OPC_ZERO_WRITE 0x80u /* spmi.c:20 -- spmi_reg0_write()    */

/*
 * OPC_SLAVE_DESC/OPC_WRITE/OPC_READ are defined by spmi.c but spmi.c itself
 * never builds a command word for them (only m1n1's Python reference,
 * proxyclient/m1n1/hw/spmi.py, implements read_reg/write_reg/
 * get_descriptor). Per the porting brief's "do not guess constants" rule,
 * this seam ports the three opcode values verbatim but does NOT invent an
 * `extra` field-packing convention or a length/address range for them --
 * see README.md.
 */

/* -- per-command-family range limits, verbatim from spmi.c's own checks ---- */

#define NTASI_SPMI_REG0_VALUE_MAX   0x7Fu /* MASK(7); spmi.c:226-229 */
#define NTASI_SPMI_EXT_LEN_MIN      1u    /* spmi.c:235-238 */
#define NTASI_SPMI_EXT_LEN_MAX      16u   /* spmi.c:235-238 */
#define NTASI_SPMI_EXT_LONG_LEN_MIN 1u    /* spmi.c:253-256 */
#define NTASI_SPMI_EXT_LONG_LEN_MAX 8u    /* spmi.c:253-256 */
/* raw_command()'s own blanket cap on the reply payload it will read back
 * (spmi.c:149-152: `if (len_out > 16) return -SPMI_ERR_INVALID_PARAM;`). */
#define NTASI_SPMI_REPLY_LEN_MAX 16u

/* -- per-generation register map (spmi.c: struct spmi_regs, :22-83) -------- */

struct ntasi_spmi_regs {
    size_t status_offset;
    size_t cmd_offset;
    size_t reply_offset;

    uint32_t status_rx_empty_mask;
    uint32_t status_rx_count_mask;
    uint32_t status_tx_empty_mask;
    uint32_t status_tx_count_mask;
};

/* regs_gen1 (spmi.c:43-62): pre-gen4 SoCs, and the fallback when an ADT has
 * no "gen" property at all (spmi_init(), spmi.c:106-120). */
extern const struct ntasi_spmi_regs ntasi_spmi_regs_gen1;
/* regs_gen4 (spmi.c:64-83): selected when ADT "gen" >= 4. Per this project's
 * research, T6050's ADT reports generation-4 SPMI. */
extern const struct ntasi_spmi_regs ntasi_spmi_regs_gen4;

enum ntasi_spmi_status {
    NTASI_SPMI_OK = 0,
    NTASI_SPMI_ERR_ARGUMENT = -1, /* NULL out-parameter */
    NTASI_SPMI_ERR_RANGE = -2,    /* sid/value/len doesn't fit its field; mirrors
                                    * spmi.c's -SPMI_ERR_INVALID_PARAM returns */
    NTASI_SPMI_ERR_BUS_IO = -3,   /* reply frame-parity/ack check failed; mirrors
                                    * spmi.c's -SPMI_ERR_BUS_IO returns (spmi.c:197-200) */
    NTASI_SPMI_ERR_UNKNOWN = -4,  /* reply sid/opcode mismatch; mirrors spmi.c's
                                    * -SPMI_ERR_UNKNOWN returns (spmi.c:181-185) */
};

/* -- core command-word encode (raw_command(), spmi.c:142-167) -------------- */

/*
 * The 32-bit word raw_command() writes to the CMD FIFO (spmi.c:164-167):
 *   FIELD_PREP(cmd_extra_mask, extra) | cmd_active_mask |
 *   FIELD_PREP(cmd_addr_mask, sid)    | FIELD_PREP(cmd_opcode_mask, opcode)
 * `cmd_active_mask` is always set (raw_command() ORs it in unconditionally
 * for every command it builds). Rejects (does not truncate) `sid` outside
 * 0..15 -- see NTASI_SPMI_SID_VALID_MASK above. `opcode` and `extra` cannot
 * overflow their fields: they are already exactly the field width (8 and 16
 * bits).
 */
int ntasi_spmi_cmd_encode(uint8_t sid, uint8_t opcode, uint16_t extra, uint32_t *cmd_out);

/* -- command-family builders: only the shapes spmi.c itself constructs ----- */

/* spmi_send_reset/sleep/shutdown/wakeup (spmi.c:204-222): opcode only, extra=0. */
int ntasi_spmi_cmd_reset(uint8_t sid, uint32_t *cmd_out);
int ntasi_spmi_cmd_sleep(uint8_t sid, uint32_t *cmd_out);
int ntasi_spmi_cmd_shutdown(uint8_t sid, uint32_t *cmd_out);
int ntasi_spmi_cmd_wakeup(uint8_t sid, uint32_t *cmd_out);

/*
 * spmi_reg0_write() (spmi.c:224-231):
 *   if (value != (value & MASK(7))) return -SPMI_ERR_INVALID_PARAM;
 *   raw_command(dev, addr, SPMI_OPC_ZERO_WRITE | value, value << 8, ...);
 * i.e. opcode = OPC_ZERO_WRITE | value (value packed into the opcode's low 7
 * bits) and extra = value << 8. `value` must fit 0..127 (NTASI_SPMI_REG0_VALUE_MAX).
 */
int ntasi_spmi_cmd_reg0_write(uint8_t sid, uint8_t value, uint32_t *cmd_out);

/*
 * spmi_ext_read()/spmi_ext_write() (spmi.c:233-249):
 *   if (len < 1 || len > 16) return -SPMI_ERR_INVALID_PARAM;
 *   raw_command(dev, addr, SPMI_OPC_EXT_READ|WRITE | (len - 1), reg, ...);
 * opcode = OPC_EXT_READ/WRITE | (len-1) (length-1 packed into the opcode's
 * low nibble), extra = reg (8-bit register address; any u8 value is valid --
 * spmi.c does not range-check `reg` itself, only `len`).
 */
int ntasi_spmi_cmd_ext_read(uint8_t sid, uint8_t reg, size_t len, uint32_t *cmd_out);
int ntasi_spmi_cmd_ext_write(uint8_t sid, uint8_t reg, size_t len, uint32_t *cmd_out);

/*
 * spmi_ext_read_long()/spmi_ext_write_long() (spmi.c:251-267):
 *   if (len < 1 || len > 8) return -SPMI_ERR_INVALID_PARAM;
 *   raw_command(dev, addr, SPMI_OPC_EXT_READL|WRITEL | (len - 1), reg, ...);
 * opcode = OPC_EXT_READL/WRITEL | (len-1), extra = reg (16-bit register
 * address; any u16 value is valid, spmi.c does not range-check `reg`).
 */
int ntasi_spmi_cmd_ext_read_long(uint8_t sid, uint16_t reg, size_t len, uint32_t *cmd_out);
int ntasi_spmi_cmd_ext_write_long(uint8_t sid, uint16_t reg, size_t len, uint32_t *cmd_out);

/* -- command-word field accessors ------------------------------------------ */
/*
 * For round-trip testing. spmi.c itself never decodes a command word it just
 * built (it only ever constructs one to write out); these use only the
 * CMD_* masks spmi.c defines, applied the same way the reply-word accessors
 * below apply the (structurally identical) REPLY_* masks.
 */
uint8_t ntasi_spmi_cmd_opcode(uint32_t cmd);
uint8_t ntasi_spmi_cmd_sid(uint32_t cmd);
uint16_t ntasi_spmi_cmd_extra(uint32_t cmd);
bool ntasi_spmi_cmd_active(uint32_t cmd);

/* -- reply-word decode (raw_command()'s read-back, spmi.c:179-200) --------- */

uint8_t ntasi_spmi_reply_opcode(uint32_t reply);
uint8_t ntasi_spmi_reply_sid(uint32_t reply);
bool ntasi_spmi_reply_ack(uint32_t reply);
uint16_t ntasi_spmi_reply_frame_parity(uint32_t reply);

/*
 * raw_command()'s unexpected-reply check (spmi.c:181-185):
 *   if (FIELD_GET(reply_opcode_mask, reply) != opc ||
 *       FIELD_GET(reply_addr_mask, reply) != addr) -> error
 */
bool ntasi_spmi_reply_matches(uint32_t reply, uint8_t sid, uint8_t opcode);

/*
 * raw_command()'s post-transfer frame check (spmi.c:149-152, :197-200):
 *   if (len_out > 16) return -SPMI_ERR_INVALID_PARAM;
 *   if (FIELD_GET(reply_frame_parity_mask, reply) != MASK(len_out))
 *       return -SPMI_ERR_BUS_IO;
 *   if (!len_out && !(reply & reply_ack_mask))
 *       return -SPMI_ERR_BUS_IO;
 * `len_out` is the number of response bytes the caller expected (0 for a
 * fire-and-forget command such as reset/sleep/reg0_write; 1..16 for an ext
 * read). MASK(len_out) = (1 << len_out) - 1: the low `len_out` bits set.
 */
int ntasi_spmi_reply_check_frame(uint32_t reply, size_t len_out);

/* -- status-word decode (per-generation masks, spmi.c:37-40, :58-61, :79-82) */

bool ntasi_spmi_status_rx_empty(const struct ntasi_spmi_regs *regs, uint32_t status);
bool ntasi_spmi_status_tx_empty(const struct ntasi_spmi_regs *regs, uint32_t status);
uint8_t ntasi_spmi_status_rx_count(const struct ntasi_spmi_regs *regs, uint32_t status);
uint8_t ntasi_spmi_status_tx_count(const struct ntasi_spmi_regs *regs, uint32_t status);

#endif
