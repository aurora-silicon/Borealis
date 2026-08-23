/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleUsbDwc3Core.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

/* Local GENMASK(h,l) for building fuse reg_mask values in tests, mirroring
 * kboot_atc.c's GENMASK usage (drivers/AppleUsbDwc3/README.md §6.2 #33/#34). */
#define GENMASK32(h, l) \
    ((uint32_t)((~0u) - ((1u << (l)) - 1u)) & (uint32_t)((~0u) >> (31 - (h))))

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-usb-dwc3: FAIL: %s\n", what);
        exit(1);
    }
}

/* #1 reg_gusb2phycfg(0) / reg_gusb3pipectl(0) -> 0xc200 / 0xc2c0 */
static void test_1_global_phy_regs(void)
{
    check(ntasi_dwc3_reg_gusb2phycfg(0) == 0xc200u, "#1 gusb2phycfg(0)");
    check(ntasi_dwc3_reg_gusb3pipectl(0) == 0xc2c0u, "#1 gusb3pipectl(0)");
    check(ntasi_dwc3_reg_gusb2phycfg(1) == 0xc204u, "#1 gusb2phycfg(1)");
}

/* #2 reg_depcmdpar2/1/0(5), depcmd(5) -> 0xc850, 0xc854, 0xc858, 0xc85c (reversed PAR order) */
static void test_2_depcmd_regs_reversed_par(void)
{
    check(ntasi_dwc3_reg_depcmdpar2(5) == 0xc850u, "#2 depcmdpar2(5)");
    check(ntasi_dwc3_reg_depcmdpar1(5) == 0xc854u, "#2 depcmdpar1(5)");
    check(ntasi_dwc3_reg_depcmdpar0(5) == 0xc858u, "#2 depcmdpar0(5)");
    check(ntasi_dwc3_reg_depcmd(5) == 0xc85cu, "#2 depcmd(5)");
}

/* #3 reg_gevntcount(0) -> 0xc40c */
static void test_3_gevntcount(void)
{
    check(ntasi_dwc3_reg_gevntcount(0) == 0xc40cu, "#3 gevntcount(0)");
    check(ntasi_dwc3_reg_gevntadrlo(0) == 0xc400u, "#3 gevntadrlo(0)");
    check(ntasi_dwc3_reg_gevntadrhi(0) == 0xc404u, "#3 gevntadrhi(0)");
    check(ntasi_dwc3_reg_gevntsiz(0) == 0xc408u, "#3 gevntsiz(0)");
}

/* #4 gctl_get_prtcap(0x30c12006) -> DEVICE(2), live T6050 GCTL */
static void test_4_get_prtcap_device(void)
{
    check(ntasi_dwc3_gctl_get_prtcap(0x30c12006u) == NTASI_DWC3_PRTCAP_DEVICE, "#4 get_prtcap device");
}

/* #5 gctl_set_prtcap(0x30c12006, HOST) -> 0x30c11006 */
static void test_5_set_prtcap_host(void)
{
    check(ntasi_dwc3_gctl_set_prtcap(0x30c12006u, NTASI_DWC3_PRTCAP_HOST) == 0x30c11006u,
          "#5 set_prtcap host");
}

/* #6 gctl_set_prtcap(0x30c11006, DEVICE) -> 0x30c12006 (inverse round-trip) */
static void test_6_set_prtcap_device_roundtrip(void)
{
    check(ntasi_dwc3_gctl_set_prtcap(0x30c11006u, NTASI_DWC3_PRTCAP_DEVICE) == 0x30c12006u,
          "#6 set_prtcap device roundtrip");
}

/* #7 snpsid_valid(0x33313130) / (0x12345678) -> true / false */
static void test_7_snpsid_valid(void)
{
    check(ntasi_dwc3_snpsid_valid(0x33313130u) == true, "#7 snpsid valid live T6050 id");
    check(ntasi_dwc3_snpsid_valid(0x12345678u) == false, "#7 snpsid invalid");
}

