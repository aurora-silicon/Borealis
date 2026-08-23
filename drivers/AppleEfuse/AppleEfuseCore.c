/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleEfuseCore.h"

#include <stddef.h>

_Static_assert(APPLE_EFUSE_WORD_SIZE == 4u,
               "fuse words are 4 bytes (32 bits) wide");
_Static_assert(APPLE_EFUSE_MAX_EXTRACT_BITS == 64u,
               "extract_bits returns into a uint64_t");

uint32_t apple_efuse_word_offset(uint32_t word_index)
{
    return word_index * APPLE_EFUSE_WORD_SIZE;
}

bool apple_efuse_word_index_is_valid(uint32_t word_index, uint32_t word_count)
{
    return word_count != 0u && word_index < word_count;
}

bool apple_efuse_range_is_valid(uint32_t start_word, uint32_t word_span,
                                 uint32_t word_count)
{
    uint64_t end;

    if (word_count == 0u || word_span == 0u)
        return false;

    /* 64-bit accumulation: start_word + word_span cannot wrap a 32-bit
     * sum into a false "in range" result the way it could in 32 bits. */
    end = (uint64_t)start_word + (uint64_t)word_span;
    return end <= (uint64_t)word_count;
}

bool apple_efuse_byte_range_is_word_aligned(uint32_t byte_offset,
                                             uint32_t length)
{
    return (byte_offset % APPLE_EFUSE_WORD_SIZE) == 0u &&
        (length % APPLE_EFUSE_WORD_SIZE) == 0u;
}

uint32_t apple_efuse_byte_offset_to_word_index(uint32_t byte_offset)
{
    return byte_offset / APPLE_EFUSE_WORD_SIZE;
}

uint32_t apple_efuse_bytes_to_word_count(uint32_t length)
{
    return length / APPLE_EFUSE_WORD_SIZE;
}

bool apple_efuse_extract_bits(const uint32_t *words, uint32_t word_count,
                               uint32_t bit_offset, uint32_t bit_width,
                               uint64_t *value)
{
    uint64_t end_bit;
    uint64_t result;
    uint32_t word_index;
    uint32_t bit_in_word;
    uint32_t bits_taken;

    if (value == NULL)
        return false;
    *value = 0;

    if (words == NULL)
        return false;
    if (bit_width == 0u || bit_width > APPLE_EFUSE_MAX_EXTRACT_BITS)
        return false;

    /* 64-bit accumulation guards against (bit_offset + bit_width)
     * wrapping a 32-bit sum into a false "in range" result. */
    end_bit = (uint64_t)bit_offset + (uint64_t)bit_width;
    if (end_bit > (uint64_t)word_count * 32u)
        return false;

    result = 0;
    word_index = bit_offset / 32u;
    bit_in_word = bit_offset % 32u;
    bits_taken = 0u;

    while (bits_taken < bit_width) {
        uint32_t available = 32u - bit_in_word;
        uint32_t remaining = bit_width - bits_taken;
        uint32_t take = (available < remaining) ? available : remaining;
        /* take is always in [1, 32]; avoid the (1u << 32) UB case. */
        uint32_t mask = (take == 32u) ? 0xFFFFFFFFu : ((1u << take) - 1u);
        uint32_t chunk = (words[word_index] >> bit_in_word) & mask;

        result |= ((uint64_t)chunk) << bits_taken;
        bits_taken += take;
        word_index++;
        bit_in_word = 0u;
    }

    *value = result;
    return true;
}
