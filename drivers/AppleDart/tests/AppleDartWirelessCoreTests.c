/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleDartWirelessCore.h"

#include <stdio.h>
#include <stdlib.h>

#define TEST_RECORDS 128u
#define STRESS_ITERATIONS 50000u

struct fixture {
    struct ntasi_dart_wireless_core core;
    struct ntasi_dart_wireless_allocation_storage allocations[TEST_RECORDS];
    uint8_t bitmap[NTASI_DART_WIRELESS_PAGE_BITMAP_BYTES];
};

struct model_allocation {
    int active;
    size_t owner;
    enum ntasi_dart_wireless_allocation_state state;
    struct ntasi_dart_wireless_reservation reservation;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dart-wireless: FAIL: %s\n", what);
        exit(1);
    }
}

static void fixture_init(struct fixture *fixture, size_t capacity)
{
    check(ntasi_dart_wireless_init(&fixture->core, fixture->allocations,
                                   capacity, fixture->bitmap) ==
              NTASI_DART_WIRELESS_OK,
          "initialize fixture");
}

static struct ntasi_dart_wireless_client_token acquire(
    struct fixture *fixture, uint32_t rid)
{
    struct ntasi_dart_wireless_client_token token = {0};

    check(ntasi_dart_wireless_acquire_client(
              &fixture->core, rid, NTASI_DART_WIRELESS_SID, &token) ==
              NTASI_DART_WIRELESS_OK,
          "acquire client");
    check(token.opaque != 0u, "acquire returns nonzero token");
    return token;
}

static struct ntasi_dart_wireless_reservation reserve_pages(
    struct fixture *fixture,
    struct ntasi_dart_wireless_client_token token,
    size_t pages)
{
    struct ntasi_dart_wireless_reservation reservation = {{0}, 0, 0};

    check(ntasi_dart_wireless_reserve(
              &fixture->core, token,
              (uint64_t)pages * NTASI_DART_PAGE_SIZE, &reservation) ==
              NTASI_DART_WIRELESS_OK,
          "reserve pages");
    check(reservation.handle.opaque != 0u,
          "reserve returns nonzero handle");
    check((reservation.iova & (NTASI_DART_PAGE_SIZE - 1u)) == 0u,
          "reserved IOVA aligned");
    check((reservation.length & (NTASI_DART_PAGE_SIZE - 1u)) == 0u,
          "reserved length aligned");
    check(reservation.iova + reservation.length <
              NTASI_DART_WIRELESS_IOVA_LIMIT,
          "allocation below low IOVA limit");
    return reservation;
}

static void publish(struct fixture *fixture,
                    struct ntasi_dart_wireless_client_token token,
                    struct ntasi_dart_wireless_reservation reservation)
{
    check(ntasi_dart_wireless_publish_mapping(
              &fixture->core, token, reservation.handle, 1) ==
              NTASI_DART_WIRELESS_OK,
          "publish mapping");
}

static void unmap_and_invalidate(
    struct fixture *fixture,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_reservation reservation)
{
    check(ntasi_dart_wireless_begin_unmap(
              &fixture->core, token, reservation.handle, 1) ==
              NTASI_DART_WIRELESS_OK,
          "begin unmap");
    check(ntasi_dart_wireless_complete_invalidation(
              &fixture->core, token, reservation.handle, 1) ==
              NTASI_DART_WIRELESS_OK,
          "complete invalidation");
}

static int overlaps(uint64_t left_iova, uint64_t left_length,
                    uint64_t right_iova, uint64_t right_length)
{
    return left_iova < right_iova + right_length &&
           right_iova < left_iova + left_length;
}

