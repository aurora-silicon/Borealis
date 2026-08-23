/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "kmd_extmem.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("kmd-extmem: FAIL: %s\n", what);
        exit(1);
    }
}

/* --- Scenario 1: NT memory export / import / close, basic lifecycle ---- */

static void test_nt_memory_basic_lifecycle(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, obj_id, tok;
    enum ntasi_kmd_extmem_kind kind;
    enum ntasi_kmd_extmem_vk_handle_type type;
    enum ntasi_kmd_extmem_handle_class class_;
    uint32_t refcount;

    ntasi_kmd_extmem_store_init(&s);

    /* object_id here plays the role of a kmd-uapi-core GEM BO handle
     * (ntasi_kmd_uapi_gem_create::handle) -- a plain uint32_t, not actually
     * created via that seam (loose composition, see kmd_extmem.h). */
    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 42,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h) == NTASI_KMD_EXTMEM_OK,
          "export NT memory handle");
    check(h != 0, "exported handle is non-zero (1-based)");

    check(ntasi_kmd_extmem_get_info(&s, h, &kind, &obj_id, &type, &class_, &refcount) ==
              NTASI_KMD_EXTMEM_OK,
          "get_info on fresh export");
    check(kind == NTASI_KMD_EXTMEM_KIND_MEMORY, "kind == MEMORY");
    check(obj_id == 42, "object_id round-trips");
    check(type == NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, "vk_handle_type round-trips");
    check(class_ == NTASI_KMD_EXTMEM_CLASS_NT, "OPAQUE_WIN32 classifies as NT");
    check(refcount == 1, "fresh NT export has refcount 1 (the handle's own reference)");

    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_OK,
          "import via the NT handle");
    check(obj_id == 42, "import returns the same object_id");
    check(ntasi_kmd_extmem_get_info(&s, h, NULL, NULL, NULL, NULL, &refcount) ==
              NTASI_KMD_EXTMEM_OK,
          "get_info after import");
    check(refcount == 2, "import adds a second reference (Reference transference)");

    /* Reference-transference corroboration: DXVK closes its own copy of the
     * NT handle immediately after opening a local reference through it
     * (dxvk_memory.cpp:391, dxvk_fence.cpp:223) -- the imported side keeps
     * the payload alive on its own from here on. */
    check(ntasi_kmd_extmem_close(&s, h) == NTASI_KMD_EXTMEM_OK, "close the NT handle");
    check(ntasi_kmd_extmem_get_info(&s, h, NULL, NULL, NULL, NULL, NULL) ==
              NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "closed handle is no longer a valid get_info target");

    /* The import, however, is still alive and must be explicitly released. */
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_OK,
          "release the import after the handle is already closed");
}

/* --- Scenario 2: KMT memory -- idempotent export, close/duplicate illegal */

static void test_kmt_memory_asymmetry(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h1, h2, obj_id, tok;
    enum ntasi_kmd_extmem_handle_class class_;
    uint32_t refcount;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 7,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT, &h1) == NTASI_KMD_EXTMEM_OK,
          "export KMT memory handle");
    check(ntasi_kmd_extmem_get_info(&s, h1, NULL, NULL, NULL, &class_, &refcount) ==
              NTASI_KMD_EXTMEM_OK,
          "get_info on fresh KMT export");
    check(class_ == NTASI_KMD_EXTMEM_CLASS_KMT, "OPAQUE_WIN32_KMT classifies as KMT");
    check(refcount == 0,
          "a KMT handle value does NOT itself own a reference (capabilities.adoc:589-595)");

    /* Repeat export for the SAME (kind, object_id, vk_handle_type): OUR
     * DESIGN says this is idempotent, not an error, and returns the SAME
     * handle value (no "call at most once" VUID exists for the KMT bit). */
    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 7,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT, &h2) == NTASI_KMD_EXTMEM_OK,
          "re-export the same KMT payload");
    check(h1 == h2, "repeat KMT export is idempotent (same handle value)");

    /* KMT is "not compatible with any native APIs" -- CloseHandle and
     * DuplicateHandle are both illegal. */
    check(ntasi_kmd_extmem_close(&s, h1) == NTASI_KMD_EXTMEM_ERR_WRONG_KIND,
          "KMT-close-is-illegal");
    check(ntasi_kmd_extmem_duplicate(&s, h1, &h2) == NTASI_KMD_EXTMEM_ERR_WRONG_KIND,
          "KMT handles cannot be DuplicateHandle'd");

    /* The failed close() must not have mutated anything: the handle is
     * still perfectly usable afterward. */
    check(ntasi_kmd_extmem_get_info(&s, h1, NULL, NULL, NULL, NULL, &refcount) ==
              NTASI_KMD_EXTMEM_OK,
          "KMT handle survives a rejected close() attempt untouched");
    check(refcount == 0, "refcount unchanged by the rejected close()");

    check(ntasi_kmd_extmem_import(&s, h1, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_OK,
          "KMT handle still importable after the rejected close()");
    check(obj_id == 7, "import returns the right object_id");
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_OK, "release the import");
}

