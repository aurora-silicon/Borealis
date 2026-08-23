/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleNvmeBlockCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_BLOCK_SIZE 4096u
#define TEST_BLOCK_COUNT 4u

struct fake_ans {
    uint8_t identify[NTASI_ANS_IDENTIFY_DATA_SIZE];
    uint8_t disk[TEST_BLOCK_SIZE * TEST_BLOCK_COUNT];
    uint8_t *dma_buffer;
    uint64_t dma_address;
    unsigned int admin_commands;
    unsigned int io_commands;
    unsigned int read_commands;
    unsigned int write_commands;
    unsigned int flush_commands;
    int failure;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-nvme-block: FAIL: %s\n", what);
        exit(1);
    }
}

static void write_le64(uint8_t *bytes, uint64_t value)
{
    unsigned int index;

    for (index = 0; index < 8; ++index)
        bytes[index] = (uint8_t)(value >> (index * 8u));
}

static void make_identify(uint8_t *identify, uint64_t blocks,
                          uint8_t format, uint8_t block_shift,
                          uint16_t metadata_size)
{
    uint8_t *lbaf;

    memset(identify, 0, NTASI_ANS_IDENTIFY_DATA_SIZE);
    write_le64(identify, blocks);
    identify[0x1a] = format;
    lbaf = identify + 0x80u + (size_t)format * 4u;
    lbaf[0] = (uint8_t)metadata_size;
    lbaf[1] = (uint8_t)(metadata_size >> 8);
    lbaf[2] = block_shift;
}

static int fake_execute(void *opaque, bool admin,
                        const struct ntasi_ans_sqe *command,
                        enum ntasi_ans_dma_direction direction,
                        uint64_t *result)
{
    struct fake_ans *fake = opaque;
    uint64_t lba;

    (void)result;
    if (fake->failure != 0)
        return fake->failure;
    if (admin) {
        check(direction == NTASI_ANS_DMA_FROM_DEVICE,
              "Identify is device-to-host DMA");
        check(command->prp1 == fake->dma_address,
              "Identify uses bounce-buffer DMA address");
        check(command->opcode == NTASI_ANS_ADMIN_CMD_IDENTIFY,
              "admin command is Identify");
        check(command->nsid == 1 && command->cdw10 == NTASI_ANS_IDENTIFY_CNS_NAMESPACE,
              "Identify Namespace fields");
        memcpy(fake->dma_buffer, fake->identify, sizeof(fake->identify));
        fake->admin_commands++;
        return 0;
    }

    if (command->opcode == NTASI_ANS_CMD_FLUSH) {
        check(direction == NTASI_ANS_DMA_FROM_DEVICE,
              "flush uses non-write direction contract");
        check(command->nsid == 1 && command->prp1 == 0,
              "flush targets namespace without data PRP");
        fake->flush_commands++;
        fake->io_commands++;
        return 0;
    }
    check(command->prp1 == fake->dma_address,
          "I/O command uses bounce-buffer DMA address");
    check(command->nsid == 1, "I/O targets identified namespace");
    check((command->cdw12 & 0xffffu) == 0,
          "one-block I/O has zero-based NLB 0");
    lba = command->cdw10 | (uint64_t)command->cdw11 << 32;
    check(lba < TEST_BLOCK_COUNT, "I/O LBA in fake disk");
    if (command->opcode == NTASI_ANS_CMD_READ) {
        check(direction == NTASI_ANS_DMA_FROM_DEVICE,
              "read is device-to-host DMA");
        memcpy(fake->dma_buffer, fake->disk + lba * TEST_BLOCK_SIZE,
               TEST_BLOCK_SIZE);
        fake->read_commands++;
    } else {
        check(command->opcode == NTASI_ANS_CMD_WRITE,
              "non-read data I/O is Write");
        check(direction == NTASI_ANS_DMA_TO_DEVICE,
              "write is host-to-device DMA");
        memcpy(fake->disk + lba * TEST_BLOCK_SIZE, fake->dma_buffer,
               TEST_BLOCK_SIZE);
        fake->write_commands++;
    }
    fake->io_commands++;
    return 0;
}

