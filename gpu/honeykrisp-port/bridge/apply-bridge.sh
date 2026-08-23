#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Overlay the runtime-device bridge onto a LOCAL, already-patched Honeykrisp
# Mesa checkout (0004-0072 applied), WITHOUT adding anything to
# gpu/honeykrisp-port/patches/. Per the user's directive, the bridge lives in
# this bridge/ directory and is overlaid onto a working tree.
#
# usage: apply-bridge.sh /path/to/patched-mesa-tree
#
# After this, build the ICD from that tree the usual way (meson/ninja against
# the same cross-file and args gpu/honeykrisp-port/build-windows.sh uses), then
# set HONEYKRISP_RT_DEVICE=1 on the guest to select the bridge at open time.
# Default (env unset) is the unchanged D3DKMTCreateDevice path.

set -euo pipefail
here=${0:A:h}
mesa=${1:?usage: apply-bridge.sh /path/to/patched-mesa-tree}
lib=$mesa/src/asahi/lib

[[ -f $lib/agx_device_d3dkmt.c ]] || {
   print -u2 "not a patched Honeykrisp tree (no $lib/agx_device_d3dkmt.c);"
   print -u2 "apply patches 0004-0072 first"
   exit 2
}

# 1. Bridge sources (Windows half + portable core + shared VA arena).
cp "$here/agx_d3dkmt_bridge.c" "$here/agx_d3dkmt_bridge.h" \
   "$here/agxw_bridge_ddi.h" \
   "$here/agxw_bridge_core.c" "$here/agxw_bridge_core.h" \
   "$here/agx_bridge_vma.c" "$here/agx_bridge_vma.h" \
   "$here/agx_bridge_vma_core.c" "$here/agx_bridge_vma_core.h" "$lib/"

# 2. Winsys open/close-device hook (idempotent: skip if already applied).
if grep -q agx_d3dkmt_bridge_install "$lib/agx_device_d3dkmt.c"; then
   print "device open/close hook already present, skipping patch"
else
   patch -p1 -d "$mesa" < "$here/agx_device_d3dkmt.bridge.diff"
fi

# 2a2. REQUIRED: winsys hardening + degraded-create tolerance. Two hunks:
# (1) d3dkmt_adopt_allocation NULL-bo guard (0.1.340 LogonUI AV follow-up);
# (2) d3dkmt_create_allocation accepts the RESOURCELESS record shape the
#     bridge's export degrade produces in bridge mode (an exportable
#     vkAllocateMemory with no Triton handoff pending is created plain and
#     VM-private; exports fail cleanly at bo_export). The degrade itself
#     lives in agx_d3dkmt_bridge.c -- a whole file, no drift -- which is why
#     the hk-level degrade overlay was retired (0.1.341: it starved the
#     resource handoff, 67/67 shared textures refused).
# Generated against the post-overlay tree, so it applies AFTER
# agx_device_d3dkmt.bridge.diff above; fail-hard like the other functional
# overlays.
if grep -q "adopt-null-bo" "$lib/agx_device_d3dkmt.c"; then
   print "agx_device_d3dkmt.c adopt hardening already present, skipping patch"
else
   patch -p1 -d "$mesa" < "$here/agx_adopt_hardening.bridge.diff"
fi

# 2b. Shared-VM VA delegation in the core allocator (agx_va.c) and the join at
# device open + leave at device close (agx_device.c). Self-gated by
# __has_include, so these are inert until the bridge sources above exist.
if grep -q HK_HAVE_BRIDGE_VMA "$lib/agx_va.c"; then
   print "agx_va.c VMA delegation already present, skipping patch"
else
   patch -p1 -d "$mesa" < "$here/agx_va.bridge.diff"
fi
if grep -q HK_HAVE_BRIDGE_VMA "$lib/agx_device.c"; then
   print "agx_device.c VMA join already present, skipping patch"
else
   patch -p1 -d "$mesa" < "$here/agx_device.bridge.diff"
fi