static void test_identities_and_acquire(void)
{
    struct fixture fixture;
    struct ntasi_dart_wireless_client_token token = {0};
    struct ntasi_dart_wireless_client_token replacement = {0};

    fixture_init(&fixture, TEST_RECORDS);
    check(ntasi_dart_wireless_acquire_client(
              &fixture.core, 0x102u, NTASI_DART_WIRELESS_SID, &token) ==
              NTASI_DART_WIRELESS_ERR_UNSUPPORTED,
          "unsupported RID rejected");
    check(ntasi_dart_wireless_acquire_client(
              &fixture.core, NTASI_DART_WIRELESS_WIFI_RID, 2u, &token) ==
              NTASI_DART_WIRELESS_ERR_UNSUPPORTED,
          "unsupported SID rejected");
    token = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    check(ntasi_dart_wireless_acquire_client(
              &fixture.core, NTASI_DART_WIRELESS_WIFI_RID,
              NTASI_DART_WIRELESS_SID, &replacement) ==
              NTASI_DART_WIRELESS_ERR_DUPLICATE,
          "duplicate acquire rejected");
    check(ntasi_dart_wireless_release_client(&fixture.core, token) ==
              NTASI_DART_WIRELESS_OK,
          "release idle client");
    replacement = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    check(replacement.opaque != token.opaque,
          "reacquire advances token generation");
    check(ntasi_dart_wireless_release_client(&fixture.core, token) ==
              NTASI_DART_WIRELESS_ERR_STALE_TOKEN,
          "released token rejected");
    check(ntasi_dart_wireless_release_client(&fixture.core, replacement) ==
              NTASI_DART_WIRELESS_OK,
          "release reacquired client");
}

static void test_concurrent_partitions_and_stats(void)
{
    struct fixture fixture;
    struct ntasi_dart_wireless_client_token wifi;
    struct ntasi_dart_wireless_client_token bluetooth;
    struct ntasi_dart_wireless_reservation wifi_allocation;
    struct ntasi_dart_wireless_reservation bluetooth_allocation;
    struct ntasi_dart_wireless_client_stats stats;
    struct ntasi_dart_wireless_allocation_info info;

    fixture_init(&fixture, TEST_RECORDS);
    wifi = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    bluetooth = acquire(&fixture, NTASI_DART_WIRELESS_BLUETOOTH_RID);
    wifi_allocation = reserve_pages(&fixture, wifi, 4u);
    bluetooth_allocation = reserve_pages(&fixture, bluetooth, 3u);

    check(wifi_allocation.iova ==
              NTASI_DART_WIRELESS_WIFI_BASE + NTASI_DART_PAGE_SIZE,
          "Wi-Fi starts after leading guard");
    check(bluetooth_allocation.iova ==
              NTASI_DART_WIRELESS_BLUETOOTH_BASE + NTASI_DART_PAGE_SIZE,
          "Bluetooth starts after leading guard");
    check(!overlaps(wifi_allocation.iova, wifi_allocation.length,
                    bluetooth_allocation.iova,
                    bluetooth_allocation.length),
          "concurrent clients do not overlap");

    publish(&fixture, wifi, wifi_allocation);
    check(ntasi_dart_wireless_query_allocation(
              &fixture.core, wifi, wifi_allocation.handle, &info) ==
              NTASI_DART_WIRELESS_OK &&
              info.rid == NTASI_DART_WIRELESS_WIFI_RID &&
              info.sid == NTASI_DART_WIRELESS_SID &&
              info.iova == wifi_allocation.iova &&
              info.length == wifi_allocation.length &&
              info.state == NTASI_DART_WIRELESS_ALLOCATION_PUBLISHED,
          "published allocation query");
    check(ntasi_dart_wireless_get_client_stats(&fixture.core, wifi,
                                                &stats) ==
              NTASI_DART_WIRELESS_OK &&
              stats.partition_base == NTASI_DART_WIRELESS_WIFI_BASE &&
              stats.partition_length == NTASI_DART_WIRELESS_WIFI_LENGTH &&
              stats.usable_base == NTASI_DART_WIRELESS_WIFI_BASE +
                                       NTASI_DART_PAGE_SIZE &&
              stats.usable_length == NTASI_DART_WIRELESS_WIFI_LENGTH -
                                         2u * NTASI_DART_PAGE_SIZE &&
              stats.guard_bytes == 2u * NTASI_DART_PAGE_SIZE &&
              stats.published_bytes == wifi_allocation.length &&
              stats.reserved_bytes == 0u &&
              stats.live_allocations == 1u,
          "Wi-Fi accounting stats");

    unmap_and_invalidate(&fixture, wifi, wifi_allocation);
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, bluetooth, bluetooth_allocation.handle) ==
              NTASI_DART_WIRELESS_OK,
          "rollback Bluetooth reservation");
    check(ntasi_dart_wireless_release_client(&fixture.core, wifi) ==
              NTASI_DART_WIRELESS_OK,
          "release Wi-Fi after cleanup");
    check(ntasi_dart_wireless_release_client(&fixture.core, bluetooth) ==
              NTASI_DART_WIRELESS_OK,
          "release Bluetooth after cleanup");
}

