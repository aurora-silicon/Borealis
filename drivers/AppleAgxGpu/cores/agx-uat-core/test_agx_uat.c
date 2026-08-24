/* SPDX-License-Identifier: MIT */
#include "agx_uat.h"

#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("agx-uat: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_user_protection(void)
{
    struct ntasi_agx_uat_prot prot;
    uint64_t pte = 0;

    check(ntasi_agx_uat_user_protection(true, true, &prot) ==
              NTASI_AGX_UAT_OK,
          "user RW protection derives");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                    UINT64_C(0x100000), &prot, &pte) ==
              NTASI_AGX_UAT_OK &&
              pte == UINT64_C(0x00c0000000100c8b),
          "user RW protection has exact Asahi encoding");
    check(ntasi_agx_uat_perm_gpu(pte) ==
                  (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W) &&
              ntasi_agx_uat_perm_fw(pte, false) == 0u,
          "user RW is GPU-RW and firmware-inaccessible");

    check(ntasi_agx_uat_user_protection(true, false, &prot) ==
              NTASI_AGX_UAT_OK &&
              ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                        UINT64_C(0x100000), &prot, &pte) ==
                  NTASI_AGX_UAT_OK &&
              pte == UINT64_C(0x0080000000100c8b),
          "user RO protection has exact Asahi encoding");
    check(ntasi_agx_uat_perm_gpu(pte) == NTASI_AGX_UAT_PERM_R &&
              ntasi_agx_uat_perm_fw(pte, false) == 0u,
          "user RO is GPU-readable and firmware-inaccessible");

    check(ntasi_agx_uat_user_protection(false, true, &prot) ==
              NTASI_AGX_UAT_OK &&
              ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14,
                                        UINT64_C(0x100000), &prot, &pte) ==
                  NTASI_AGX_UAT_OK &&
              pte == UINT64_C(0x00a0000000100c8b),
          "user WO protection has exact Asahi encoding");
    check(ntasi_agx_uat_perm_gpu(pte) == NTASI_AGX_UAT_PERM_W &&
              ntasi_agx_uat_perm_fw(pte, false) == 0u,
          "user WO is GPU-writable and firmware-inaccessible");

    check(ntasi_agx_uat_user_protection(false, false, &prot) ==
                  NTASI_AGX_UAT_OK &&
              prot.ap == 2u && prot.uxn == 0u && prot.pxn == 0u,
          "empty user access retains Asahi read-only default");
    check(ntasi_agx_uat_user_protection(true, true, NULL) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "user protection rejects NULL output");
}

/* ---- Tiny mock physical-memory model for ntasi_agx_uat_walk() tests ---- */
struct mock_mem_entry {
    uint64_t addr;
    uint64_t val;
};

struct mock_mem {
    struct mock_mem_entry entries[16];
    size_t count;
};

static void mock_mem_set(struct mock_mem *m, uint64_t addr, uint64_t val)
{
    for (size_t i = 0; i < m->count; i++) {
        if (m->entries[i].addr == addr) {
            m->entries[i].val = val;
            return;
        }
    }
    m->entries[m->count].addr = addr;
    m->entries[m->count].val = val;
    m->count++;
}

/* Counts every physical read so a test can assert how much work a walk did. */
static unsigned long mock_read_count;

/* Unmapped physical addresses fail the read, like a real bad-address fault. */
static int mock_read64(void *ctxp, uint64_t pa, uint64_t *out)
{
    struct mock_mem *m = (struct mock_mem *)ctxp;
    mock_read_count++;
    for (size_t i = 0; i < m->count; i++) {
        if (m->entries[i].addr == pa) {
            *out = m->entries[i].val;
            return 0;
        }
    }
    return -1;
}

#define MUT_PAGE_COUNT 8u
#define MUT_PAGE_WORDS (NTASI_AGX_UAT_PAGE_SIZE / sizeof(uint64_t))

struct mut_mem {
    uint64_t words[MUT_PAGE_COUNT][MUT_PAGE_WORDS];
    bool used[MUT_PAGE_COUNT];
    unsigned level[MUT_PAGE_COUNT];
    unsigned alloc_budget; /* UINT_MAX = unlimited */
    bool defer_frees;
    bool deferred[MUT_PAGE_COUNT];
};

static uint64_t mut_page_pa(unsigned page)
{
    return 0x40000000ull + (uint64_t)page * NTASI_AGX_UAT_PAGE_SIZE;
}

static int mut_locate(struct mut_mem *m, uint64_t pa, unsigned *page_out, unsigned *word_out)
{
    if (pa < mut_page_pa(0) || (pa & 7u) != 0)
        return -1;
    uint64_t delta = pa - mut_page_pa(0);
    unsigned page = (unsigned)(delta / NTASI_AGX_UAT_PAGE_SIZE);
    unsigned word = (unsigned)((delta % NTASI_AGX_UAT_PAGE_SIZE) / sizeof(uint64_t));
    if (page >= MUT_PAGE_COUNT || !m->used[page])
        return -1;
    *page_out = page;
    *word_out = word;
    return 0;
}

static int mut_read64(void *ctxp, uint64_t pa, uint64_t *out)
{
    struct mut_mem *m = (struct mut_mem *)ctxp;
    unsigned page, word;
    if (mut_locate(m, pa, &page, &word) != 0)
        return -1;
    *out = m->words[page][word];
    return 0;
}

static int mut_write64(void *ctxp, uint64_t pa, uint64_t value)
{
    struct mut_mem *m = (struct mut_mem *)ctxp;
    unsigned page, word;
    if (mut_locate(m, pa, &page, &word) != 0)
        return -1;
    m->words[page][word] = value;
    return 0;
}

static int mut_alloc_page(void *ctxp, unsigned level, uint64_t *pa_out)
{
    struct mut_mem *m = (struct mut_mem *)ctxp;
    if (m->alloc_budget == 0)
        return -1;
    if (m->alloc_budget != UINT_MAX)
        m->alloc_budget--;
    for (unsigned page = 1; page < MUT_PAGE_COUNT; page++) {
        if (m->used[page])
            continue;
        m->used[page] = true;
        m->level[page] = level;
        memset(m->words[page], 0, sizeof(m->words[page]));
        *pa_out = mut_page_pa(page);
        return 0;
    }
    return -1;
}

static void mut_free_page(void *ctxp, uint64_t pa)
{
    struct mut_mem *m = (struct mut_mem *)ctxp;
    unsigned page, word;
    check(mut_locate(m, pa, &page, &word) == 0 && word == 0 && page != 0,
          "mutable backend free receives allocated page base");
    if (m->defer_frees) {
        m->deferred[page] = true;
        return;
    }
    m->used[page] = false;
    m->level[page] = 0;
    memset(m->words[page], 0, sizeof(m->words[page]));
}

static unsigned mut_live_pages(const struct mut_mem *m);

