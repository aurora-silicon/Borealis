/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DART_X1N1_CORE_H
#define ASI_APPLE_DART_X1N1_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Windows x1n1 sptm2mmio ABI v1. Retained queries are op9/op10, feature5.
 * Feature4 already means NVME_NATIVE_ADDR in the Windows fork. The saved
 * Linux fork's use of feature4 for retained queries is NOT compatible.
 * No INIT, ENABLE, DISABLE, ATTACH, MAP or UNMAP is issued by this reader.
 * The producer publishes immutable snapshots until the guest is destroyed.
 * The platform must serialize this object and discard it across guest resets.
 * No raw firmware PA is a guest address: UINT64_MAX means backing not granted.
 */
#define ASI_DART_X1N1_PAGE UINT64_C(0x4000)
#define ASI_DART_X1N1_APERTURE_END (UINT64_C(1) << 42)
#define ASI_DART_X1N1_MAX_RUNS 131072u
#define ASI_DART_X1N1_BATCH_OPS 32u
#define ASI_DART_X1N1_RETAINED_INFO 9u
#define ASI_DART_X1N1_RETAINED_RUN 10u
#define ASI_DART_X1N1_FEATURE_DART UINT64_C(1)
#define ASI_DART_X1N1_FEATURE_RETAINED (UINT64_C(1) << 5)
#define ASI_DART_X1N1_UNGRANTED UINT64_MAX

enum asi_dart_x1n1_status {
    ASI_DART_X1N1_OK = 0,
    ASI_DART_X1N1_ERR_ARGUMENT = -280,
    ASI_DART_X1N1_ERR_UNSUPPORTED = -281,
    ASI_DART_X1N1_ERR_TRANSPORT = -282,
    ASI_DART_X1N1_ERR_PROTOCOL = -283,
    ASI_DART_X1N1_ERR_CAPACITY = -284,
    ASI_DART_X1N1_ERR_NOT_FOUND = -285,
    ASI_DART_X1N1_ERR_AMBIGUOUS = -286
};

struct asi_dart_x1n1_op {
    uint32_t op, flags;
    uint64_t arg[6];
    int64_t ret;
};
struct asi_dart_x1n1_batch {
    uint32_t count, flags;
    int32_t status;
    uint32_t done;
    struct asi_dart_x1n1_op op[ASI_DART_X1N1_BATCH_OPS];
};

struct asi_dart_x1n1_caps {
    uint64_t magic, version, max_ops, features;
};
struct asi_dart_x1n1_info {
    uint32_t dart_id, sid, root_level, run_count;
    uint64_t dva_base, dva_size;
};
struct asi_dart_x1n1_run {
    uint64_t dva, ipa, size, attrs;
};
struct asi_dart_x1n1_snapshot {
    struct asi_dart_x1n1_info info;
    const struct asi_dart_x1n1_run *runs;
    bool valid;
};

/* Synchronous platform hook. The batch is stable, DMA-visible guest RAM.
 * The platform provides barriers and rings 0x800 + 8*dart_id. Success means
 * the hypervisor returned, not that every operation succeeded; core checks
 * status, done, each return value, and all echoed request identifiers.
 */
typedef int (*asi_dart_x1n1_submit)(void *context, uint32_t dart_id,
                                  struct asi_dart_x1n1_batch *batch);
struct asi_dart_x1n1_transport {
    struct asi_dart_x1n1_caps caps;
    struct asi_dart_x1n1_batch *batch;
    asi_dart_x1n1_submit submit;
    void *context;
};

int asi_dart_x1n1_caps_check(const struct asi_dart_x1n1_caps *caps);

int asi_dart_x1n1_get_info(const struct asi_dart_x1n1_transport *transport,
                          uint32_t dart_id, uint32_t sid,
                          struct asi_dart_x1n1_info *info);
/* Caller owns runs/storage. Partial replies never become a valid snapshot.
 * Query batches contain up to 32 runs: no per-run trap when capacity allows.
 * Expected info must describe the resource-granted DART/SID/aperture. */
int asi_dart_x1n1_read_snapshot(const struct asi_dart_x1n1_transport *transport,
                               const struct asi_dart_x1n1_info *expected,
                               struct asi_dart_x1n1_run *runs, size_t capacity,
                               struct asi_dart_x1n1_snapshot *snapshot);
/* Validates the complete immutable run set before publication. Useful for
 * consuming a previously captured snapshot in host tests as well. */
int asi_dart_x1n1_snapshot_init(struct asi_dart_x1n1_snapshot *snapshot,
                               const struct asi_dart_x1n1_info *info,
                               const struct asi_dart_x1n1_run *runs, size_t count);

/* Byte-range lookups include sub-page offsets and can cross contiguous runs.
 * They require a validated immutable snapshot. Ungranted runs reserve IOVA
 * but are never returned as guest backing or bypassed in free-range search. */
int asi_dart_x1n1_translate(const struct asi_dart_x1n1_snapshot *snapshot,
                           uint64_t dva, uint64_t size, uint64_t *ipa);
int asi_dart_x1n1_find_common(const struct asi_dart_x1n1_snapshot *const *snapshots,
                             size_t count, uint64_t ipa, uint64_t size,
                             uint64_t *dva);
int asi_dart_x1n1_find_free(const struct asi_dart_x1n1_snapshot *const *snapshots,
                           size_t count, uint64_t start, uint64_t size,
                           uint64_t alignment, uint64_t *dva);
/* find_free excludes only immutable retained runs. The mapping owner must
 * also reserve its dynamic allocations, under the same allocation lock. */

#endif