/* #8 dcfg_set_devaddr(0, 0x2a) -> 0x150 */
static void test_8_dcfg_set_devaddr(void)
{
    check(ntasi_dwc3_dcfg_set_devaddr(0, 0x2a) == 0x150u, "#8 dcfg_set_devaddr");
}

/* #9 dcfg_set_speed(0x157, 0) -> 0x150 (HIGHSPEED clears bits2:0) */
static void test_9_dcfg_set_speed(void)
{
    check(ntasi_dwc3_dcfg_set_speed(0x157u, 0) == 0x150u, "#9 dcfg_set_speed highspeed");
}

/* #10 ep_to_num(0x81,0x02,0x82,0x04,0x84) -> 3,4,5,8,9 */
static void test_10_ep_to_num(void)
{
    check(ntasi_dwc3_ep_to_num(0x81) == 3, "#10 ep_to_num(0x81)");
    check(ntasi_dwc3_ep_to_num(0x02) == 4, "#10 ep_to_num(0x02)");
    check(ntasi_dwc3_ep_to_num(0x82) == 5, "#10 ep_to_num(0x82)");
    check(ntasi_dwc3_ep_to_num(0x04) == 8, "#10 ep_to_num(0x04)");
    check(ntasi_dwc3_ep_to_num(0x84) == 9, "#10 ep_to_num(0x84)");
}

/* #11 depcfg_pack(ep=1, CONTROL, 64) -> p0=0x200, p1=0x2000500 */
static void test_11_depcfg_pack_control(void)
{
    uint32_t p0 = 0, p1 = 0;
    check(ntasi_dwc3_depcfg_pack(1, NTASI_DWC3_EP_CONTROL, 64, &p0, &p1) == 0, "#11 depcfg_pack ok");
    check(p0 == 0x200u, "#11 depcfg_pack control param0");
    check(p1 == 0x2000500u, "#11 depcfg_pack control param1");
}

/* #12 depcfg_pack(ep=5, BULK, 512) -> p0=0xa1004, p1=0xa000500 */
static void test_12_depcfg_pack_bulk(void)
{
    uint32_t p0 = 0, p1 = 0;
    check(ntasi_dwc3_depcfg_pack(5, NTASI_DWC3_EP_BULK, 512, &p0, &p1) == 0, "#12 depcfg_pack ok");
    check(p0 == 0xa1004u, "#12 depcfg_pack bulk param0");
    check(p1 == 0xa000500u, "#12 depcfg_pack bulk param1");
}

/* #13 depcfg_pack(ep=3, INTR, 64) -> p0=0x60206, p1=0x6000500 */
static void test_13_depcfg_pack_intr(void)
{
    uint32_t p0 = 0, p1 = 0;
    check(ntasi_dwc3_depcfg_pack(3, NTASI_DWC3_EP_INTR, 64, &p0, &p1) == 0, "#13 depcfg_pack ok");
    check(p0 == 0x60206u, "#13 depcfg_pack intr param0");
    check(p1 == 0x6000500u, "#13 depcfg_pack intr param1");
}

/* #14 starttransfer_params(0xf00d0000) -> hi=0, lo=0xf00d0000 */
static void test_14_starttransfer_params_lo(void)
{
    uint32_t hi = 0xdeadbeef, lo = 0xdeadbeef;
    ntasi_dwc3_starttransfer_params(0xf00d0000ull, &hi, &lo);
    check(hi == 0u, "#14 starttransfer hi");
    check(lo == 0xf00d0000u, "#14 starttransfer lo");
}

/* #15 starttransfer_params(0x123456789) -> hi=0x1, lo=0x23456789 */
static void test_15_starttransfer_params_hi(void)
{
    uint32_t hi = 0, lo = 0;
    ntasi_dwc3_starttransfer_params(0x123456789ull, &hi, &lo);
    check(hi == 0x1u, "#15 starttransfer hi split");
    check(lo == 0x23456789u, "#15 starttransfer lo split");
}

