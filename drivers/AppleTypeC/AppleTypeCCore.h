/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_TPS6598X_H
#define NTASI_APPLE_TPS6598X_H

/*
 * TI TPS6598x ("CD3217"/"CD3218B12", ADT compatible "usbc,cd3217") USB-PD +
 * Type-C mux controller register/command codec, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/tps6598x.c,
 * tps6598x.h). Second half of driver #8 in the driver roadmap
 * ("SPMI + tps6598x PMU/PD") -- the first half, the SPMI command/reply
 * transport codec, is src/apple-spmi-core. This seam models the TPS6598x's
 * own register map and 4-character-code ("4CC") command protocol,
 * independent of whichever bus (I2C or SPMI) carries the register
 * read/writes -- see README.md for what is left to the runtime.
 *
 * tps6598x.c drives the chip through plain 8-bit-indexed register
 * read/writes (tps6598x_read_reg / tps6598x_write_reg, tps6598x.c:104-134):
 * every operation is "read/write N bytes starting at register index R" on
 * whichever transport dev->i2c / dev->spmi is set (i2c_smbus_read/write for
 * I2C; a TPS_SPMI_REG_SELECT+DATA indirection for SPMI). Two registers
 * carry the command protocol (tps6598x_command, tps6598x.c:136-162):
 *
 *   TPS_REG_CMD1  (tps6598x.c:14) -- write a 4-byte 4CC here to issue a
 *                                    command; poll it afterward: it reads
 *                                    back 0 once the command completes, or
 *                                    the TPS_CMD_INVALID sentinel if the
 *                                    chip didn't recognize the 4CC.
 *   TPS_REG_DATA1 (tps6598x.c:15) -- command argument bytes are written
 *                                    here before CMD1 is written, and/or
 *                                    the command's result bytes are read
 *                                    from here after CMD1 reads back 0.
 *
 * -- 4CC command codec: byte order, confirmed not guessed -------------------
 *
 * u32 <-> 4-char ASCII command, LITTLE-endian: cmd[0] is the LEAST
 * significant byte (bits[7:0]) of the encoded u32. This is the OPPOSITE
 * byte order from the sibling apple-smc-core 4CC *key* codec (which is
 * big-endian, key[0] = MSB) -- the two m1n1 drivers do not agree with each
 * other, so do not assume one from the other.
 *
 * Unlike smc.c (which never performs the ASCII<->u32 conversion in C --
 * see apple-smc-core/README.md), tps6598x.c DOES build a 4CC value in C
 * twice, which is how this byte order is confirmed here rather than
 * guessed:
 *
 *   1. TPS_MODE_DBMA (tps6598x.c:21):
 *        #define TPS_MODE_DBMA \
 *            ((u32)'D' | ((u32)'B' << 8) | ((u32)'M' << 16) | ((u32)'a' << 24))
 *      -- literally builds the u32 for "DBMa" with the first character in
 *      bits[7:0] and the last character in bits[31:24].
 *
 *   2. TPS_CMD_INVALID (tps6598x.c:20):
 *        #define TPS_CMD_INVALID 0x444d4321 // !CMD as LE u32
 *      -- the comment states outright "as LE u32". Splitting 0x444d4321
 *      into bytes low-to-high gives 0x21='!', 0x43='C', 0x4d='M', 0x44='D',
 *      i.e. the string "!CMD" with '!' (the first character) in bits[7:0]
 *      -- the exact same first-char-is-LSB order as TPS_MODE_DBMA, and it
 *      cross-confirms it.
 *
 *   The underlying mechanism: tps6598x_command() writes the `cmd` C
 *   string's 4 bytes directly to TPS_REG_CMD1 as raw bytes
 *   (`tps6598x_write_reg(dev, TPS_REG_CMD1, (const u8 *)cmd, 4)`,
 *   tps6598x.c:144) and reads TPS_REG_CMD1 back by reinterpreting 4 raw
 *   bytes as a `u32 cmd_status` local
 *   (`tps6598x_read_reg(dev, TPS_REG_CMD1, (u8 *)&cmd_status, 4)`,
 *   tps6598x.c:149) -- on the little-endian AArch64 host m1n1 runs on,
 *   that byte-for-byte reinterpretation of a 4-byte buffer as a u32 IS a
 *   little-endian pack (buffer byte 0 -> bits[7:0]). TPS_MODE_DBMA and
 *   TPS_CMD_INVALID are that identical pack spelled out with explicit
 *   shifts/a precomputed literal, which is what lets this byte order be
 *   pinned exactly rather than inferred from host endianness.
 */

#include <stdbool.h>
#include <stdint.h>

/* -- register addresses, tps6598x.c:13-19, verbatim ------------------------ */