static void test_identify_builder_and_parser(void)
{
    uint8_t identify[NTASI_ANS_IDENTIFY_DATA_SIZE];
    struct ntasi_ans_namespace media;
    struct ntasi_ans_sqe command;

    ntasi_ans_cmd_identify_namespace(&command, 7, UINT64_C(0x4000));
    check(command.opcode == NTASI_ANS_ADMIN_CMD_IDENTIFY, "Identify opcode");
    check(command.nsid == 7, "Identify NSID");
    check(command.prp1 == UINT64_C(0x4000), "Identify PRP1");
    check(command.cdw10 == NTASI_ANS_IDENTIFY_CNS_NAMESPACE, "Identify CNS=namespace");

    make_identify(identify, UINT64_C(0x123456789), 3, 12, 0);
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 7,
                                             &media) == NTASI_ANS_BLOCK_OK,
          "valid Identify Namespace parses");
    check(media.nsid == 7 && media.block_count == UINT64_C(0x123456789),
          "namespace identity and capacity");
    check(media.block_size == 4096 && media.lba_format == 3,
          "formatted LBA size selected from FLBAS/LBAF");

    make_identify(identify, 4, 0, 12, 8);
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                             &media) == NTASI_ANS_BLOCK_ERR_FORMAT,
          "metadata-bearing LBA format rejected for EFI Block I/O");
    make_identify(identify, 0, 0, 12, 0);
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                             &media) == NTASI_ANS_BLOCK_ERR_FORMAT,
          "zero-sized namespace rejected");
    make_identify(identify, 4, 0, 8, 0);
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                             &media) == NTASI_ANS_BLOCK_ERR_FORMAT,
          "sub-512-byte logical block rejected");
    check(ntasi_ans_parse_identify_namespace(identify, 128, 1, &media) ==
              NTASI_ANS_BLOCK_ERR_ARGUMENT,
          "truncated Identify data rejected");
}