static void test_path_journal(void)
{
    struct mut_mem mem = {0};
    const struct ntasi_agx_uat_pt_ops ops = {
        .read64 = mut_read64,
        .write64 = mut_write64,
        .alloc_page = mut_alloc_page,
        .free_page = mut_free_page,
    };
    const struct ntasi_agx_uat_prot rw = {
        .os = 1, .ap = 2, .uxn = 1, .pxn = 0, .attridx = 2, .sh = 0, .ng = 1,
    };
    const uint64_t va0 = 0x200000ull;
    const uint64_t va1 = va0 + NTASI_AGX_UAT_PAGE_SIZE;
    uint64_t ttbr[2] = {ntasi_agx_uat_ttbr_encode(mut_page_pa(0), 9), 0};
    struct ntasi_agx_uat_path_snapshot before;
    struct ntasi_agx_uat_path_snapshot after;

    mem.used[0] = true;
    mem.level[0] = 1;
    mem.alloc_budget = UINT_MAX;
    check(ntasi_agx_uat_map_page(&ntasi_agx_uat_params_g13g14, &ops, &mem,
                                  ttbr, va0, 0x90000000ull, &rw) == NTASI_AGX_UAT_OK,
          "journal setup map");
    check(ntasi_agx_uat_snapshot_path(&ntasi_agx_uat_params_g13g14, &ops,
                                       &mem, ttbr, va0, &before) == NTASI_AGX_UAT_OK &&
              before.entry_count == 3,
          "journal snapshots complete mapped path");

    /* KMD transactions defer table frees so a rollback can restore parent
     * descriptors whose L2/L3 pages would otherwise have disappeared. */
    mem.defer_frees = true;
    check(ntasi_agx_uat_unmap_page(&ntasi_agx_uat_params_g13g14, &ops, &mem,
                                    ttbr, va0) == NTASI_AGX_UAT_OK,
          "journal setup unmap with deferred reclaim");
    check(mut_live_pages(&mem) == 3 && (mem.deferred[1] || mem.deferred[2]),
          "journal backend retains deferred tables");
    check(ntasi_agx_uat_restore_path(&ops, &mem, &before) == NTASI_AGX_UAT_OK,
          "journal restores mapped descriptor path");
    check(ntasi_agx_uat_snapshot_path(&ntasi_agx_uat_params_g13g14, &ops,
                                       &mem, ttbr, va0, &after) == NTASI_AGX_UAT_OK &&
              memcmp(&before, &after, sizeof(before)) == 0,
          "journal restoration is byte-exact");

    /* Reverse snapshots also roll a two-page map back to the original empty
     * root. Newly allocated table pages are deliberately still live here;
     * their ownership/freeing is the caller's transaction responsibility. */
    memset(&mem, 0, sizeof(mem));
    mem.used[0] = true;
    mem.level[0] = 1;
    mem.alloc_budget = UINT_MAX;
    check(ntasi_agx_uat_snapshot_path(&ntasi_agx_uat_params_g13g14, &ops,
                                       &mem, ttbr, va0, &before) == NTASI_AGX_UAT_OK &&
              before.entry_count == 1 && before.entries[0].value == 0,
          "journal snapshots empty root path");
    check(ntasi_agx_uat_map_page(&ntasi_agx_uat_params_g13g14, &ops, &mem,
                                  ttbr, va0, 0x90000000ull, &rw) == NTASI_AGX_UAT_OK,
          "journal maps first transaction page");
    check(ntasi_agx_uat_snapshot_path(&ntasi_agx_uat_params_g13g14, &ops,
                                       &mem, ttbr, va1, &after) == NTASI_AGX_UAT_OK,
          "journal snapshots second transaction path");
    check(ntasi_agx_uat_map_page(&ntasi_agx_uat_params_g13g14, &ops, &mem,
                                  ttbr, va1, 0x90004000ull, &rw) == NTASI_AGX_UAT_OK,
          "journal maps second transaction page");
    check(ntasi_agx_uat_restore_path(&ops, &mem, &after) == NTASI_AGX_UAT_OK &&
              ntasi_agx_uat_restore_path(&ops, &mem, &before) == NTASI_AGX_UAT_OK,
          "journal reverses page snapshots");
    check(mem.words[0][ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14,
                                            va0, 1)] == 0,
          "journal rollback restores original empty root");

    after.entry_count = 4;
    check(ntasi_agx_uat_restore_path(&ops, &mem, &after) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "journal rejects oversized snapshot");
}

static unsigned mut_live_pages(const struct mut_mem *m)
{
    unsigned count = 0;
    for (unsigned i = 0; i < MUT_PAGE_COUNT; i++)
        count += m->used[i] ? 1u : 0u;
    return count;
}

static void test_masks(void)
{
    check(NTASI_AGX_UAT_GENMASK(47, 14) == 0xFFFFFFFFC000ull, "GENMASK(47,14) OFFSET");
    check(NTASI_AGX_UAT_GENMASK(47, 1) == 0xFFFFFFFFFFFEull, "GENMASK(47,1) TTBR BADDR");
    check(NTASI_AGX_UAT_OFFSET_MASK == 0xFFFFFFFFC000ull, "OFFSET_MASK");
    check(NTASI_AGX_UAT_TTBR_BADDR_MASK == 0xFFFFFFFFFFFEull, "TTBR_BADDR_MASK");
    check(NTASI_AGX_UAT_PAGE_SIZE == 0x4000u, "PAGE_SIZE 16 KiB");
    check(NTASI_AGX_UAT_PPL_MAGIC == 0x4b1d000000000002ull, "PPL handoff magic");
    check(sizeof(struct ntasi_agx_uat_handoff) == 1608u &&
              offsetof(struct ntasi_agx_uat_handoff, flush) == 32u,
          "firmware handoff layout");
    check(sizeof(struct ntasi_agx_uat_slot_ttbs) == 16u,
          "TTBAT has one 16-byte TTBR pair per context");

    /* uat.py:243-246 */
    check(ntasi_agx_uat_params_g13g14.l0_bit == 39, "g13g14 l0_bit");
    check(ntasi_agx_uat_params_g15plus.l0_bit == 42, "g15plus l0_bit");
}

/* Worked test #1 (agx-hardware-contract.md sec 8.1): m1n1 default map flags
 * OS=1, AttrIdx=0, AP=1, AF=1, UXN=1, TYPE=1, VALID=1 (uat.py:361), applied to
 * paddr 0x800004000. */
static void test_pte_worked_vector(void)
{
    struct ntasi_agx_uat_prot prot_os_default = {
        .os = 1, .ap = 1, .uxn = 1, .pxn = 0, .attridx = 0, .sh = 0, .ng = 0,
    };
    uint64_t pte = 0;

    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x800004000ull,
                                    &prot_os_default, &pte) == NTASI_AGX_UAT_OK,
          "encode worked vector");
    if (pte != 0xC0000800004443ull) {
        printf("agx-uat: FAIL pte mismatch: got %#" PRIx64 " want 0xC0000800004443\n", pte);
        exit(1);
    }
    check(ntasi_agx_uat_pte_valid_page(pte), "worked pte valid page");

    uint64_t paddr = 0;
    struct ntasi_agx_uat_prot prot_out = {0};
    check(ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14, pte, &paddr, &prot_out) ==
              NTASI_AGX_UAT_OK,
          "decode worked vector");
    check(paddr == 0x800004000ull, "decoded paddr");
    check(prot_out.os == 1 && prot_out.ap == 1 && prot_out.uxn == 1 && prot_out.pxn == 0,
          "decoded os/ap/uxn/pxn");
}

