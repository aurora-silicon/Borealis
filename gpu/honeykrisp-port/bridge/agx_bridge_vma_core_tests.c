/*
 * Copyright 2026 the Asahi Linux contributors
 * Copyright (c) 2026 Aurora Silicon
 * SPDX-License-Identifier: MIT
 *
 * Host tests for the bootstrap-alias ownership core (claimant model v2).
 *
 * The properties under test are exactly the 0.1.336 failure and its fix:
 * 48x "BOOTSTRAP COLLISION kind=zero" was every concurrent sibling device
 * dying at the zero page because an identical-shape claim was refused. Now:
 *
 *   - many concurrent siblings with identical-shape claims DEFER (no bind,
 *     success) -- measured need is 14 concurrent devices, tested well past;
 *   - a mismatched-shape claim is still a hard COLLISION (adoption stays
 *     dead: VA equality alone proves nothing);
 *   - owner exit promotes a successor whose backing replaces the mapping
 *     BEFORE the departing backing dies, through a failure-retry chain;
 *   - a deferred claimant's exit touches nothing.
 */

#include "agx_bridge_vma_core.h"

#include <stdio.h>
#include <string.h>

static unsigned g_failures;

#define CHECK(cond)                                                           \
   do {                                                                       \
      if (!(cond)) {                                                          \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
         g_failures++;                                                        \
      }                                                                       \
   } while (0)

/* Distinct non-NULL identities; the core never dereferences them. */
static char g_dev[64];
static char g_bo[64];
static char g_rt[4];

#define ZERO_ADDR 0x100000000ull
#define ZERO_SIZE 0x4000ull
#define ZERO_FLAGS 1u /* read */
#define PRINTF_ADDR 0x1000000000ull
#define PRINTF_SIZE 0x100000ull
#define RW_FLAGS 3u /* read|write */

static void
test_concurrent_siblings_defer(void)
{
   struct agx_bridge_bootstrap_core core;
   memset(&core, 0, sizeof(core));

   /* First device binds. */
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 0x100, &g_bo[0],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_NEW);

   /* 20 concurrent siblings (measured need: 14) defer, never collide. */
   for (unsigned i = 1; i <= 20; ++i) {
      CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[i], &g_rt[0], 0x100 + i,
                                       &g_bo[i], ZERO_ADDR, ZERO_SIZE,
                                       ZERO_FLAGS, NULL) ==
            AGX_BRIDGE_BOOTSTRAP_CLAIM_DEFERRED);
   }
   CHECK(agx_bridge_bootstrap_claimant_count(&core, ZERO_ADDR, ZERO_SIZE) ==
         20);

   /* Re-claim by the owner with the same backing is SAME; with a different
    * backing it is a caller bug -> COLLISION. */
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 0x100, &g_bo[0],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_SAME);
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 0x999,
                                    &g_bo[63], ZERO_ADDR, ZERO_SIZE,
                                    ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_COLLISION);
   /* Deferred claimant re-claim: SAME with same backing. */
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[5], &g_rt[0], 0x105, &g_bo[5],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_SAME);
}

static void
test_mismatched_shape_still_collides(void)
{
   struct agx_bridge_bootstrap_core core;
   memset(&core, 0, sizeof(core));
   const struct agx_bridge_bootstrap_mapping *conflict = NULL;

   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 0x100, &g_bo[0],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_NEW);

   /* Same base, different size. */
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[1], &g_rt[0], 0x101, &g_bo[1],
                                    ZERO_ADDR, ZERO_SIZE * 2, ZERO_FLAGS,
                                    &conflict) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_COLLISION);
   CHECK(conflict != NULL && conflict->addr == ZERO_ADDR);
   /* Same shape, different flags. */
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[1], &g_rt[0], 0x101, &g_bo[1],
                                    ZERO_ADDR, ZERO_SIZE, RW_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_COLLISION);
   /* Partial overlap. */
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[1], &g_rt[0], 0x101, &g_bo[1],
                                    ZERO_ADDR + ZERO_SIZE / 2, ZERO_SIZE,
                                    ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_COLLISION);
}