/* #16 trb_pack(len=8, CONTROL_SETUP) -> ctrl=0x423, size=8 */
static void test_16_trb_pack_control_setup(void)
{
    struct ntasi_dwc3_trb trb;
    ntasi_dwc3_trb_pack(&trb, 0x1000, 8, NTASI_DWC3_TRBCTL_CONTROL_SETUP);
    check(trb.ctrl == 0x423u, "#16 trb ctrl control_setup");
    check(trb.size == 8u, "#16 trb size");
}

/* #17 trb_pack(len=0x4000, NORMAL) -> ctrl=0x413, size=0x4000 */
static void test_17_trb_pack_normal(void)
{
    struct ntasi_dwc3_trb trb;
    ntasi_dwc3_trb_pack(&trb, 0x1000, 0x4000, NTASI_DWC3_TRBCTL_NORMAL);
    check(trb.ctrl == 0x413u, "#17 trb ctrl normal");
    check(trb.size == 0x4000u, "#17 trb size normal");
}

/* #18 trb_pack(len=0, CONTROL_STATUS2) -> ctrl=0x433 */
static void test_18_trb_pack_control_status2(void)
{
    struct ntasi_dwc3_trb trb;
    ntasi_dwc3_trb_pack(&trb, 0x1000, 0, NTASI_DWC3_TRBCTL_CONTROL_STATUS2);
    check(trb.ctrl == 0x433u, "#18 trb ctrl control_status2");
    check(trb.size == 0u, "#18 trb size zero");
}

/* #19 trb_pack(CONTROL_DATA) -> ctrl=0x453 */
static void test_19_trb_pack_control_data(void)
{
    struct ntasi_dwc3_trb trb;
    ntasi_dwc3_trb_pack(&trb, 0x1000, 64, NTASI_DWC3_TRBCTL_CONTROL_DATA);
    check(trb.ctrl == 0x453u, "#19 trb ctrl control_data");
}

/* buf_iova hi/lo split (general 64-bit convention documented in the header) */
static void test_trb_pack_bpl_bph_split(void)
{
    struct ntasi_dwc3_trb trb;
    ntasi_dwc3_trb_pack(&trb, 0x123456789ull, 4, NTASI_DWC3_TRBCTL_NORMAL);
    check(trb.bpl == 0x23456789u, "trb bpl low32");
    check(trb.bph == 0x1u, "trb bph high32");
}

/* #20 event_decode(0x40) -> ep event, ep=0, XferComplete(1) */
static void test_20_event_decode_xfercomplete(void)
{
    struct ntasi_dwc3_event ev = ntasi_dwc3_event_decode(0x40u);
    check(ev.is_dev == false, "#20 event not dev");
    check(ev.ep == 0, "#20 event ep");
    check(ev.ep_event == 1, "#20 event XferComplete");
}

/* #21 event_decode(0xc2) -> ep event, ep=1, XferNotReady(3) */
static void test_21_event_decode_xfernotready(void)
{
    struct ntasi_dwc3_event ev = ntasi_dwc3_event_decode(0xc2u);
    check(ev.is_dev == false, "#21 event not dev");
    check(ev.ep == 1, "#21 event ep");
    check(ev.ep_event == 3, "#21 event XferNotReady");
}

/* #22 event_decode(0x101) / (0x201) -> dev USBRst / dev ConnectDone */
static void test_22_event_decode_dev_events(void)
{
    struct ntasi_dwc3_event usbrst = ntasi_dwc3_event_decode(0x101u);
    check(usbrst.is_dev == true, "#22 usbrst is_dev");
    check(usbrst.dev_type == 1, "#22 usbrst dev_type");

    struct ntasi_dwc3_event connectdone = ntasi_dwc3_event_decode(0x201u);
    check(connectdone.is_dev == true, "#22 connectdone is_dev");
    check(connectdone.dev_type == 2, "#22 connectdone dev_type");
}