static void test_guards_quotas_and_exhaustion(void)
{
    struct fixture fixture;
    struct ntasi_dart_wireless_client_token wifi;
    struct ntasi_dart_wireless_client_token bluetooth;
    struct ntasi_dart_wireless_reservation wifi_allocation = {{0}, 0, 0};
    struct ntasi_dart_wireless_reservation bluetooth_allocation = {{0}, 0, 0};
    struct ntasi_dart_wireless_reservation extra = {{0}, 0, 0};
    struct ntasi_dart_wireless_client_stats stats;
    uint64_t wifi_usable = NTASI_DART_WIRELESS_WIFI_LENGTH -
                           2u * NTASI_DART_PAGE_SIZE;
    uint64_t bluetooth_usable = NTASI_DART_WIRELESS_BLUETOOTH_LENGTH -
                                2u * NTASI_DART_PAGE_SIZE;

    fixture_init(&fixture, TEST_RECORDS);
    wifi = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    bluetooth = acquire(&fixture, NTASI_DART_WIRELESS_BLUETOOTH_RID);
    check(ntasi_dart_wireless_reserve(&fixture.core, wifi, wifi_usable,
                                      &wifi_allocation) ==
              NTASI_DART_WIRELESS_OK,
          "reserve entire Wi-Fi usable quota");
    check(wifi_allocation.iova == NTASI_DART_WIRELESS_WIFI_BASE +
                                      NTASI_DART_PAGE_SIZE &&
              wifi_allocation.iova + wifi_allocation.length ==
                  NTASI_DART_WIRELESS_WIFI_BASE +
                      NTASI_DART_WIRELESS_WIFI_LENGTH -
                      NTASI_DART_PAGE_SIZE,
          "Wi-Fi guards remain outside allocation");
    check(ntasi_dart_wireless_reserve(&fixture.core, wifi,
                                      NTASI_DART_PAGE_SIZE, &extra) ==
              NTASI_DART_WIRELESS_ERR_QUOTA,
          "Wi-Fi exhaustion reported");
    check(ntasi_dart_wireless_reserve(&fixture.core, bluetooth,
                                      bluetooth_usable,
                                      &bluetooth_allocation) ==
              NTASI_DART_WIRELESS_OK,
          "reserve entire Bluetooth usable quota");
    check(bluetooth_allocation.iova ==
              NTASI_DART_WIRELESS_BLUETOOTH_BASE + NTASI_DART_PAGE_SIZE &&
              bluetooth_allocation.iova + bluetooth_allocation.length ==
                  NTASI_DART_WIRELESS_BLUETOOTH_BASE +
                      NTASI_DART_WIRELESS_BLUETOOTH_LENGTH -
                      NTASI_DART_PAGE_SIZE,
          "Bluetooth guards remain outside allocation");
    check(ntasi_dart_wireless_reserve(&fixture.core, bluetooth,
                                      NTASI_DART_PAGE_SIZE, &extra) ==
              NTASI_DART_WIRELESS_ERR_QUOTA,
          "Bluetooth exhaustion reported");
    check(ntasi_dart_wireless_get_client_stats(&fixture.core, bluetooth,
                                                &stats) ==
              NTASI_DART_WIRELESS_OK &&
              stats.free_bytes == 0u &&
              stats.reserved_bytes == bluetooth_usable,
          "exhausted stats retain guard accounting");
    check(ntasi_dart_wireless_reserve(
              &fixture.core, wifi, NTASI_DART_WIRELESS_WIFI_LENGTH,
              &extra) == NTASI_DART_WIRELESS_ERR_QUOTA,
          "partition-sized request cannot consume guards");
    check(ntasi_dart_wireless_reserve(&fixture.core, wifi, 1u, &extra) ==
              NTASI_DART_WIRELESS_ERR_ALIGN,
          "unaligned length rejected");
    check(ntasi_dart_wireless_reserve(&fixture.core, wifi, 0u, &extra) ==
              NTASI_DART_WIRELESS_ERR_ARGUMENT,
          "zero length rejected");

    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, wifi_allocation.handle) ==
              NTASI_DART_WIRELESS_OK,
          "rollback full Wi-Fi quota");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, bluetooth, bluetooth_allocation.handle) ==
              NTASI_DART_WIRELESS_OK,
          "rollback full Bluetooth quota");

    fixture_init(&fixture, 1u);
    wifi = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    bluetooth = acquire(&fixture, NTASI_DART_WIRELESS_BLUETOOTH_RID);
    wifi_allocation = reserve_pages(&fixture, wifi, 1u);
    check(ntasi_dart_wireless_reserve(&fixture.core, bluetooth,
                                      NTASI_DART_PAGE_SIZE, &extra) ==
              NTASI_DART_WIRELESS_ERR_CAPACITY,
          "caller storage exhaustion reported");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, wifi_allocation.handle) ==
              NTASI_DART_WIRELESS_OK,
          "release only metadata slot");
    bluetooth_allocation = reserve_pages(&fixture, bluetooth, 1u);
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, bluetooth, bluetooth_allocation.handle) ==
              NTASI_DART_WIRELESS_OK,
          "metadata slot reusable with new generation");
}

