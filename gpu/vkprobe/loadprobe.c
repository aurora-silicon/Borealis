/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * loadprobe -- find out WHICH STAGE of loading a DLL fails, not just that it
 * failed.
 *
 * WHY. On 2026-08-06 the Honeykrisp ICD failed with
 *   Failed to open dynamic library "...vulkan_asahi.dll" with error 998
 * ERROR_NOACCESS (998) from LoadLibrary is ambiguous in the worst way: it is
 * raised for a malformed image, for a base-relocation that lands outside the
 * image, for a static-TLS block that cannot be extended into every existing
 * thread, and for an access violation raised inside DllMain or a TLS
 * callback. Those have completely different fixes, and the loader's own
 * message distinguishes none of them.
 *
 * Static analysis on the build host had already cleared the image itself
 * (gpu/honeykrisp-port/verify-pe-loadable.py: sections, data directories,
 * every relocation target, the TLS directory), so the remaining candidates
 * are all runtime. This trisects them by loading the same file three times
 * with progressively more of the loader's work enabled:
 *
 *   1. LOAD_LIBRARY_AS_IMAGE_RESOURCE -- maps the image, no relocations, no
 *      imports, no TLS, no DllMain. Failure here means the FILE or its
 *      headers are the problem (or it is not a valid image at all).
 *
 *   2. DONT_RESOLVE_DLL_REFERENCES -- maps and RELOCATES, but binds no
 *      imports, allocates no static TLS and runs no DllMain. Success at 1 and
 *      failure here indicts base relocations.
 *
 *   3. plain LoadLibraryEx -- the real thing: imports bound, static TLS allocated
 *      for every thread, DllMain and TLS callbacks run. Success at 2 and
 *      failure here indicts static TLS or initialization code, NOT the image.
 *
 * A missing dependency shows up as ERROR_MOD_NOT_FOUND (126) at stage 3 and
 * is reported as such, so "the DLL is fine but something it needs is absent"
 * cannot be mistaken for "the DLL is broken".
 *
 *   loadprobe-arm64.exe C:\NTASI\vulkan\bin\vulkan_asahi.dll
 *
 * Exit code 0 if the full load succeeded, 1 otherwise.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>

#ifndef LOAD_LIBRARY_AS_IMAGE_RESOURCE
#define LOAD_LIBRARY_AS_IMAGE_RESOURCE 0x00000020
#endif

static const char *
error_name(DWORD e)
{
   switch (e) {
   case 0:     return "SUCCESS";
   case 5:     return "ERROR_ACCESS_DENIED -- ACL or execution policy, not the image";
   case 8:     return "ERROR_NOT_ENOUGH_MEMORY";
   case 87:    return "ERROR_INVALID_PARAMETER -- loader rejected the path form";
   case 126:   return "ERROR_MOD_NOT_FOUND -- a DEPENDENCY is missing, not this DLL";
   case 127:   return "ERROR_PROC_NOT_FOUND -- an import symbol is missing";
   case 193:   return "ERROR_BAD_EXE_FORMAT -- wrong machine type or malformed image";
   case 998:   return "ERROR_NOACCESS -- relocation, static TLS, or a fault in DllMain";
   case 1114:  return "ERROR_DLL_INIT_FAILED -- DllMain returned FALSE or threw";
   case 1455:  return "ERROR_COMMITMENT_LIMIT -- out of commit charge";
   default:    return "(see winerror.h)";
   }
}

static int
attempt(const char *path, DWORD flags, const char *label, int *ok)
{
   SetLastError(0);
   HMODULE h = LoadLibraryExA(path, NULL, flags);
   DWORD err = h ? 0 : GetLastError();

   printf("  %-34s %-8s  error=%lu  %s\n", label, h ? "LOADED" : "FAILED",
          (unsigned long)err, error_name(err));
   *ok = h != NULL;

   /* An image-resource mapping is freed with FreeLibrary too, but the handle
    * has its low bits tagged; FreeLibrary handles that correctly. */
   if (h)
      FreeLibrary(h);
   return h != NULL;
}

int
main(int argc, char **argv)
{
   if (argc < 2) {
      printf("usage: loadprobe <path-to-dll>\n");
      return 2;
   }

   const char *path = argv[1];
   printf("loadprobe: %s\n", path);

   /* Report the file's basic reachability first: "the loader could not even
    * see it" is a different finding from any load-stage failure. */
   {
      WIN32_FILE_ATTRIBUTE_DATA fad;
      if (GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
         unsigned long long size =
            ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
         printf("  file present, %llu bytes\n", size);
      } else {
         printf("  file NOT reachable: error=%lu %s\n",
                (unsigned long)GetLastError(), error_name(GetLastError()));
         return 1;
      }
   }

   int stage1 = 0, stage2 = 0, stage3 = 0;
   attempt(path, LOAD_LIBRARY_AS_IMAGE_RESOURCE, "1 map only (no reloc/init)", &stage1);
   attempt(path, DONT_RESOLVE_DLL_REFERENCES, "2 map + relocate (no init)", &stage2);
   attempt(path, 0, "3 full load (imports+TLS+init)", &stage3);

   printf("\nverdict: ");
   if (stage3)
      printf("the DLL loads fully. The load failure is not reproducible here.\n");
   else if (!stage1)
      printf("the IMAGE or FILE is rejected before any relocation. Rebuild it;"
             " check machine type and section table.\n");
   else if (!stage2)
      printf("mapping is fine but RELOCATION fails. Suspect the base"
             " relocation table.\n");
   else
      printf("the image maps and relocates cleanly; only the FULL load fails."
             " This is static TLS, a missing dependency, or a fault in"
             " DllMain/TLS callbacks -- NOT a malformed image. Check the"
             " stage-3 error code above.\n");

   return stage3 ? 0 : 1;
}