/* --- Scenario 3: D3D12_FENCE semaphore (vkd3d-proton ID3D12Fence path) -- */

static void test_d3d12_fence_semaphore(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, obj_id, tok;
    enum ntasi_kmd_extmem_handle_class class_;

    ntasi_kmd_extmem_store_init(&s);

    /* object_id here plays the role of a kmd-syncobj-core TIMELINE syncobj
     * handle (matching vkd3d-proton's timeline_semaphore, which is always
     * VK_SEMAPHORE_TYPE_TIMELINE -- vkd3d_create_timeline_semaphore(),
     * command.c:607-657). */
    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_SEMAPHORE, 3,
                                   NTASI_KMD_EXTMEM_VK_D3D12_FENCE, &h) == NTASI_KMD_EXTMEM_OK,
          "export D3D12_FENCE semaphore handle");
    check(ntasi_kmd_extmem_get_info(&s, h, NULL, NULL, NULL, &class_, NULL) ==
              NTASI_KMD_EXTMEM_OK,
          "get_info on D3D12_FENCE export");
    check(class_ == NTASI_KMD_EXTMEM_CLASS_NT,
          "D3D12_FENCE_BIT is an NT handle (capabilities.adoc:1609-1614)");

    /* D3D12_FENCE has no memory equivalent -- rejected for MEMORY kind. */
    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 3,
                                   NTASI_KMD_EXTMEM_VK_D3D12_FENCE,
                                   &h) == NTASI_KMD_EXTMEM_ERR_ARGUMENT,
          "D3D12_FENCE rejected for MEMORY kind (no such VkExternalMemoryHandleTypeFlagBits)");

    /* The rejected MEMORY-kind attempt above must not have touched the
     * original SEMAPHORE payload -- it is still live under the same handle
     * value `h`. */

    /* Importing with the WRONG vk_handle_type (right kind, wrong type) is
     * rejected, mirroring "handleType must have been included in
     * ...::handleTypes when [the semaphore]'s current payload was created"
     * (VkSemaphoreGetWin32HandleInfoKHR-handleType-01126). */
    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_SEMAPHORE,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_ERR_WRONG_KIND,
          "importing a D3D12_FENCE payload as OPAQUE_WIN32 is rejected");

    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_SEMAPHORE,
                                   NTASI_KMD_EXTMEM_VK_D3D12_FENCE, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_OK,
          "importing with the matching vk_handle_type succeeds");
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_OK, "release");
    check(ntasi_kmd_extmem_close(&s, h) == NTASI_KMD_EXTMEM_OK, "close (D3D12_FENCE is NT-classed)");
}

/* --- Scenario 4: NT duplicate -- independently closeable handles -------- */