static void test_owner_token_handle_and_release_rejections(void)
{
    struct fixture fixture;
    struct ntasi_dart_wireless_client_token wifi;
    struct ntasi_dart_wireless_client_token bluetooth;
    struct ntasi_dart_wireless_client_token new_wifi;
    struct ntasi_dart_wireless_reservation allocation;
    struct ntasi_dart_wireless_reservation replacement;
    struct ntasi_dart_wireless_allocation_info info;

    fixture_init(&fixture, TEST_RECORDS);
    wifi = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    bluetooth = acquire(&fixture, NTASI_DART_WIRELESS_BLUETOOTH_RID);
    allocation = reserve_pages(&fixture, wifi, 2u);
    check(ntasi_dart_wireless_query_allocation(
              &fixture.core, bluetooth, allocation.handle, &info) ==
              NTASI_DART_WIRELESS_ERR_OWNER,
          "wrong-owner query rejected");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, bluetooth, allocation.handle) ==
              NTASI_DART_WIRELESS_ERR_OWNER,
          "wrong-owner free rejected");
    check(ntasi_dart_wireless_release_client(&fixture.core, wifi) ==
              NTASI_DART_WIRELESS_ERR_BUSY,
          "release with live allocation rejected");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, allocation.handle) ==
              NTASI_DART_WIRELESS_OK,
          "owner rolls back allocation");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, allocation.handle) ==
              NTASI_DART_WIRELESS_ERR_STALE_HANDLE,
          "double free rejected");
    check(ntasi_dart_wireless_release_client(&fixture.core, wifi) ==
              NTASI_DART_WIRELESS_OK,
          "release after rollback");
    check(ntasi_dart_wireless_reserve(&fixture.core, wifi,
                                      NTASI_DART_PAGE_SIZE,
                                      &replacement) ==
              NTASI_DART_WIRELESS_ERR_STALE_TOKEN,
          "stale token reserve rejected");

    new_wifi = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    replacement = reserve_pages(&fixture, new_wifi, 2u);
    check(replacement.handle.opaque != allocation.handle.opaque,
          "reused record has new handle generation");
    check(ntasi_dart_wireless_query_allocation(
              &fixture.core, new_wifi, allocation.handle, &info) ==
              NTASI_DART_WIRELESS_ERR_STALE_HANDLE,
          "stale handle rejected after slot reuse");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, new_wifi, replacement.handle) ==
              NTASI_DART_WIRELESS_OK,
          "rollback replacement");
    check(ntasi_dart_wireless_release_client(&fixture.core, new_wifi) ==
              NTASI_DART_WIRELESS_OK,
          "release replacement Wi-Fi client");
    check(ntasi_dart_wireless_release_client(&fixture.core, bluetooth) ==
              NTASI_DART_WIRELESS_OK,
          "release idle Bluetooth client");
}