# 2b2. REQUIRED: hk runtime-resource consumer. DXVK (dxvk-port 0007) marks the
# compositor's runtime-owned image with a private pNext (sType 0x7ff84159) and
# deliberately NO Win32 export info; without this, hk allocates it plain, it
# never carries CreateResource, and Triton's published resource scope is never
# claimed -- the whole runtime-resource handoff is dead (measured 0.1.341:
# claimed=0, EXPORT-DEGRADED=0, REFUSED=0). This routes it through the
# OPAQUE_WIN32 resource-owned create (bridge-gated by agx_bridge_vma_registered)
# so the bridge handoff claims it. Functional -> fail-hard; it also owns the
# HK_HAVE_BRIDGE_HOOKS include block the optional breadcrumbs below depend on,
# so it MUST apply before 2c.
if grep -q "HK RUNTIME-RESOURCE routing" "$mesa/src/asahi/vulkan/hk_device_memory.c"; then
   print "hk runtime-resource consumer already present, skipping patch"
else
   patch -p1 -d "$mesa" < "$here/hk_runtime_resource.bridge.diff"
fi

# 2b3. REQUIRED: Win32-export capability suppression. In bridge mode a callback
# allocation can never mint an hGlobalShare/NT handle, so DXVK's speculative
# export-mode shared IMAGES take the unsatisfiable Vulkan export path:
# canShareImage() -> VkExportMemoryAllocateInfo -> the fork's eager
# vkGetMemoryWin32HandleKHR redemption -> image storage fails outright (measured
# 0.1.34x: 8x "Failed to get shared handle for memory" + 8x "Failed to allocate
# image storage", with EXPORT-DEGRADED=0, i.e. the bridge-side degrade never
# saw them). Advertising OPAQUE_WIN32/KMT as IMPORT-ONLY in bridge mode makes
# canShareImage() return false, so DXVK never chains the export struct and the
# image is created as a plain local allocation (which succeeds); the eager
# redemption then returns VK_ERROR_INVALID_EXTERNAL_HANDLE, a harmless warn.
# This is a capability-query change (it stops DXVK REQUESTING the export), NOT
# the retired hk-level allocator degrade (2a2) that starved the handoff -- the
# runtime-resource handoff routes on a private pNext and never consults these
# caps, so it is untouched. Self-gated by __has_include; patches hk_image.c,
# which no other overlay touches (no drift/order dependency). Functional ->
# fail-hard.
if grep -q "HK_HAVE_BRIDGE_EXPORT_SUPPRESS" "$mesa/src/asahi/vulkan/hk_image.c"; then
   print "hk win32 export suppression already present, skipping patch"
else
   patch -p1 -d "$mesa" < "$here/hk_win32_export_suppress.bridge.diff"
fi

# 2b3b. Export-refusal breadcrumb (restored; was uncommitted working-copy work
# and got clobbered by a `git checkout --` on patch 0035 -- keep it HERE as an
# anchor overlay so it survives the next revert). Four different faults collapse
# into one VK_ERROR_INVALID_EXTERNAL_HANDLE and one DXVK "Failed to get shared
# handle" line, which is exactly how the black desktop kept getting blamed on
# whichever was most recently suspected. Name the failing condition, its values,
# and the bo size so a refusal can be correlated back to its HK ALLOC line.
# Diagnostic only -> never fatal.
if grep -q "bo_export_external REFUSED" "$mesa/src/asahi/lib/agx_device_d3dkmt.c"; then
   print "bo_export refusal log already present, skipping"
else
   python3 - "$mesa/src/asahi/lib/agx_device_d3dkmt.c" <<'PYEOF'
import sys
path = sys.argv[1]
text = open(path).read()
anchor = "       record.external_type != external_type || record.resource == 0) {\n"
block = """      {
         extern void agx_bridge_valog(const char *fmt, ...);
         agx_bridge_valog(
            "bo_export_external REFUSED found=%d record.allocation=0x%llx "
            "bo.uapi=0x%llx record.external_type=%d want_external_type=%d "
            "record.resource=0x%llx bo.size=%llu",
            found ? 1 : 0,
            (unsigned long long)record.allocation,
            (unsigned long long)bo->uapi_handle,
            (int)record.external_type, (int)external_type,
            (unsigned long long)record.resource,
            (unsigned long long)bo->size);
      }
"""
if anchor in text:
    open(path, "w").write(text.replace(anchor, anchor + block, 1))
    print("bo_export refusal log inserted")
else:
    sys.stderr.write("WARNING: bo_export refusal anchor not found; skipping\n")
PYEOF
fi