static void test_nt_duplicate_independence(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h1, h2, obj_id, tok;
    uint32_t refcount;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 99,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h1) == NTASI_KMD_EXTMEM_OK,
          "export");
    check(ntasi_kmd_extmem_duplicate(&s, h1, &h2) == NTASI_KMD_EXTMEM_OK,
          "duplicate (mirrors DuplicateHandle)");
    check(h1 != h2, "duplicate mints a DIFFERENT handle value than the original");

    check(ntasi_kmd_extmem_get_info(&s, h1, NULL, NULL, NULL, NULL, &refcount) ==
              NTASI_KMD_EXTMEM_OK,
          "get_info via original after duplicate");
    check(refcount == 2, "duplicate adds a second reference, visible from either handle value");
    check(ntasi_kmd_extmem_get_info(&s, h2, NULL, NULL, NULL, NULL, &refcount) ==
              NTASI_KMD_EXTMEM_OK,
          "get_info via duplicate sees the SAME payload");
    check(refcount == 2, "both handle values report the same shared refcount");

    /* Closing the ORIGINAL must not invalidate the DUPLICATE. */
    check(ntasi_kmd_extmem_close(&s, h1) == NTASI_KMD_EXTMEM_OK, "close the original");
    check(ntasi_kmd_extmem_get_info(&s, h1, NULL, NULL, NULL, NULL, NULL) ==
              NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "the original handle value is gone");
    check(ntasi_kmd_extmem_get_info(&s, h2, NULL, NULL, NULL, NULL, &refcount) ==
              NTASI_KMD_EXTMEM_OK,
          "the duplicate is STILL valid -- independently closeable handles");
    check(refcount == 1, "refcount dropped by exactly one");

    /* And the duplicate is still fully usable: importable, then closeable. */
    check(ntasi_kmd_extmem_import(&s, h2, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_OK,
          "import via the surviving duplicate");
    check(obj_id == 99, "correct object_id");
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_OK, "release");
    check(ntasi_kmd_extmem_close(&s, h2) == NTASI_KMD_EXTMEM_OK, "close the duplicate too");
}

/* --- Scenario 5: NT payload survives after ALL handles are closed, as
 * long as an import reference is still outstanding. --------------------- */

static void test_nt_import_outlives_handle(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, obj_id, tok;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 5,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h) == NTASI_KMD_EXTMEM_OK,
          "export");
    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_OK,
          "import");
    check(ntasi_kmd_extmem_close(&s, h) == NTASI_KMD_EXTMEM_OK,
          "close the handle right after importing (the DXVK idiom, "
          "dxvk_memory.cpp:391/dxvk_fence.cpp:223)");

    /* The payload is still alive purely via the import reference; a NEW
     * import cannot happen (the handle is gone), but the existing token can
     * still be released cleanly. */
    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "cannot import via an already-closed handle value");
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_OK,
          "the earlier import token is still valid and releasable");
}

/* --- Scenario 6: notify_object_destroyed() -- NT is a no-op, KMT is not - */

static void test_notify_object_destroyed_asymmetry(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h_nt, h_kmt, obj_id, tok;
    uint32_t refcount;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 11,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h_nt) == NTASI_KMD_EXTMEM_OK,
          "export NT");
    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 12,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT, &h_kmt) == NTASI_KMD_EXTMEM_OK,
          "export KMT");

    /* KMT with NO outstanding import: notify_object_destroyed() invalidates
     * it IMMEDIATELY (capabilities.adoc:589-595, "will therefore become
     * invalid when all Vulkan memory objects associated with it are
     * destroyed" -- here that's just the original source object). */
    ntasi_kmd_extmem_notify_object_destroyed(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 12);
    check(ntasi_kmd_extmem_get_info(&s, h_kmt, NULL, NULL, NULL, NULL, NULL) ==
              NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "KMT handle invalidated the instant its source is destroyed (no importer holding it)");

    /* NT: notify_object_destroyed() is a documented no-op regardless of
     * import state -- "Destroying the memory object will not destroy the
     * handle or the handle's reference to the underlying memory resource"
     * (VK_KHR_external_memory_win32.adoc Issue 1). */
    ntasi_kmd_extmem_notify_object_destroyed(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 11);
    check(ntasi_kmd_extmem_get_info(&s, h_nt, NULL, NULL, NULL, NULL, &refcount) ==
              NTASI_KMD_EXTMEM_OK,
          "NT handle survives its source object's destruction");
    check(refcount == 1, "NT refcount untouched by notify_object_destroyed()");

    check(ntasi_kmd_extmem_import(&s, h_nt, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_OK,
          "NT handle is still importable after its source is destroyed");
    check(obj_id == 11, "import still returns the original object_id");
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_OK, "release");
    check(ntasi_kmd_extmem_close(&s, h_nt) == NTASI_KMD_EXTMEM_OK, "close cleanly at the end");
}

