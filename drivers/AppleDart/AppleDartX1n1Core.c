/* SPDX-License-Identifier: MIT */
/* Independent guest implementation of x1n1's MIT sptm.c retained-query ABI.
 * Wire source: sptm_hv_dart_op, SPTM_HV_DART_RETAINED_{INFO,RUN}.
 * Allocation, MMIO and locks belong to the Windows platform provider. */
#include "AppleDartX1n1Core.h"
#include <string.h>

_Static_assert(sizeof(struct asi_dart_x1n1_op) == 64, "x1n1 op size");
_Static_assert(offsetof(struct asi_dart_x1n1_op, arg) == 8, "x1n1 args");
_Static_assert(offsetof(struct asi_dart_x1n1_op, ret) == 56, "x1n1 return");
_Static_assert(offsetof(struct asi_dart_x1n1_batch, op) == 16, "x1n1 header");
_Static_assert(sizeof(struct asi_dart_x1n1_batch) <= 4096, "one Windows page");

static bool info_valid(const struct asi_dart_x1n1_info *i)
{
    return i && i->dart_id <= 255 && i->sid <= 255 && i->root_level <= 1 &&
        i->run_count <= ASI_DART_X1N1_MAX_RUNS && i->dva_size &&
        !((i->dva_base | i->dva_size) & (ASI_DART_X1N1_PAGE - 1)) &&
        i->dva_base < ASI_DART_X1N1_APERTURE_END &&
        i->dva_size <= ASI_DART_X1N1_APERTURE_END - i->dva_base;
}

int asi_dart_x1n1_caps_check(const struct asi_dart_x1n1_caps *c)
{
    if (!c)
        return ASI_DART_X1N1_ERR_ARGUMENT;
    const uint64_t required = ASI_DART_X1N1_FEATURE_DART | ASI_DART_X1N1_FEATURE_RETAINED;
    if (c->magic != UINT64_C(0x78316e31) || c->version != 1 ||
        (c->features & required) != required || !c->max_ops)
        return ASI_DART_X1N1_ERR_UNSUPPORTED;
    return 0;
}

static int transport_check(const struct asi_dart_x1n1_transport *t)
{
    if (!t || !t->batch || !t->submit)
        return ASI_DART_X1N1_ERR_ARGUMENT;
    return asi_dart_x1n1_caps_check(&t->caps);
}

static void prepare(struct asi_dart_x1n1_batch *b, uint32_t count,
                    uint32_t op, uint32_t sid, uint32_t first)
{
    memset(b, 0, offsetof(struct asi_dart_x1n1_batch, op) +
                    count * sizeof(b->op[0]));
    b->count = count;
    b->status = -1;
    for (uint32_t j = 0; j < count; ++j) {
        b->op[j].op = op;
        b->op[j].arg[0] = sid;
        b->op[j].arg[1] = first + j;
        b->op[j].ret = -1;
    }
}

static int submit_checked(const struct asi_dart_x1n1_transport *t,
                          uint32_t dart, uint32_t sid, uint32_t count,
                          uint32_t op, uint32_t first)
{
    struct asi_dart_x1n1_batch *b = t->batch;
    if (t->submit(t->context, dart, b))
        return ASI_DART_X1N1_ERR_TRANSPORT;
    if (b->count != count || b->flags || b->status || b->done != count)
        return ASI_DART_X1N1_ERR_PROTOCOL;
    for (uint32_t j = 0; j < count; ++j)
        if (b->op[j].op != op || b->op[j].flags || b->op[j].ret ||
            b->op[j].arg[0] != sid ||
            (op == ASI_DART_X1N1_RETAINED_RUN && b->op[j].arg[1] != first + j))
            return ASI_DART_X1N1_ERR_PROTOCOL;
    return 0;
}

int asi_dart_x1n1_get_info(const struct asi_dart_x1n1_transport *t,
                          uint32_t dart, uint32_t sid,
                          struct asi_dart_x1n1_info *info)
{
    struct asi_dart_x1n1_info value;
    int status = transport_check(t);
    if (status)
        return status;
    if (!info || dart > 255 || sid > 255)
        return ASI_DART_X1N1_ERR_ARGUMENT;
    prepare(t->batch, 1, ASI_DART_X1N1_RETAINED_INFO, sid, 0);
    status = submit_checked(t, dart, sid, 1, ASI_DART_X1N1_RETAINED_INFO, 0);
    if (status)
        return status;
    const uint64_t *a = t->batch->op[0].arg;
    if (a[1] > 1 || a[2] > ASI_DART_X1N1_MAX_RUNS || a[5] != 1)
        return ASI_DART_X1N1_ERR_PROTOCOL;
    value = (struct asi_dart_x1n1_info){dart, sid, (uint32_t)a[1], (uint32_t)a[2], a[3], a[4]};
    if (!info_valid(&value))
        return ASI_DART_X1N1_ERR_PROTOCOL;
    *info = value;
    return 0;
}