/* Worked test #2: TTBR base 0x800010000, asid 5; TTBAT offset for ctx=7,
 * TTBR1. */
static void test_ttbr_worked_vector(void)
{
    uint64_t ttbr = ntasi_agx_uat_ttbr_encode(0x800010000ull, 5);
    if (ttbr != 0x0005000800010001ull) {
        printf("agx-uat: FAIL ttbr mismatch: got %#" PRIx64 "\n", ttbr);
        exit(1);
    }

    uint64_t off = ntasi_agx_uat_ttbat_off(7, NTASI_AGX_UAT_TTBR1);
    check(off == 0x78ull, "ttbat_off(ctx=7, ttbr1)");

    uint64_t pa = 0;
    uint16_t asid = 0;
    check(ntasi_agx_uat_ttbr_decode(ttbr, &pa, &asid) == NTASI_AGX_UAT_OK, "ttbr decode");
    check(pa == 0x800010000ull, "ttbr decoded pa");
    check(asid == 5, "ttbr decoded asid");
}

/* Worked tests #3/#4: real RegionB address (initdata.py:2122, cited via
 * agx-hardware-contract.md sec 5.2/8.1) split under both L0 variants
 * (uat.py:243-246,257-258). Same VA, different index math per generation --
 * mirrors apple-dart-core's test_generation_difference. */
static void test_generation_difference(void)
{
    uint64_t va = 0xffffffa00c338000ull;

    check(ntasi_agx_uat_ttbr_sel(&ntasi_agx_uat_params_g13g14, va) == 1, "g13g14 ttbr_sel");
    check(ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14, va, 1) == 2, "g13g14 L1 idx");
    check(ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14, va, 2) == 0x006u, "g13g14 L2 idx");
    check(ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14, va, 3) == 0x0CEu, "g13g14 L3 idx");
    check((va & (NTASI_AGX_UAT_PAGE_SIZE - 1)) == 0, "page_off");

    /* G15+: L0 moves to bit 42, L1 widens from 3 bits to 6 bits. */
    check(ntasi_agx_uat_ttbr_sel(&ntasi_agx_uat_params_g15plus, va) == 1, "g15plus ttbr_sel");
    check(ntasi_agx_uat_index(&ntasi_agx_uat_params_g15plus, va, 1) == 58u,
          "g15plus L1 idx widens to 6 bits");
}

/* Permission matrices, uat.py:86-116. AP=1 is m1n1's "AP_FW" combo (default
 * map flags use it) -- note it denies GPU access while granting FW RW, which
 * is exactly why it is named "FW-only" downstream (pgtable.rs AP_FW). */
static void test_perm_matrices(void)
{
    uint64_t pte_default = 0; /* os=1,ap=1,uxn=1,pxn=0 -- the worked-vector PTE */
    struct ntasi_agx_uat_prot prot = {.os = 1, .ap = 1, .uxn = 1, .pxn = 0, .attridx = 0};
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x4000ull, &prot, &pte_default) ==
              NTASI_AGX_UAT_OK,
          "encode perm pte 1");
    check(ntasi_agx_uat_perm_gpu(pte_default) == 0, "perm_gpu AP_FW is GPU-inaccessible");
    check(ntasi_agx_uat_perm_fw(pte_default, false) ==
              (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W),
          "perm_fw el1 AP_FW is RW");
    check(ntasi_agx_uat_perm_fw(pte_default, true) == (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W),
          "perm_fw gl1 AP_FW is RW");

    /* OS=0 (firmware-owned): GPU access is unconditionally "--" (uat.py:108-109). */
    uint64_t pte_fw_owned = 0;
    struct ntasi_agx_uat_prot prot2 = {.os = 0, .ap = 3, .uxn = 0, .pxn = 0, .attridx = 0};
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x8000ull, &prot2, &pte_fw_owned) ==
              NTASI_AGX_UAT_OK,
          "encode perm pte 2");
    check(ntasi_agx_uat_perm_gpu(pte_fw_owned) == 0, "perm_gpu OS=0 always none");
    check(ntasi_agx_uat_perm_fw(pte_fw_owned, false) == NTASI_AGX_UAT_PERM_R + NTASI_AGX_UAT_PERM_X,
          "perm_fw el1 OS=0,AP=3,uxn=0,pxn=0 is RX");
    check(ntasi_agx_uat_perm_fw(pte_fw_owned, true) == NTASI_AGX_UAT_PERM_R + NTASI_AGX_UAT_PERM_X,
          "perm_fw gl1 OS=0,AP=3,uxn=0,pxn=0 is RX");

    /* gl actually changes the result when OS=0: AP=2,uxn=0,pxn=1 is RX for
     * EL1 but "--" for GL1 (uat.py:91,96). */
    uint64_t pte_gl_diff = 0;
    struct ntasi_agx_uat_prot prot3 = {.os = 0, .ap = 2, .uxn = 0, .pxn = 1, .attridx = 0};
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0xc000ull, &prot3, &pte_gl_diff) ==
              NTASI_AGX_UAT_OK,
          "encode perm pte 3");
    check(ntasi_agx_uat_perm_fw(pte_gl_diff, false) == (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_X),
          "perm_fw el1 gl-sensitive case is RX");
    check(ntasi_agx_uat_perm_fw(pte_gl_diff, true) == 0, "perm_fw gl1 gl-sensitive case is none");

    /* OS=1,AP=0,UXN=1,PXN=0: GPU sees write-only; FW sees uat.py's own
     * unresolved "-?" entry (uat.py:101) -- surfaced as the UNKNOWN sentinel,
     * not guessed. gl is ignored when OS=1 (uat.py:99-105). */
    uint64_t pte_unknown = 0;
    struct ntasi_agx_uat_prot prot4 = {.os = 1, .ap = 0, .uxn = 1, .pxn = 0, .attridx = 0};
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x10000ull, &prot4, &pte_unknown) ==
              NTASI_AGX_UAT_OK,
          "encode perm pte 4");
    check(ntasi_agx_uat_perm_gpu(pte_unknown) == NTASI_AGX_UAT_PERM_W, "perm_gpu OS=1,AP=0 is -W");
    check(ntasi_agx_uat_perm_fw(pte_unknown, false) == NTASI_AGX_UAT_PERM_UNKNOWN,
          "perm_fw el1 OS=1,AP=0,uxn=1,pxn=0 is uat.py's own unresolved entry");
    check(ntasi_agx_uat_perm_fw(pte_unknown, true) == NTASI_AGX_UAT_PERM_UNKNOWN,
          "perm_fw gl1 same (OS=1 branch ignores gl)");
}