#define NTASI_TPS6598X_REG_MODE        0x03u /* tps6598x.c:13 TPS_REG_MODE */
#define NTASI_TPS6598X_REG_CMD1        0x08u /* tps6598x.c:14 TPS_REG_CMD1 */
#define NTASI_TPS6598X_REG_DATA1       0x09u /* tps6598x.c:15 TPS_REG_DATA1 */
#define NTASI_TPS6598X_REG_INT_EVENT1  0x14u /* tps6598x.c:16 TPS_REG_INT_EVENT1 */
#define NTASI_TPS6598X_REG_INT_MASK1   0x16u /* tps6598x.c:17 TPS_REG_INT_MASK1 */
#define NTASI_TPS6598X_REG_INT_CLEAR1  0x18u /* tps6598x.c:18 TPS_REG_INT_CLEAR1 */
#define NTASI_TPS6598X_REG_STATUS      0x1au
#define NTASI_TPS6598X_REG_POWER_STATE 0x20u /* tps6598x.c:19 TPS_REG_POWER_STATE */
#define NTASI_TPS6598X_REG_USB4_STATUS 0x24u
#define NTASI_TPS6598X_REG_DP_SID_STATUS 0x58u
#define NTASI_TPS6598X_REG_INTEL_VID_STATUS 0x59u
#define NTASI_TPS6598X_REG_DATA_STATUS 0x5fu

_Static_assert(NTASI_TPS6598X_REG_MODE == 0x03u, "TPS_REG_MODE, tps6598x.c:13");
_Static_assert(NTASI_TPS6598X_REG_CMD1 == 0x08u, "TPS_REG_CMD1, tps6598x.c:14");
_Static_assert(NTASI_TPS6598X_REG_DATA1 == 0x09u, "TPS_REG_DATA1, tps6598x.c:15");
_Static_assert(NTASI_TPS6598X_REG_INT_EVENT1 == 0x14u, "TPS_REG_INT_EVENT1, tps6598x.c:16");
_Static_assert(NTASI_TPS6598X_REG_INT_MASK1 == 0x16u, "TPS_REG_INT_MASK1, tps6598x.c:17");
_Static_assert(NTASI_TPS6598X_REG_INT_CLEAR1 == 0x18u, "TPS_REG_INT_CLEAR1, tps6598x.c:18");
_Static_assert(NTASI_TPS6598X_REG_POWER_STATE == 0x20u, "TPS_REG_POWER_STATE, tps6598x.c:19");

/*
 * CD321x connection-state vocabulary used by Asahi's active 2026 USB4 /
 * Thunderbolt work.  This is an original, dependency-free codec for the
 * public register fields; it does not copy the Linux driver's control flow.
 * Runtime register I/O and any ACIO/NHI power transition remain out of scope.
 */
#define NTASI_TPS_STATUS_PLUG_PRESENT      (1u << 0)
#define NTASI_TPS_STATUS_UPSIDE_DOWN       (1u << 4)
#define NTASI_TPS_STATUS_PORT_ROLE_SOURCE  (1u << 5)
#define NTASI_TPS_STATUS_DATA_ROLE_DFP     (1u << 6)

#define NTASI_TPS_DATA_CONNECTION          (1u << 0)
#define NTASI_TPS_DATA_ACTIVE_CABLE        (1u << 2)
#define NTASI_TPS_DATA_USB2                (1u << 4)
#define NTASI_TPS_DATA_USB3                (1u << 5)
#define NTASI_TPS_DATA_USB3_GEN2           (1u << 6)
#define NTASI_TPS_DATA_DP                   (1u << 8)
#define NTASI_TPS_DATA_DP_PIN_MASK          (3u << 10)
#define NTASI_TPS_DATA_TBT                  (1u << 16)
#define NTASI_TPS_DATA_ACTIVE_LINK_TRAINING (1u << 20)
#define NTASI_CD321X_DATA_USB4              (1u << 23)

typedef enum {
    NTASI_TYPEC_TRANSPORT_DISCONNECTED = 0,
    NTASI_TYPEC_TRANSPORT_SAFE,
    NTASI_TYPEC_TRANSPORT_USB,
    NTASI_TYPEC_TRANSPORT_DISPLAYPORT,
    NTASI_TYPEC_TRANSPORT_THUNDERBOLT,
    NTASI_TYPEC_TRANSPORT_USB4,
    NTASI_TYPEC_TRANSPORT_AMBIGUOUS,
} ntasi_typec_transport_t;

/* Fail closed on contradictory DP/TBT/USB4 flags instead of selecting one. */
ntasi_typec_transport_t ntasi_cd321x_transport(uint32_t status, uint32_t data_status);