static void
test_owner_exit_promotes_successor(void)
{
   struct agx_bridge_bootstrap_core core;
   memset(&core, 0, sizeof(core));
   struct agx_bridge_bootstrap_claimant successor;

   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 0x100, &g_bo[0],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_NEW);
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[1], &g_rt[0], 0x101, &g_bo[1],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_DEFERRED);
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[2], &g_rt[0], 0x102, &g_bo[2],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_DEFERRED);

   /* Owner leaves: a successor is promoted with ITS backing. */
   CHECK(agx_bridge_bootstrap_release(&core, &g_dev[0], ZERO_ADDR, ZERO_SIZE,
                                      &successor) ==
         AGX_BRIDGE_BOOTSTRAP_RELEASE_HANDOVER);
   CHECK(successor.owner == &g_dev[1] && successor.backing == &g_bo[1]);
   CHECK(agx_bridge_bootstrap_claimant_count(&core, ZERO_ADDR, ZERO_SIZE) ==
         1);

   /* The promoted successor's bind failed: demote, promote the next. */
   CHECK(agx_bridge_bootstrap_demote_owner(&core, ZERO_ADDR, ZERO_SIZE));
   CHECK(agx_bridge_bootstrap_promote_next(&core, ZERO_ADDR, ZERO_SIZE,
                                           &successor));
   CHECK(successor.owner == &g_dev[2] && successor.backing == &g_bo[2]);

   /* That one's bind failed too; nobody left -> mapping cleared. */
   CHECK(agx_bridge_bootstrap_demote_owner(&core, ZERO_ADDR, ZERO_SIZE));
   CHECK(!agx_bridge_bootstrap_promote_next(&core, ZERO_ADDR, ZERO_SIZE,
                                            &successor));
   CHECK(agx_bridge_bootstrap_count(&core) == 0);
}

static void
test_deferred_exit_touches_nothing(void)
{
   struct agx_bridge_bootstrap_core core;
   memset(&core, 0, sizeof(core));
   struct agx_bridge_bootstrap_claimant successor;

   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 0x100, &g_bo[0],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_NEW);
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[1], &g_rt[0], 0x101, &g_bo[1],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_DEFERRED);

   CHECK(agx_bridge_bootstrap_release(&core, &g_dev[1], ZERO_ADDR, ZERO_SIZE,
                                      &successor) ==
         AGX_BRIDGE_BOOTSTRAP_RELEASE_DEFERRED);
   CHECK(agx_bridge_bootstrap_count(&core) == 1);
   CHECK(agx_bridge_bootstrap_claimant_count(&core, ZERO_ADDR, ZERO_SIZE) ==
         0);

   /* Sole owner leaves last: caller must unbind. */
   CHECK(agx_bridge_bootstrap_release(&core, &g_dev[0], ZERO_ADDR, ZERO_SIZE,
                                      &successor) ==
         AGX_BRIDGE_BOOTSTRAP_RELEASE_LAST);
   CHECK(agx_bridge_bootstrap_count(&core) == 0);
   CHECK(agx_bridge_bootstrap_release(&core, &g_dev[0], ZERO_ADDR, ZERO_SIZE,
                                      &successor) ==
         AGX_BRIDGE_BOOTSTRAP_RELEASE_NOT_FOUND);
}

static void
test_multiple_aliases_and_churn(void)
{
   struct agx_bridge_bootstrap_core core;
   memset(&core, 0, sizeof(core));
   struct agx_bridge_bootstrap_claimant successor;

   /* Two aliases, LogonUI-style device churn: open A, open B, close A,
    * open C, close B, close C. Each alias must survive with a live owner
    * at every step. */
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 0x100, &g_bo[0],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_NEW);
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 0x110,
                                    &g_bo[10], PRINTF_ADDR, PRINTF_SIZE,
                                    RW_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_NEW);

   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[1], &g_rt[0], 0x101, &g_bo[1],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_DEFERRED);
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[1], &g_rt[0], 0x111,
                                    &g_bo[11], PRINTF_ADDR, PRINTF_SIZE,
                                    RW_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_DEFERRED);

   /* A closes: B inherits BOTH aliases with its own backings. */
   CHECK(agx_bridge_bootstrap_release(&core, &g_dev[0], ZERO_ADDR, ZERO_SIZE,
                                      &successor) ==
         AGX_BRIDGE_BOOTSTRAP_RELEASE_HANDOVER);
   CHECK(successor.owner == &g_dev[1] && successor.backing == &g_bo[1]);
   CHECK(agx_bridge_bootstrap_release(&core, &g_dev[0], PRINTF_ADDR,
                                      PRINTF_SIZE, &successor) ==
         AGX_BRIDGE_BOOTSTRAP_RELEASE_HANDOVER);
   CHECK(successor.owner == &g_dev[1] && successor.backing == &g_bo[11]);

   /* C opens against B's ownership: defers. */
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[2], &g_rt[0], 0x102, &g_bo[2],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_DEFERRED);

   /* B closes: C inherits zero; printf (no claimant) is unbound. */
   CHECK(agx_bridge_bootstrap_release(&core, &g_dev[1], ZERO_ADDR, ZERO_SIZE,
                                      &successor) ==
         AGX_BRIDGE_BOOTSTRAP_RELEASE_HANDOVER);
   CHECK(successor.owner == &g_dev[2] && successor.backing == &g_bo[2]);
   CHECK(agx_bridge_bootstrap_release(&core, &g_dev[1], PRINTF_ADDR,
                                      PRINTF_SIZE, &successor) ==
         AGX_BRIDGE_BOOTSTRAP_RELEASE_LAST);

   /* C closes last. */
   CHECK(agx_bridge_bootstrap_release(&core, &g_dev[2], ZERO_ADDR, ZERO_SIZE,
                                      &successor) ==
         AGX_BRIDGE_BOOTSTRAP_RELEASE_LAST);
   CHECK(agx_bridge_bootstrap_count(&core) == 0);
}