static void test_rejects(void)
{
    uint64_t pte = 0, paddr = 0;
    struct ntasi_agx_uat_prot prot = {.os = 1, .ap = 1, .uxn = 1, .pxn = 0, .attridx = 0};
    struct ntasi_agx_uat_prot prot_out;

    /* Non-16-KiB-aligned physical addresses are rejected, not truncated. */
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x1000ull, &prot, &pte) ==
              NTASI_AGX_UAT_ERR_ALIGN,
          "reject 4K-aligned paddr");

    /* OFFSET is bits 47:14: paddr with any bit at/above 48 does not fit. */
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 1ull << 48, &prot, &pte) ==
              NTASI_AGX_UAT_ERR_RANGE,
          "reject paddr >= 2^48");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, (1ull << 48) - 0x4000ull, &prot,
                                    &pte) == NTASI_AGX_UAT_OK,
          "accept largest representable paddr");

    /* Optional stricter caller-supplied OAS bound. */
    struct ntasi_agx_uat_params narrow = {.l0_bit = 39, .oas = 32};
    check(ntasi_agx_uat_pte_encode(&narrow, 1ull << 32, &prot, &pte) == NTASI_AGX_UAT_ERR_RANGE,
          "reject paddr >= 2^oas when oas is set");
    check(ntasi_agx_uat_pte_encode(&narrow, 0x4000ull, &prot, &pte) == NTASI_AGX_UAT_OK,
          "accept paddr < 2^oas when oas is set");

    /* Malformed protection fields. */
    struct ntasi_agx_uat_prot bad_ap = {.os = 1, .ap = 4, .uxn = 0, .pxn = 0, .attridx = 0};
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x4000ull, &bad_ap, &pte) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "reject ap > 3");
    struct ntasi_agx_uat_prot bad_attridx = {.os = 1, .ap = 0, .uxn = 0, .pxn = 0, .attridx = 8};
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x4000ull, &bad_attridx, &pte) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "reject attridx > 7");
    struct ntasi_agx_uat_prot bad_os = {.os = 2, .ap = 0, .uxn = 0, .pxn = 0, .attridx = 0};
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x4000ull, &bad_os, &pte) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "reject os > 1");

    /* NULL argument guards. */
    check(ntasi_agx_uat_pte_encode(NULL, 0x4000ull, &prot, &pte) == NTASI_AGX_UAT_ERR_ARGUMENT,
          "reject null params");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x4000ull, NULL, &pte) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "reject null prot");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, 0x4000ull, &prot, NULL) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "reject null pte_out");

    /* Decoding a PTE with VALID clear fails. */
    check(ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14, 0x4000ull /* no VALID */, &paddr,
                                    &prot_out) == NTASI_AGX_UAT_ERR_INVALID,
          "decode invalid pte");
    check(!ntasi_agx_uat_pte_valid_page(0x4000ull), "pte_valid_page VALID clear");
    check(!ntasi_agx_uat_pte_valid_page(0x4001ull), "pte_valid_page TYPE clear (VALID only)");
    check(ntasi_agx_uat_pte_valid_page(0x4003ull), "pte_valid_page VALID+TYPE set");

    /* TTBR decode: VALID clear, NULL guards. */
    uint64_t ttbr_pa = 0;
    uint16_t ttbr_asid = 0;
    check(ntasi_agx_uat_ttbr_decode(0x800010000ull /* no VALID */, &ttbr_pa, &ttbr_asid) ==
              NTASI_AGX_UAT_ERR_INVALID,
          "reject ttbr VALID clear");
    check(ntasi_agx_uat_ttbr_decode(0x800010001ull, NULL, &ttbr_asid) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "reject ttbr null pa");

    /* Index/ttbr_sel fail closed (return ~0u) on bad level/params rather than
     * invoking undefined-shift behavior. */
    check(ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14, 0, 0) == ~0u, "reject level 0");
    check(ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14, 0, 4) == ~0u, "reject level 4");
    check(ntasi_agx_uat_index(NULL, 0, 1) == ~0u, "reject index null params");
    struct ntasi_agx_uat_params bad_l0 = {.l0_bit = 200, .oas = 0};
    check(ntasi_agx_uat_index(&bad_l0, 0, 1) == ~0u, "reject index l0_bit >= 64");
    check(ntasi_agx_uat_ttbr_sel(&bad_l0, 0) == ~0u, "reject ttbr_sel l0_bit >= 64");
    check(ntasi_agx_uat_ttbr_sel(NULL, 0) == ~0u, "reject ttbr_sel null params");
}

/* The cached walker must agree with the uncached one page for page, and must
 * do strictly less work when the pages share an L3 table. That second half is
 * the entire reason it exists: a read-set sync walks thousands of pages per
 * submit and was paying four physical reads for each of them. */