typedef enum {
    NTASI_DP_PIN_E = 0,
    NTASI_DP_PIN_F = 1,
    NTASI_DP_PIN_C = 2,
    NTASI_DP_PIN_D = 3,
    NTASI_DP_PIN_A = 4,
    NTASI_DP_PIN_B = 6,
} ntasi_dp_pin_assignment_t;

/* Returns -1 unless data_status describes a valid active DP assignment. */
int ntasi_cd321x_dp_pin_assignment(uint32_t data_status);

/* Apple Host Router VSE cable-info word used by the WIP ACIO/NHI driver. */
#define NTASI_APPLE_CABLE_PRESENT             (1u << 0)
#define NTASI_APPLE_CABLE_REVERSE             (1u << 1)
#define NTASI_APPLE_CABLE_ACTIVE              (1u << 2)
#define NTASI_APPLE_CABLE_LINK_TRAINING       (1u << 3)
#define NTASI_APPLE_CABLE_20_GBPS             (1u << 4)
#define NTASI_APPLE_CABLE_LEGACY_ADAPTER      (1u << 9)
#define NTASI_APPLE_CABLE_TBT2_3              (1u << 10)

#define NTASI_TBT_DEVICE_ADAPTER_TBT3         (1u << 16)
#define NTASI_TBT_CABLE_SPEED_MASK             (7u << 16)
#define NTASI_TBT_CABLE_SPEED_10_20_GBPS      (3u << 16)
#define NTASI_TBT_CABLE_LINK_TRAINING          (1u << 23)
#define NTASI_TBT_ENTER_ACTIVE_CABLE           (1u << 24)

/*
 * Compose the cable word that must be written only after ACIO is powered and
 * its NHI has exposed the Apple VSE capability.  The full-width enter_vdo is
 * intentional: the current Asahi CD321x WIP stores this register field in a
 * 16-bit member while testing bit 24.  Our host contract refuses to bake that
 * truncation into an ABI before hardware evidence resolves it.
 */
int ntasi_apple_cable_info_encode(ntasi_typec_transport_t transport,
                                  bool reverse, uint32_t device_mode,
                                  uint32_t cable_mode, uint32_t enter_vdo,
                                  uint32_t *cable_info);

/* Width in bytes of the INT_EVENT1/INT_MASK1/INT_CLEAR1 interrupt bitmap
 * (tps6598x.h:23 CD3218B12_IRQ_WIDTH; used as the `zeros`/`ones` buffer size
 * in tps6598x_disable_irqs/tps6598x_restore_irqs, tps6598x.c:184-251). The
 * all-zero/all-one mask buffers themselves are trivial (memset 0x00/0xFF)
 * and are not separately modeled here -- only the width they're sized to. */
#define NTASI_TPS6598X_IRQ_WIDTH 9u
_Static_assert(NTASI_TPS6598X_IRQ_WIDTH == 9u, "CD3218B12_IRQ_WIDTH, tps6598x.h:23");

/* CMD1 sentinel meaning "the chip did not recognize the last 4CC written"
 * (tps6598x.c:20): TPS_CMD_INVALID = 0x444d4321 // !CMD as LE u32 */
#define NTASI_TPS6598X_CMD_INVALID 0x444d4321u
_Static_assert(NTASI_TPS6598X_CMD_INVALID == 0x444d4321u, "TPS_CMD_INVALID, tps6598x.c:20");

/* MODE register value once "DBMa" (debug mode) has been entered
 * (tps6598x.c:21): TPS_MODE_DBMA = 'D' | ('B'<<8) | ('M'<<16) | ('a'<<24).
 * Numerically identical to NTASI_TPS6598X_CMD_DBMA below -- tps6598x.c
 * reuses the same LE 4CC pack for both the command and the mode value it
 * produces (tps6598x_enter_kis, tps6598x.c:313-317). */
#define NTASI_TPS6598X_MODE_DBMA 0x614d4244u
_Static_assert(NTASI_TPS6598X_MODE_DBMA == 0x614d4244u, "TPS_MODE_DBMA, tps6598x.c:21");

/* Command-response low nibble: 0 = success. Pattern used verbatim three
 * times in tps6598x_enter_kis (`out & 0xf`, tps6598x.c:301, 308, 320) on
 * the first byte of a command's DATA1 result. */
#define NTASI_TPS6598X_CMD_RESULT_MASK 0x0Fu
_Static_assert(NTASI_TPS6598X_CMD_RESULT_MASK == 0x0Fu, "`out & 0xf`, tps6598x.c:301,308,320");

/* -- 4CC command codec ------------------------------------------------------ */

/*
 * `cmd`/`out` need not be NUL-terminated (only 4 bytes are read/written).
 * See the byte-order derivation above the includes.
 */