/* --- Scenario 7: KMT payload deferred invalidation via a live import --- */

static void test_kmt_deferred_invalidation(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, obj_id, tok;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_SEMAPHORE, 21,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT, &h) == NTASI_KMD_EXTMEM_OK,
          "export KMT semaphore");
    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_SEMAPHORE,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_OK,
          "import while the source is still alive");

    /* Source destroyed, but an importer still holds a local reference: the
     * KMT payload must survive ("all Vulkan [objects] associated with it"
     * includes the importer's). */
    ntasi_kmd_extmem_notify_object_destroyed(&s, NTASI_KMD_EXTMEM_KIND_SEMAPHORE, 21);
    check(ntasi_kmd_extmem_get_info(&s, h, NULL, NULL, NULL, NULL, NULL) == NTASI_KMD_EXTMEM_OK,
          "KMT payload survives source destruction while an import is outstanding");

    /* A SECOND notify (e.g. redundant GEM_CLOSE-equivalent) is a harmless
     * no-op -- source_alive was already false. */
    ntasi_kmd_extmem_notify_object_destroyed(&s, NTASI_KMD_EXTMEM_KIND_SEMAPHORE, 21);
    check(ntasi_kmd_extmem_get_info(&s, h, NULL, NULL, NULL, NULL, NULL) == NTASI_KMD_EXTMEM_OK,
          "redundant notify_object_destroyed() does not double-invalidate");

    /* Releasing the LAST import reference finally invalidates it. */
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_OK, "release the last import");
    check(ntasi_kmd_extmem_get_info(&s, h, NULL, NULL, NULL, NULL, NULL) ==
              NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "KMT payload invalidated the moment its last reference (the import) is released");
}

/* --- Scenario 8: abuse -- importing a closed handle -------------------- */

static void test_abuse_import_closed_handle(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, obj_id, tok;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 1,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h) == NTASI_KMD_EXTMEM_OK,
          "export");
    check(ntasi_kmd_extmem_close(&s, h) == NTASI_KMD_EXTMEM_OK, "close (only reference, payload freed)");
    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "importing an already-closed handle is rejected");
}

/* --- Scenario 9: abuse -- importing with the wrong kind ----------------- */

static void test_abuse_import_wrong_kind(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, obj_id, tok;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 1,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h) == NTASI_KMD_EXTMEM_OK,
          "export MEMORY");
    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_SEMAPHORE,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_ERR_WRONG_KIND,
          "importing a MEMORY payload while requesting SEMAPHORE is rejected");

    /* The rejected import must not have consumed a table slot / mutated
     * refcounts -- confirm the handle is still cleanly usable afterward. */
    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_OK,
          "the correctly-kinded import still succeeds afterward");
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_OK, "release");
    check(ntasi_kmd_extmem_close(&s, h) == NTASI_KMD_EXTMEM_OK, "close");
}

/* --- Scenario 10: abuse -- double close ---------------------------------- */

static void test_abuse_double_close(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 1,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h) == NTASI_KMD_EXTMEM_OK,
          "export");
    check(ntasi_kmd_extmem_close(&s, h) == NTASI_KMD_EXTMEM_OK, "first close succeeds");
    check(ntasi_kmd_extmem_close(&s, h) == NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "second close on the same handle value is rejected, not a silent no-op");
}

/* --- Scenario 11: abuse -- refcount underflow (double import_release) -- */

