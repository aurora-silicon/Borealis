/* SPDX-License-Identifier: MIT */
#include "../AppleDartX1n1Core.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define PAGE ASI_DART_X1N1_PAGE
struct mock {
    unsigned int calls, run_batches, fault;
    struct asi_dart_x1n1_info info;
    struct asi_dart_x1n1_run runs[65];
};

static int submit(void *context, uint32_t dart, struct asi_dart_x1n1_batch *b)
{
    struct mock *m = context;
    ++m->calls;
    assert(dart == m->info.dart_id);
    assert(b->count >= 1 && b->count <= 32);
    assert(b->flags == 0 && b->status == -1 && b->done == 0);
    if (b->op[0].op == ASI_DART_X1N1_RETAINED_RUN)
        ++m->run_batches;
    for (uint32_t j = 0; j < b->count; ++j) {
        struct asi_dart_x1n1_op *o = &b->op[j];
        assert(o->flags == 0 && o->ret == -1);
        assert(o->arg[0] == m->info.sid);
        if (o->op == ASI_DART_X1N1_RETAINED_INFO) {
            o->arg[1] = m->info.root_level;
            o->arg[2] = m->info.run_count;
            o->arg[3] = m->info.dva_base;
            o->arg[4] = m->info.dva_size;
            o->arg[5] = 1;
        } else {
            /* Any mutating opcode is an immediate test failure. */
            assert(o->op == ASI_DART_X1N1_RETAINED_RUN);
            assert(o->arg[1] < m->info.run_count);
            const struct asi_dart_x1n1_run *r = &m->runs[o->arg[1]];
            o->arg[2] = r->dva;
            o->arg[3] = r->ipa;
            o->arg[4] = r->size;
            o->arg[5] = r->attrs;
        }
        o->ret = 0;
    }
    b->status = 0;
    b->done = b->count;
    switch (m->fault) {
    case 1: b->done = 0; break;
    case 2: b->op[0].ret = -1; break;
    case 3: ++b->op[0].arg[0]; break;
    case 4: b->op[0].flags = 1; break;
    case 5: b->status = -1; break;
    case 6: b->count = UINT32_MAX; break;
    case 7: b->flags = 1; break;
    case 8: return -1;
    case 9:
        if (b->op[0].op == ASI_DART_X1N1_RETAINED_RUN)
            ++b->op[0].arg[1];
        break;
    case 10:
        if (b->op[0].op == ASI_DART_X1N1_RETAINED_INFO && m->calls > 1)
            b->op[0].arg[1] ^= 1; /* Snapshot changed while being queried. */
        break;
    case 11: b->op[0].op = 0; break;
    default: break;
    }
    return 0;
}

static void initialize(struct mock *m, struct asi_dart_x1n1_transport *t,
                       struct asi_dart_x1n1_batch *batch)
{
    memset(m, 0, sizeof(*m));
    m->info = (struct asi_dart_x1n1_info){16, 5, 0, 65, 0, PAGE * 256};
    for (unsigned int i = 0; i < 65; ++i)
        m->runs[i] = (struct asi_dart_x1n1_run){
            PAGE * (i * 2u + 1u), UINT64_C(0x800000000) + PAGE * i, PAGE, 0x401
        };
    *t = (struct asi_dart_x1n1_transport){
        .caps = {UINT64_C(0x78316e31), 1, 255, 0x31},
        .batch = batch, .submit = submit, .context = m
    };
}