static void test_walk_cache(void)
{
    struct mock_mem mem = {0};
    const uint64_t ttbat_base = 0x1000ull;
    const uint32_t vm_ctx = 3;
    const uint64_t l1_base = 0x20000000ull;
    const uint64_t l2_base = 0x20004000ull;
    const uint64_t l3_base = 0x20008000ull;
    const uint64_t l3_base_b = 0x20100000ull;
    const uint64_t leaf_pa = 0x2000c000ull;
    const uint64_t leaf_pa_b = 0x20104000ull;
    const uint64_t va_base = 0x300a01c000ull;   /* L3 idx 7 within its table */
    struct ntasi_agx_uat_prot prot = {.os = 1, .ap = 1, .uxn = 1, .pxn = 0,
                                      .attridx = 0};
    uint64_t pte_l1 = 0, pte_l2 = 0;
    struct ntasi_agx_uat_walk_cache cache;
    unsigned long uncached_reads;
    unsigned long cached_reads;
    unsigned i;

    mock_mem_set(&mem, ttbat_base + ntasi_agx_uat_ttbat_off(vm_ctx,
                                                            NTASI_AGX_UAT_TTBR0),
                 ntasi_agx_uat_ttbr_encode(l1_base, 3));
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, l2_base,
                                   &prot, &pte_l1) == NTASI_AGX_UAT_OK,
          "walk-cache encode l1");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, l3_base,
                                   &prot, &pte_l2) == NTASI_AGX_UAT_OK,
          "walk-cache encode l2");
    mock_mem_set(&mem, l1_base + 3u * 8u, pte_l1);
    mock_mem_set(&mem, l2_base + 5u * 8u, pte_l2);
    /* Four consecutive leaves in the SAME L3 table. */
    for (i = 0; i < 4u; i++) {
        uint64_t pte_l3 = 0;

        check(ntasi_agx_uat_pte_encode(
                  &ntasi_agx_uat_params_g13g14,
                  leaf_pa + (uint64_t)i * NTASI_AGX_UAT_PAGE_SIZE,
                  &prot, &pte_l3) == NTASI_AGX_UAT_OK,
              "walk-cache encode l3");
        mock_mem_set(&mem, l3_base + (7u + i) * 8u, pte_l3);
    }

    mock_read_count = 0;
    for (i = 0; i < 4u; i++) {
        uint64_t pa = 0, leaf = 0;

        check(ntasi_agx_uat_walk(
                  &ntasi_agx_uat_params_g13g14, mock_read64, &mem, ttbat_base,
                  vm_ctx, va_base + (uint64_t)i * NTASI_AGX_UAT_PAGE_SIZE,
                  &pa, &leaf) == NTASI_AGX_UAT_OK,
              "walk-cache uncached walk succeeds");
        check(pa == leaf_pa + (uint64_t)i * NTASI_AGX_UAT_PAGE_SIZE,
              "walk-cache uncached pa");
    }
    uncached_reads = mock_read_count;

    memset(&cache, 0, sizeof(cache));
    mock_read_count = 0;
    for (i = 0; i < 4u; i++) {
        uint64_t pa = 0, leaf = 0;

        check(ntasi_agx_uat_walk_cached(
                  &ntasi_agx_uat_params_g13g14, mock_read64, &mem, ttbat_base,
                  vm_ctx, va_base + (uint64_t)i * NTASI_AGX_UAT_PAGE_SIZE,
                  &cache, &pa, &leaf) == NTASI_AGX_UAT_OK,
              "walk-cache cached walk succeeds");
        check(pa == leaf_pa + (uint64_t)i * NTASI_AGX_UAT_PAGE_SIZE,
              "walk-cache cached pa matches uncached");
    }
    cached_reads = mock_read_count;

    check(uncached_reads == 16ul, "walk-cache uncached costs four reads a page");
    check(cached_reads == 7ul,
          "walk-cache cached pays the upper levels once");
    check(cache.hits == 3u && cache.misses == 1u,
          "walk-cache reports exact upper-level hits and misses");

    /* Alternate between two L3 windows. A one-entry cache would evict A when
     * B is walked and pay the three upper reads again on the return to A. */
    {
        uint64_t pte_l2_b = 0;
        uint64_t pte_l3_b = 0;
        uint64_t pa = 0, leaf = 0;
        const uint64_t va_b = va_base +
            (UINT64_C(1) << NTASI_AGX_UAT_L2_BIT);

        check(ntasi_agx_uat_pte_encode(
                  &ntasi_agx_uat_params_g13g14, l3_base_b,
                  &prot, &pte_l2_b) == NTASI_AGX_UAT_OK,
              "walk-cache encode second l2 leaf");
        check(ntasi_agx_uat_pte_encode(
                  &ntasi_agx_uat_params_g13g14, leaf_pa_b,
                  &prot, &pte_l3_b) == NTASI_AGX_UAT_OK,
              "walk-cache encode second l3 leaf");
        mock_mem_set(
            &mem, l2_base + 6u * 8u, pte_l2_b);
        mock_mem_set(
            &mem, l3_base_b + 7u * 8u, pte_l3_b);
        mock_read_count = 0;
        check(ntasi_agx_uat_walk_cached(
                  &ntasi_agx_uat_params_g13g14, mock_read64, &mem,
                  ttbat_base, vm_ctx, va_b, &cache, &pa, &leaf) ==
                  NTASI_AGX_UAT_OK && pa == leaf_pa_b,
              "walk-cache resolves second L3 window");
        check(ntasi_agx_uat_walk_cached(
                  &ntasi_agx_uat_params_g13g14, mock_read64, &mem,
                  ttbat_base, vm_ctx, va_base, &cache, &pa, &leaf) ==
                  NTASI_AGX_UAT_OK && pa == leaf_pa,
              "walk-cache retains first L3 window across alternation");
        check(mock_read_count == 5ul &&
                  cache.hits == 4u && cache.misses == 2u,
              "multi-window cache pays one full walk and one live leaf");
    }

    /* Cached upper identity never caches the leaf contents or permissions. */
    {
        uint64_t replacement_leaf = 0;
        uint64_t pa = 0, leaf = 0;

        check(ntasi_agx_uat_pte_encode(
                  &ntasi_agx_uat_params_g13g14,
                  leaf_pa + NTASI_AGX_UAT_PAGE_SIZE * 16u,
                  &prot, &replacement_leaf) == NTASI_AGX_UAT_OK,
              "walk-cache encode replacement live leaf");
        mock_mem_set(&mem, l3_base + 7u * 8u, replacement_leaf);
        mock_read_count = 0;
        check(ntasi_agx_uat_walk_cached(
                  &ntasi_agx_uat_params_g13g14, mock_read64, &mem,
                  ttbat_base, vm_ctx, va_base, &cache, &pa, &leaf) ==
                  NTASI_AGX_UAT_OK &&
                  pa == leaf_pa + NTASI_AGX_UAT_PAGE_SIZE * 16u &&
                  mock_read_count == 1ul,
              "walk-cache always rereads replacement live leaf");
    }

    /* A NULL cache must behave exactly like the uncached walk. */
    mock_read_count = 0;
    {
        uint64_t pa = 0, leaf = 0;

        check(ntasi_agx_uat_walk_cached(
                  &ntasi_agx_uat_params_g13g14, mock_read64, &mem, ttbat_base,
                  vm_ctx, va_base, NULL, &pa, &leaf) == NTASI_AGX_UAT_OK,
              "walk-cache NULL cache succeeds");
        check(mock_read_count == 4ul, "walk-cache NULL cache does the full walk");
    }

    /* A different context must not be answered from a stale cached table. */
    {
        uint64_t pa = 0, leaf = 0;

        check(ntasi_agx_uat_walk_cached(
                  &ntasi_agx_uat_params_g13g14, mock_read64, &mem, ttbat_base,
                  vm_ctx + 1u, va_base, &cache, &pa, &leaf) !=
                  NTASI_AGX_UAT_OK,
              "walk-cache refuses a foreign context from the cached table");
    }
}