int asi_dart_x1n1_snapshot_init(struct asi_dart_x1n1_snapshot *s,
                               const struct asi_dart_x1n1_info *info,
                               const struct asi_dart_x1n1_run *runs, size_t count)
{
    uint64_t previous = 0;
    if (!s)
        return ASI_DART_X1N1_ERR_ARGUMENT;
    memset(s, 0, sizeof(*s));
    if (!info_valid(info) || count != info->run_count || (count && !runs))
        return ASI_DART_X1N1_ERR_ARGUMENT;
    for (size_t j = 0; j < count; ++j) {
        const struct asi_dart_x1n1_run *r = &runs[j];
        if (!r->size || ((r->dva | r->size) & (ASI_DART_X1N1_PAGE - 1)) ||
            r->dva < info->dva_base || r->dva - info->dva_base >= info->dva_size ||
            r->size > info->dva_size - (r->dva - info->dva_base) ||
            (j && r->dva < previous) ||
            (r->ipa != ASI_DART_X1N1_UNGRANTED &&
             ((r->ipa & (ASI_DART_X1N1_PAGE - 1)) || r->size > UINT64_MAX - r->ipa)))
            return ASI_DART_X1N1_ERR_PROTOCOL;
        previous = r->dva + r->size;
    }
    s->info = *info;
    s->runs = runs;
    s->valid = true;
    return 0;
}

int asi_dart_x1n1_read_snapshot(const struct asi_dart_x1n1_transport *t,
                               const struct asi_dart_x1n1_info *expected,
                               struct asi_dart_x1n1_run *runs, size_t capacity,
                               struct asi_dart_x1n1_snapshot *s)
{
    struct asi_dart_x1n1_info final;
    uint32_t offset = 0, max_ops;
    int status;
    if (!s)
        return ASI_DART_X1N1_ERR_ARGUMENT;
    memset(s, 0, sizeof(*s));
    status = transport_check(t);
    if (status)
        return status;
    if (!info_valid(expected) || (expected->run_count && !runs))
        return ASI_DART_X1N1_ERR_ARGUMENT;
    if (capacity < expected->run_count)
        return ASI_DART_X1N1_ERR_CAPACITY;
    max_ops = t->caps.max_ops < ASI_DART_X1N1_BATCH_OPS ?
        (uint32_t)t->caps.max_ops : ASI_DART_X1N1_BATCH_OPS;
    while (offset < expected->run_count) {
        uint32_t count = expected->run_count - offset;
        if (count > max_ops)
            count = max_ops;
        prepare(t->batch, count, ASI_DART_X1N1_RETAINED_RUN, expected->sid, offset);
        status = submit_checked(t, expected->dart_id, expected->sid, count,
                                ASI_DART_X1N1_RETAINED_RUN, offset);
        if (status)
            return status;
        for (uint32_t j = 0; j < count; ++j) {
            const uint64_t *a = t->batch->op[j].arg;
            runs[offset + j] = (struct asi_dart_x1n1_run){a[2], a[3], a[4], a[5]};
        }
        offset += count;
    }
    status = asi_dart_x1n1_get_info(t, expected->dart_id, expected->sid, &final);
    if (status)
        return status;
    if (final.root_level != expected->root_level || final.run_count != expected->run_count ||
        final.dva_base != expected->dva_base || final.dva_size != expected->dva_size)
        return ASI_DART_X1N1_ERR_PROTOCOL;
    return asi_dart_x1n1_snapshot_init(s, &final, runs, final.run_count);
}