static void test_query(void)
{
    struct mock m;
    struct asi_dart_x1n1_transport t;
    struct asi_dart_x1n1_batch batch;
    struct asi_dart_x1n1_info info;
    struct asi_dart_x1n1_run runs[65];
    struct asi_dart_x1n1_snapshot s;
    initialize(&m, &t, &batch);
    assert(asi_dart_x1n1_get_info(&t, 16, 5, &info) == 0);
    assert(asi_dart_x1n1_read_snapshot(&t, &info, runs, 65, &s) == 0);
    assert(s.valid && s.info.run_count == 65 && m.calls == 5 && m.run_batches == 3);
    assert(memcmp(runs, m.runs, sizeof(runs)) == 0);
    initialize(&m, &t, &batch);
    t.caps.max_ops = 3;
    assert(asi_dart_x1n1_read_snapshot(&t, &m.info, runs, 65, &s) == 0);
    assert(m.run_batches == 22 && m.calls == 23);
    initialize(&m, &t, &batch);
    assert(asi_dart_x1n1_read_snapshot(&t, &m.info, runs, 64, &s) == ASI_DART_X1N1_ERR_CAPACITY);
    assert(!s.valid && m.calls == 0);
    t.caps.features = 0x1f; /* Bit4 is NVMe, NOT retained DART in Windows. */
    assert(asi_dart_x1n1_get_info(&t, 16, 5, &info) == ASI_DART_X1N1_ERR_UNSUPPORTED);
    assert(m.calls == 0);
    t.caps.features = 0x31;
    t.caps.version = 2;
    assert(asi_dart_x1n1_get_info(&t, 16, 5, &info) == ASI_DART_X1N1_ERR_UNSUPPORTED);
    assert(m.calls == 0);
    for (unsigned int fault = 1; fault <= 11; ++fault) {
        initialize(&m, &t, &batch);
        m.fault = fault;
        s.valid = true;
        assert(asi_dart_x1n1_read_snapshot(&t, &m.info, runs, 65, &s) < 0);
        assert(!s.valid && s.runs == NULL);
    }
    initialize(&m, &t, &batch);
    m.info.run_count = 0;
    assert(asi_dart_x1n1_read_snapshot(&t, &m.info, NULL, 0, &s) == 0);
    assert(s.valid && s.info.run_count == 0 && m.calls == 1);
}

static void test_validation(void)
{
    struct asi_dart_x1n1_info info = {16, 5, 0, 2, PAGE, PAGE * 16};
    struct asi_dart_x1n1_run base[] = {{PAGE, PAGE * 100, PAGE, 0}, {PAGE * 3, PAGE * 102, PAGE, 0}};
    struct asi_dart_x1n1_run r[2];
    struct asi_dart_x1n1_snapshot s;
    assert(asi_dart_x1n1_snapshot_init(&s, &info, base, 2) == 0);
    for (unsigned int n = 0; n < 9; ++n) {
        memcpy(r, base, sizeof(r));
        switch (n) {
        case 0: r[1].dva = r[0].dva; break;
        case 1: r[1].dva = 0; break;
        case 2: ++r[1].dva; break;
        case 3: ++r[1].size; break;
        case 4: r[1].size = UINT64_MAX; break;
        case 5: r[1].size = 0; break;
        case 6: ++r[1].ipa; break;
        case 7: r[1].ipa = UINT64_MAX - PAGE + 1; break;
        case 8: r[1].dva = PAGE * 17; break;
        }
        assert(asi_dart_x1n1_snapshot_init(&s, &info, r, 2) < 0);
        assert(!s.valid);
    }
    memcpy(r, base, sizeof(r));
    r[1].ipa = ASI_DART_X1N1_UNGRANTED;
    assert(asi_dart_x1n1_snapshot_init(&s, &info, r, 2) == 0);
    info.dva_size = UINT64_MAX;
    assert(asi_dart_x1n1_snapshot_init(&s, &info, r, 2) < 0);
    assert(!s.valid);
}