static void test_walk(void)
{
    struct mock_mem mem = {0};
    const uint64_t ttbat_base = 0x1000ull;
    const uint32_t vm_ctx = 3;
    const uint64_t l1_base = 0x20000000ull;
    const uint64_t l2_base = 0x20004000ull;
    const uint64_t l3_base = 0x20008000ull;
    const uint64_t leaf_pa = 0x2000c000ull;
    /* sel=0, L1 idx=3, L2 idx=5, L3 idx=7, page_off=0x100 */
    const uint64_t va = 0x300a01c100ull;

    uint64_t ttbr_addr = ttbat_base + ntasi_agx_uat_ttbat_off(vm_ctx, NTASI_AGX_UAT_TTBR0);
    check(ttbr_addr == 0x1030ull, "walk ttbr_addr");
    mock_mem_set(&mem, ttbr_addr, ntasi_agx_uat_ttbr_encode(l1_base, 3));

    struct ntasi_agx_uat_prot prot = {.os = 1, .ap = 1, .uxn = 1, .pxn = 0, .attridx = 0};
    uint64_t pte_l1 = 0, pte_l2 = 0, pte_l3 = 0;
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, l2_base, &prot, &pte_l1) ==
              NTASI_AGX_UAT_OK,
          "walk encode l1 pte");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, l3_base, &prot, &pte_l2) ==
              NTASI_AGX_UAT_OK,
          "walk encode l2 pte");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, leaf_pa, &prot, &pte_l3) ==
              NTASI_AGX_UAT_OK,
          "walk encode l3 pte");
    mock_mem_set(&mem, l1_base + 3u * 8u, pte_l1);
    mock_mem_set(&mem, l2_base + 5u * 8u, pte_l2);
    mock_mem_set(&mem, l3_base + 7u * 8u, pte_l3);

    uint64_t pa_out = 0, leaf_pte = 0;
    int rc = ntasi_agx_uat_walk(&ntasi_agx_uat_params_g13g14, mock_read64, &mem, ttbat_base, vm_ctx,
                                 va, &pa_out, &leaf_pte);
    check(rc == NTASI_AGX_UAT_OK, "walk succeeds");
    check(pa_out == 0x2000c100ull, "walk resolves va to leaf pa | page_off");
    check(leaf_pte == pte_l3, "walk returns the raw leaf pte");

    /* Clearing the L2 entry's VALID bit stops the walk with ERR_UNMAPPED. */
    mock_mem_set(&mem, l2_base + 5u * 8u, 0);
    rc = ntasi_agx_uat_walk(&ntasi_agx_uat_params_g13g14, mock_read64, &mem, ttbat_base, vm_ctx, va,
                             &pa_out, &leaf_pte);
    check(rc == NTASI_AGX_UAT_ERR_UNMAPPED, "walk reports unmapped L2");

    /* A read callback that cannot service any address surfaces ERR_READ. */
    struct mock_mem empty = {0};
    rc = ntasi_agx_uat_walk(&ntasi_agx_uat_params_g13g14, mock_read64, &empty, ttbat_base, vm_ctx,
                             va, &pa_out, &leaf_pte);
    check(rc == NTASI_AGX_UAT_ERR_READ, "walk reports read failure");

    /* Argument guards. */
    check(ntasi_agx_uat_walk(NULL, mock_read64, &mem, ttbat_base, vm_ctx, va, &pa_out, &leaf_pte) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "walk reject null params");
    check(ntasi_agx_uat_walk(&ntasi_agx_uat_params_g13g14, NULL, &mem, ttbat_base, vm_ctx, va,
                              &pa_out, &leaf_pte) == NTASI_AGX_UAT_ERR_ARGUMENT,
          "walk reject null rd");
    check(ntasi_agx_uat_walk(&ntasi_agx_uat_params_g13g14, mock_read64, &mem, ttbat_base, vm_ctx, va,
                              NULL, &leaf_pte) == NTASI_AGX_UAT_ERR_ARGUMENT,
          "walk reject null pa_out");
}