static void test_emulated_identify_and_reads(void)
{
    struct fake_ans fake;
    struct ntasi_ans_block_device device;
    uint8_t dma[TEST_BLOCK_SIZE];
    uint8_t output[TEST_BLOCK_SIZE * 2u + 1u];
    unsigned int block;
    size_t byte;

    memset(&fake, 0, sizeof(fake));
    make_identify(fake.identify, TEST_BLOCK_COUNT, 0, 12, 0);
    for (block = 0; block < TEST_BLOCK_COUNT; ++block) {
        for (byte = 0; byte < TEST_BLOCK_SIZE; ++byte)
            fake.disk[(size_t)block * TEST_BLOCK_SIZE + byte] =
                (uint8_t)(block * 37u + (unsigned int)byte);
    }
    fake.dma_buffer = dma;
    fake.dma_address = UINT64_C(0x8000);

    check(ntasi_ans_block_device_init(&device, fake_execute, &fake, dma,
                                      fake.dma_address, sizeof(dma)) == 0,
          "block device accepts aligned 4K bounce buffer");
    check(ntasi_ans_block_read(&device, 0, 1, output + 1, TEST_BLOCK_SIZE) ==
              NTASI_ANS_BLOCK_ERR_NOT_IDENTIFIED,
          "read requires Identify first");
    make_identify(fake.identify, TEST_BLOCK_COUNT, 0, 13, 0);
    check(ntasi_ans_block_identify(&device, 1) ==
              NTASI_ANS_BLOCK_ERR_BUFFER,
          "LBA larger than bounce buffer is rejected safely");
    make_identify(fake.identify, TEST_BLOCK_COUNT, 0, 12, 0);
    check(ntasi_ans_block_identify(&device, 1) == 0,
          "Identify Namespace succeeds through fake ANS backend");
    check(device.media.block_count == TEST_BLOCK_COUNT &&
              device.media.block_size == TEST_BLOCK_SIZE,
          "identified media geometry retained");
    check(ntasi_ans_block_read(&device, 1, 2, output + 1,
                               sizeof(output) - 1u) == 0,
          "two-block read succeeds into deliberately unaligned EFI buffer");
    check(memcmp(output + 1, fake.disk + TEST_BLOCK_SIZE,
                 TEST_BLOCK_SIZE * 2u) == 0,
          "bounce-buffer reads reproduce fake disk bytes");
    check(fake.admin_commands == 2 && fake.io_commands == 2 &&
              fake.read_commands == 2,
          "one Identify and one command per logical block submitted");

    memset(output + 1, 0x6d, TEST_BLOCK_SIZE * 2u);
    check(ntasi_ans_block_write(&device, 0, 2, output + 1,
                                sizeof(output) - 1u) == 0,
          "two-block write succeeds from unaligned EFI buffer");
    check(memcmp(fake.disk, output + 1, TEST_BLOCK_SIZE * 2u) == 0 &&
              fake.write_commands == 2,
          "bounce-buffer writes update exact fake disk bytes");
    check(ntasi_ans_block_flush(&device) == 0 && fake.flush_commands == 1,
          "namespace flush reaches backend");

    check(ntasi_ans_block_read(&device, TEST_BLOCK_COUNT, 1, output,
                               sizeof(output)) == NTASI_ANS_BLOCK_ERR_RANGE,
          "out-of-range LBA rejected");
    check(ntasi_ans_block_read(&device, 3, 2, output,
                               sizeof(output)) == NTASI_ANS_BLOCK_ERR_RANGE,
          "range crossing end of namespace rejected");
    check(ntasi_ans_block_read(&device, 0, 2, output, TEST_BLOCK_SIZE) ==
              NTASI_ANS_BLOCK_ERR_BUFFER,
          "short caller buffer rejected");
    check(ntasi_ans_block_read(&device, 0, 0, NULL, 0) == 0,
          "zero-length EFI read is a no-op");
    check(ntasi_ans_block_write(&device, 0, 0, NULL, 0) == 0,
          "zero-length EFI write is a no-op");
    check(ntasi_ans_block_write(&device, 3, 2, output,
                                sizeof(output)) == NTASI_ANS_BLOCK_ERR_RANGE,
          "write crossing end of namespace rejected");

    fake.failure = -777;
    check(ntasi_ans_block_read(&device, 0, 1, output, sizeof(output)) == -777,
          "transport failure propagates unchanged");
}

/*
 * Every LBA format, not one.
 *
 * The whole storage stack is built on `block_size = 1 << LBAF[FLBAS].LBADS`.
 * Until now exactly ONE non-rejected value was ever exercised (index 3, shift
 * 12), which is the value this machine happens to use -- so a wrong LBAF
 * stride, a mis-masked FLBAS or an off-by-one in the index bound would all
 * have passed. Coverage of one point on a curve does not test the curve.
 *
 * The disk this driver exists to read reports 4096-byte sectors, and the
 * measured GPT confirms it independently (partition 1 at LBA 6 is only
 * possible when a 16 KiB entry array fits in LBAs 2..5). Getting this
 * derivation wrong by a factor of 8 is precisely the failure that was
 * hypothesised for the unmountable Windows partitions, so it is worth
 * pinning across the whole domain rather than at the single point that works.
 */