static void test_lookup(void)
{
    struct asi_dart_x1n1_info info = {16, 5, 0, 4, 0, PAGE * 64};
    struct asi_dart_x1n1_run a[] = {
        {PAGE, PAGE * 100, PAGE, 0}, {PAGE * 2, PAGE * 101, PAGE * 2, 1},
        {PAGE * 8, ASI_DART_X1N1_UNGRANTED, PAGE, 0},
        {PAGE * 16, PAGE * 100, PAGE * 3, 0}
    };
    struct asi_dart_x1n1_run b[] = {{PAGE, PAGE * 100, PAGE * 3, 0}};
    struct asi_dart_x1n1_snapshot sa, sb;
    const struct asi_dart_x1n1_snapshot *pair[] = {&sa, &sb};
    uint64_t result = 0;
    assert(asi_dart_x1n1_snapshot_init(&sa, &info, a, 4) == 0);
    info.run_count = 1;
    assert(asi_dart_x1n1_snapshot_init(&sb, &info, b, 1) == 0);
    assert(asi_dart_x1n1_translate(&sa, PAGE + 37, PAGE * 3 - 37, &result) == 0);
    assert(result == PAGE * 100 + 37);
    result = 7;
    assert(asi_dart_x1n1_translate(&sa, PAGE, PAGE * 3 + 1, &result) == ASI_DART_X1N1_ERR_NOT_FOUND);
    assert(result == 7);
    assert(asi_dart_x1n1_translate(&sa, PAGE * 8, 1, &result) == ASI_DART_X1N1_ERR_NOT_FOUND);
    assert(asi_dart_x1n1_translate(&sa, UINT64_MAX, 2, &result) == ASI_DART_X1N1_ERR_ARGUMENT);
    assert(asi_dart_x1n1_find_common(pair, 1, PAGE * 100, PAGE * 3, &result) == ASI_DART_X1N1_ERR_AMBIGUOUS);
    assert(asi_dart_x1n1_find_common(pair, 2, PAGE * 100 + 37, PAGE * 3 - 37, &result) == 0);
    assert(result == PAGE + 37);
    b[0].ipa += PAGE;
    assert(asi_dart_x1n1_snapshot_init(&sb, &info, b, 1) == 0);
    assert(asi_dart_x1n1_find_common(pair, 2, PAGE * 100, PAGE, &result) == ASI_DART_X1N1_ERR_NOT_FOUND);
}

static void test_free_oracle(void)
{
    struct asi_dart_x1n1_run r[2][32];
    struct asi_dart_x1n1_snapshot s[2];
    const struct asi_dart_x1n1_snapshot *pair[] = {&s[0], &s[1]};
    bool reserved[64] = {false};
    for (unsigned int side = 0; side < 2; ++side) {
        unsigned int n = 0;
        struct asi_dart_x1n1_info info = {16 + side, 0, 1, 0, PAGE, PAGE * 63};
        for (unsigned int page = 1; page < 64; ++page) {
            if (page % (side + 5) != 0)
                continue;
            reserved[page] = true;
            r[side][n++] = (struct asi_dart_x1n1_run){PAGE * page, ASI_DART_X1N1_UNGRANTED, PAGE, 0};
        }
        info.run_count = n;
        assert(asi_dart_x1n1_snapshot_init(&s[side], &info, r[side], n) == 0);
    }
    for (unsigned int start = 0; start < 65; ++start)
        for (unsigned int size = 1; size < 12; ++size)
            for (unsigned int alignment = 1; alignment <= 8; alignment *= 2) {
                uint64_t result = UINT64_MAX;
                unsigned int expected = 64;
                for (unsigned int page = start ? start : 1; page + size <= 64; ++page) {
                    bool clear = true;
                    if (page % alignment)
                        continue;
                    for (unsigned int k = page; k < page + size; ++k)
                        if (reserved[k]) clear = false;
                    if (clear) { expected = page; break; }
                }
                int status = asi_dart_x1n1_find_free(pair, 2, PAGE * start,
                    PAGE * size, PAGE * alignment, &result);
                if (expected == 64)
                    assert(status == ASI_DART_X1N1_ERR_NOT_FOUND && result == UINT64_MAX);
                else
                    assert(status == 0 && result == PAGE * expected);
            }
    uint64_t result;
    assert(asi_dart_x1n1_find_free(pair, 2, UINT64_MAX, PAGE, PAGE, &result) == ASI_DART_X1N1_ERR_NOT_FOUND);
    assert(asi_dart_x1n1_find_free(pair, 2, 0, PAGE, PAGE * 3, &result) == ASI_DART_X1N1_ERR_ARGUMENT);
}

int main(void)
{
    test_query();
    test_validation();
    test_lookup();
    test_free_oracle();
    puts("x1n1 DART: batched immutable discovery, fault rejection, shared lookup and free-range oracle passed");
    return 0;
}