static void
test_claimant_exhaustion_is_graceful(void)
{
   struct agx_bridge_bootstrap_core core;
   memset(&core, 0, sizeof(core));

   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 1, &g_bo[0],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_NEW);
   /* Distinct synthetic identities beyond the static arrays. */
   static char devs[AGX_BRIDGE_BOOTSTRAP_CLAIMANTS + 2];
   static char bos[AGX_BRIDGE_BOOTSTRAP_CLAIMANTS + 2];
   for (unsigned i = 0; i < AGX_BRIDGE_BOOTSTRAP_CLAIMANTS; ++i) {
      CHECK(agx_bridge_bootstrap_claim(&core, &devs[i], &g_rt[0], 2 + i,
                                       &bos[i], ZERO_ADDR, ZERO_SIZE,
                                       ZERO_FLAGS, NULL) ==
            AGX_BRIDGE_BOOTSTRAP_CLAIM_DEFERRED);
   }
   /* One past capacity fails gracefully, not fatally. */
   CHECK(agx_bridge_bootstrap_claim(
            &core, &devs[AGX_BRIDGE_BOOTSTRAP_CLAIMANTS], &g_rt[0], 999,
            &bos[AGX_BRIDGE_BOOTSTRAP_CLAIMANTS], ZERO_ADDR, ZERO_SIZE,
            ZERO_FLAGS, NULL) == AGX_BRIDGE_BOOTSTRAP_CLAIM_FULL);
}

static void
test_backing_of_names_the_stake(void)
{
   struct agx_bridge_bootstrap_core core;
   memset(&core, 0, sizeof(core));

   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[0], &g_rt[0], 0x100, &g_bo[0],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_NEW);
   CHECK(agx_bridge_bootstrap_claim(&core, &g_dev[1], &g_rt[0], 0x101, &g_bo[1],
                                    ZERO_ADDR, ZERO_SIZE, ZERO_FLAGS, NULL) ==
         AGX_BRIDGE_BOOTSTRAP_CLAIM_DEFERRED);

   /* Owner and claimant each resolve to exactly their recorded backing; a
    * stranger resolves to NULL. This is what lets the wrapper's COLLISION
    * line print cause=owner-rebacking vs claimant-rebacking vs shape. */
   CHECK(agx_bridge_bootstrap_backing_of(&core, ZERO_ADDR, ZERO_SIZE,
                                         &g_dev[0]) == &g_bo[0]);
   CHECK(agx_bridge_bootstrap_backing_of(&core, ZERO_ADDR, ZERO_SIZE,
                                         &g_dev[1]) == &g_bo[1]);
   CHECK(agx_bridge_bootstrap_backing_of(&core, ZERO_ADDR, ZERO_SIZE,
                                         &g_dev[2]) == NULL);
   CHECK(agx_bridge_bootstrap_backing_of(&core, ZERO_ADDR + 0x4000, ZERO_SIZE,
                                         &g_dev[0]) == NULL);
}

int
main(void)
{
   test_concurrent_siblings_defer();
   test_mismatched_shape_still_collides();
   test_owner_exit_promotes_successor();
   test_deferred_exit_touches_nothing();
   test_multiple_aliases_and_churn();
   test_claimant_exhaustion_is_graceful();
   test_backing_of_names_the_stake();

   if (g_failures == 0) {
      printf("agx-bridge-vma-core: OK (identical-shape siblings defer, "
             "mismatches fail closed, owner exit hands the alias over)\n");
      return 0;
   }
   fprintf(stderr, "agx-bridge-vma-core: %u checks FAILED\n", g_failures);
   return 1;
}