static void test_transactional_lifecycle_and_reuse(void)
{
    struct fixture fixture;
    struct ntasi_dart_wireless_client_token wifi;
    struct ntasi_dart_wireless_reservation first;
    struct ntasi_dart_wireless_reservation second;
    struct ntasi_dart_wireless_reservation third;
    struct ntasi_dart_wireless_allocation_info info;

    fixture_init(&fixture, TEST_RECORDS);
    wifi = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    first = reserve_pages(&fixture, wifi, 2u);
    check(ntasi_dart_wireless_publish_mapping(
              &fixture.core, wifi, first.handle, 0) ==
              NTASI_DART_WIRELESS_ERR_TRANSITION,
          "failed publication reported");
    check(ntasi_dart_wireless_query_allocation(
              &fixture.core, wifi, first.handle, &info) ==
              NTASI_DART_WIRELESS_OK &&
              info.state == NTASI_DART_WIRELESS_ALLOCATION_RESERVED,
          "failed publication retains reservation");
    second = reserve_pages(&fixture, wifi, 2u);
    check(second.iova == first.iova + first.length,
          "failed publication IOVA is not reused");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, first.handle) ==
              NTASI_DART_WIRELESS_OK,
          "explicit rollback after failed publication");
    third = reserve_pages(&fixture, wifi, 2u);
    check(third.iova == first.iova,
          "rollback-before-publish makes IOVA reusable");

    publish(&fixture, wifi, third);
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, third.handle) ==
              NTASI_DART_WIRELESS_ERR_STATE,
          "published mapping cannot roll back");
    check(ntasi_dart_wireless_begin_unmap(
              &fixture.core, wifi, third.handle, 0) ==
              NTASI_DART_WIRELESS_ERR_TRANSITION,
          "failed unmap reported");
    check(ntasi_dart_wireless_query_allocation(
              &fixture.core, wifi, third.handle, &info) ==
              NTASI_DART_WIRELESS_OK &&
              info.state == NTASI_DART_WIRELESS_ALLOCATION_PUBLISHED,
          "failed unmap remains published");
    check(ntasi_dart_wireless_begin_unmap(
              &fixture.core, wifi, third.handle, 1) ==
              NTASI_DART_WIRELESS_OK,
          "successful unmap awaits invalidation");
    check(ntasi_dart_wireless_complete_invalidation(
              &fixture.core, wifi, third.handle, 0) ==
              NTASI_DART_WIRELESS_ERR_TRANSITION,
          "failed invalidation reported");
    check(ntasi_dart_wireless_query_allocation(
              &fixture.core, wifi, third.handle, &info) ==
              NTASI_DART_WIRELESS_OK &&
              info.state ==
                  NTASI_DART_WIRELESS_ALLOCATION_AWAIT_INVALIDATION,
          "failed invalidation retains reservation");

    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, second.handle) ==
              NTASI_DART_WIRELESS_OK,
          "free adjacent reservation");
    second = reserve_pages(&fixture, wifi, 2u);
    check(second.iova == first.iova + first.length,
          "awaiting-invalidation IOVA is not reused");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, second.handle) ==
              NTASI_DART_WIRELESS_OK,
          "free temporary adjacent reservation");
    check(ntasi_dart_wireless_complete_invalidation(
              &fixture.core, wifi, third.handle, 1) ==
              NTASI_DART_WIRELESS_OK,
          "successful invalidation releases IOVA");
    first = reserve_pages(&fixture, wifi, 2u);
    check(first.iova == third.iova,
          "IOVA reused only after successful invalidation");
    check(ntasi_dart_wireless_complete_invalidation(
              &fixture.core, wifi, third.handle, 1) ==
              NTASI_DART_WIRELESS_ERR_STALE_HANDLE,
          "double invalidation completion rejected");
    check(ntasi_dart_wireless_publish_mapping(
              &fixture.core, wifi, first.handle, 2) ==
              NTASI_DART_WIRELESS_ERR_ARGUMENT,
          "non-boolean transition result rejected");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, first.handle) ==
              NTASI_DART_WIRELESS_OK,
          "cleanup final reservation");
    check(ntasi_dart_wireless_release_client(&fixture.core, wifi) ==
              NTASI_DART_WIRELESS_OK,
          "release after transactional test");
}

