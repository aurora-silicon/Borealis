/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_vm.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-vm: FAIL: %s\n", what);
        exit(1);
    }
}

struct backend {
    uint32_t events[256];
    uint32_t event_count;
    uint32_t fail_create_id;
    uint32_t fail_destroy_id;
};

static int32_t create_context(void *context, uint32_t vm_id,
                              const struct agxw_vm_description *description)
{
    struct backend *backend = (struct backend *)context;

    check(description != NULL, "create receives a description");
    backend->events[backend->event_count++] = vm_id;
    if (backend->fail_create_id == vm_id) {
        return -1001;
    }
    return 0;
}

static int32_t destroy_context(void *context, uint32_t vm_id,
                               const struct agxw_vm_description *description)
{
    struct backend *backend = (struct backend *)context;

    check(description != NULL, "destroy receives a description");
    backend->events[backend->event_count++] = 100u + vm_id;
    if (backend->fail_destroy_id == vm_id) {
        return -1002;
    }
    return 0;
}

static void init_backend(struct backend *backend, struct agxw_vm_backend *ops)
{
    memset(backend, 0, sizeof(*backend));
    memset(ops, 0, sizeof(*ops));
    ops->context = backend;
    ops->create_context = create_context;
    ops->destroy_context = destroy_context;
}

static struct agxw_vm_description make_description(void)
{
    struct agxw_vm_description description;

    agxw_vm_description_init(&description);
    description.runtime_device_cookie = UINT64_C(0x123456789abcdef0);
    description.process_cookie = UINT64_C(0xfedcba9876543210);
    description.pasid = 47u;
    return description;
}

static void test_default_description_and_validation(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct backend backend;
    int32_t backend_status;
    uint32_t vm_id;

    check(description.kernel_start == AGXW_VM_KERNEL_START &&
              description.kernel_end == AGXW_VM_ADDRESS_END,
          "default VM uses measured T6020 kernel carveout");
    check((description.kernel_start & (AGXW_VM_PAGE_SIZE - 1u)) == 0u &&
              (description.kernel_end & (AGXW_VM_PAGE_SIZE - 1u)) == 0u,
          "default VM boundaries are 16 KiB aligned");

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    description.kernel_start++;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_ERR_ARGUMENT,
          "misaligned kernel carveout rejected");
    description = make_description();
    description.kernel_start = description.kernel_end;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_ERR_ARGUMENT,
          "empty kernel carveout rejected");
    check(backend.event_count == 0u && table.live_count == 0u,
          "invalid descriptions never reach hardware");
}

static void test_backend_preflight_and_transaction(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct agxw_vm_slot slot;
    struct backend backend;
    int32_t backend_status = 99;
    uint32_t vm_id = 99;

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    ops.create_context = NULL;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_ERR_BACKEND_UNAVAILABLE,
          "missing UAT create callback rejected");
    check(vm_id == 0u && backend_status == 0 && table.live_count == 0u &&
              backend.event_count == 0u,
          "backend preflight is inert and clears outputs");

    init_backend(&backend, &ops);
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_OK,
          "real backend creates a UAT context");
    check(vm_id == 1u && table.live_count == 1u && backend.events[0] == 1u,
          "first WDDM device owns ASID one");
    check(agxw_vm_lookup(&table, vm_id, &slot) == AGXW_VM_OK,
          "published VM can be looked up");
    check(slot.state == AGXW_VM_SLOT_LIVE && slot.vm_id == 1u &&
              slot.description.runtime_device_cookie ==
                  description.runtime_device_cookie &&
              slot.description.process_cookie == description.process_cookie &&
              slot.description.pasid == description.pasid,
          "runtime/process/PASID identity published after UAT succeeds");
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) == AGXW_VM_OK,
          "UAT context destroys");
    check(table.live_count == 0u && backend.events[1] == 101u,
          "hardware destroy precedes slot release");
    check(agxw_vm_lookup(&table, vm_id, &slot) == AGXW_VM_ERR_NOT_FOUND,
          "destroyed VM identity is gone");
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) ==
              AGXW_VM_ERR_NOT_FOUND,
          "double destroy is refused");
}

static void test_create_and_destroy_failures_are_recoverable(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct agxw_vm_slot slot;
    struct backend backend;
    int32_t backend_status;
    uint32_t vm_id;

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    backend.fail_create_id = 1u;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_ERR_BACKEND,
          "UAT allocation failure is returned");
    check(backend_status == -1001 && vm_id == 0u && table.live_count == 0u,
          "failed create publishes no identity");
    backend.fail_create_id = 0u;
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_OK && vm_id == 1u,
          "failed create returns its ASID slot for reuse");

    backend.fail_destroy_id = 1u;
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) ==
              AGXW_VM_ERR_BACKEND,
          "TTBAT unpublish failure is returned");
    check(backend_status == -1002 && table.live_count == 1u &&
              agxw_vm_lookup(&table, vm_id, &slot) == AGXW_VM_OK,
          "failed hardware destroy preserves the live identity");
    backend.fail_destroy_id = 0u;
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) == AGXW_VM_OK,
          "failed hardware destroy can be retried");
}

static void test_busy_lifetime(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct backend backend;
    int32_t backend_status;
    uint32_t vm_id;

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    check(agxw_vm_create(&table, &ops, &description, &vm_id,
                         &backend_status) == AGXW_VM_OK,
          "busy test creates VM");
    check(agxw_vm_retain(&table, vm_id) == AGXW_VM_OK,
          "child context retains VM");
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) ==
              AGXW_VM_ERR_BUSY,
          "live child blocks UAT teardown");
    check(backend.event_count == 1u,
          "busy destroy never calls hardware backend");
    check(agxw_vm_release(&table, vm_id) == AGXW_VM_OK,
          "child context releases VM");
    check(agxw_vm_release(&table, vm_id) == AGXW_VM_ERR_STATE,
          "retain underflow refused");
    check(agxw_vm_destroy(&table, &ops, vm_id, &backend_status) == AGXW_VM_OK,
          "VM destroys after last child release");
}

static void test_all_63_asids(void)
{
    struct agxw_vm_table table;
    struct agxw_vm_backend ops;
    struct agxw_vm_description description = make_description();
    struct backend backend;
    int32_t backend_status;
    uint32_t ids[AGXW_VM_MAX_USER_CONTEXTS];
    uint32_t i;
    uint32_t extra;

    agxw_vm_table_init(&table);
    init_backend(&backend, &ops);
    for (i = 0; i < AGXW_VM_MAX_USER_CONTEXTS; i++) {
        check(agxw_vm_create(&table, &ops, &description, &ids[i],
                             &backend_status) == AGXW_VM_OK,
              "ASID slot creates");
        check(ids[i] == i + 1u, "ASIDs are exactly 1 through 63");
    }
    check(table.live_count == 63u, "all 63 user contexts are live");
    check(agxw_vm_create(&table, &ops, &description, &extra,
                         &backend_status) == AGXW_VM_ERR_CAPACITY,
          "context zero stays reserved and a 64th device is refused");
    for (i = 0; i < AGXW_VM_MAX_USER_CONTEXTS; i++) {
        check(agxw_vm_destroy(&table, &ops, ids[i], &backend_status) ==
                  AGXW_VM_OK,
              "each ASID destroys");
    }
    check(table.live_count == 0u, "all ASID slots returned");
}

int main(void)
{
    test_default_description_and_validation();
    test_backend_preflight_and_transaction();
    test_create_and_destroy_failures_are_recoverable();
    test_busy_lifetime();
    test_all_63_asids();
    printf("agxw-vm: OK (%d checks)\n", g_checks);
    return 0;
}
