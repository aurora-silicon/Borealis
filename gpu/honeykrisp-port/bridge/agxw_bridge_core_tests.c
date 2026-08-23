/*
 * Copyright 2026 the Asahi Linux contributors
 * Copyright (c) 2026 Aurora Silicon
 * SPDX-License-Identifier: MIT
 *
 * Host tests for the runtime-device bridge core: the multi-device provider
 * registry and per-provider context tables. This is the piece that turns the
 * single-device-per-process bridge into an N-device one, so the properties
 * under test are exactly the ones a lit desktop needs and the ones most likely
 * to leak or cross wires:
 *
 *   - many concurrent providers, each keyed to its own (callbacks, hRTDevice);
 *   - context tokens are per-provider and never resolve in another provider;
 *   - tearing down one provider leaves every other provider intact;
 *   - the sentinel encodes and recovers the slot;
 *   - graceful exhaustion of both the provider and context tables.
 */

#include "agxw_bridge_core.h"

#include <assert.h>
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

/* Distinct non-NULL stand-ins for callback tables and device/context handles;
 * the core only stores and compares the pointers, never dereferences them. */
static char g_cb_store[AGXW_BRIDGE_MAX_DEVICES];
static char g_dev_store[AGXW_BRIDGE_MAX_DEVICES];
static char g_ctx_store[4096];
static char g_resource_store[AGXW_BRIDGE_MAX_DEVICES];

static void
test_sentinel_roundtrip(void)
{
   for (unsigned slot = 0; slot < AGXW_BRIDGE_MAX_DEVICES; ++slot) {
      uint32_t dev = agxw_bridge_sentinel_for_slot(slot);
      CHECK(agxw_bridge_is_sentinel(dev));
      CHECK(agxw_bridge_slot_of_sentinel(dev) == slot);
   }
   /* A real-looking small handle is not mistaken for a bridge device. */
   CHECK(!agxw_bridge_is_sentinel(0x00000000u));
   CHECK(!agxw_bridge_is_sentinel(0x40000300u));
}

static void
test_many_concurrent_providers(void)
{
   struct agxw_bridge_registry reg;
   memset(&reg, 0, sizeof(reg));

   int slots[AGXW_BRIDGE_MAX_DEVICES];

   /* Fill every slot; each must be distinct and route to its own pair. */
   for (unsigned i = 0; i < AGXW_BRIDGE_MAX_DEVICES; ++i) {
      slots[i] = agxw_bridge_provider_alloc(&reg, &g_cb_store[i],
                                            &g_dev_store[i]);
      CHECK(slots[i] >= 0);
   }
   CHECK(agxw_bridge_provider_count(&reg) == AGXW_BRIDGE_MAX_DEVICES);

   for (unsigned i = 0; i < AGXW_BRIDGE_MAX_DEVICES; ++i) {
      for (unsigned j = i + 1; j < AGXW_BRIDGE_MAX_DEVICES; ++j)
         CHECK(slots[i] != slots[j]);
   }
   for (unsigned i = 0; i < AGXW_BRIDGE_MAX_DEVICES; ++i) {
      struct agxw_bridge_provider_core *p =
         agxw_bridge_provider_get(&reg, (unsigned)slots[i]);
      CHECK(p != NULL);
      CHECK(p->cb == &g_cb_store[i]);
      CHECK(p->hRTDevice == &g_dev_store[i]);
   }

   /* One more must fail gracefully, not alias slot 0. */
   int overflow = agxw_bridge_provider_alloc(&reg, &g_cb_store[0],
                                             &g_dev_store[0]);
   CHECK(overflow == -1);
   CHECK(agxw_bridge_provider_count(&reg) == AGXW_BRIDGE_MAX_DEVICES);
}