static void test_release_busy_in_every_state(void)
{
    struct fixture fixture;
    struct ntasi_dart_wireless_client_token wifi;
    struct ntasi_dart_wireless_reservation reserved;
    struct ntasi_dart_wireless_reservation published;
    struct ntasi_dart_wireless_reservation awaiting;

    fixture_init(&fixture, TEST_RECORDS);
    wifi = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    reserved = reserve_pages(&fixture, wifi, 1u);
    published = reserve_pages(&fixture, wifi, 1u);
    awaiting = reserve_pages(&fixture, wifi, 1u);
    publish(&fixture, wifi, published);
    publish(&fixture, wifi, awaiting);
    check(ntasi_dart_wireless_begin_unmap(
              &fixture.core, wifi, awaiting.handle, 1) ==
              NTASI_DART_WIRELESS_OK,
          "create awaiting-invalidation allocation");
    check(ntasi_dart_wireless_release_client(&fixture.core, wifi) ==
              NTASI_DART_WIRELESS_ERR_BUSY,
          "release busy across lifecycle states");
    check(ntasi_dart_wireless_rollback_before_publish(
              &fixture.core, wifi, reserved.handle) ==
              NTASI_DART_WIRELESS_OK,
          "cleanup reserved state");
    unmap_and_invalidate(&fixture, wifi, published);
    check(ntasi_dart_wireless_complete_invalidation(
              &fixture.core, wifi, awaiting.handle, 1) ==
              NTASI_DART_WIRELESS_OK,
          "cleanup awaiting state");
    check(ntasi_dart_wireless_release_client(&fixture.core, wifi) ==
              NTASI_DART_WIRELESS_OK,
          "release after all lifecycle states cleaned");
}

static uint32_t random_next(uint32_t *state)
{
    uint32_t value = *state;

    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    *state = value;
    return value;
}