static void test_abuse_refcount_underflow(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, obj_id, tok;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 1,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h) == NTASI_KMD_EXTMEM_OK,
          "export");
    check(ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_OK,
          "import");
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_OK,
          "first release succeeds");
    check(ntasi_kmd_extmem_import_release(&s, tok) == NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "second release of the same token is rejected -- refuses to underflow "
          "the payload's unsigned import_refs counter rather than wrapping silently");

    /* The handle's own reference is untouched by any of this. */
    check(ntasi_kmd_extmem_close(&s, h) == NTASI_KMD_EXTMEM_OK,
          "the handle itself is still cleanly closeable");
}

/* --- Scenario 12: abuse -- exhausting the payload table ----------------- */

static void test_abuse_exhaust_payloads(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h;
    uint32_t created = 0;
    int rc;

    ntasi_kmd_extmem_store_init(&s);

    /* Distinct object_id per call so every export() mints a NEW payload
     * (same object_id would hit the ALREADY_EXPORTED path instead). */
    do {
        rc = ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, created,
                                      NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h);
        if (rc == NTASI_KMD_EXTMEM_OK)
            created++;
    } while (rc == NTASI_KMD_EXTMEM_OK);

    check(rc == NTASI_KMD_EXTMEM_ERR_NO_SPACE, "payload table exhaustion reported, not dropped");
    check(created == NTASI_KMD_EXTMEM_MAX_PAYLOADS, "exactly MAX_PAYLOADS payloads fit");
}

/* --- Scenario 13: abuse -- exhausting the handle table via duplicate() - */

static void test_abuse_exhaust_handles(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, dup;
    uint32_t created = 0;
    int rc;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 1,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h) == NTASI_KMD_EXTMEM_OK,
          "export the one payload every duplicate will share");

    do {
        rc = ntasi_kmd_extmem_duplicate(&s, h, &dup);
        if (rc == NTASI_KMD_EXTMEM_OK)
            created++;
    } while (rc == NTASI_KMD_EXTMEM_OK);

    check(rc == NTASI_KMD_EXTMEM_ERR_NO_SPACE, "handle table exhaustion reported, not dropped");
    /* MAX_HANDLES total rows, minus the one row export() itself already used. */
    check(created == NTASI_KMD_EXTMEM_MAX_HANDLES - 1, "exactly the remaining rows fit");
}

/* --- Scenario 14: abuse -- exhausting the import table ------------------ */

static void test_abuse_exhaust_imports(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, obj_id, tok;
    uint32_t created = 0;
    int rc;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 1,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h) == NTASI_KMD_EXTMEM_OK,
          "export");

    do {
        rc = ntasi_kmd_extmem_import(&s, h, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                      NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id, &tok);
        if (rc == NTASI_KMD_EXTMEM_OK)
            created++;
    } while (rc == NTASI_KMD_EXTMEM_OK);

    check(rc == NTASI_KMD_EXTMEM_ERR_NO_SPACE, "import table exhaustion reported, not dropped");
    check(created == NTASI_KMD_EXTMEM_MAX_IMPORTS, "exactly MAX_IMPORTS imports fit");
}

/* --- Scenario 15: NT re-export while live is rejected -------------------- */

static void test_abuse_nt_already_exported(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h1, h2;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 4,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h1) == NTASI_KMD_EXTMEM_OK,
          "first NT export");
    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 4,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h2) ==
              NTASI_KMD_EXTMEM_ERR_ALREADY_EXPORTED,
          "re-exporting the same (kind,object_id,vk_handle_type) as NT while live is "
          "rejected (VUID-VkMemoryGetWin32HandleInfoKHR-handleType-00663)");

    /* Once closed, exporting again is legal and mints an independent
     * payload. */
    check(ntasi_kmd_extmem_close(&s, h1) == NTASI_KMD_EXTMEM_OK, "close the first export");
    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 4,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &h2) == NTASI_KMD_EXTMEM_OK,
          "re-export after the prior one is closed succeeds");

    /* A DIFFERENT vk_handle_type for the SAME object_id is a distinct
     * payload and is never blocked by the NT-liveness check above (a real
     * resource can simultaneously back an OPAQUE_WIN32 export for one
     * consumer and an OPAQUE_WIN32_KMT export for another). */
    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 4,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT,
                                   &h1) == NTASI_KMD_EXTMEM_OK,
          "a different vk_handle_type for the same object_id is independent");
}