static void test_block_size_derived_from_every_lba_format(void)
{
    uint8_t identify[NTASI_ANS_IDENTIFY_DATA_SIZE];
    struct ntasi_ans_namespace media;
    unsigned int format;
    unsigned int shift;

    /* Each of the 16 LBAF slots must be selected by FLBAS and read at the
     * right stride. A stride error shows up as the wrong shift being found
     * for every index except 0, which a single-index test cannot see. */
    for (format = 0; format < 16u; ++format) {
        shift = 9u + (format % 7u); /* 512 .. 32768 */
        make_identify(identify, UINT64_C(0x1000), (uint8_t)format,
                      (uint8_t)shift, 0);
        check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                                 &media) == NTASI_ANS_BLOCK_OK,
              "every LBAF index parses");
        check(media.lba_format == format, "FLBAS selects the reported format");
        check(media.block_size == (UINT32_C(1) << shift),
              "block size is 1 << LBADS for every LBAF index");
    }

    /* The sizes that actually occur in the wild, at a fixed index, so a
     * failure names the size rather than the slot. */
    for (shift = 9u; shift <= 15u; ++shift) {
        make_identify(identify, UINT64_C(0x2000), 5, (uint8_t)shift, 0);
        check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                                 &media) == NTASI_ANS_BLOCK_OK,
              "each real-world LBADS parses");
        check(media.block_size == (UINT32_C(1) << shift),
              "512, 1024, 2048, 4096, 8192, 16384 and 32768 all derive");
    }

    /* This machine, exactly. */
    make_identify(identify, UINT64_C(122096646), 0, 12, 0);
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                             &media) == NTASI_ANS_BLOCK_OK,
          "the target's own geometry parses");
    check(media.block_size == 4096u,
          "the target reports 4096-byte logical blocks");
    check(media.block_count == UINT64_C(122096646),
          "namespace size in blocks is taken from NSZE");

    /* FLBAS bits 4..7 are metadata-placement flags, not part of the index.
     * Masking them off is what makes 0x13 select format 3; failing to mask
     * would index slot 19 and read four bytes past the LBAF array. */
    memset(identify, 0, sizeof(identify));
    write_le64(identify, UINT64_C(0x800));
    identify[0x1a] = 0x13u;
    identify[0x80u + 3u * 4u + 2u] = 12u; /* slot 3 -> 4096 */
    identify[0x80u + 3u * 4u + 0u] = 0u;
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                             &media) == NTASI_ANS_BLOCK_OK,
          "FLBAS with metadata flags set still parses");
    check(media.lba_format == 3u && media.block_size == 4096u,
          "FLBAS is masked to its low four bits");

    /* Boundaries of the accepted shift range, from both sides. */
    make_identify(identify, 4, 0, 8, 0);
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                             &media) ==
              NTASI_ANS_BLOCK_ERR_FORMAT,
          "LBADS below 9 rejected");
    make_identify(identify, 4, 0, 9, 0);
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                             &media) == NTASI_ANS_BLOCK_OK,
          "LBADS 9 is the smallest accepted");
    make_identify(identify, 4, 0, 31, 0);
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                             &media) == NTASI_ANS_BLOCK_OK,
          "LBADS 31 is the largest accepted");
    check(media.block_size == UINT32_C(0x80000000),
          "LBADS 31 derives without overflowing the u32 block size");
    make_identify(identify, 4, 0, 32, 0);
    check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                             &media) ==
              NTASI_ANS_BLOCK_ERR_FORMAT,
          "LBADS 32 rejected before it shifts a u32 by its own width");

    /* Metadata must be refused at every index, not just at index 0 -- an
     * EFI Block I/O consumer cannot describe per-LBA metadata. */
    for (format = 0; format < 16u; format += 5u) {
        make_identify(identify, 4, (uint8_t)format, 12, 8);
        check(ntasi_ans_parse_identify_namespace(identify, sizeof(identify), 1,
                                                 &media) ==
                  NTASI_ANS_BLOCK_ERR_FORMAT,
              "metadata-bearing format rejected at any index");
    }
}

static void test_initialization_validation(void)
{
    struct ntasi_ans_block_device device;
    uint8_t dma[TEST_BLOCK_SIZE];

    check(ntasi_ans_block_device_init(&device, fake_execute, NULL, dma,
                                      UINT64_C(0x8001), sizeof(dma)) ==
              NTASI_ANS_BLOCK_ERR_ALIGNMENT,
          "unaligned DMA address rejected");
    check(ntasi_ans_block_device_init(&device, fake_execute, NULL, dma,
                                      UINT64_C(0x8000), sizeof(dma) - 1u) ==
              NTASI_ANS_BLOCK_ERR_ARGUMENT,
          "undersized Identify bounce buffer rejected");
}

int main(void)
{
    test_identify_builder_and_parser();
    test_block_size_derived_from_every_lba_format();
    test_emulated_identify_and_reads();
    test_initialization_validation();
    puts("apple-nvme-block: Identify + EFI bounce read/write/flush passed");
    return 0;
}