/* #23 evt_ring_advance(63) -> 0 */
static void test_23_evt_ring_advance_wrap(void)
{
    check(ntasi_dwc3_evt_ring_advance(63) == 0, "#23 evt_ring_advance wrap");
    check(ntasi_dwc3_evt_ring_advance(5) == 6, "#23 evt_ring_advance normal");
}

/* #24 evt_ack_bytes(3) -> 12 */
static void test_24_evt_ack_bytes(void)
{
    check(ntasi_dwc3_evt_ack_bytes(3) == 12, "#24 evt_ack_bytes");
}

/* #25 dalepena_mask({0,1,3,4,5,7,8,9}) -> 0x3bb */
static void test_25_dalepena_mask(void)
{
    const uint8_t eps[] = {0, 1, 3, 4, 5, 7, 8, 9};
    check(ntasi_dwc3_dalepena_mask(eps, sizeof(eps) / sizeof(eps[0])) == 0x3bbu, "#25 dalepena_mask");
}

/* #26 pipehandler mux values USB3=0x08, USB4=0x11, DUMMY=0x22 @ reg 0x0c */
static void test_26_pipehandler_mux_values(void)
{
    check(NTASI_PIPEHANDLER_USB3 == 0x08, "#26 mux USB3");
    check(NTASI_PIPEHANDLER_USB4_TUNNEL == 0x11, "#26 mux USB4 tunnel");
    check(NTASI_PIPEHANDLER_DUMMY == 0x22, "#26 mux dummy");
    check(ntasi_pipehandler_reg_mux_ctrl() == 0x0cu, "#26 mux_ctrl reg");
    check(ntasi_pipehandler_reg_aon_gen() == 0x1cu, "#26 aon_gen reg");
}

/* #27 pipehandler_aon_gen_value(true, false) -> 0x1 */
static void test_27_pipehandler_aon_gen_value(void)
{
    check(ntasi_pipehandler_aon_gen_value(true, false) == 0x1u, "#27 aon_gen reset_n only");
    check(ntasi_pipehandler_aon_gen_value(false, true) == 0x10u, "#27 aon_gen clamp only");
    check(ntasi_pipehandler_aon_gen_value(true, true) == 0x11u, "#27 aon_gen both");
    check(ntasi_pipehandler_aon_gen_value(false, false) == 0x0u, "#27 aon_gen neither");
}

/* #28 atc_tunable_decode(word0=0x2000041c) -> offset=0x41c, size=32 */
static void test_28_atc_tunable_decode_ok(void)
{
    const uint8_t raw[NTASI_ATC_TUNABLE_WIRE_SIZE] = {
        0x1c, 0x04, 0x00, 0x20, /* offset:24=0x41c, size:8=32 (word0=0x2000041c) */
        0x34, 0x12, 0x00, 0x00, /* mask = 0x00001234 */
        0x78, 0x56, 0x00, 0x00, /* value = 0x00005678 */
    };
    struct ntasi_atc_tunable t;
    check(ntasi_atc_tunable_decode(raw, &t) == NTASI_ATC_OK, "#28 decode ok");
    check(t.offset == 0x41cu, "#28 decode offset");
    check(t.size == 32, "#28 decode size");
    check(t.mask == 0x1234u, "#28 decode mask");
    check(t.value == 0x5678u, "#28 decode value");
}

/* #29 atc_tunable_decode with size != 32 -> NTASI_ATC_BAD_SIZE */
static void test_29_atc_tunable_decode_bad_size(void)
{
    const uint8_t raw[NTASI_ATC_TUNABLE_WIRE_SIZE] = {
        0x1c, 0x04, 0x00, 0x10, /* size:8 = 16, invalid */
        0, 0, 0, 0, 0, 0, 0, 0,
    };
    struct ntasi_atc_tunable t;
    check(ntasi_atc_tunable_decode(raw, &t) == NTASI_ATC_BAD_SIZE, "#29 decode bad size");
}