/* --- Scenario 16: handle_class_of() pure classifier ---------------------- */

static void test_handle_class_of(void)
{
    check(ntasi_kmd_extmem_handle_class_of(NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32) ==
              NTASI_KMD_EXTMEM_CLASS_NT,
          "OPAQUE_WIN32 -> NT");
    check(ntasi_kmd_extmem_handle_class_of(NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32_KMT) ==
              NTASI_KMD_EXTMEM_CLASS_KMT,
          "OPAQUE_WIN32_KMT -> KMT");
    check(ntasi_kmd_extmem_handle_class_of(NTASI_KMD_EXTMEM_VK_D3D12_FENCE) ==
              NTASI_KMD_EXTMEM_CLASS_NT,
          "D3D12_FENCE -> NT");
}

/* --- Scenario 17: structural/argument errors ----------------------------- */

static void test_structural_errors(void)
{
    struct ntasi_kmd_extmem_store s;
    uint32_t h, dummy, obj_id, tok;

    ntasi_kmd_extmem_store_init(&s);

    check(ntasi_kmd_extmem_export(NULL, NTASI_KMD_EXTMEM_KIND_MEMORY, 1,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32,
                                   &h) == NTASI_KMD_EXTMEM_ERR_ARGUMENT,
          "NULL store rejected");
    check(ntasi_kmd_extmem_export(&s, (enum ntasi_kmd_extmem_kind)99, 1,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32,
                                   &h) == NTASI_KMD_EXTMEM_ERR_ARGUMENT,
          "bad kind rejected");
    check(ntasi_kmd_extmem_export(&s, NTASI_KMD_EXTMEM_KIND_MEMORY, 1,
                                   (enum ntasi_kmd_extmem_vk_handle_type)99,
                                   &h) == NTASI_KMD_EXTMEM_ERR_ARGUMENT,
          "bad vk_handle_type rejected");

    check(ntasi_kmd_extmem_close(&s, 0) == NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "handle 0 is never valid (matches this project's 1-based handle convention)");
    check(ntasi_kmd_extmem_close(&s, NTASI_KMD_EXTMEM_MAX_HANDLES + 1000) ==
              NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "out-of-range handle value rejected, not read out of bounds");

    check(ntasi_kmd_extmem_import(&s, 12345, NTASI_KMD_EXTMEM_KIND_MEMORY,
                                   NTASI_KMD_EXTMEM_VK_OPAQUE_WIN32, &obj_id,
                                   &tok) == NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "importing a never-issued handle value is rejected");

    check(ntasi_kmd_extmem_import_release(&s, 0) == NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "import token 0 is never valid");

    check(ntasi_kmd_extmem_get_info(&s, 1, NULL, NULL, NULL, NULL, NULL) ==
              NTASI_KMD_EXTMEM_ERR_NOT_FOUND,
          "get_info on a never-issued handle value is rejected");

    (void)dummy;
}

int main(void)
{
    test_nt_memory_basic_lifecycle();
    test_kmt_memory_asymmetry();
    test_d3d12_fence_semaphore();
    test_nt_duplicate_independence();
    test_nt_import_outlives_handle();
    test_notify_object_destroyed_asymmetry();
    test_kmt_deferred_invalidation();
    test_abuse_import_closed_handle();
    test_abuse_import_wrong_kind();
    test_abuse_double_close();
    test_abuse_refcount_underflow();
    test_abuse_exhaust_payloads();
    test_abuse_exhaust_handles();
    test_abuse_exhaust_imports();
    test_abuse_nt_already_exported();
    test_handle_class_of();
    test_structural_errors();
    printf("kmd-extmem: Win32 external memory/semaphore NT-vs-KMT handle-table "
           "contract + abuse cases passed\n");
    return 0;
}