static void verify_model(
    struct fixture *fixture,
    const struct ntasi_dart_wireless_client_token tokens[2],
    const struct model_allocation model[TEST_RECORDS])
{
    uint64_t state_bytes[2][3] = {{0, 0, 0}, {0, 0, 0}};
    size_t live[2] = {0u, 0u};
    size_t left;
    size_t right;

    for (left = 0u; left < TEST_RECORDS; left++) {
        struct ntasi_dart_wireless_allocation_info info;
        uint64_t partition_base;
        uint64_t partition_length;

        if (model[left].active == 0)
            continue;
        check(ntasi_dart_wireless_query_allocation(
                  &fixture->core, tokens[model[left].owner],
                  model[left].reservation.handle, &info) ==
                  NTASI_DART_WIRELESS_OK,
              "stress query active allocation");
        check(info.iova == model[left].reservation.iova &&
                  info.length == model[left].reservation.length &&
                  info.state == model[left].state,
              "stress model matches query");
        partition_base = model[left].owner == 0u ?
            NTASI_DART_WIRELESS_WIFI_BASE :
            NTASI_DART_WIRELESS_BLUETOOTH_BASE;
        partition_length = model[left].owner == 0u ?
            NTASI_DART_WIRELESS_WIFI_LENGTH :
            NTASI_DART_WIRELESS_BLUETOOTH_LENGTH;
        check(info.iova >= partition_base + NTASI_DART_PAGE_SIZE &&
                  info.iova + info.length <=
                      partition_base + partition_length -
                          NTASI_DART_PAGE_SIZE,
              "stress allocation inside guarded partition");
        check((info.iova & (NTASI_DART_PAGE_SIZE - 1u)) == 0u &&
                  (info.length & (NTASI_DART_PAGE_SIZE - 1u)) == 0u &&
                  info.iova + info.length <
                      NTASI_DART_WIRELESS_IOVA_LIMIT,
              "stress alignment and low IOVA");
        live[model[left].owner]++;
        state_bytes[model[left].owner][(size_t)model[left].state - 1u] +=
            info.length;
        for (right = left + 1u; right < TEST_RECORDS; right++) {
            if (model[right].active != 0)
                check(!overlaps(model[left].reservation.iova,
                                model[left].reservation.length,
                                model[right].reservation.iova,
                                model[right].reservation.length),
                      "stress allocations never overlap");
        }
    }

    for (left = 0u; left < 2u; left++) {
        struct ntasi_dart_wireless_client_stats stats;

        check(ntasi_dart_wireless_get_client_stats(
                  &fixture->core, tokens[left], &stats) ==
                  NTASI_DART_WIRELESS_OK,
              "stress query client stats");
        check(stats.live_allocations == live[left] &&
                  stats.reserved_bytes == state_bytes[left][0] &&
                  stats.published_bytes == state_bytes[left][1] &&
                  stats.awaiting_invalidation_bytes ==
                      state_bytes[left][2] &&
                  stats.free_bytes + stats.reserved_bytes +
                          stats.published_bytes +
                          stats.awaiting_invalidation_bytes ==
                      stats.usable_length,
              "stress stats match model");
    }
}