static void
test_context_tokens_are_per_provider(void)
{
   struct agxw_bridge_registry reg;
   memset(&reg, 0, sizeof(reg));

   int a = agxw_bridge_provider_alloc(&reg, &g_cb_store[0], &g_dev_store[0]);
   int b = agxw_bridge_provider_alloc(&reg, &g_cb_store[1], &g_dev_store[1]);
   CHECK(a >= 0 && b >= 0 && a != b);
   struct agxw_bridge_provider_core *pa =
      agxw_bridge_provider_get(&reg, (unsigned)a);
   struct agxw_bridge_provider_core *pb =
      agxw_bridge_provider_get(&reg, (unsigned)b);
   CHECK(pa != NULL && pb != NULL);

   uint32_t ta = agxw_bridge_ctx_alloc(pa, &g_ctx_store[0]);
   uint32_t tb = agxw_bridge_ctx_alloc(pb, &g_ctx_store[1]);
   CHECK(ta != 0 && tb != 0);

   /* Each token resolves only in its own provider. */
   CHECK(agxw_bridge_ctx_lookup(pa, ta) == &g_ctx_store[0]);
   CHECK(agxw_bridge_ctx_lookup(pb, tb) == &g_ctx_store[1]);
   CHECK(agxw_bridge_ctx_lookup(pb, ta) == NULL);
   CHECK(agxw_bridge_ctx_lookup(pa, tb) == NULL);

   /* Freeing a context in A does not touch B. */
   CHECK(agxw_bridge_ctx_free(pa, ta));
   CHECK(agxw_bridge_ctx_lookup(pa, ta) == NULL);
   CHECK(agxw_bridge_ctx_lookup(pb, tb) == &g_ctx_store[1]);
   CHECK(!agxw_bridge_ctx_free(pa, ta)); /* double free is false, not a crash */
}

static void
test_independent_teardown(void)
{
   struct agxw_bridge_registry reg;
   memset(&reg, 0, sizeof(reg));

   int a = agxw_bridge_provider_alloc(&reg, &g_cb_store[0], &g_dev_store[0]);
   int b = agxw_bridge_provider_alloc(&reg, &g_cb_store[1], &g_dev_store[1]);
   int c = agxw_bridge_provider_alloc(&reg, &g_cb_store[2], &g_dev_store[2]);
   CHECK(a >= 0 && b >= 0 && c >= 0);

   struct agxw_bridge_provider_core *pb =
      agxw_bridge_provider_get(&reg, (unsigned)b);
   uint32_t tb = agxw_bridge_ctx_alloc(pb, &g_ctx_store[10]);
   CHECK(tb != 0);

   /* Destroying A must leave B (its device handle AND its live context) and C
    * completely intact -- the exact "a device destroy must not tear down
    * another live device's bridge" requirement. */
   agxw_bridge_provider_free(&reg, (unsigned)a);
   CHECK(agxw_bridge_provider_get(&reg, (unsigned)a) == NULL);

   pb = agxw_bridge_provider_get(&reg, (unsigned)b);
   struct agxw_bridge_provider_core *pc =
      agxw_bridge_provider_get(&reg, (unsigned)c);
   CHECK(pb != NULL && pb->hRTDevice == &g_dev_store[1]);
   CHECK(pc != NULL && pc->hRTDevice == &g_dev_store[2]);
   CHECK(agxw_bridge_ctx_lookup(pb, tb) == &g_ctx_store[10]);

   /* The freed slot is reusable and does not resurrect A's old context. */
   int d = agxw_bridge_provider_alloc(&reg, &g_cb_store[3], &g_dev_store[3]);
   CHECK(d >= 0);
   struct agxw_bridge_provider_core *pd =
      agxw_bridge_provider_get(&reg, (unsigned)d);
   CHECK(pd != NULL && pd->hRTDevice == &g_dev_store[3]);
   CHECK(agxw_bridge_ctx_count(pd) == 0);
}