# 2b4. Allocation-time breadcrumb: log the handle types the runtime asked for.
# bo_export_external can only mint a share for a record whose external_type
# matches, so an export refused with record.external_type=0 was decided at
# ALLOCATION, not at export.  Inserted by ANCHOR, not by a context diff: several
# later patches also touch hk_device_memory.c, so a generated .diff goes stale
# every time one of them moves a line.  Diagnostic only -> never fatal.
if grep -q "HK ALLOC handle_types" "$mesa/src/asahi/vulkan/hk_device_memory.c"; then
   print "hk alloc external log already present, skipping"
else
   python3 - "$mesa/src/asahi/vulkan/hk_device_memory.c" <<'PYEOF'
import sys
path = sys.argv[1]
text = open(path).read()
anchor = "      hk_d3dkmt_external_type(handle_types);\n"
block = """   {
      extern void agx_bridge_valog(const char *fmt, ...);
      static unsigned hk_alloc_ext_logged;
      if (hk_alloc_ext_logged < 16u) {
         hk_alloc_ext_logged++;
         agx_bridge_valog(
            "HK ALLOC handle_types=0x%x win32_type=%d export=%d fd=%d "
            "win32import=%d size=%llu",
            (unsigned)handle_types, (int)win32_type,
            export_info != NULL ? 1 : 0, fd_info != NULL ? 1 : 0,
            win32_info != NULL ? 1 : 0,
            (unsigned long long)pAllocateInfo->allocationSize);
      }
   }
"""
if anchor in text:
    open(path, "w").write(text.replace(anchor, anchor + block, 1))
    print("hk alloc external log inserted")
else:
    sys.stderr.write("WARNING: hk alloc anchor not found; skipping\n")
PYEOF
fi

# 2c. vkAllocateMemory failure breadcrumbs (hk_AllocateMemory names every
# early-return path in honeykrisp-va.log). Optional; depends on 2b2 having
# added HK_HAVE_BRIDGE_HOOKS, and is generated against the post-2b2 shape.
if grep -q hk_alloc_faillog "$mesa/src/asahi/vulkan/hk_device_memory.c"; then
   print "hk_device_memory.c faillog already present, skipping patch"
else
   # OPTIONAL DIAGNOSTIC OVERLAY -- must never break the build.
   # These are hk-layer allocation-failure breadcrumbs, not functional code, and
   # the diff is generated against a specific patched-tree shape. When the
   # underlying patch series moves, hunks drift and `patch` fails; on 2026-08-15
   # 2 of 11 hunks rejected because the base no longer contained the
   # `win32_type != ... || runtime_resource` branch. Losing breadcrumbs is a
   # nuisance; losing the ICD build is a stopped hardware loop. So: dry-run
   # first, apply only if it applies CLEANLY, and otherwise carry on loudly
   # without it. The load-bearing counter for the same question lives in
   # agx_d3dkmt_bridge.c (`refused_no_handoff=` in BO SUMMARY), which is a whole
   # file and never drifts.
   if patch -p1 --dry-run --silent -d "$mesa" < "$here/hk_device_memory.bridge.diff" >/dev/null 2>&1; then
      patch -p1 -d "$mesa" < "$here/hk_device_memory.bridge.diff"
   else
      print -u2 "WARNING: hk_device_memory.bridge.diff does not apply to this tree;"
      print -u2 "         building WITHOUT hk-layer alloc breadcrumbs (bridge-side"
      print -u2 "         refused_no_handoff counters are unaffected)."
   fi
fi

# 2d. The heap-full gate, made to say so.
#
# hk_AllocateMemory refuses on `p_atomic_read(&heap->used) > heap->size`
# BEFORE looking at the request, so a 16 KiB allocation fails exactly like a
# 24 MiB one and DXVK reports only "Memory allocation failed" with its OWN
# accounting (which disagrees: measured DXVK "Allocated 100 / Budget 384"
# while this gate was refusing). Nothing else in the stack can see hk's
# counter, and the allocation never reaches the bridge or the KMD, so this is
# the only place the truth exists.
#
# Deliberately a programmatic edit rather than a hunk in
# hk_device_memory.bridge.diff: that diff is generated against a specific
# patched-tree shape, has been silently unapplied since it went malformed, and
# losing the breadcrumb is exactly how this cost a hardware cycle.
if grep -q "HK ALLOC FAIL reason=heap-full" "$mesa/src/asahi/vulkan/hk_device_memory.c"; then
   print "hk_device_memory.c alloc breadcrumbs already present, skipping"