/* #30 atc_tunable_resolve(offset=0x41c, block 0x11000/0x1000) -> abs=0x1141c
 *     (lane1 USB RX_EQ base, kboot_atc.c:92) */
static void test_30_atc_tunable_resolve_ok(void)
{
    struct ntasi_atc_tunable t = {.offset = 0x41c, .size = 32, .mask = 0, .value = 0};
    uint32_t abs_offset = 0;
    check(ntasi_atc_tunable_resolve(&t, 0x11000u, 0x1000u, &abs_offset) == NTASI_ATC_OK,
          "#30 resolve ok");
    check(abs_offset == 0x1141cu, "#30 resolve abs offset lane1 RX_EQ");
}

/* #31 atc_tunable_resolve(offset=0xffd, ...) -> NTASI_ATC_UNALIGNED */
static void test_31_atc_tunable_resolve_unaligned(void)
{
    struct ntasi_atc_tunable t = {.offset = 0xffd, .size = 32, .mask = 0, .value = 0};
    uint32_t abs_offset = 0;
    check(ntasi_atc_tunable_resolve(&t, 0x11000u, 0x1000u, &abs_offset) == NTASI_ATC_UNALIGNED,
          "#31 resolve unaligned");
}

/* #32 atc_tunable_resolve where offset + size/8 > block size -> NTASI_ATC_OUT_OF_RANGE.
 * offset=0xffc (4-aligned) with a block_size of 0xffc means offset+4=0x1000 > 0xffc. */
static void test_32_atc_tunable_resolve_out_of_range(void)
{
    struct ntasi_atc_tunable t = {.offset = 0xffc, .size = 32, .mask = 0, .value = 0};
    uint32_t abs_offset = 0;
    check(ntasi_atc_tunable_resolve(&t, 0x11000u, 0xffcu, &abs_offset) == NTASI_ATC_OUT_OF_RANGE,
          "#32 resolve out of range");
}

/* #33 atc_fuse_extract(0xdeadbeef, bit=5, len=6, GENMASK(6,0)) -> 0x37
 *     (kboot_atc.c t6000_port0[0]: bit=5, len=6, mask=CIO3PLL_DCO_COARSEBIN_EFUSE0) */
static void test_33_atc_fuse_extract_shift0(void)
{
    uint32_t mask = GENMASK32(6, 0);
    check(mask == 0x7fu, "#33 GENMASK(6,0) sanity");
    check(ntasi_atc_fuse_extract(0xdeadbeefull, 5, 6, mask) == 0x37u, "#33 fuse_extract shift0");
}

/* #34 atc_fuse_extract(q, bit=11, len=6, GENMASK(23,17)) -> ((q>>11)&0x3f)<<17
 *     (kboot_atc.c t6000_port0[1]: bit=11, len=6, mask=CIO3PLL_DCO_COARSEBIN_EFUSE1) */
static void test_34_atc_fuse_extract_shift17(void)
{
    uint32_t mask = GENMASK32(23, 17);
    check(mask == 0x00fe0000u, "#34 GENMASK(23,17) sanity");

    uint64_t q = 0x2922bca14ull; /* arbitrary fuse qword, matches kboot_atc.c fuse addr style */
    uint32_t expected = (uint32_t)(((q >> 11) & 0x3fu) << 17) & mask;
    check(ntasi_atc_fuse_extract(q, 11, 6, mask) == expected, "#34 fuse_extract shift17");
}

/* #35 atc_tunable_apply(0xffffffff, 0x00ff0000, 0x00ab0000) -> 0xffabffff */
static void test_35_atc_tunable_apply(void)
{
    check(ntasi_atc_tunable_apply(0xffffffffu, 0x00ff0000u, 0x00ab0000u) == 0xffabffffu,
          "#35 tunable_apply");
}