/* First run whose exclusive end exceeds the requested byte. */
static size_t lower_run(const struct asi_dart_x1n1_snapshot *s, uint64_t dva)
{
    size_t lo = 0, hi = s->info.run_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (s->runs[mid].dva + s->runs[mid].size <= dva)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

int asi_dart_x1n1_translate(const struct asi_dart_x1n1_snapshot *s,
                           uint64_t dva, uint64_t size, uint64_t *ipa)
{
    uint64_t first = 0, done = 0;
    if (!s || !s->valid || !ipa || !size || size > UINT64_MAX - dva)
        return ASI_DART_X1N1_ERR_ARGUMENT;
    size_t j = lower_run(s, dva);
    while (done < size && j < s->info.run_count) {
        const struct asi_dart_x1n1_run *r = &s->runs[j++];
        uint64_t at = dva + done, offset, take, backing;
        if (at < r->dva || r->ipa == ASI_DART_X1N1_UNGRANTED)
            return ASI_DART_X1N1_ERR_NOT_FOUND;
        offset = at - r->dva;
        backing = r->ipa + offset;
        if (!done)
            first = backing;
        else if (done > UINT64_MAX - first || backing != first + done)
            return ASI_DART_X1N1_ERR_NOT_FOUND;
        take = r->size - offset;
        if (take > size - done)
            take = size - done;
        done += take;
    }
    if (done != size)
        return ASI_DART_X1N1_ERR_NOT_FOUND;
    *ipa = first;
    return 0;
}

static bool snapshots_valid(const struct asi_dart_x1n1_snapshot *const *s, size_t count)
{
    if (!s || !count || count > 256)
        return false;
    for (size_t j = 0; j < count; ++j)
        if (!s[j] || !s[j]->valid)
            return false;
    return true;
}

int asi_dart_x1n1_find_common(const struct asi_dart_x1n1_snapshot *const *s,
                             size_t count, uint64_t ipa, uint64_t size,
                             uint64_t *dva)
{
    bool found = false;
    uint64_t result = 0;
    if (!dva || !snapshots_valid(s, count) || !size || size > UINT64_MAX - ipa)
        return ASI_DART_X1N1_ERR_ARGUMENT;
    for (size_t j = 0; j < s[0]->info.run_count; ++j) {
        const struct asi_dart_x1n1_run *r = &s[0]->runs[j];
        if (r->ipa == ASI_DART_X1N1_UNGRANTED || ipa < r->ipa || ipa - r->ipa >= r->size)
            continue;
        uint64_t candidate = r->dva + ipa - r->ipa;
        bool matches = true;
        for (size_t k = 0; k < count; ++k) {
            uint64_t translated;
            if (asi_dart_x1n1_translate(s[k], candidate, size, &translated) || translated != ipa) {
                matches = false;
                break;
            }
        }
        if (!matches)
            continue;
        if (found && candidate != result)
            return ASI_DART_X1N1_ERR_AMBIGUOUS;
        result = candidate;
        found = true;
    }
    if (!found)
        return ASI_DART_X1N1_ERR_NOT_FOUND;
    *dva = result;
    return 0;
}

int asi_dart_x1n1_find_free(const struct asi_dart_x1n1_snapshot *const *s,
                           size_t count, uint64_t start, uint64_t size,
                           uint64_t alignment, uint64_t *dva)
{
    uint64_t end = ASI_DART_X1N1_APERTURE_END;
    if (!dva || !snapshots_valid(s, count) || !size ||
        (size & (ASI_DART_X1N1_PAGE - 1)) || alignment < ASI_DART_X1N1_PAGE ||
        (alignment & (alignment - 1)))
        return ASI_DART_X1N1_ERR_ARGUMENT;
    for (size_t j = 0; j < count; ++j) {
        uint64_t limit = s[j]->info.dva_base + s[j]->info.dva_size;
        if (start < s[j]->info.dva_base)
            start = s[j]->info.dva_base;
        if (limit < end)
            end = limit;
    }
    while (start < end) {
        uint64_t next;
        if (start > UINT64_MAX - (alignment - 1))
            break;
        start = (start + alignment - 1) & ~(alignment - 1);
        if (start >= end || size > end - start)
            break;
        next = start;
        for (size_t j = 0; j < count; ++j) {
            size_t k = lower_run(s[j], start);
            if (k < s[j]->info.run_count && s[j]->runs[k].dva < start + size) {
                uint64_t after = s[j]->runs[k].dva + s[j]->runs[k].size;
                if (after > next)
                    next = after;
            }
        }
        if (next == start) {
            *dva = start;
            return 0;
        }
        start = next;
    }
    return ASI_DART_X1N1_ERR_NOT_FOUND;
}