else
   python3 - "$mesa/src/asahi/vulkan/hk_device_memory.c" <<'PYEOF'
import io, sys
p = sys.argv[1]
s = io.open(p, encoding='utf-8').read()
gate = """   if (p_atomic_read(&heap->used) > heap->size)
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
"""
if s.count(gate) != 1:
    sys.stderr.write("heap-full gate not found (%d); skipping breadcrumb\n" % s.count(gate))
    sys.exit(0)
new = """   if (p_atomic_read(&heap->used) > heap->size) {
#if defined(__has_include)
#if __has_include("asahi/lib/agx_bridge_vma.h")
      {
         static unsigned hk_heap_full_logged;
         if (hk_heap_full_logged < 16u) {
            hk_heap_full_logged++;
            agx_bridge_valog(
               "HK ALLOC FAIL reason=heap-full size=%llu typeIndex=%u "
               "heapIndex=%u heap=%llu/%llu",
               (unsigned long long)pAllocateInfo->allocationSize,
               pAllocateInfo->memoryTypeIndex, type->heapIndex,
               (unsigned long long)p_atomic_read(&heap->used),
               (unsigned long long)heap->size);
         }
      }
#endif
#endif
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
"""
s = s.replace(gate, new, 1)

# The post-add heap check silently frees what it just made; without this the
# refusal is invisible to the bridge, the KMD and DXVK alike.
post = """   uint64_t heap_used = p_atomic_add_return(&heap->used, mem->bo->size);
   if (heap_used > heap->size) {
"""
post_new = """   uint64_t heap_used = p_atomic_add_return(&heap->used, mem->bo->size);
   if (heap_used > heap->size) {
#if defined(__has_include)
#if __has_include("asahi/lib/agx_bridge_vma.h")
      {
         static unsigned hk_post_full_logged;
         if (hk_post_full_logged < 16u) {
            hk_post_full_logged++;
            agx_bridge_valog(
               "HK ALLOC FAIL reason=post-add size=%llu bo_size=%llu "
               "typeIndex=%u heap=%llu/%llu",
               (unsigned long long)pAllocateInfo->allocationSize,
               (unsigned long long)mem->bo->size,
               pAllocateInfo->memoryTypeIndex,
               (unsigned long long)heap_used,
               (unsigned long long)heap->size);
         }
      }
#endif
#endif
"""
if s.count(post) == 1:
    s = s.replace(post, post_new, 1)
else:
    sys.stderr.write("post-add breadcrumb site not found (%d)\n" % s.count(post))

io.open(p, 'w', encoding='utf-8').write(s)
sys.stderr.write("alloc breadcrumbs injected\n")
PYEOF
fi

# 3. meson source list (idempotent, including upgrades of an older overlay).
if grep -q "agx_bridge_vma_core.c" "$lib/meson.build"; then
   print "meson.build already lists the bridge, skipping"
else
   python3 - "$lib/meson.build" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
if "    'agx_d3dkmt_bridge.c',\n" in s:
    anchor = "    'agx_bridge_vma.h',\n  )"
    add = ("    'agx_bridge_vma.h',\n"
           "    'agx_bridge_vma_core.c',\n"
           "    'agx_bridge_vma_core.h',\n  )")
else:
    anchor = "    'agx_sync_d3dkmt.c',\n  )"
    add = ("    'agx_sync_d3dkmt.c',\n"
           "    'agx_d3dkmt_bridge.c',\n"
           "    'agx_d3dkmt_bridge.h',\n"
           "    'agxw_bridge_ddi.h',\n"
           "    'agxw_bridge_core.c',\n"
           "    'agxw_bridge_core.h',\n"
           "    'agx_bridge_vma.c',\n"
           "    'agx_bridge_vma.h',\n"
           "    'agx_bridge_vma_core.c',\n"
           "    'agx_bridge_vma_core.h',\n  )")
assert anchor in s, "d3dkmt source list anchor not found in meson.build"
open(p, "w").write(s.replace(anchor, add, 1))
print("meson.build: bridge sources added")
PY
fi

print "runtime-device bridge overlaid onto $mesa"