static void
test_context_table_exhaustion(void)
{
   struct agxw_bridge_registry reg;
   memset(&reg, 0, sizeof(reg));

   int a = agxw_bridge_provider_alloc(&reg, &g_cb_store[0], &g_dev_store[0]);
   CHECK(a >= 0);
   struct agxw_bridge_provider_core *p =
      agxw_bridge_provider_get(&reg, (unsigned)a);

   for (unsigned i = 0; i < AGXW_BRIDGE_MAX_CONTEXTS; ++i) {
      uint32_t t = agxw_bridge_ctx_alloc(p, &g_ctx_store[100 + i]);
      CHECK(t != 0);
   }
   CHECK(agxw_bridge_ctx_count(p) == AGXW_BRIDGE_MAX_CONTEXTS);
   /* One past capacity fails gracefully. */
   CHECK(agxw_bridge_ctx_alloc(p, &g_ctx_store[100]) == 0);

   /* Freeing one makes room again, with a fresh (non-reissued) token. */
   uint32_t first = p->ctx[0].token;
   CHECK(agxw_bridge_ctx_free(p, first));
   uint32_t again = agxw_bridge_ctx_alloc(p, &g_ctx_store[200]);
   CHECK(again != 0);
   CHECK(again != first); /* monotonic: no ABA reuse of the token value */
}

static void
test_resource_tokens_preserve_handle_domains(void)
{
   struct agxw_bridge_registry reg;
   memset(&reg, 0, sizeof(reg));

   int a = agxw_bridge_provider_alloc(&reg, &g_cb_store[0], &g_dev_store[0]);
   int b = agxw_bridge_provider_alloc(&reg, &g_cb_store[1], &g_dev_store[1]);
   CHECK(a >= 0 && b >= 0 && a != b);
   struct agxw_bridge_provider_core *pa =
      agxw_bridge_provider_get(&reg, (unsigned)a);
   struct agxw_bridge_provider_core *pb =
      agxw_bridge_provider_get(&reg, (unsigned)b);

   /* hKMResource=0 is a valid callback result. The bridge still gives the
    * winsys a nonzero token and retains a borrowed view of the pointer-width
    * runtime resource owned by Triton. */
   uint32_t ta = agxw_bridge_resource_alloc(
      pa, &g_resource_store[0], 0, 0x1234u);
   uint32_t tb = agxw_bridge_resource_alloc(
      pb, &g_resource_store[1], 0x4567u, 0x89abu);
   CHECK(ta != 0 && tb != 0 && ta != tb);
   CHECK((ta & 0xF0000000u) == AGXW_BRIDGE_RESOURCE_TOKEN_MARKER);
   const struct agxw_bridge_resource_slot *ra =
      agxw_bridge_resource_lookup(pa, ta);
   CHECK(ra != NULL);
   CHECK(ra->hRTResource == &g_resource_store[0]);
   CHECK(ra->hKMResource == 0);
   CHECK(ra->hAllocation == 0x1234u);
   CHECK(agxw_bridge_resource_lookup(pb, ta) == NULL);
   CHECK(agxw_bridge_resource_count(pa) == 1);

   CHECK(agxw_bridge_resource_free(pa, ta));
   CHECK(agxw_bridge_resource_lookup(pa, ta) == NULL);
   CHECK(!agxw_bridge_resource_free(pa, ta));
   CHECK(agxw_bridge_resource_lookup(pb, tb) != NULL);

   /* Every borrowed resource token must be released before provider teardown;
    * the Windows wrapper logs severely and asserts if this invariant breaks. */
   CHECK(agxw_bridge_resource_free(pb, tb));
   CHECK(agxw_bridge_resource_count(pb) == 0);
   agxw_bridge_provider_free(&reg, (unsigned)b);
   CHECK(agxw_bridge_provider_get(&reg, (unsigned)b) == NULL);
}

int
main(void)
{
   test_sentinel_roundtrip();
   test_many_concurrent_providers();
   test_context_tokens_are_per_provider();
   test_independent_teardown();
   test_context_table_exhaustion();
   test_resource_tokens_preserve_handle_domains();

   if (g_failures == 0) {
      printf("agxw-bridge-core: OK (%u concurrent providers, per-provider "
             "context/resource tokens, independent teardown)\n",
             AGXW_BRIDGE_MAX_DEVICES);
      return 0;
   }
   fprintf(stderr, "agxw-bridge-core: %u checks FAILED\n", g_failures);
   return 1;
}
