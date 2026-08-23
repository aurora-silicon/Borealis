/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleEfuseCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-efuse: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_word_offset(void)
{
    check(apple_efuse_word_offset(0) == 0u, "word 0 offset");
    check(apple_efuse_word_offset(1) == 4u, "word 1 offset");
    check(apple_efuse_word_offset(10) == 40u, "word 10 offset");
}

static void test_word_index_valid(void)
{
    check(apple_efuse_word_index_is_valid(0, 16), "word 0 valid in 16-word block");
    check(apple_efuse_word_index_is_valid(15, 16), "word 15 valid in 16-word block");
    check(!apple_efuse_word_index_is_valid(16, 16), "word 16 invalid (off by one)");
    check(!apple_efuse_word_index_is_valid(0, 0), "word_count 0 -> always invalid");
}

static void test_range_valid(void)
{
    check(apple_efuse_range_is_valid(0, 16, 16), "[0,16) valid in 16-word block");
    check(apple_efuse_range_is_valid(4, 4, 16), "[4,8) valid in 16-word block");
    check(!apple_efuse_range_is_valid(15, 2, 16), "[15,17) invalid (out of range)");
    check(!apple_efuse_range_is_valid(0, 0, 16), "zero span invalid");
    check(!apple_efuse_range_is_valid(0, 4, 0), "word_count 0 -> always invalid");
    /* Overflow guard: start_word + word_span must not wrap into a false
     * "valid" result. */
    check(!apple_efuse_range_is_valid(0xFFFFFFFFu, 2u, 16u),
          "near-UINT32_MAX start does not wrap into valid");
}

static void test_byte_alignment(void)
{
    check(apple_efuse_byte_range_is_word_aligned(0, 4), "0,4 aligned");
    check(apple_efuse_byte_range_is_word_aligned(8, 16), "8,16 aligned");
    check(!apple_efuse_byte_range_is_word_aligned(1, 4), "offset 1 misaligned");
    check(!apple_efuse_byte_range_is_word_aligned(0, 3), "length 3 misaligned");

    check(apple_efuse_byte_offset_to_word_index(8) == 2u,
          "byte offset 8 -> word index 2");
    check(apple_efuse_bytes_to_word_count(16) == 4u,
          "16 bytes -> 4 words");
}

static void test_extract_bits_single_word(void)
{
    uint32_t words[1] = { 0xABCD1234u };
    uint64_t value = 0;

    check(apple_efuse_extract_bits(words, 1, 0, 8, &value), "extract low byte");
    check(value == 0x34u, "low byte value");

    check(apple_efuse_extract_bits(words, 1, 8, 8, &value), "extract second byte");
    check(value == 0x12u, "second byte value");

    check(apple_efuse_extract_bits(words, 1, 16, 16, &value), "extract high halfword");
    check(value == 0xABCDu, "high halfword value");

    check(apple_efuse_extract_bits(words, 1, 0, 32, &value), "extract full word");
    check(value == 0xABCD1234u, "full word value");

    check(apple_efuse_extract_bits(words, 1, 4, 4, &value), "extract nibble");
    check(value == 0x3u, "nibble value (bits [7:4] of 0x34)");
}

static void test_extract_bits_spanning_words(void)
{
    /* word0 = 0x0000FFFF (bits 16..31 = 0), word1 = 0x0000000F */
    uint32_t words[2] = { 0x0000FFFFu, 0x0000000Fu };
    uint64_t value = 0;

    /* Field spans bits [24:39]: top byte of word0 (0x00) and low byte of
     * word1 (0x0F) -> 0x0F00 when packed little-endian-word-order. */
    check(apple_efuse_extract_bits(words, 2, 24, 16, &value),
          "extract field spanning two words");
    check(value == 0x0F00u, "spanning field value");

    /* Full 64-bit extraction across both words. */
    check(apple_efuse_extract_bits(words, 2, 0, 64, &value),
          "extract full 64 bits across two words");
    check(value == (((uint64_t)0x0000000Fu << 32) | 0x0000FFFFu),
          "full 64-bit value");
}

static void test_extract_bits_bounds_and_errors(void)
{
    uint32_t words[1] = { 0x12345678u };
    uint64_t value = 0xDEADBEEFu;

    check(!apple_efuse_extract_bits(words, 1, 0, 0, &value),
          "zero bit_width rejected");
    check(value == 0u, "zero bit_width clears *value");

    value = 0xDEADBEEFu;
    check(!apple_efuse_extract_bits(words, 1, 0, 65, &value),
          "bit_width > 64 rejected");
    check(value == 0u, "over-width clears *value");

    value = 0xDEADBEEFu;
    check(!apple_efuse_extract_bits(words, 1, 24, 16, &value),
          "field extending past the array is rejected");
    check(value == 0u, "out-of-range read clears *value");

    check(!apple_efuse_extract_bits(NULL, 1, 0, 8, &value), "NULL words rejected");
    check(!apple_efuse_extract_bits(words, 1, 0, 8, NULL), "NULL value rejected");

    /* Overflow guard: bit_offset + bit_width must not wrap into a false
     * "in range" result. */
    check(!apple_efuse_extract_bits(words, 1, 0xFFFFFFFFu, 8, &value),
          "near-UINT32_MAX bit_offset does not wrap into valid");
}

int main(void)
{
    test_word_offset();
    test_word_index_valid();
    test_range_valid();
    test_byte_alignment();
    test_extract_bits_single_word();
    test_extract_bits_spanning_words();
    test_extract_bits_bounds_and_errors();
    printf("apple-efuse: register/word-index contract passed\n");
    return 0;
}