static void test_mutable_page_tables(void)
{
    struct mut_mem mem = {0};
    const struct ntasi_agx_uat_pt_ops ops = {
        .read64 = mut_read64,
        .write64 = mut_write64,
        .alloc_page = mut_alloc_page,
        .free_page = mut_free_page,
    };
    const struct ntasi_agx_uat_prot rw = {
        .os = 1, .ap = 2, .uxn = 1, .pxn = 0, .attridx = 2, .sh = 0, .ng = 1,
    };
    const struct ntasi_agx_uat_prot fw_shared_rw = {
        .os = 1, .ap = 1, .uxn = 1, .pxn = 0, .attridx = 2, .sh = 0, .ng = 0,
    };
    const uint64_t va0 = 0x100000ull;
    const uint64_t va1 = va0 + NTASI_AGX_UAT_PAGE_SIZE;
    const uint64_t pa0 = 0x80000000ull;
    uint64_t ttbr[2] = {ntasi_agx_uat_ttbr_encode(mut_page_pa(0), 7), 0};
    uint64_t l1e = 0, l2e = 0, leaf = 0;
    uint64_t l2, l3;
    unsigned i1 = ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14, va0, 1);
    unsigned i2 = ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14, va0, 2);
    unsigned i3 = ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14, va0, 3);

    mem.used[0] = true;
    mem.level[0] = 1;
    mem.alloc_budget = UINT_MAX;

    check(ntasi_agx_uat_map_page(&ntasi_agx_uat_params_g13g14, &ops, &mem, ttbr,
                                  va0, pa0, &rw) == NTASI_AGX_UAT_OK,
          "mutable map allocates a leaf path");
    check(mut_live_pages(&mem) == 3, "mutable map owns root plus L2/L3");
    check(mut_read64(&mem, mut_page_pa(0) + (uint64_t)i1 * 8u, &l1e) == 0,
          "mutable read L1 descriptor");
    l2 = l1e & NTASI_AGX_UAT_OFFSET_MASK;
    check((l1e & 3u) == 3u && mut_read64(&mem, l2 + (uint64_t)i2 * 8u, &l2e) == 0,
          "mutable L1 points at valid L2");
    l3 = l2e & NTASI_AGX_UAT_OFFSET_MASK;
    check((l2e & 3u) == 3u && mut_read64(&mem, l3 + (uint64_t)i3 * 8u, &leaf) == 0,
          "mutable L2 points at valid L3");
    check((leaf & NTASI_AGX_UAT_OFFSET_MASK) == pa0,
          "mutable leaf carries physical page");
    check(ntasi_agx_uat_perm_gpu(leaf) ==
              (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W),
          "mutable leaf carries Asahi GPU RW permissions");
    check(((leaf >> 2) & 7u) == 2u && (leaf & (1ull << 11)) != 0,
          "mutable leaf is uncached/shared and non-global");

    /* Idempotent re-map: same VA, same PA, same protection is a no-op.  The
     * Windows WSI present path re-asserts the read-only "RO shadow" bind of a
     * swapchain image BO, firing the identical bind twice; the second must
     * succeed and must not allocate or free any tables. */
    check(ntasi_agx_uat_map_page(&ntasi_agx_uat_params_g13g14, &ops, &mem, ttbr,
                                  va0, pa0, &rw) == NTASI_AGX_UAT_OK,
          "idempotent duplicate map succeeds");
    check(mut_live_pages(&mem) == 3, "idempotent map does not leak tables");
    check(mut_read64(&mem, l3 + (uint64_t)i3 * 8u, &leaf) == 0 &&
              (leaf & NTASI_AGX_UAT_OFFSET_MASK) == pa0,
          "idempotent map leaves the original PTE untouched");
    /* A genuine clash -- same VA, different PA -- is still rejected. */
    check(ntasi_agx_uat_map_page(&ntasi_agx_uat_params_g13g14, &ops, &mem, ttbr,
                                  va0, pa0 + NTASI_AGX_UAT_PAGE_SIZE, &rw) ==
              NTASI_AGX_UAT_ERR_MAPPED,
          "conflicting map at same VA different PA is rejected");
    check(mut_live_pages(&mem) == 3, "conflicting map does not leak tables");
    check(mut_read64(&mem, l3 + (uint64_t)i3 * 8u, &leaf) == 0 &&
              (leaf & NTASI_AGX_UAT_OFFSET_MASK) == pa0,
          "conflicting map does not disturb the existing PTE");
    check(ntasi_agx_uat_map_page(&ntasi_agx_uat_params_g13g14, &ops, &mem, ttbr,
                                  va1, pa0 + NTASI_AGX_UAT_PAGE_SIZE, &rw) ==
              NTASI_AGX_UAT_OK,
          "mutable adjacent map reuses tables");
    check(mut_live_pages(&mem) == 3, "adjacent map allocates no tables");

    check(ntasi_agx_uat_unmap_page(&ntasi_agx_uat_params_g13g14, &ops, &mem,
                                    ttbr, va0) == NTASI_AGX_UAT_OK,
          "mutable unmap first leaf");
    check(mut_live_pages(&mem) == 3, "tables retained while adjacent leaf lives");
    check(ntasi_agx_uat_unmap_page(&ntasi_agx_uat_params_g13g14, &ops, &mem,
                                    ttbr, va1) == NTASI_AGX_UAT_OK,
          "mutable unmap final leaf");
    check(mut_live_pages(&mem) == 1, "empty L3 and L2 reclaimed");
    check(mem.words[0][i1] == 0, "root descriptor cleared after final unmap");
    check(ntasi_agx_uat_unmap_page(&ntasi_agx_uat_params_g13g14, &ops, &mem,
                                    ttbr, va1) == NTASI_AGX_UAT_OK,
          "mutable absent unmap is idempotent");

    /* The Windows RTKit platform binding maps canonical high addresses
     * through context-0 TTBR1 with Linux Asahi's PROT_FW_SHARED_RW. */
    {
        const uint64_t rtkit_va = UINT64_C(0xffffffae00000000);
        unsigned rtkit_i1 = ntasi_agx_uat_index(
            &ntasi_agx_uat_params_g13g14, rtkit_va, 1);
        unsigned rtkit_i2 = ntasi_agx_uat_index(
            &ntasi_agx_uat_params_g13g14, rtkit_va, 2);
        unsigned rtkit_i3 = ntasi_agx_uat_index(
            &ntasi_agx_uat_params_g13g14, rtkit_va, 3);

        ttbr[0] = 0;
        ttbr[1] = ntasi_agx_uat_ttbr_encode(mut_page_pa(0), 0);
        check(ntasi_agx_uat_map_page(
                  &ntasi_agx_uat_params_g13g14, &ops, &mem, ttbr,
                  rtkit_va, pa0, &fw_shared_rw) == NTASI_AGX_UAT_OK,
              "canonical RTKit DVA maps through TTBR1");
        check(mut_read64(&mem, mut_page_pa(0) +
                                   (uint64_t)rtkit_i1 * 8u, &l1e) == 0,
              "read canonical RTKit L1 descriptor");
        l2 = l1e & NTASI_AGX_UAT_OFFSET_MASK;
        check(mut_read64(&mem, l2 + (uint64_t)rtkit_i2 * 8u, &l2e) == 0,
              "read canonical RTKit L2 descriptor");
        l3 = l2e & NTASI_AGX_UAT_OFFSET_MASK;
        check(mut_read64(&mem, l3 + (uint64_t)rtkit_i3 * 8u, &leaf) == 0 &&
                  (leaf & NTASI_AGX_UAT_PTE_OS) != 0 &&
                  ntasi_agx_uat_perm_gpu(leaf) == 0 &&
                  ntasi_agx_uat_perm_fw(leaf, false) ==
                      (NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W) &&
                  ((leaf >> 2) & 7u) == 2u &&
                  (leaf & (1ull << 11)) == 0,
              "RTKit leaf is host-owned, firmware-RW, GPU-inaccessible, uncached, global");
        check(ntasi_agx_uat_unmap_page(
                  &ntasi_agx_uat_params_g13g14, &ops, &mem, ttbr,
                  rtkit_va) == NTASI_AGX_UAT_OK && mut_live_pages(&mem) == 1,
              "canonical RTKit unmap reclaims TTBR1 children");
        ttbr[0] = ntasi_agx_uat_ttbr_encode(mut_page_pa(0), 7);
        ttbr[1] = 0;
    }

    /* Force L3 allocation failure after a fresh L2 was installed. The map
     * must clear the root descriptor and free that L2 before returning. */
    mem.alloc_budget = 1;
    check(ntasi_agx_uat_map_page(&ntasi_agx_uat_params_g13g14, &ops, &mem, ttbr,
                                  0x1000000000ull, pa0, &rw) == NTASI_AGX_UAT_ERR_ALLOC,
          "mutable allocation failure surfaced");
    check(mut_live_pages(&mem) == 1, "allocation failure rolls back new tables");
    check(mem.words[0][ntasi_agx_uat_index(&ntasi_agx_uat_params_g13g14,
                                           0x1000000000ull, 1)] == 0,
          "allocation failure clears parent descriptor");
}

static void test_absent_leaf_reclaims_owned_path(void)
{
    struct mut_mem mem = {0};
    const struct ntasi_agx_uat_pt_ops ops = {
        .read64 = mut_read64,
        .write64 = mut_write64,
        .alloc_page = mut_alloc_page,
        .free_page = mut_free_page,
    };
    const struct ntasi_agx_uat_prot rw = {
        .os = 1, .ap = 2, .uxn = 1, .pxn = 0,
        .attridx = 2, .sh = 0, .ng = 1,
    };
    const uint64_t va = UINT64_C(0x200000);
    const uint64_t pa = UINT64_C(0x81000000);
    uint64_t ttbr[2] = {
        ntasi_agx_uat_ttbr_encode(mut_page_pa(0), 7), 0
    };
    uint64_t l1e;
    uint64_t l2e;
    uint64_t l2;
    uint64_t l3;
    unsigned i1 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, va, 1u);
    unsigned i2 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, va, 2u);
    unsigned i3 = ntasi_agx_uat_index(
        &ntasi_agx_uat_params_g13g14, va, 3u);

    mem.used[0] = true;
    mem.level[0] = 1u;
    mem.alloc_budget = UINT_MAX;
    check(ntasi_agx_uat_map_page(
              &ntasi_agx_uat_params_g13g14, &ops, &mem,
              ttbr, va, pa, &rw) == NTASI_AGX_UAT_OK,
          "absent-leaf setup owns a complete path");
    check(mut_read64(&mem, mut_page_pa(0) + (uint64_t)i1 * 8u,
                     &l1e) == 0,
          "absent-leaf setup reads L1");
    l2 = l1e & NTASI_AGX_UAT_OFFSET_MASK;
    check(mut_read64(&mem, l2 + (uint64_t)i2 * 8u, &l2e) == 0,
          "absent-leaf setup reads L2");
    l3 = l2e & NTASI_AGX_UAT_OFFSET_MASK;
    check(mut_write64(&mem, l3 + (uint64_t)i3 * 8u, 0u) == 0,
          "external owner clears the tracked leaf first");
    check(ntasi_agx_uat_unmap_page(
              &ntasi_agx_uat_params_g13g14, &ops, &mem,
              ttbr, va) == NTASI_AGX_UAT_OK,
          "idempotent unmap prunes an already-absent leaf path");
    check(mut_live_pages(&mem) == 1u && mem.words[0][i1] == 0u,
          "already-absent leaf does not strand owned tables");
}