static void test_randomized_stress(void)
{
    struct fixture fixture;
    struct ntasi_dart_wireless_client_token tokens[2];
    struct model_allocation model[TEST_RECORDS] = {{0}};
    uint32_t random_state = 0x43884388u;
    size_t iteration;

    fixture_init(&fixture, TEST_RECORDS);
    tokens[0] = acquire(&fixture, NTASI_DART_WIRELESS_WIFI_RID);
    tokens[1] = acquire(&fixture, NTASI_DART_WIRELESS_BLUETOOTH_RID);

    for (iteration = 0u; iteration < STRESS_ITERATIONS; iteration++) {
        uint32_t random = random_next(&random_state);
        size_t model_slot = (size_t)(random % TEST_RECORDS);
        struct model_allocation *allocation = &model[model_slot];

        if (allocation->active == 0) {
            struct ntasi_dart_wireless_reservation reservation = {{0}, 0, 0};
            size_t owner = (size_t)((random >> 8) & 1u);
            size_t pages = (size_t)(((random >> 9) & 15u) + 1u);
            int status = ntasi_dart_wireless_reserve(
                &fixture.core, tokens[owner],
                (uint64_t)pages * NTASI_DART_PAGE_SIZE, &reservation);

            if (status == NTASI_DART_WIRELESS_OK) {
                allocation->active = 1;
                allocation->owner = owner;
                allocation->state =
                    NTASI_DART_WIRELESS_ALLOCATION_RESERVED;
                allocation->reservation = reservation;
            } else {
                check(status == NTASI_DART_WIRELESS_ERR_QUOTA ||
                          status == NTASI_DART_WIRELESS_ERR_CAPACITY,
                      "stress allocation fails only from bounded capacity");
            }
        } else if (allocation->state ==
                   NTASI_DART_WIRELESS_ALLOCATION_RESERVED) {
            if ((random & 3u) == 0u) {
                check(ntasi_dart_wireless_publish_mapping(
                          &fixture.core, tokens[allocation->owner],
                          allocation->reservation.handle, 0) ==
                          NTASI_DART_WIRELESS_ERR_TRANSITION,
                      "stress failed publish retains state");
            } else if ((random & 3u) == 1u) {
                check(ntasi_dart_wireless_rollback_before_publish(
                          &fixture.core, tokens[allocation->owner],
                          allocation->reservation.handle) ==
                          NTASI_DART_WIRELESS_OK,
                      "stress rollback");
                allocation->active = 0;
            } else {
                check(ntasi_dart_wireless_publish_mapping(
                          &fixture.core, tokens[allocation->owner],
                          allocation->reservation.handle, 1) ==
                          NTASI_DART_WIRELESS_OK,
                      "stress publish");
                allocation->state =
                    NTASI_DART_WIRELESS_ALLOCATION_PUBLISHED;
            }
        } else if (allocation->state ==
                   NTASI_DART_WIRELESS_ALLOCATION_PUBLISHED) {
            int completed = (random & 3u) != 0u;
            int status = ntasi_dart_wireless_begin_unmap(
                &fixture.core, tokens[allocation->owner],
                allocation->reservation.handle, completed);

            check(status == (completed != 0 ?
                                NTASI_DART_WIRELESS_OK :
                                NTASI_DART_WIRELESS_ERR_TRANSITION),
                  "stress unmap result");
            if (completed != 0)
                allocation->state =
                    NTASI_DART_WIRELESS_ALLOCATION_AWAIT_INVALIDATION;
        } else {
            int completed = (random & 3u) != 0u;
            int status = ntasi_dart_wireless_complete_invalidation(
                &fixture.core, tokens[allocation->owner],
                allocation->reservation.handle, completed);

            check(status == (completed != 0 ?
                                NTASI_DART_WIRELESS_OK :
                                NTASI_DART_WIRELESS_ERR_TRANSITION),
                  "stress invalidation result");
            if (completed != 0)
                allocation->active = 0;
        }

        if (iteration % 97u == 0u)
            verify_model(&fixture, tokens, model);
    }
    verify_model(&fixture, tokens, model);

    for (iteration = 0u; iteration < TEST_RECORDS; iteration++) {
        if (model[iteration].active == 0)
            continue;
        if (model[iteration].state ==
            NTASI_DART_WIRELESS_ALLOCATION_RESERVED) {
            check(ntasi_dart_wireless_rollback_before_publish(
                      &fixture.core, tokens[model[iteration].owner],
                      model[iteration].reservation.handle) ==
                      NTASI_DART_WIRELESS_OK,
                  "stress cleanup reserved");
        } else {
            if (model[iteration].state ==
                NTASI_DART_WIRELESS_ALLOCATION_PUBLISHED)
                check(ntasi_dart_wireless_begin_unmap(
                          &fixture.core, tokens[model[iteration].owner],
                          model[iteration].reservation.handle, 1) ==
                          NTASI_DART_WIRELESS_OK,
                      "stress cleanup published");
            check(ntasi_dart_wireless_complete_invalidation(
                      &fixture.core, tokens[model[iteration].owner],
                      model[iteration].reservation.handle, 1) ==
                      NTASI_DART_WIRELESS_OK,
                  "stress cleanup invalidation");
        }
    }
    check(ntasi_dart_wireless_release_client(&fixture.core, tokens[0]) ==
              NTASI_DART_WIRELESS_OK,
          "stress release Wi-Fi");
    check(ntasi_dart_wireless_release_client(&fixture.core, tokens[1]) ==
              NTASI_DART_WIRELESS_OK,
          "stress release Bluetooth");
}

int main(void)
{
    test_identities_and_acquire();
    test_concurrent_partitions_and_stats();
    test_guards_quotas_and_exhaustion();
    test_owner_token_handle_and_release_rejections();
    test_transactional_lifecycle_and_reuse();
    test_release_busy_in_every_state();
    test_randomized_stress();
    printf("apple-dart-wireless: shared ownership lifecycle passed\n");
    return 0;
}