# D3DKMT failure logging: names the NTSTATUS of the first failing sync/submit
# call, which is what marks the winsys device_lost.  Done as an in-place
# insertion rather than a diff: this file is generated by the patch series, so
# a context diff against it is brittle.  Diagnostic only.
if rg -Fq "agx_d3dkmt_fail: NTSTATUS" "$mesa/src/asahi/lib/agx_device_d3dkmt.c"; then
   print "agx_d3dkmt_fail logging already present, skipping"
else
   python3 - "$mesa/src/asahi/lib/agx_device_d3dkmt.c" <<'PYEOF'
import io,sys
p=sys.argv[1]
s=io.open(p,encoding='utf-8').read()
anchor="""int\nagx_d3dkmt_fail(agx_kmt_status st)\n{\n"""
if s.count(anchor)!=1:
    sys.stderr.write("agx_d3dkmt_fail anchor not found (%d)\n" % s.count(anchor))
    sys.exit(0)
log = """#if AGX_GPU_DIAG >= 2\n   extern IMAGE_DOS_HEADER __ImageBase;\n   /* BRIDGE DIAGNOSTIC: name every D3DKMT failure with its raw NTSTATUS.
    * Every sync/submit failure funnels through here and the first one marks
    * the winsys device_lost, after which every sync op returns EIO and DXVK
    * reports only "waitForIdle: Operation failed" / "Failed to create a DXGI
    * factory" -- naming neither the call nor the status. */
   {
      char aurora_line[160];
      int aurora_len = _snprintf_s(aurora_line, sizeof(aurora_line), _TRUNCATE,
                                   "agx_d3dkmt_fail: NTSTATUS=0x%08x rva=0x%08llx\\n",
                                   (unsigned)st,
                                   (unsigned long long)((char *)__builtin_return_address(0) -
                                                        (char *)&__ImageBase));
      if (aurora_len > 0) {
         HANDLE aurora_h = CreateFileA(
            "C:\\\\aurora\\\\logs\\\\agx_d3dkmt_fail.log", FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
         if (aurora_h != INVALID_HANDLE_VALUE) {
            DWORD aurora_written = 0;
            (void)WriteFile(aurora_h, aurora_line, (DWORD)aurora_len,
                            &aurora_written, NULL);
            CloseHandle(aurora_h);
         }
      }
   }
#endif
"""
s=s.replace(anchor, anchor+log, 1)
io.open(p,'w',encoding='utf-8').write(s)
print("inserted agx_d3dkmt_fail NTSTATUS logging")
PYEOF
fi

# device_lost latch logging: prints the winsys pointer each time a device is
# marked lost, so one boot separates "the same winsys is reused and stays
# poisoned" from "each new device starts clean but its runtime handle is
# already dead". Diagnostic only.
if rg -Fq "agx_d3dkmt_device_lost: ws=" "$mesa/src/asahi/lib/agx_d3dkmt_priv.h"; then
   print "device_lost logging already present, skipping"
else
   python3 - "$mesa/src/asahi/lib/agx_d3dkmt_priv.h" <<'PYEOF'
import io,sys
p=sys.argv[1]
s=io.open(p,encoding='utf-8').read()
anchor="""   simple_mtx_lock(&ws->lock);
   ws->device_lost = true;
   if (ctx != NULL)
      ctx->submit_failed = true;
   simple_mtx_unlock(&ws->lock);
"""
if s.count(anchor)!=1:
    sys.stderr.write("mark_device_lost anchor not found (%d)\n" % s.count(anchor))
    sys.exit(0)
log = """#if AGX_GPU_DIAG >= 2
   {
      char aurora_line[160];
      int aurora_len = _snprintf_s(aurora_line, sizeof(aurora_line), _TRUNCATE,
                                   "agx_d3dkmt_device_lost: ws=%p already=%d\\n",
                                   (void *)ws, (int)ws->device_lost);
      if (aurora_len > 0) {
         HANDLE aurora_h = CreateFileA(
            "C:\\\\aurora\\\\logs\\\\agx_d3dkmt_fail.log", FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
         if (aurora_h != INVALID_HANDLE_VALUE) {
            DWORD aurora_written = 0;
            (void)WriteFile(aurora_h, aurora_line, (DWORD)aurora_len,
                            &aurora_written, NULL);
            CloseHandle(aurora_h);
         }
      }
   }
#endif
"""
s=s.replace(anchor, log+anchor, 1)
io.open(p,'w',encoding='utf-8').write(s)
print("inserted device_lost latch logging")
PYEOF
fi