/* Fail-closed guards beyond the worked table: reject rather than truncate/UB. */
static void test_fail_closed_guards(void)
{
    uint32_t p0 = 0, p1 = 0;
    check(ntasi_dwc3_depcfg_pack(0x20, NTASI_DWC3_EP_BULK, 64, &p0, &p1) == -1,
          "depcfg_pack rejects ep > 0x1f");
    check(ntasi_dwc3_depcfg_pack(1, NTASI_DWC3_EP_BULK, 0x800, &p0, &p1) == -1,
          "depcfg_pack rejects mps > 0x7ff");
    check(ntasi_dwc3_depcfg_pack(1, NTASI_DWC3_EP_BULK, 64, NULL, &p1) == -1,
          "depcfg_pack rejects NULL param0");

    check(ntasi_dwc3_dalepena_mask(NULL, 3) == 0, "dalepena_mask NULL input");
    const uint8_t eps_oob[] = {0, 32, 255};
    check(ntasi_dwc3_dalepena_mask(eps_oob, 3) == 0x1u, "dalepena_mask ignores ep >= 32");

    struct ntasi_atc_tunable bad_size_t = {.offset = 0, .size = 16, .mask = 0, .value = 0};
    uint32_t abs_offset = 0;
    check(ntasi_atc_tunable_resolve(&bad_size_t, 0, 0x1000, &abs_offset) == NTASI_ATC_BAD_SIZE,
          "resolve rejects size != 32");

    check(ntasi_atc_fuse_extract(0xffffffffffffffffull, 0, 0, GENMASK32(6, 0)) == 0,
          "fuse_extract rejects len == 0");
    /* kboot_atc.c:302-306: bit + len > 64 is rejected outright (bit=60, len=6 -> 66 > 64). */
    check(ntasi_atc_fuse_extract(0xffffffffffffffffull, 60, 6, GENMASK32(6, 0)) == 0,
          "fuse_extract rejects bit+len > 64");
    check(ntasi_atc_fuse_extract(0xffffffffffffffffull, 0, 6, 0) == 0,
          "fuse_extract rejects reg_mask == 0");

    /* NULL trb / NULL starttransfer output pointers must not crash. */
    ntasi_dwc3_trb_pack(NULL, 0, 0, NTASI_DWC3_TRBCTL_NORMAL);
    ntasi_dwc3_starttransfer_params(0x1000, NULL, NULL);
}

int main(void)
{
    test_1_global_phy_regs();
    test_2_depcmd_regs_reversed_par();
    test_3_gevntcount();
    test_4_get_prtcap_device();
    test_5_set_prtcap_host();
    test_6_set_prtcap_device_roundtrip();
    test_7_snpsid_valid();
    test_8_dcfg_set_devaddr();
    test_9_dcfg_set_speed();
    test_10_ep_to_num();
    test_11_depcfg_pack_control();
    test_12_depcfg_pack_bulk();
    test_13_depcfg_pack_intr();
    test_14_starttransfer_params_lo();
    test_15_starttransfer_params_hi();
    test_16_trb_pack_control_setup();
    test_17_trb_pack_normal();
    test_18_trb_pack_control_status2();
    test_19_trb_pack_control_data();
    test_trb_pack_bpl_bph_split();
    test_20_event_decode_xfercomplete();
    test_21_event_decode_xfernotready();
    test_22_event_decode_dev_events();
    test_23_evt_ring_advance_wrap();
    test_24_evt_ack_bytes();
    test_25_dalepena_mask();
    test_26_pipehandler_mux_values();
    test_27_pipehandler_aon_gen_value();
    test_28_atc_tunable_decode_ok();
    test_29_atc_tunable_decode_bad_size();
    test_30_atc_tunable_resolve_ok();
    test_31_atc_tunable_resolve_unaligned();
    test_32_atc_tunable_resolve_out_of_range();
    test_33_atc_fuse_extract_shift0();
    test_34_atc_fuse_extract_shift17();
    test_35_atc_tunable_apply();
    test_fail_closed_guards();

    printf("apple-usb-dwc3: DWC3 + pipehandler + ATC tunable/fuse contract passed\n");
    return 0;
}
