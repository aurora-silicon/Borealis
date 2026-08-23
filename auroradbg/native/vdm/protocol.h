/*
 * Copyright (c) 2026 Aurora Silicon
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace auroradbg::vdm {
constexpr const char *kToolPath = "/usr/local/libexec/auroradbg/macvdmtool";
constexpr const char *kRecoveryToolPath = "/usr/local/libexec/auroradbg/hpm-recover-reboot";
constexpr std::uint32_t kResponseMagic = 0x56444d31; // VDM1
constexpr std::size_t kMaxRequestSize = 64;
constexpr std::size_t kMaxOutputSize = 1024 * 1024;

struct ResponseHeader {
    std::uint32_t magic;
    std::uint32_t exit_status;
    std::uint32_t output_size;
};
static_assert(sizeof(ResponseHeader) == 12);
} // namespace auroradbg::vdm