uint32_t ntasi_tps6598x_cmd_encode(const char cmd[4]);
void ntasi_tps6598x_cmd_decode(uint32_t cmd, char out[4]);

/* -- named command 4CCs: every literal tps6598x.c itself constructs -------- */

/*
 * These are the only 4CC command strings any call site in tps6598x.c (or
 * its one caller, usb.c, which never builds a custom command) passes to
 * tps6598x_command()/tps6598x_cmd_status(). No other command 4CC is
 * invented here. Values are the LE pack of the literal string as it
 * appears in the source -- including tps6598x.c's own mixed case, e.g.
 * "Gaid" is spelled exactly that way at tps6598x.c:296, not "GAID".
 */
#define NTASI_TPS6598X_CMD_SSPS 0x53505353u /* "SSPS", tps6598x_powerup, tps6598x.c:264 */
#define NTASI_TPS6598X_CMD_LOCK 0x4b434f4cu /* "LOCK", tps6598x_enter_kis, tps6598x.c:295,300,327 */
#define NTASI_TPS6598X_CMD_GAID 0x64696147u /* "Gaid", tps6598x_enter_kis soft reset, tps6598x.c:296 */
#define NTASI_TPS6598X_CMD_DBMA 0x614d4244u /* "DBMa", tps6598x_enter_kis, tps6598x.c:307,326 */
#define NTASI_TPS6598X_CMD_DVEN 0x6e455644u /* "DVEn", tps6598x_enter_kis, tps6598x.c:319 */

_Static_assert(NTASI_TPS6598X_CMD_SSPS == 0x53505353u, "\"SSPS\" LE 4CC, tps6598x.c:264");
_Static_assert(NTASI_TPS6598X_CMD_LOCK == 0x4b434f4cu, "\"LOCK\" LE 4CC, tps6598x.c:295,300,327");
_Static_assert(NTASI_TPS6598X_CMD_GAID == 0x64696147u, "\"Gaid\" LE 4CC, tps6598x.c:296");
_Static_assert(NTASI_TPS6598X_CMD_DBMA == 0x614d4244u, "\"DBMa\" LE 4CC, tps6598x.c:307,326");
_Static_assert(NTASI_TPS6598X_CMD_DVEN == 0x6e455644u, "\"DVEn\" LE 4CC, tps6598x.c:319");
_Static_assert(NTASI_TPS6598X_CMD_DBMA == NTASI_TPS6598X_MODE_DBMA,
               "TPS_MODE_DBMA reuses the \"DBMa\" command's LE pack, tps6598x.c:21 vs 313-317");

/* -- command-response decode (`out & 0xf`, tps6598x.c:301,308,320) --------- */

uint8_t ntasi_tps6598x_cmd_result(uint8_t data_out0);
bool ntasi_tps6598x_cmd_ok(uint8_t data_out0);

/* -- CMD1 status-word classification ---------------------------------------
 *
 * The raw value read back from TPS_REG_CMD1 is classified identically at
 * both of tps6598x.c's read sites (the value is either 0, the
 * TPS_CMD_INVALID sentinel, or -- while a command is still executing --
 * some other nonzero value):
 *
 *   - tps6598x_command()'s poll loop (tps6598x.c:147-154) keeps polling
 *     (NTASI_TPS6598X_CMD1_PENDING) until the value goes to 0
 *     (NTASI_TPS6598X_CMD1_IDLE, meaning "command completed"), or bails
 *     out immediately on NTASI_TPS6598X_CMD1_INVALID.
 *   - tps6598x_cmd_status() (tps6598x.c:164-182), called when no command
 *     is being actively polled, instead treats PENDING/nonzero as a
 *     terminal error (an unexpected leftover nonzero status), alongside
 *     the same INVALID check and the same IDLE/success case.
 *
 * Both call sites are the same 3-way classification of the same register
 * value; this enum names that classification once. Which of the two
 * *interpretations* of PENDING applies (busy vs. error) is a caller
 * decision, exactly as it is a caller (tps6598x.c function) decision
 * upstream.
 */
typedef enum {
    NTASI_TPS6598X_CMD1_IDLE = 0,    /* cmd1_value == 0 */
    NTASI_TPS6598X_CMD1_PENDING = 1, /* cmd1_value != 0 && != TPS_CMD_INVALID */
    NTASI_TPS6598X_CMD1_INVALID = 2, /* cmd1_value == TPS_CMD_INVALID ("!CMD") */
} ntasi_tps6598x_cmd1_state_t;

ntasi_tps6598x_cmd1_state_t ntasi_tps6598x_cmd1_status(uint32_t cmd1_value);

#endif