/* The explicit-root walker must agree with the TTBAT walker page for page: it
 * is the same descent with the root supplied instead of looked up.  A paging
 * context that owns page tables but has no VM-context slot depends on that
 * equivalence, so prove it rather than assume it. */
static void test_walk_root(void)
{
    struct mock_mem mem = {0};
    const uint64_t ttbat_base = 0x1000ull;
    const uint32_t vm_ctx = 3;
    const uint64_t l1_base = 0x10000ull;
    const uint64_t l2_base = 0x20000ull;
    const uint64_t l3_base = 0x30000ull;
    const uint64_t leaf_pa = 0x20008000ull;
    uint64_t va = 0;
    uint64_t ttbr_addr;
    struct ntasi_agx_uat_prot prot = {.os = 1, .ap = 1, .uxn = 1, .pxn = 0,
                                      .attridx = 0};
    uint64_t pte_l1 = 0, pte_l2 = 0, pte_l3 = 0;
    uint64_t pa_ttbat = 0, leaf_ttbat = 0;
    uint64_t pa_root = 0, leaf_root = 0;

    va = ((uint64_t)3u << NTASI_AGX_UAT_L1_BIT) |
         ((uint64_t)5u << NTASI_AGX_UAT_L2_BIT) |
         ((uint64_t)7u << NTASI_AGX_UAT_L3_BIT) | 0x100ull;
    ttbr_addr = ttbat_base + ntasi_agx_uat_ttbat_off(vm_ctx, 0);
    mock_mem_set(&mem, ttbr_addr, ntasi_agx_uat_ttbr_encode(l1_base, 3));
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, l2_base,
                                   &prot, &pte_l1) == NTASI_AGX_UAT_OK,
          "walk-root encode l1 pte");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, l3_base,
                                   &prot, &pte_l2) == NTASI_AGX_UAT_OK,
          "walk-root encode l2 pte");
    check(ntasi_agx_uat_pte_encode(&ntasi_agx_uat_params_g13g14, leaf_pa,
                                   &prot, &pte_l3) == NTASI_AGX_UAT_OK,
          "walk-root encode l3 pte");
    mock_mem_set(&mem, l1_base + 3u * 8u, pte_l1);
    mock_mem_set(&mem, l2_base + 5u * 8u, pte_l2);
    mock_mem_set(&mem, l3_base + 7u * 8u, pte_l3);

    check(ntasi_agx_uat_walk(&ntasi_agx_uat_params_g13g14, mock_read64, &mem,
                             ttbat_base, vm_ctx, va, &pa_ttbat,
                             &leaf_ttbat) == NTASI_AGX_UAT_OK,
          "walk-root ttbat reference succeeds");
    check(ntasi_agx_uat_walk_root(&ntasi_agx_uat_params_g13g14, mock_read64,
                                  &mem, l1_base, va, &pa_root,
                                  &leaf_root) == NTASI_AGX_UAT_OK,
          "walk-root succeeds");
    check(pa_root == pa_ttbat, "walk-root matches ttbat physical address");
    check(leaf_root == leaf_ttbat, "walk-root matches ttbat leaf pte");
    check(pa_root == 0x20008100ull, "walk-root resolves leaf pa | page_off");

    /* The root walker stops at the same invalid entry the TTBAT walker does. */
    mock_mem_set(&mem, l2_base + 5u * 8u, 0);
    check(ntasi_agx_uat_walk_root(&ntasi_agx_uat_params_g13g14, mock_read64,
                                  &mem, l1_base, va, &pa_root, &leaf_root) ==
              NTASI_AGX_UAT_ERR_UNMAPPED,
          "walk-root reports unmapped L2");
    mock_mem_set(&mem, l2_base + 5u * 8u, pte_l2);

    /* A root that was never published must never be walked. */
    check(ntasi_agx_uat_walk_root(&ntasi_agx_uat_params_g13g14, mock_read64,
                                  &mem, 0, va, &pa_root, &leaf_root) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "walk-root rejects a zero root");
    check(ntasi_agx_uat_walk_root(&ntasi_agx_uat_params_g13g14, mock_read64,
                                  &mem, l1_base + 8u, va, &pa_root,
                                  &leaf_root) == NTASI_AGX_UAT_ERR_ARGUMENT,
          "walk-root rejects an unaligned root");
    check(ntasi_agx_uat_walk_root(NULL, mock_read64, &mem, l1_base, va,
                                  &pa_root, &leaf_root) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "walk-root rejects null params");
    check(ntasi_agx_uat_walk_root(&ntasi_agx_uat_params_g13g14, NULL, &mem,
                                  l1_base, va, &pa_root, &leaf_root) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "walk-root rejects null rd");
    check(ntasi_agx_uat_walk_root(&ntasi_agx_uat_params_g13g14, mock_read64,
                                  &mem, l1_base, va, NULL, &leaf_root) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "walk-root rejects null pa_out");
    check(ntasi_agx_uat_walk_root(&ntasi_agx_uat_params_g13g14, mock_read64,
                                  &mem, l1_base, va, &pa_root, NULL) ==
              NTASI_AGX_UAT_ERR_ARGUMENT,
          "walk-root rejects null leaf_out");

    /* An unserviceable reader surfaces ERR_READ, not a fabricated address. */
    {
        struct mock_mem empty = {0};

        check(ntasi_agx_uat_walk_root(&ntasi_agx_uat_params_g13g14,
                                      mock_read64, &empty, l1_base, va,
                                      &pa_root, &leaf_root) ==
                  NTASI_AGX_UAT_ERR_READ,
              "walk-root reports read failure");
    }
}

int main(void)
{
    test_user_protection();
    test_masks();
    test_pte_worked_vector();
    test_ttbr_worked_vector();
    test_generation_difference();
    test_perm_matrices();
    test_rejects();
    test_walk();
    test_walk_cache();
    test_walk_root();
    test_mutable_page_tables();
    test_absent_leaf_reclaims_owned_path();
    test_path_journal();
    printf("agx-uat: UAT PTE/TTBR/index/walk/map/unmap/journal contract passed\n");
    return 0;
}
