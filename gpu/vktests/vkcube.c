/*
 * vkcube -- a spinning, shaded cube in a real Win32 window, through
 * VK_KHR_surface + VK_KHR_win32_surface + VK_KHR_swapchain.
 *
 * vkcompute proves the GPU executes and returns correct data. This proves the
 * other half: rasterisation and PRESENTATION. On this target presentation is
 * not the usual DXGI path -- the Honeykrisp Windows port sets
 * wsi_options.sw_device = true (patch 0013-win-gdi-wsi), because Honeykrisp
 * provides none of Mesa WSI's D3D12 resource/queue interop callbacks and
 * DCompositionCreateDevice fails in a headless session. Presentation therefore
 * goes through Mesa's Win32 GDI copy-present backend: the driver renders to an
 * image it can read back and blits it to the window HDC. Nothing in this
 * program depends on that choice -- it is written against plain WSI -- but it
 * is why the swapchain surface caps look like a software presenter, and why
 * this program does not assume MAILBOX or any particular image count.
 *
 * Design notes worth not rediscovering:
 *
 *  - NO VERTEX BUFFER. The cube's 8 corners and 36 indices live in the vertex
 *    shader and are selected by gl_VertexIndex; the only per-frame input is a
 *    mat4 push constant. A failure here therefore cannot be vertex plumbing.
 *
 *  - NO DEPTH BUFFER. A cube is convex, so back-face culling alone produces a
 *    correct image. That removes depth image creation, memory allocation and
 *    format selection from the critical path. See vkcube.vert for the winding
 *    argument (the projection's Y-negation and Vulkan's Y-down framebuffer
 *    cancel, so VK_FRONT_FACE_COUNTER_CLOCKWISE is correct).
 *
 *  - -mconsole, not -municode. This defines main(); -municode selects the GUI
 *    CRT startup object and the link fails with `undefined symbol: wWinMain`.
 *    A console window on double-click is a feature here, but it vanishes when
 *    the process exits, so EVERYTHING PRINTED IS ALSO WRITTEN TO A LOG FILE
 *    (%TEMP%\vkcube.log, or next to the exe if %TEMP% is unusable). A failure
 *    that is only visible for 200 ms is a failure nobody can report.
 *
 * Usage:
 *   vkcube-arm64.exe                     interactive; Esc or close to quit
 *   vkcube-arm64.exe --frames 120        render 120 frames, exit with a status
 *   vkcube-arm64.exe --probe-surface     print surface caps/formats/modes, exit
 *   vkcube-arm64.exe --offscreen --meta-clear
 *                                         isolate image clear/copy from raster
 *   --width N --height N                 initial window size (default 800x600)
 *   --cull back|front|none               override face culling
 *   --present-mode fifo|immediate|mailbox
 *   --timeout-ms N                       watchdog for --frames (default 30000)
 *   --linger-ms N                        keep offscreen BOs live for diagnostics
 *   --log PATH                           override the log file location
 *
 * Exit codes:
 *    0 ok
 *    2 vulkan-1.dll would not load
 *    3 a required entry point was missing
 *    4 vkCreateInstance failed, or the WSI instance extensions are absent
 *    5 physical-device enumeration failed, or zero devices
 *    6 window creation failed
 *    7 surface creation failed, or no queue family can present to it
 *    8 vkCreateDevice failed, or VK_KHR_swapchain is not supported
 *    9 swapchain / image view / framebuffer creation failed
 *   10 render pass, shader module or graphics pipeline creation failed
 *   11 command buffer recording or vkQueueSubmit failed
 *   12 vkAcquireNextImageKHR or vkQueuePresentKHR failed
 *   13 --frames requested but the loop ended early (window closed / lost)
 *   14 offscreen pixel validation failed
 *   20 watchdog fired -- the frame loop hung
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>

#include "vkmini.h"
#include "vkfault.h"
#include "vkcube_vert.h"   /* static const uint32_t vkcube_vert_spv[] */
#include "vkcube_frag.h"   /* static const uint32_t vkcube_frag_spv[] */

#define MAX_SWAP_IMAGES 8

/* ---- logging ----------------------------------------------------------- */
static FILE *g_log;

static void lg(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fputs(buf, stdout);
    fflush(stdout);
    if (g_log) { fputs(buf, g_log); fflush(g_log); }
}

static void open_log(const char *override_path)
{
    char path[MAX_PATH * 2];
    if (override_path) {
        snprintf(path, sizeof path, "%s", override_path);
    } else {
        char tmp[MAX_PATH];
        DWORD n = GetTempPathA(MAX_PATH, tmp);
        if (n > 0 && n < MAX_PATH) {
            snprintf(path, sizeof path, "%svkcube.log", tmp);
        } else {
            /* Fall back to next to the exe -- see the -mconsole note above:
             * if this program fails on a double-click, the log is the only
             * thing that survives. */
            char exe[MAX_PATH] = {0};
            GetModuleFileNameA(NULL, exe, MAX_PATH);
            char *slash = strrchr(exe, '\\');
            if (slash) slash[1] = '\0'; else exe[0] = '\0';
            snprintf(path, sizeof path, "%svkcube.log", exe);
        }
    }
    g_log = fopen(path, "w");
    printf("log: %s%s\n", path, g_log ? "" : "  (COULD NOT OPEN)");
    if (g_log) fprintf(g_log, "log: %s\n", path);
}

/* ---- timing / watchdog ------------------------------------------------- */
static LARGE_INTEGER g_freq;
static double now_ms(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)g_freq.QuadPart;
}

static DWORD g_watchdog_ms;
enum watchdog_stage {
    WD_STAGE_STARTUP = 0,
    WD_STAGE_MESSAGE_PUMP,
    WD_STAGE_WAIT_FENCE,
    WD_STAGE_ACQUIRE_IMAGE,
    WD_STAGE_RESET_FENCE,
    WD_STAGE_RECORD_COMMANDS,
    WD_STAGE_QUEUE_SUBMIT,
    WD_STAGE_QUEUE_PRESENT,
    WD_STAGE_FRAME_COMPLETE,
};
static volatile LONG g_watchdog_stage = WD_STAGE_STARTUP;
static volatile LONG g_watchdog_frame;
static const char *const g_watchdog_stage_names[] = {
    "startup", "message-pump", "vkWaitForFences",
    "vkAcquireNextImageKHR", "vkResetFences", "record-commands",
    "vkQueueSubmit", "vkQueuePresentKHR", "frame-complete",
};
static DWORD WINAPI watchdog(LPVOID p)
{
    LONG stage;
    LONG frame;

    (void)p;
    Sleep(g_watchdog_ms);
    stage = InterlockedCompareExchange(&g_watchdog_stage, 0, 0);
    frame = InterlockedCompareExchange(&g_watchdog_frame, 0, 0);
    if (stage < 0 || (size_t)stage >= ARRAYSIZE(g_watchdog_stage_names))
        stage = WD_STAGE_STARTUP;
    lg("\nFAIL: watchdog fired after %lu ms -- the frame loop is hung.\n"
       "      frame=%ld stage=%s\n",
       (unsigned long)g_watchdog_ms, (long)frame,
       g_watchdog_stage_names[stage]);
    ExitProcess(20);
    return 0;
}

/* ---- 4x4 column-major matrix math -------------------------------------- */
static void mat_mul(float *o, const float *a, const float *b)
{
    float t[16];
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) s += a[k * 4 + r] * b[c * 4 + k];
            t[c * 4 + r] = s;
        }
    memcpy(o, t, sizeof t);
}

/* Vulkan convention: depth 0..1, and Y negated because Vulkan's framebuffer
 * origin is top-left. That negation is what makes CCW-outside geometry come
 * out front-facing under VK_FRONT_FACE_COUNTER_CLOCKWISE -- see vkcube.vert. */
static void mat_perspective(float *m, float fovy, float aspect, float zn, float zf)
{
    float f = 1.0f / tanf(fovy * 0.5f);
    memset(m, 0, 16 * sizeof(float));
    m[0]  = f / aspect;
    m[5]  = -f;
    m[10] = zf / (zn - zf);
    m[11] = -1.0f;
    m[14] = (zn * zf) / (zn - zf);
}

static void mat_lookat(float *m, const float e[3], const float c[3], const float u[3])
{
    float f[3] = { c[0] - e[0], c[1] - e[1], c[2] - e[2] };
    float fl = sqrtf(f[0]*f[0] + f[1]*f[1] + f[2]*f[2]);
    f[0] /= fl; f[1] /= fl; f[2] /= fl;
    float s[3] = { f[1]*u[2] - f[2]*u[1], f[2]*u[0] - f[0]*u[2], f[0]*u[1] - f[1]*u[0] };
    float sl = sqrtf(s[0]*s[0] + s[1]*s[1] + s[2]*s[2]);
    s[0] /= sl; s[1] /= sl; s[2] /= sl;
    float v[3] = { s[1]*f[2] - s[2]*f[1], s[2]*f[0] - s[0]*f[2], s[0]*f[1] - s[1]*f[0] };
    memset(m, 0, 16 * sizeof(float));
    m[0] = s[0]; m[4] = s[1]; m[8]  = s[2];
    m[1] = v[0]; m[5] = v[1]; m[9]  = v[2];
    m[2] = -f[0]; m[6] = -f[1]; m[10] = -f[2];
    m[12] = -(s[0]*e[0] + s[1]*e[1] + s[2]*e[2]);
    m[13] = -(v[0]*e[0] + v[1]*e[1] + v[2]*e[2]);
    m[14] =  (f[0]*e[0] + f[1]*e[1] + f[2]*e[2]);
    m[15] = 1.0f;
}

static void mat_rot_y(float *m, float a)
{
    float s = sinf(a), c = cosf(a);
    memset(m, 0, 16 * sizeof(float));
    m[0] = c; m[8] = s; m[2] = -s; m[10] = c; m[5] = 1.0f; m[15] = 1.0f;
}

static void mat_rot_x(float *m, float a)
{
    float s = sinf(a), c = cosf(a);
    memset(m, 0, 16 * sizeof(float));
    m[0] = 1.0f; m[5] = c; m[9] = -s; m[6] = s; m[10] = c; m[15] = 1.0f;
}

/* ---- entry points ------------------------------------------------------ */
static PFN_vkGetInstanceProcAddr gipa;
static VkInstance g_inst;

#define GET(name) \
    pfn_##name = (PFN_##name)(void *)gipa(g_inst, #name); \
    if (!pfn_##name) { lg("FAIL: entry point missing: %s\n", #name); return 3; }

#define DECL(name) static PFN_##name pfn_##name
DECL(vkCreateInstance); DECL(vkDestroyInstance);
DECL(vkEnumerateInstanceExtensionProperties);
DECL(vkEnumeratePhysicalDevices); DECL(vkGetPhysicalDeviceProperties);
DECL(vkGetPhysicalDeviceQueueFamilyProperties);
DECL(vkEnumerateDeviceExtensionProperties);
DECL(vkCreateDevice); DECL(vkDestroyDevice); DECL(vkGetDeviceQueue);
DECL(vkDeviceWaitIdle); DECL(vkQueueWaitIdle);
DECL(vkCreateWin32SurfaceKHR); DECL(vkDestroySurfaceKHR);
DECL(vkGetPhysicalDeviceSurfaceSupportKHR);
DECL(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
DECL(vkGetPhysicalDeviceSurfaceFormatsKHR);
DECL(vkGetPhysicalDeviceSurfacePresentModesKHR);
DECL(vkCreateSwapchainKHR); DECL(vkDestroySwapchainKHR);
DECL(vkGetSwapchainImagesKHR); DECL(vkAcquireNextImageKHR); DECL(vkQueuePresentKHR);
DECL(vkCreateImageView); DECL(vkDestroyImageView);
DECL(vkCreateRenderPass); DECL(vkDestroyRenderPass);
DECL(vkCreateFramebuffer); DECL(vkDestroyFramebuffer);
DECL(vkCreateShaderModule); DECL(vkDestroyShaderModule);
DECL(vkCreatePipelineLayout); DECL(vkCreateGraphicsPipelines); DECL(vkDestroyPipeline);
DECL(vkCreateCommandPool); DECL(vkDestroyCommandPool); DECL(vkAllocateCommandBuffers);
DECL(vkDestroyFence);
DECL(vkBeginCommandBuffer); DECL(vkEndCommandBuffer); DECL(vkResetCommandBuffer);
DECL(vkCmdBeginRenderPass); DECL(vkCmdEndRenderPass);
DECL(vkCmdBindPipeline); DECL(vkCmdPushConstants);
DECL(vkCmdSetViewport); DECL(vkCmdSetScissor); DECL(vkCmdDraw);
DECL(vkCreateFence); DECL(vkWaitForFences); DECL(vkResetFences);
DECL(vkCreateSemaphore); DECL(vkDestroySemaphore);
DECL(vkQueueSubmit);
/* --offscreen only */
DECL(vkGetPhysicalDeviceMemoryProperties);
DECL(vkCreateImage); DECL(vkDestroyImage); DECL(vkGetImageMemoryRequirements);
DECL(vkBindImageMemory); DECL(vkAllocateMemory); DECL(vkFreeMemory);
DECL(vkCreateBuffer); DECL(vkDestroyBuffer); DECL(vkGetBufferMemoryRequirements);
DECL(vkBindBufferMemory); DECL(vkMapMemory); DECL(vkUnmapMemory);
DECL(vkInvalidateMappedMemoryRanges);
DECL(vkCmdCopyImageToBuffer); DECL(vkCmdClearColorImage);
DECL(vkCmdPipelineBarrier);
#undef DECL

/* ---- window ------------------------------------------------------------ */

/* Report which window station and desktop this process is attached to.
 *
 * This is not decoration. A process started by the OpenSSH server does not run
 * on the interactive window station: it gets something like
 * "Service-0x0-3e7$" \ "Default", where there is no display output at all.
 * CreateWindowEx and vkCreateWin32SurfaceKHR both still SUCCEED there, so a
 * swapchain failure over SSH looks exactly like a driver bug unless you can
 * see that the session was never presentable in the first place. Measured on
 * the x64 validation box: with a non-interactive station, AMD's ICD fails
 * vkCreateSwapchainKHR with VK_ERROR_FORMAT_NOT_SUPPORTED for EVERY format the
 * surface itself advertises -- an error that means nothing about formats.
 */
static void report_window_station(void)
{
    char sta[128] = {0}, dsk[128] = {0};
    DWORD len = 0;
    HWINSTA ws = GetProcessWindowStation();
    if (ws) GetUserObjectInformationA(ws, UOI_NAME, sta, sizeof sta, &len);
    HDESK dk = GetThreadDesktop(GetCurrentThreadId());
    if (dk) GetUserObjectInformationA(dk, UOI_NAME, dsk, sizeof dsk, &len);
    int interactive = (sta[0] && _stricmp(sta, "WinSta0") == 0);
    lg("session: window station \"%s\", desktop \"%s\" -- %s\n",
       sta[0] ? sta : "?", dsk[0] ? dsk : "?",
       interactive ? "INTERACTIVE (presentable)"
                   : "NON-INTERACTIVE (no display output; presentation may fail here "
                     "for reasons that are not the driver's fault)");
}

static HWND g_hwnd;
static volatile int g_quit;
static volatile int g_resized;
static volatile uint32_t g_win_w = 800, g_win_h = 600;

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    switch (msg) {
    case WM_CLOSE:
        g_quit = 1;
        return 0;
    case WM_DESTROY:
        g_quit = 1;
        PostQuitMessage(0);
        return 0;
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) { g_quit = 1; return 0; }
        break;
    case WM_SIZE:
        g_win_w = (uint32_t)LOWORD(l);
        g_win_h = (uint32_t)HIWORD(l);
        g_resized = 1;
        return 0;
    case WM_ERASEBKGND:
        /* The GDI copy-present backend paints the whole client area every
         * frame; letting Windows erase it first only causes flicker. */
        return 1;
    }
    return DefWindowProcA(h, msg, w, l);
}

/* ---- swapchain --------------------------------------------------------- */
struct swap {
    VkSwapchainKHR handle;
    uint32_t image_count;
    VkImage images[MAX_SWAP_IMAGES];
    VkImageView views[MAX_SWAP_IMAGES];
    VkFramebuffer fbs[MAX_SWAP_IMAGES];
    VkSemaphore done[MAX_SWAP_IMAGES];
    uint32_t width, height;
    uint32_t format;
};

static VkDevice g_dev;
static VkRenderPass g_rp;
static DWORD g_linger_ms;

/* --format N pins the swapchain format instead of preferring BGRA8. Bringup
 * aid: when vkCreateSwapchainKHR answers VK_ERROR_FORMAT_NOT_SUPPORTED for a
 * format the surface itself just advertised, walking the advertised list is
 * the fastest way to tell a format problem from a session/window problem. */
static uint32_t g_force_format;

static void destroy_swap(struct swap *s)
{
    for (uint32_t i = 0; i < s->image_count; i++) {
        if (s->fbs[i])   pfn_vkDestroyFramebuffer(g_dev, s->fbs[i], NULL);
        if (s->views[i]) pfn_vkDestroyImageView(g_dev, s->views[i], NULL);
        if (s->done[i])  pfn_vkDestroySemaphore(g_dev, s->done[i], NULL);
        s->fbs[i] = 0; s->views[i] = 0; s->done[i] = 0;
    }
    if (s->handle) pfn_vkDestroySwapchainKHR(g_dev, s->handle, NULL);
    s->handle = 0;
    s->image_count = 0;
}

static const char *present_mode_name(uint32_t m)
{
    switch (m) {
    case 0: return "IMMEDIATE";
    case 1: return "MAILBOX";
    case 2: return "FIFO";
    case 3: return "FIFO_RELAXED";
    default: return "?";
    }
}

/* Returns 0 on success, an exit code on failure, or -1 to mean "the window has
 * zero area, try again later" (minimised). */
static int create_swap(VkPhysicalDevice pd, VkSurfaceKHR surf, struct swap *s,
                       uint32_t want_present_mode, int quiet)
{
    memset(s, 0, sizeof *s);

    VkSurfaceCapabilitiesKHR caps;
    memset(&caps, 0, sizeof caps);
    VkResult r = pfn_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
    if (r != VK_SUCCESS) {
        lg("FAIL: vkGetPhysicalDeviceSurfaceCapabilitiesKHR -> %s\n", vkres(r));
        return 9;
    }

    uint32_t w = caps.currentExtent.width, h = caps.currentExtent.height;
    if (w == 0xFFFFFFFFu) {   /* surface defers to the app */
        w = g_win_w; h = g_win_h;
        if (w < caps.minImageExtent.width)  w = caps.minImageExtent.width;
        if (h < caps.minImageExtent.height) h = caps.minImageExtent.height;
        if (w > caps.maxImageExtent.width)  w = caps.maxImageExtent.width;
        if (h > caps.maxImageExtent.height) h = caps.maxImageExtent.height;
    }
    if (w == 0 || h == 0) return -1;

    uint32_t nfmt = 0;
    pfn_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nfmt, NULL);
    if (nfmt == 0) { lg("FAIL: surface reports zero formats\n"); return 9; }
    if (nfmt > 64) nfmt = 64;
    VkSurfaceFormatKHR fmts[64];
    memset(fmts, 0, sizeof fmts);
    pfn_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nfmt, fmts);

    /* Prefer BGRA8 UNORM: the GDI copy-present backend blits into a
     * BI_RGB DIB, so BGRA is the format that needs no swizzle on the way
     * out. Fall back to whatever the surface offers first. */
    uint32_t format = fmts[0].format, colorspace = fmts[0].colorSpace;
    if (g_force_format) {
        for (uint32_t i = 0; i < nfmt; i++)
            if (fmts[i].format == g_force_format) {
                format = fmts[i].format; colorspace = fmts[i].colorSpace; break;
            }
    } else {
        for (uint32_t i = 0; i < nfmt; i++)
            if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM &&
                fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                format = fmts[i].format; colorspace = fmts[i].colorSpace; break;
            }
    }

    uint32_t nmodes = 0;
    pfn_vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &nmodes, NULL);
    if (nmodes > 16) nmodes = 16;
    uint32_t modes[16];
    memset(modes, 0, sizeof modes);
    if (nmodes) pfn_vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &nmodes, modes);

    uint32_t present_mode = VK_PRESENT_MODE_FIFO_KHR;  /* always supported */
    for (uint32_t i = 0; i < nmodes; i++)
        if (modes[i] == want_present_mode) { present_mode = want_present_mode; break; }

    uint32_t nimg = caps.minImageCount + 1;
    if (caps.maxImageCount && nimg > caps.maxImageCount) nimg = caps.maxImageCount;
    if (nimg > MAX_SWAP_IMAGES) nimg = MAX_SWAP_IMAGES;

    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        lg("FAIL: surface does not support COLOR_ATTACHMENT usage (0x%x)\n",
           caps.supportedUsageFlags);
        return 9;
    }

    uint32_t transform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                       ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    uint32_t composite = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                       ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                       : (caps.supportedCompositeAlpha & ~(caps.supportedCompositeAlpha - 1));

    if (!quiet) {
        lg("surface caps: images %u..%u  extent %ux%u  usage 0x%x  transforms 0x%x  alpha 0x%x\n",
           caps.minImageCount, caps.maxImageCount, w, h,
           caps.supportedUsageFlags, caps.supportedTransforms,
           caps.supportedCompositeAlpha);
        lg("surface formats: %u", nfmt);
        for (uint32_t i = 0; i < nfmt && i < 8; i++)
            lg("  [%u] format=%u colorSpace=%u", i, fmts[i].format, fmts[i].colorSpace);
        lg("\npresent modes: %u", nmodes);
        for (uint32_t i = 0; i < nmodes; i++)
            lg("  %s", present_mode_name(modes[i]));
        lg("\nchosen: format=%u colorSpace=%u presentMode=%s images=%u\n",
           format, colorspace, present_mode_name(present_mode), nimg);
    }

    VkSwapchainCreateInfoKHR sci;
    memset(&sci, 0, sizeof sci);
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surf;
    sci.minImageCount = nimg;
    sci.imageFormat = format;
    sci.imageColorSpace = colorspace;
    sci.imageExtent.width = w;
    sci.imageExtent.height = h;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = transform;
    sci.compositeAlpha = composite;
    sci.presentMode = present_mode;
    sci.clipped = 1;

    r = pfn_vkCreateSwapchainKHR(g_dev, &sci, NULL, &s->handle);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateSwapchainKHR -> %s\n", vkres(r)); return 9; }

    s->width = w; s->height = h; s->format = format;

    uint32_t n = 0;
    r = pfn_vkGetSwapchainImagesKHR(g_dev, s->handle, &n, NULL);
    if (r != VK_SUCCESS) { lg("FAIL: vkGetSwapchainImagesKHR -> %s\n", vkres(r)); return 9; }
    if (n > MAX_SWAP_IMAGES) n = MAX_SWAP_IMAGES;
    r = pfn_vkGetSwapchainImagesKHR(g_dev, s->handle, &n, s->images);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        lg("FAIL: vkGetSwapchainImagesKHR(fill) -> %s\n", vkres(r));
        return 9;
    }
    s->image_count = n;
    if (!quiet) lg("swapchain: %ux%u, %u images\n", w, h, n);

    for (uint32_t i = 0; i < n; i++) {
        VkImageViewCreateInfo ivci;
        memset(&ivci, 0, sizeof ivci);
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = s->images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = format;
        ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivci.subresourceRange.levelCount = 1;
        ivci.subresourceRange.layerCount = 1;
        r = pfn_vkCreateImageView(g_dev, &ivci, NULL, &s->views[i]);
        if (r != VK_SUCCESS) { lg("FAIL: vkCreateImageView[%u] -> %s\n", i, vkres(r)); return 9; }

        VkFramebufferCreateInfo fbci;
        memset(&fbci, 0, sizeof fbci);
        fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbci.renderPass = g_rp;
        fbci.attachmentCount = 1;
        fbci.pAttachments = &s->views[i];
        fbci.width = w; fbci.height = h; fbci.layers = 1;
        r = pfn_vkCreateFramebuffer(g_dev, &fbci, NULL, &s->fbs[i]);
        if (r != VK_SUCCESS) { lg("FAIL: vkCreateFramebuffer[%u] -> %s\n", i, vkres(r)); return 9; }

        VkSemaphoreCreateInfo semci;
        memset(&semci, 0, sizeof semci);
        semci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        r = pfn_vkCreateSemaphore(g_dev, &semci, NULL, &s->done[i]);
        if (r != VK_SUCCESS) { lg("FAIL: vkCreateSemaphore[%u] -> %s\n", i, vkres(r)); return 9; }
    }
    return 0;
}

/* ---- offscreen render + pixel verification ----------------------------- *
 *
 * Why this mode exists. A windowed swapchain cannot be validated over SSH: an
 * sshd-launched process lands on a non-interactive window station with no
 * display output, and drivers legitimately refuse to create a swapchain there
 * (see report_window_station() -- the x64 validation box fails with
 * VK_ERROR_FORMAT_NOT_SUPPORTED for every advertised format). Without this
 * mode, a headless run can say nothing at all about whether the GPU rasterises
 * correctly, and "the cube is unverified" would cover two very different
 * situations: a rendering bug, and a session limitation.
 *
 * --offscreen renders ONE frame of the SAME cube with the SAME pipeline into
 * an image this program allocates itself, copies it back, and checks the
 * pixels. It uses a second render pass that differs from the presentation one
 * only in finalLayout (TRANSFER_SRC_OPTIMAL instead of PRESENT_SRC_KHR); the
 * two are "compatible" in the Vulkan sense, so the pipeline object is shared
 * and what is proven here is genuinely the presentation path minus the
 * present. It therefore isolates rasterisation from WSI exactly.
 */
static VkPhysicalDeviceMemoryProperties g_memprops;

static uint32_t find_memtype(uint32_t bits, uint32_t want)
{
    for (uint32_t i = 0; i < g_memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) &&
            (g_memprops.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return 0xFFFFFFFFu;
}

/* Classify a pixel as background or one of the six face hues. Lighting scales
 * all three channels by the same factor, so normalising by the max channel
 * recovers the hue and the comparison is shading-independent. */
static char classify(float r, float g, float b, float br, float bg, float bb)
{
    float d = fabsf(r - br) + fabsf(g - bg) + fabsf(b - bb);
    if (d < 0.10f) return '.';
    float m = r > g ? (r > b ? r : b) : (g > b ? g : b);
    if (m < 0.001f) return '.';
    r /= m; g /= m; b /= m;
    static const float ref[6][3] = {
        { 1.00f, 0.22f, 0.22f },   /* R  +Z */
        { 0.25f, 1.00f, 0.38f },   /* G  -Z */
        { 0.26f, 0.47f, 1.00f },   /* B  +X */
        { 1.00f, 0.84f, 0.16f },   /* Y  -X */
        { 1.00f, 0.35f, 1.00f },   /* M  +Y */
        { 0.22f, 0.94f, 1.00f },   /* C  -Y */
    };
    static const char ch[6] = { 'R', 'G', 'B', 'Y', 'M', 'C' };
    int best = 0;
    float bestd = 1e9f;
    for (int i = 0; i < 6; i++) {
        float dd = fabsf(r - ref[i][0]) + fabsf(g - ref[i][1]) + fabsf(b - ref[i][2]);
        if (dd < bestd) { bestd = dd; best = i; }
    }
    return ch[best];
}

static int render_offscreen(VkPhysicalDevice pd, VkQueue queue, uint32_t qfi,
                            VkPipeline pipe, VkPipelineLayout pl,
                            uint32_t format, uint32_t w, uint32_t h,
                            int meta_clear, int no_readback,
                            int raw_image_scan, int split_readback)
{
    VkResult r;
    lg("\n--offscreen: %s one %ux%u frame in a private image "
       "(no surface, no swapchain)\n",
       meta_clear ? "meta-clearing and copying" : "rendering", w, h);

    pfn_vkGetPhysicalDeviceMemoryProperties(pd, &g_memprops);

    /* render pass: identical to the presentation one except finalLayout */
    VkAttachmentDescription att;
    memset(&att, 0, sizeof att);
    att.format = format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub;
    memset(&sub, 0, sizeof sub);
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpci;
    memset(&rpci, 0, sizeof rpci);
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    VkRenderPass rp = 0;
    r = pfn_vkCreateRenderPass(g_dev, &rpci, NULL, &rp);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkCreateRenderPass -> %s\n", vkres(r)); return 10; }

    /* colour image */
    VkImageCreateInfo ici2;
    memset(&ici2, 0, sizeof ici2);
    ici2.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici2.imageType = VK_IMAGE_TYPE_2D;
    ici2.format = format;
    ici2.extent.width = w; ici2.extent.height = h; ici2.extent.depth = 1;
    ici2.mipLevels = 1;
    ici2.arrayLayers = 1;
    ici2.samples = VK_SAMPLE_COUNT_1_BIT;
    ici2.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici2.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 (meta_clear ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0);
    ici2.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici2.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img = 0;
    r = pfn_vkCreateImage(g_dev, &ici2, NULL, &img);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateImage -> %s\n", vkres(r)); return 9; }

    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof mr);
    pfn_vkGetImageMemoryRequirements(g_dev, img, &mr);
    uint32_t mt = find_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == 0xFFFFFFFFu) mt = find_memtype(mr.memoryTypeBits, 0);
    if (mt == 0xFFFFFFFFu) { lg("FAIL: no memory type for the offscreen image\n"); return 9; }
    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof mai);
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    VkDeviceSize image_memory_size = mr.size;
    uint32_t image_memory_type = mt;
    VkDeviceMemory imem = 0;
    r = pfn_vkAllocateMemory(g_dev, &mai, NULL, &imem);
    if (r != VK_SUCCESS) { lg("FAIL: vkAllocateMemory(image, %llu B) -> %s\n",
                              (unsigned long long)mr.size, vkres(r)); return 9; }
    r = pfn_vkBindImageMemory(g_dev, img, imem, 0);
    if (r != VK_SUCCESS) { lg("FAIL: vkBindImageMemory -> %s\n", vkres(r)); return 9; }

    VkImageViewCreateInfo ivci;
    memset(&ivci, 0, sizeof ivci);
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = img;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = 1;
    ivci.subresourceRange.layerCount = 1;
    VkImageView view = 0;
    r = pfn_vkCreateImageView(g_dev, &ivci, NULL, &view);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkCreateImageView -> %s\n", vkres(r)); return 9; }

    VkFramebufferCreateInfo fbci;
    memset(&fbci, 0, sizeof fbci);
    fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbci.renderPass = rp;
    fbci.attachmentCount = 1;
    fbci.pAttachments = &view;
    fbci.width = w; fbci.height = h; fbci.layers = 1;
    VkFramebuffer fb = 0;
    r = pfn_vkCreateFramebuffer(g_dev, &fbci, NULL, &fb);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkCreateFramebuffer -> %s\n", vkres(r)); return 9; }

    /* readback buffer */
    VkDeviceSize bytes = (VkDeviceSize)w * h * 4;
    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof bci);
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer rb = 0;
    r = pfn_vkCreateBuffer(g_dev, &bci, NULL, &rb);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkCreateBuffer -> %s\n", vkres(r)); return 9; }
    memset(&mr, 0, sizeof mr);
    pfn_vkGetBufferMemoryRequirements(g_dev, rb, &mr);
    mt = find_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == 0xFFFFFFFFu) { lg("FAIL: no host-visible memory type for readback\n"); return 9; }
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    VkDeviceMemory rmem = 0;
    r = pfn_vkAllocateMemory(g_dev, &mai, NULL, &rmem);
    if (r != VK_SUCCESS) { lg("FAIL: vkAllocateMemory(readback) -> %s\n", vkres(r)); return 9; }
    r = pfn_vkBindBufferMemory(g_dev, rb, rmem, 0);
    if (r != VK_SUCCESS) { lg("FAIL: vkBindBufferMemory -> %s\n", vkres(r)); return 9; }

    /* command buffer */
    VkCommandPoolCreateInfo cpci;
    memset(&cpci, 0, sizeof cpci);
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.queueFamilyIndex = qfi;
    VkCommandPool cpool = 0;
    r = pfn_vkCreateCommandPool(g_dev, &cpci, NULL, &cpool);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkCreateCommandPool -> %s\n", vkres(r)); return 11; }
    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof cbai);
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cpool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = NULL;
    r = pfn_vkAllocateCommandBuffers(g_dev, &cbai, &cb);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkAllocateCommandBuffers -> %s\n", vkres(r)); return 11; }

    VkCommandBufferBeginInfo cbbi;
    memset(&cbbi, 0, sizeof cbbi);
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = pfn_vkBeginCommandBuffer(cb, &cbbi);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkBeginCommandBuffer -> %s\n", vkres(r)); return 11; }

    if (meta_clear) {
        VkImageMemoryBarrier barrier;
        VkClearColorValue clear;

        memset(&barrier, 0, sizeof barrier);
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = img;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.layerCount = 1;
        pfn_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                 0, NULL, 0, NULL, 1, &barrier);

        memset(&clear, 0, sizeof clear);
        clear.float32[0] = 0.25f;
        clear.float32[1] = 0.50f;
        clear.float32[2] = 0.75f;
        clear.float32[3] = 1.00f;
        pfn_vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 &clear, 1, &barrier.subresourceRange);

        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        pfn_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                 0, NULL, 0, NULL, 1, &barrier);
    } else {
        VkClearValue clear;
        VkRenderPassBeginInfo rpbi;
        VkViewport vpt = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
        VkRect2D sc;

        memset(&clear, 0, sizeof clear);
        clear.color.float32[0] = 0.06f;
        clear.color.float32[1] = 0.07f;
        clear.color.float32[2] = 0.10f;
        clear.color.float32[3] = 1.0f;
        memset(&rpbi, 0, sizeof rpbi);
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = rp;
        rpbi.framebuffer = fb;
        rpbi.renderArea.extent.width = w;
        rpbi.renderArea.extent.height = h;
        rpbi.clearValueCount = 1;
        rpbi.pClearValues = &clear;
        pfn_vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

        memset(&sc, 0, sizeof sc);
        sc.extent.width = w; sc.extent.height = h;
        pfn_vkCmdSetViewport(cb, 0, 1, &vpt);
        pfn_vkCmdSetScissor(cb, 0, 1, &sc);

        /* A fixed, deliberately off-axis orientation so three faces are visible;
         * a face-on cube would prove far less. */
        float proj[16], viewm[16], ry[16], rx[16], m1[16], m2[16], mvp[16];
        float eye[3] = { 0.0f, 0.0f, 5.0f };
        float ctr[3] = { 0.0f, 0.0f, 0.0f };
        float up[3]  = { 0.0f, 1.0f, 0.0f };
        mat_perspective(proj, 45.0f * 3.14159265f / 180.0f, (float)w / (float)h, 0.1f, 100.0f);
        mat_lookat(viewm, eye, ctr, up);
        mat_rot_y(ry, 0.6f);
        mat_rot_x(rx, 0.45f);
        mat_mul(m1, ry, rx);
        mat_mul(m2, viewm, m1);
        mat_mul(mvp, proj, m2);

        pfn_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        pfn_vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof mvp, mvp);
        pfn_vkCmdDraw(cb, 36, 1, 0, 0);
        pfn_vkCmdEndRenderPass(cb);
    }

    if (!no_readback && !split_readback) {
        VkBufferImageCopy bic;
        memset(&bic, 0, sizeof bic);
        bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bic.imageSubresource.layerCount = 1;
        bic.imageExtent.width = w;
        bic.imageExtent.height = h;
        bic.imageExtent.depth = 1;
        pfn_vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   rb, 1, &bic);
    }

    r = pfn_vkEndCommandBuffer(cb);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkEndCommandBuffer -> %s\n", vkres(r)); return 11; }

    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof fci);
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = 0;
    r = pfn_vkCreateFence(g_dev, &fci, NULL, &fence);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkCreateFence -> %s\n", vkres(r)); return 11; }

    VkSubmitInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    double t_sub = now_ms();
    r = pfn_vkQueueSubmit(queue, 1, &si, fence);
    if (r != VK_SUCCESS) { lg("FAIL: offscreen vkQueueSubmit -> %s\n", vkres(r)); return 11; }
    r = pfn_vkWaitForFences(g_dev, 1, &fence, 1, 10000000000ULL);
    if (r != VK_SUCCESS) {
        lg("FAIL: offscreen fence -> %s (GPU hang or lost submission)\n", vkres(r));
        return 11;
    }
    lg("offscreen %s%s: submitted and completed in %.2f ms\n",
       meta_clear ? "meta clear" : "draw",
       no_readback ? " (no readback)" :
       (split_readback ? " (before split copy)" : "/copy"),
       now_ms() - t_sub);

    if (!no_readback && split_readback) {
        VkCommandBuffer copy_cb = NULL;
        VkBufferImageCopy bic;

        r = pfn_vkResetFences(g_dev, 1, &fence);
        if (r != VK_SUCCESS) {
            lg("FAIL: split vkResetFences -> %s\n", vkres(r));
            return 11;
        }
        r = pfn_vkAllocateCommandBuffers(g_dev, &cbai, &copy_cb);
        if (r != VK_SUCCESS) {
            lg("FAIL: split vkAllocateCommandBuffers -> %s\n", vkres(r));
            return 11;
        }
        r = pfn_vkBeginCommandBuffer(copy_cb, &cbbi);
        if (r != VK_SUCCESS) {
            lg("FAIL: split vkBeginCommandBuffer -> %s\n", vkres(r));
            return 11;
        }
        memset(&bic, 0, sizeof bic);
        bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bic.imageSubresource.layerCount = 1;
        bic.imageExtent.width = w;
        bic.imageExtent.height = h;
        bic.imageExtent.depth = 1;
        pfn_vkCmdCopyImageToBuffer(copy_cb, img,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   rb, 1, &bic);
        r = pfn_vkEndCommandBuffer(copy_cb);
        if (r != VK_SUCCESS) {
            lg("FAIL: split vkEndCommandBuffer -> %s\n", vkres(r));
            return 11;
        }
        si.pCommandBuffers = &copy_cb;
        t_sub = now_ms();
        r = pfn_vkQueueSubmit(queue, 1, &si, fence);
        if (r != VK_SUCCESS) {
            lg("FAIL: split copy vkQueueSubmit -> %s\n", vkres(r));
            return 11;
        }
        r = pfn_vkWaitForFences(g_dev, 1, &fence, 1, 10000000000ULL);
        if (r != VK_SUCCESS) {
            lg("FAIL: split copy fence -> %s\n", vkres(r));
            return 11;
        }
        lg("offscreen split image-to-buffer copy completed in %.2f ms\n",
           now_ms() - t_sub);
    }

    if (raw_image_scan) {
        uint32_t memory_flags =
            g_memprops.memoryTypes[image_memory_type].propertyFlags;
        uint8_t *raw = NULL;

        lg("raw image scan: bytes=%llu memory_type=%u flags=0x%x\n",
           (unsigned long long)image_memory_size, image_memory_type,
           memory_flags);
        r = pfn_vkMapMemory(
            g_dev, imem, 0, image_memory_size, 0, (void **)&raw);
        if (r != VK_SUCCESS) {
            lg("raw image scan: map unavailable (%s)\n", vkres(r));
        } else {
            if ((memory_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0) {
                VkMappedMemoryRange mapped;

                memset(&mapped, 0, sizeof mapped);
                mapped.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
                mapped.memory = imem;
                mapped.size = VK_WHOLE_SIZE;
                r = pfn_vkInvalidateMappedMemoryRanges(g_dev, 1, &mapped);
                lg("raw image scan: invalidate=%s\n", vkres(r));
            }
            size_t nonzero = 0;
            size_t first = SIZE_MAX;
            size_t last = SIZE_MAX;
            uint32_t hash = 2166136261u;
            for (size_t i = 0; i < (size_t)image_memory_size; i++) {
                uint8_t value = raw[i];
                if (value != 0) {
                    if (first == SIZE_MAX) first = i;
                    last = i;
                    nonzero++;
                }
                hash ^= value;
                hash *= 16777619u;
            }
            lg("raw image scan: nonzero=%llu first=0x%llx last=0x%llx"
               " hash=%08x\n",
               (unsigned long long)nonzero,
               (unsigned long long)first,
               (unsigned long long)last, hash);
            if (image_memory_size >= (VkDeviceSize)w * h * 4u) {
                uint32_t reference;
                size_t different = 0;

                memcpy(&reference, raw, sizeof reference);
                for (size_t i = 0; i < (size_t)w * h; i++) {
                    uint32_t pixel;
                    memcpy(&pixel, raw + i * sizeof pixel, sizeof pixel);
                    if (pixel != reference) different++;
                }
                lg("raw image pixels: reference=%08x different=%llu/%llu"
                   " samples=", reference,
                   (unsigned long long)different,
                   (unsigned long long)((size_t)w * h));
                for (size_t i = 0; i < 16; i++) {
                    uint32_t pixel;
                    memcpy(&pixel, raw + i * sizeof pixel, sizeof pixel);
                    lg("%s%08x", i == 0 ? "" : "/", pixel);
                }
                lg("\n");
            }
            pfn_vkUnmapMemory(g_dev, imem);
        }
    }

    int fail = 0;
    if (no_readback) {
        lg("PASS: image work completed without an image-to-buffer copy.\n");
        goto offscreen_cleanup;
    }

    /* --- inspect the pixels --- */
    uint8_t *px = NULL;
    r = pfn_vkMapMemory(g_dev, rmem, 0, VK_WHOLE_SIZE, 0, (void **)&px);
    if (r != VK_SUCCESS) { lg("FAIL: vkMapMemory(readback) -> %s\n", vkres(r)); return 11; }

    /* BGRA vs RGBA byte order depends on the format we rendered to. */
    int bgr = (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB);
    #define PX(x, y, c) (px[((size_t)(y) * w + (x)) * 4 + (c)])
    #define PR(x, y) (PX(x, y, bgr ? 2 : 0) / 255.0f)
    #define PG(x, y) (PX(x, y, 1) / 255.0f)
    #define PB(x, y) (PX(x, y, bgr ? 0 : 2) / 255.0f)

    if (meta_clear) {
        size_t mismatches = 0;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                float r0 = PR(x, y), g0 = PG(x, y), b0 = PB(x, y);
                if (fabsf(r0 - 0.25f) > 0.02f ||
                    fabsf(g0 - 0.50f) > 0.02f ||
                    fabsf(b0 - 0.75f) > 0.02f)
                    mismatches++;
            }
        lg("meta clear readback: pixel(0,0)=%.3f,%.3f,%.3f  mismatches=%llu/%llu\n",
           PR(0, 0), PG(0, 0), PB(0, 0),
           (unsigned long long)mismatches,
           (unsigned long long)((size_t)w * h));
        if (mismatches != 0) {
            lg("FAIL: image meta clear/copy did not preserve the requested colour.\n");
            fail = 1;
        } else {
            lg("PASS: image meta clear and image-to-buffer copy returned exact GPU output.\n");
        }
    } else {
    /* The top-left corner is background under this projection, so use it as
     * the reference rather than assuming an encoding for the clear colour. */
    float br = PR(0, 0), bg = PG(0, 0), bb = PB(0, 0);
    lg("background reference (pixel 0,0): r=%.3f g=%.3f b=%.3f\n", br, bg, bb);

    size_t total = (size_t)w * h, nonbg = 0;
    int seen[6] = {0, 0, 0, 0, 0, 0};
    static const char order[6] = { 'R', 'G', 'B', 'Y', 'M', 'C' };
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            char c = classify(PR(x, y), PG(x, y), PB(x, y), br, bg, bb);
            if (c != '.') {
                nonbg++;
                for (int i = 0; i < 6; i++) if (order[i] == c) seen[i]++;
            }
        }

    lg("\nthumbnail (%c=background, letters are face colours):\n", '.');
    const uint32_t TW = 56, TH = 24;
    for (uint32_t ty = 0; ty < TH; ty++) {
        char row[TW + 2];
        for (uint32_t tx = 0; tx < TW; tx++) {
            uint32_t x = (uint32_t)((tx + 0.5) * w / TW);
            uint32_t y = (uint32_t)((ty + 0.5) * h / TH);
            if (x >= w) x = w - 1;
            if (y >= h) y = h - 1;
            row[tx] = classify(PR(x, y), PG(x, y), PB(x, y), br, bg, bb);
        }
        row[TW] = '\0';
        lg("  |%s|\n", row);
    }

    double frac = (double)nonbg / (double)total;
    lg("\ncovered pixels: %llu / %llu (%.1f%%)  faces seen:",
       (unsigned long long)nonbg, (unsigned long long)total, frac * 100.0);
    int nfaces = 0;
    for (int i = 0; i < 6; i++)
        if (seen[i] > (int)(total / 200)) { lg(" %c=%d", order[i], seen[i]); nfaces++; }
    lg("  (%d distinct)\n", nfaces);

    pfn_vkUnmapMemory(g_dev, rmem);

    if (frac < 0.05 || frac > 0.90) {
        lg("FAIL: the cube covers %.1f%% of the frame; expected roughly 10-40%%.\n"
           "      Near 0%% means nothing rasterised; near 100%% means culling or the\n"
           "      projection is wrong.\n", frac * 100.0);
        fail = 1;
    }
    if (nfaces < 2) {
        lg("FAIL: only %d face colour(s) present. A cube at this orientation must\n"
           "      show three. One face suggests back-face culling is inverted or the\n"
           "      per-face colour selection in the vertex shader is not working.\n", nfaces);
        fail = 1;
    }
    if (!fail)
        lg("PASS: a solid, correctly-shaded cube was rasterised and read back.\n");
    }

    #undef PX
    #undef PR
    #undef PG
    #undef PB

offscreen_cleanup:
    if (g_linger_ms != 0) {
        lg("diagnostic linger: keeping image/control-stream BOs alive for %lu ms\n",
           (unsigned long)g_linger_ms);
        Sleep(g_linger_ms);
    }

    pfn_vkDestroyFramebuffer(g_dev, fb, NULL);
    pfn_vkDestroyImageView(g_dev, view, NULL);
    pfn_vkDestroyImage(g_dev, img, NULL);
    pfn_vkFreeMemory(g_dev, imem, NULL);
    pfn_vkDestroyBuffer(g_dev, rb, NULL);
    pfn_vkFreeMemory(g_dev, rmem, NULL);
    pfn_vkDestroyCommandPool(g_dev, cpool, NULL);
    pfn_vkDestroyFence(g_dev, fence, NULL);
    pfn_vkDestroyRenderPass(g_dev, rp, NULL);
    if (fail) {
        lg("OFFSCREEN_RESULT=FAIL exit=14\n");
        return 14;
    }
    lg("OFFSCREEN_RESULT=PASS exit=0\n");
    return 0;
}

/* ---- main -------------------------------------------------------------- */
int main(int argc, char **argv)
{
    long want_frames = -1;              /* -1 = interactive, run until closed */
    int probe_only = 0;
    int offscreen = 0;
    int meta_clear = 0;
    int no_readback = 0;
    int raw_image_scan = 0;
    int split_readback = 0;
    int topmost = 0;
    uint32_t cull = VK_CULL_MODE_BACK_BIT;
    uint32_t want_pm = VK_PRESENT_MODE_FIFO_KHR;
    const char *log_path = NULL;
    g_watchdog_ms = 30000;
    g_force_format = 0;   /* 0 = choose automatically */

    vkfault_install();

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) want_frames = strtol(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--width") && i + 1 < argc) g_win_w = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--height") && i + 1 < argc) g_win_h = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--timeout-ms") && i + 1 < argc) g_watchdog_ms = (DWORD)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--linger-ms") && i + 1 < argc) g_linger_ms = (DWORD)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) log_path = argv[++i];
        else if (!strcmp(argv[i], "--probe-surface")) probe_only = 1;
        else if (!strcmp(argv[i], "--offscreen")) offscreen = 1;
        else if (!strcmp(argv[i], "--meta-clear")) { offscreen = 1; meta_clear = 1; }
        else if (!strcmp(argv[i], "--no-readback")) { offscreen = 1; no_readback = 1; }
        else if (!strcmp(argv[i], "--raw-image-scan")) { offscreen = 1; raw_image_scan = 1; }
        else if (!strcmp(argv[i], "--split-readback")) { offscreen = 1; split_readback = 1; }
        else if (!strcmp(argv[i], "--topmost")) topmost = 1;
        else if (!strcmp(argv[i], "--format") && i + 1 < argc) g_force_format = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--cull") && i + 1 < argc) {
            const char *c = argv[++i];
            cull = !strcmp(c, "none") ? VK_CULL_MODE_NONE
                 : !strcmp(c, "front") ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
        } else if (!strcmp(argv[i], "--present-mode") && i + 1 < argc) {
            const char *m = argv[++i];
            want_pm = !strcmp(m, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR
                    : !strcmp(m, "mailbox")   ? VK_PRESENT_MODE_MAILBOX_KHR
                                              : VK_PRESENT_MODE_FIFO_KHR;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            printf("usage: vkcube [--frames N] [--width W] [--height H] [--cull back|front|none]\n"
                   "              [--present-mode fifo|immediate|mailbox]\n"
                   "              [--probe-surface] [--offscreen] [--meta-clear] [--no-readback]\n"
                   "              [--raw-image-scan] [--split-readback]\n"
                   "              [--format VKFORMAT] [--topmost]\n"
                   "              [--timeout-ms N] [--linger-ms N] [--log PATH]\n"
                   "\n"
                   "  --offscreen       render one frame into a private image, read the\n"
                   "                    pixels back and verify them. Works over SSH, where\n"
                   "                    a swapchain cannot be created at all.\n"
                   "  --meta-clear      offscreen compute/meta clear+copy isolation test;\n"
                   "                    no vertex or fragment work is submitted.\n"
                   "  --no-readback     submit and fence image work without copying it to\n"
                   "                    a buffer; isolates clear/draw from IMG2BUF.\n"
                   "  --raw-image-scan  diagnostic scan of host-visible optimal image memory\n"
                   "                    before any image-to-buffer copy.\n"
                   "  --split-readback  submit and fence rendering before recording the\n"
                   "                    image-to-buffer copy in a second command buffer.\n"
                   "  --linger-ms N     keep offscreen resources live after readback so a\n"
                   "                    second process can query their GPU mappings.\n"
                   "  --probe-surface   print surface caps/formats/present modes and exit\n");
            return 0;
        }
    }

    QueryPerformanceFrequency(&g_freq);
    setvbuf(stdout, NULL, _IONBF, 0);
    open_log(log_path);

    lg("vkcube -- Win32 surface + swapchain + spinning cube\n");
    report_window_station();

    /* Arm the watchdog for every NON-INTERACTIVE mode, and arm it here rather
     * than just before the frame loop: over SSH there is no interactive
     * desktop, so CreateWindowEx / vkCreateWin32SurfaceKHR / swapchain
     * creation are themselves plausible places to block forever. A hang there
     * would wedge the calling ssh instead of reporting a diagnosis. */
    if (want_frames >= 0 || probe_only || offscreen) {
        lg("watchdog: armed at %lu ms (non-interactive run)\n",
           (unsigned long)g_watchdog_ms);
        CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    }

    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk) { lg("FAIL: LoadLibraryA(vulkan-1.dll) err=%lu\n", GetLastError()); return 2; }
    char path[MAX_PATH] = {0};
    GetModuleFileNameA(vk, path, MAX_PATH);
    lg("loader: %s\n", path);

    gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    if (!gipa) { lg("FAIL: no vkGetInstanceProcAddr\n"); return 3; }

    GET(vkCreateInstance);
    GET(vkEnumerateInstanceExtensionProperties);

    /* The two WSI instance extensions must be present before we ask for them;
     * vkCreateInstance would otherwise fail with EXTENSION_NOT_PRESENT and say
     * nothing about which one. */
    uint32_t nie = 0;
    pfn_vkEnumerateInstanceExtensionProperties(NULL, &nie, NULL);
    if (nie > 128) nie = 128;
    VkExtensionProperties *ie = calloc(nie ? nie : 1, sizeof *ie);
    if (nie) pfn_vkEnumerateInstanceExtensionProperties(NULL, &nie, ie);
    int have_surface = 0, have_win32 = 0;
    for (uint32_t i = 0; i < nie; i++) {
        if (!strcmp(ie[i].extensionName, "VK_KHR_surface")) have_surface = 1;
        if (!strcmp(ie[i].extensionName, "VK_KHR_win32_surface")) have_win32 = 1;
    }
    lg("instance extensions: %u advertised, VK_KHR_surface=%s VK_KHR_win32_surface=%s\n",
       nie, have_surface ? "yes" : "NO", have_win32 ? "yes" : "NO");
    if (!have_surface || !have_win32) {
        lg("FAIL: the loader/ICD does not advertise the WSI instance extensions.\n"
           "      Without VK_KHR_win32_surface there is no presentation path at all.\n");
        free(ie);
        return 4;
    }
    free(ie);

    const char *inst_exts[2] = { "VK_KHR_surface", "VK_KHR_win32_surface" };

    VkApplicationInfo app;
    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "vkcube";
    app.apiVersion = VK_API_VERSION_1_0;

    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = inst_exts;

    VkResult r = pfn_vkCreateInstance(&ici, NULL, &g_inst);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateInstance -> %s\n", vkres(r)); return 4; }
    lg("instance: created with WSI extensions\n");

    GET(vkDestroyInstance);
    GET(vkEnumeratePhysicalDevices);
    GET(vkGetPhysicalDeviceProperties);
    GET(vkGetPhysicalDeviceQueueFamilyProperties);
    GET(vkEnumerateDeviceExtensionProperties);
    GET(vkCreateDevice);
    GET(vkCreateWin32SurfaceKHR);
    GET(vkDestroySurfaceKHR);
    GET(vkGetPhysicalDeviceSurfaceSupportKHR);
    GET(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    GET(vkGetPhysicalDeviceSurfaceFormatsKHR);
    GET(vkGetPhysicalDeviceSurfacePresentModesKHR);

    uint32_t n = 0;
    r = pfn_vkEnumeratePhysicalDevices(g_inst, &n, NULL);
    if (r != VK_SUCCESS || n == 0) {
        lg("FAIL: vkEnumeratePhysicalDevices -> %s (count %u)\n", vkres(r), n);
        return 5;
    }
    if (n > 8) n = 8;
    VkPhysicalDevice pds[8];
    pfn_vkEnumeratePhysicalDevices(g_inst, &n, pds);
    VkPhysicalDevice pd = pds[0];

    VkPhysicalDeviceProperties_local props;
    memset(&props, 0, sizeof props);
    pfn_vkGetPhysicalDeviceProperties(pd, &props);
    lg("device: %s (apiVersion %u.%u.%u, driverVer 0x%08x)\n", props.deviceName,
       (props.apiVersion >> 22) & 0x7f, (props.apiVersion >> 12) & 0x3ff,
       props.apiVersion & 0xfff, props.driverVersion);

    /* --- window + surface ---
     * Skipped entirely in --offscreen mode. That is deliberate: it makes the
     * offscreen test independent of VK_KHR_win32_surface, so it still returns
     * a verdict on rasterisation when the WSI path is the very thing that is
     * broken. */
    VkSurfaceKHR surf = 0;
    HINSTANCE hinst = GetModuleHandleA(NULL);
    if (!offscreen) {
    WNDCLASSEXA wc = {0};
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "AuroraVkCube";
    if (!RegisterClassExA(&wc)) { lg("FAIL: RegisterClassExA err=%lu\n", GetLastError()); return 6; }

    RECT rc = { 0, 0, (LONG)g_win_w, (LONG)g_win_h };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    g_hwnd = CreateWindowExA(0, "AuroraVkCube",
                             "Aurora Silicon -- Vulkan cube on Apple GPU (Esc to quit)",
                             WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             rc.right - rc.left, rc.bottom - rc.top,
                             NULL, NULL, hinst, NULL);
    if (!g_hwnd) { lg("FAIL: CreateWindowExA err=%lu\n", GetLastError()); return 6; }
    ShowWindow(g_hwnd, SW_SHOW);
    if (topmost) {
        if (!SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                          SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW)) {
            lg("FAIL: SetWindowPos(HWND_TOPMOST) err=%lu\n", GetLastError());
            return 6;
        }
        lg("window: promoted to HWND_TOPMOST for secure-desktop scanout proof\n");
    }
    UpdateWindow(g_hwnd);
    lg("window: created %ux%u (hwnd %p)\n", g_win_w, g_win_h, (void *)g_hwnd);

    /* --- surface --- */
    VkWin32SurfaceCreateInfoKHR wsci;
    memset(&wsci, 0, sizeof wsci);
    wsci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    wsci.hinstance = (void *)hinst;
    wsci.hwnd = (void *)g_hwnd;
    r = pfn_vkCreateWin32SurfaceKHR(g_inst, &wsci, NULL, &surf);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateWin32SurfaceKHR -> %s\n", vkres(r)); return 7; }
    lg("surface: created\n");
    }   /* !offscreen */

    /* --- queue family: graphics, plus present unless we are offscreen --- */
    uint32_t qn = 0;
    pfn_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, NULL);
    if (qn > 16) qn = 16;
    VkQueueFamilyProperties qf[16];
    memset(qf, 0, sizeof qf);
    pfn_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf);

    uint32_t qfi = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < qn; i++) {
        VkBool32 sup = 0;
        if (!offscreen) pfn_vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surf, &sup);
        lg("  queue family %u: flags 0x%x count %u present=%s\n",
           i, qf[i].queueFlags, qf[i].queueCount,
           offscreen ? "n/a" : (sup ? "yes" : "no"));
        if ((offscreen || sup) && (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
            qfi == 0xFFFFFFFFu)
            qfi = i;
    }
    if (qfi == 0xFFFFFFFFu) {
        lg("FAIL: no queue family is GRAPHICS-capable%s\n",
           offscreen ? "" : " and able to present");
        return offscreen ? 8 : 7;
    }
    lg("queue family: %u (graphics%s)\n", qfi, offscreen ? "" : " + present");

    /* --- device --- */
    uint32_t nde = 0;
    pfn_vkEnumerateDeviceExtensionProperties(pd, NULL, &nde, NULL);
    if (nde > 512) nde = 512;
    VkExtensionProperties *de = calloc(nde ? nde : 1, sizeof *de);
    if (nde) pfn_vkEnumerateDeviceExtensionProperties(pd, NULL, &nde, de);
    int have_swapchain = 0;
    for (uint32_t i = 0; i < nde; i++)
        if (!strcmp(de[i].extensionName, "VK_KHR_swapchain")) have_swapchain = 1;
    free(de);
    lg("device extensions: %u advertised, VK_KHR_swapchain=%s\n",
       nde, have_swapchain ? "yes" : "NO");
    if (!have_swapchain && !offscreen) {
        lg("FAIL: VK_KHR_swapchain not supported by this device\n");
        return 8;
    }

    const char *dev_exts[1] = { "VK_KHR_swapchain" };
    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci;
    memset(&dqci, 0, sizeof dqci);
    dqci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    dqci.queueFamilyIndex = qfi;
    dqci.queueCount = 1;
    dqci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof dci);
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &dqci;
    dci.enabledExtensionCount = offscreen ? 0 : 1;
    dci.ppEnabledExtensionNames = offscreen ? NULL : dev_exts;

    r = pfn_vkCreateDevice(pd, &dci, NULL, &g_dev);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateDevice -> %s\n", vkres(r)); return 8; }
    lg("logical device: created\n");

    GET(vkDestroyDevice); GET(vkGetDeviceQueue); GET(vkDeviceWaitIdle); GET(vkQueueWaitIdle);
    if (!offscreen) {
        GET(vkCreateSwapchainKHR); GET(vkDestroySwapchainKHR);
        GET(vkGetSwapchainImagesKHR); GET(vkAcquireNextImageKHR); GET(vkQueuePresentKHR);
    }
    GET(vkCreateImageView); GET(vkDestroyImageView);
    GET(vkCreateRenderPass); GET(vkDestroyRenderPass);
    GET(vkCreateFramebuffer); GET(vkDestroyFramebuffer);
    GET(vkCreateShaderModule); GET(vkDestroyShaderModule);
    GET(vkCreatePipelineLayout); GET(vkCreateGraphicsPipelines); GET(vkDestroyPipeline);
    GET(vkCreateCommandPool); GET(vkDestroyCommandPool); GET(vkAllocateCommandBuffers);
    GET(vkBeginCommandBuffer); GET(vkEndCommandBuffer); GET(vkResetCommandBuffer);
    GET(vkCmdBeginRenderPass); GET(vkCmdEndRenderPass);
    GET(vkCmdBindPipeline); GET(vkCmdPushConstants);
    GET(vkCmdSetViewport); GET(vkCmdSetScissor); GET(vkCmdDraw);
    GET(vkCreateFence); GET(vkDestroyFence); GET(vkWaitForFences); GET(vkResetFences);
    GET(vkCreateSemaphore); GET(vkDestroySemaphore);
    GET(vkQueueSubmit);
    GET(vkGetPhysicalDeviceMemoryProperties);
    GET(vkCreateImage); GET(vkDestroyImage); GET(vkGetImageMemoryRequirements);
    GET(vkBindImageMemory); GET(vkAllocateMemory); GET(vkFreeMemory);
    GET(vkCreateBuffer); GET(vkDestroyBuffer); GET(vkGetBufferMemoryRequirements);
    GET(vkBindBufferMemory); GET(vkMapMemory); GET(vkUnmapMemory);
    GET(vkInvalidateMappedMemoryRanges);
    GET(vkCmdCopyImageToBuffer); GET(vkCmdClearColorImage);
    GET(vkCmdPipelineBarrier);

    VkQueue queue = NULL;
    pfn_vkGetDeviceQueue(g_dev, qfi, 0, &queue);
    if (!queue) { lg("FAIL: vkGetDeviceQueue returned NULL\n"); return 8; }

    /* --- pick a format up front so the render pass matches the swapchain --- */
    uint32_t rp_format;
    if (offscreen) {
        rp_format = g_force_format ? g_force_format : VK_FORMAT_B8G8R8A8_UNORM;
        lg("offscreen colour format: %u\n", rp_format);
    } else {
        uint32_t nfmt0 = 0;
        pfn_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nfmt0, NULL);
        if (nfmt0 == 0) { lg("FAIL: surface reports zero formats\n"); return 9; }
        if (nfmt0 > 64) nfmt0 = 64;
        VkSurfaceFormatKHR fmts0[64];
        memset(fmts0, 0, sizeof fmts0);
        pfn_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nfmt0, fmts0);
        rp_format = fmts0[0].format;
        for (uint32_t i = 0; i < nfmt0; i++)
            if (fmts0[i].format == (g_force_format ? g_force_format : VK_FORMAT_B8G8R8A8_UNORM) &&
                (g_force_format || fmts0[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)) {
                rp_format = fmts0[i].format; break;
            }
    }

    if (probe_only) {
        struct swap tmp;
        int rc2 = create_swap(pd, surf, &tmp, want_pm, 0);
        lg("\n--probe-surface: swapchain creation returned %d\n", rc2);
        if (rc2 == 0) destroy_swap(&tmp);
        return rc2 > 0 ? rc2 : 0;
    }

    /* --- render pass --- */
    VkAttachmentDescription att;
    memset(&att, 0, sizeof att);
    att.format = rp_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };

    VkSubpassDescription sub;
    memset(&sub, 0, sizeof sub);
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;

    VkSubpassDependency dep;
    memset(&dep, 0, sizeof dep);
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpci;
    memset(&rpci, 0, sizeof rpci);
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    rpci.dependencyCount = 1;
    rpci.pDependencies = &dep;
    r = pfn_vkCreateRenderPass(g_dev, &rpci, NULL, &g_rp);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateRenderPass -> %s\n", vkres(r)); return 10; }
    lg("render pass: created (1 colour attachment, format %u)\n", rp_format);

    /* --- shaders + pipeline --- */
    VkShaderModule vs = 0, fs = 0;
    VkShaderModuleCreateInfo smci;
    memset(&smci, 0, sizeof smci);
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = sizeof vkcube_vert_spv;
    smci.pCode = vkcube_vert_spv;
    r = pfn_vkCreateShaderModule(g_dev, &smci, NULL, &vs);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateShaderModule(vert) -> %s\n", vkres(r)); return 10; }
    smci.codeSize = sizeof vkcube_frag_spv;
    smci.pCode = vkcube_frag_spv;
    r = pfn_vkCreateShaderModule(g_dev, &smci, NULL, &fs);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateShaderModule(frag) -> %s\n", vkres(r)); return 10; }
    lg("shader modules: vert %u B, frag %u B\n",
       (unsigned)sizeof vkcube_vert_spv, (unsigned)sizeof vkcube_frag_spv);

    VkPushConstantRange pcr;
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pcr.offset = 0;
    pcr.size = 16 * sizeof(float);

    VkPipelineLayoutCreateInfo plci;
    memset(&plci, 0, sizeof plci);
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    VkPipelineLayout pl = 0;
    r = pfn_vkCreatePipelineLayout(g_dev, &plci, NULL, &pl);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreatePipelineLayout -> %s\n", vkres(r)); return 10; }

    VkPipelineShaderStageCreateInfo stages[2];
    memset(stages, 0, sizeof stages);
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi;
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo ia;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp;
    memset(&vp, 0, sizeof vp);
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;   /* both dynamic -- resize needs no pipeline rebuild */

    VkPipelineRasterizationStateCreateInfo rs;
    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = cull;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    ms.minSampleShading = 1.0f;

    VkPipelineColorBlendAttachmentState cba;
    memset(&cba, 0, sizeof cba);
    cba.colorWriteMask = VK_COLOR_COMPONENT_RGBA_BITS;

    VkPipelineColorBlendStateCreateInfo cb;
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.logicOp = VK_LOGIC_OP_COPY;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    uint32_t dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;

    VkGraphicsPipelineCreateInfo gpci;
    memset(&gpci, 0, sizeof gpci);
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = NULL;   /* no depth attachment in the subpass */
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &ds;
    gpci.layout = pl;
    gpci.renderPass = g_rp;
    gpci.subpass = 0;
    gpci.basePipelineIndex = -1;

    VkPipeline pipe = 0;
    double t_pipe = now_ms();
    r = pfn_vkCreateGraphicsPipelines(g_dev, 0, 1, &gpci, NULL, &pipe);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateGraphicsPipelines -> %s\n", vkres(r)); return 10; }
    lg("graphics pipeline: created (%.1f ms -- SPIR-V compiled to native ISA here), cullMode=0x%x\n",
       now_ms() - t_pipe, cull);

    if (offscreen) {
        int oc = render_offscreen(pd, queue, qfi, pipe, pl, rp_format,
                                  g_win_w, g_win_h, meta_clear, no_readback,
                                  raw_image_scan, split_readback);
        lg("\n--offscreen: exit code %d\n", oc);
        if (g_log) fclose(g_log);
        return oc;
    }

    /* --- swapchain --- */
    struct swap sw;
    int rc2 = create_swap(pd, surf, &sw, want_pm, 0);
    if (rc2 > 0) return rc2;
    if (rc2 < 0) { lg("FAIL: window has zero area at startup\n"); return 9; }

    /* --- command buffers, one per swapchain image --- */
    VkCommandPoolCreateInfo cpci;
    memset(&cpci, 0, sizeof cpci);
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = qfi;
    VkCommandPool cpool = 0;
    r = pfn_vkCreateCommandPool(g_dev, &cpci, NULL, &cpool);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateCommandPool -> %s\n", vkres(r)); return 11; }

    VkCommandBuffer cbs[MAX_SWAP_IMAGES];
    memset(cbs, 0, sizeof cbs);
    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof cbai);
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cpool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = MAX_SWAP_IMAGES;
    r = pfn_vkAllocateCommandBuffers(g_dev, &cbai, cbs);
    if (r != VK_SUCCESS) { lg("FAIL: vkAllocateCommandBuffers -> %s\n", vkres(r)); return 11; }

    VkSemaphoreCreateInfo semci;
    memset(&semci, 0, sizeof semci);
    semci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkSemaphore acquired = 0;
    r = pfn_vkCreateSemaphore(g_dev, &semci, NULL, &acquired);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateSemaphore(acquire) -> %s\n", vkres(r)); return 11; }

    /* One frame in flight. The fence gates reuse of `acquired` and of the
     * command buffers; per-image semaphores gate reuse of the present wait.
     * A bringup test does not need more overlap than that, and less
     * synchronisation state means fewer ways to be subtly wrong. */
    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof fci);
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = 1;   /* VK_FENCE_CREATE_SIGNALED_BIT */
    VkFence inflight = 0;
    r = pfn_vkCreateFence(g_dev, &fci, NULL, &inflight);
    if (r != VK_SUCCESS) { lg("FAIL: vkCreateFence -> %s\n", vkres(r)); return 11; }

    lg("\nentering frame loop%s...\n",
       want_frames >= 0 ? " (--frames mode)" : " -- close the window or press Esc to quit");

    long frames = 0;
    double t_start = now_ms(), t_last_report = t_start;
    int exit_code = 0;

    while (!g_quit) {
        InterlockedExchange(&g_watchdog_frame, frames);
        InterlockedExchange(&g_watchdog_stage, WD_STAGE_MESSAGE_PUMP);
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { g_quit = 1; break; }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (g_quit) break;

        if (g_resized) {
            g_resized = 0;
            pfn_vkDeviceWaitIdle(g_dev);
            destroy_swap(&sw);
            rc2 = create_swap(pd, surf, &sw, want_pm, 1);
            if (rc2 > 0) { exit_code = rc2; break; }
            if (rc2 < 0) { Sleep(50); continue; }   /* minimised */
        }

        InterlockedExchange(&g_watchdog_stage, WD_STAGE_WAIT_FENCE);
        r = pfn_vkWaitForFences(g_dev, 1, &inflight, 1, 1000000000ULL);
        if (r != VK_SUCCESS) {
            lg("FAIL: vkWaitForFences -> %s (frame %ld)\n", vkres(r), frames);
            exit_code = 11;
            break;
        }

        uint32_t idx = 0;
        InterlockedExchange(&g_watchdog_stage, WD_STAGE_ACQUIRE_IMAGE);
        r = pfn_vkAcquireNextImageKHR(g_dev, sw.handle, 1000000000ULL, acquired, 0, &idx);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { g_resized = 1; continue; }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            lg("FAIL: vkAcquireNextImageKHR -> %s (frame %ld)\n", vkres(r), frames);
            exit_code = 12;
            break;
        }
        if (idx >= sw.image_count) {
            lg("FAIL: vkAcquireNextImageKHR returned index %u, swapchain has %u images\n",
               idx, sw.image_count);
            exit_code = 12;
            break;
        }

        InterlockedExchange(&g_watchdog_stage, WD_STAGE_RESET_FENCE);
        r = pfn_vkResetFences(g_dev, 1, &inflight);
        if (r != VK_SUCCESS) {
            lg("FAIL: vkResetFences -> %s (frame %ld)\n", vkres(r), frames);
            exit_code = 11;
            break;
        }

        /* --- record --- */
        InterlockedExchange(&g_watchdog_stage, WD_STAGE_RECORD_COMMANDS);
        float t = (float)((now_ms() - t_start) / 1000.0);
        float proj[16], view[16], ry[16], rx[16], m1[16], m2[16], mvp[16];
        float eye[3] = { 0.0f, 0.0f, 5.0f };
        float ctr[3] = { 0.0f, 0.0f, 0.0f };
        float up[3]  = { 0.0f, 1.0f, 0.0f };
        mat_perspective(proj, 45.0f * 3.14159265f / 180.0f,
                        (float)sw.width / (float)sw.height, 0.1f, 100.0f);
        mat_lookat(view, eye, ctr, up);
        mat_rot_y(ry, t * 0.9f);
        mat_rot_x(rx, t * 0.55f);
        mat_mul(m1, ry, rx);
        mat_mul(m2, view, m1);
        mat_mul(mvp, proj, m2);

        VkCommandBuffer cb2 = cbs[idx];
        pfn_vkResetCommandBuffer(cb2, 0);

        VkCommandBufferBeginInfo cbbi;
        memset(&cbbi, 0, sizeof cbbi);
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        r = pfn_vkBeginCommandBuffer(cb2, &cbbi);
        if (r != VK_SUCCESS) { lg("FAIL: vkBeginCommandBuffer -> %s\n", vkres(r)); exit_code = 11; break; }

        VkClearValue clear;
        memset(&clear, 0, sizeof clear);
        clear.color.float32[0] = 0.06f;
        clear.color.float32[1] = 0.07f;
        clear.color.float32[2] = 0.10f;
        clear.color.float32[3] = 1.0f;

        VkRenderPassBeginInfo rpbi;
        memset(&rpbi, 0, sizeof rpbi);
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = g_rp;
        rpbi.framebuffer = sw.fbs[idx];
        rpbi.renderArea.extent.width = sw.width;
        rpbi.renderArea.extent.height = sw.height;
        rpbi.clearValueCount = 1;
        rpbi.pClearValues = &clear;
        pfn_vkCmdBeginRenderPass(cb2, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport vpt = { 0.0f, 0.0f, (float)sw.width, (float)sw.height, 0.0f, 1.0f };
        VkRect2D sc;
        memset(&sc, 0, sizeof sc);
        sc.extent.width = sw.width;
        sc.extent.height = sw.height;
        pfn_vkCmdSetViewport(cb2, 0, 1, &vpt);
        pfn_vkCmdSetScissor(cb2, 0, 1, &sc);

        pfn_vkCmdBindPipeline(cb2, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        pfn_vkCmdPushConstants(cb2, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof mvp, mvp);
        pfn_vkCmdDraw(cb2, 36, 1, 0, 0);

        pfn_vkCmdEndRenderPass(cb2);
        r = pfn_vkEndCommandBuffer(cb2);
        if (r != VK_SUCCESS) { lg("FAIL: vkEndCommandBuffer -> %s\n", vkres(r)); exit_code = 11; break; }

        /* --- submit --- */
        uint32_t waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si;
        memset(&si, 0, sizeof si);
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &acquired;
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb2;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &sw.done[idx];
        InterlockedExchange(&g_watchdog_stage, WD_STAGE_QUEUE_SUBMIT);
        r = pfn_vkQueueSubmit(queue, 1, &si, inflight);
        if (r != VK_SUCCESS) {
            lg("FAIL: vkQueueSubmit -> %s (frame %ld)\n", vkres(r), frames);
            exit_code = 11;
            break;
        }

        /* --- present --- */
        VkPresentInfoKHR pi;
        memset(&pi, 0, sizeof pi);
        pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &sw.done[idx];
        pi.swapchainCount = 1;
        pi.pSwapchains = &sw.handle;
        pi.pImageIndices = &idx;
        InterlockedExchange(&g_watchdog_stage, WD_STAGE_QUEUE_PRESENT);
        r = pfn_vkQueuePresentKHR(queue, &pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
            g_resized = 1;
        } else if (r != VK_SUCCESS) {
            lg("FAIL: vkQueuePresentKHR -> %s (frame %ld)\n", vkres(r), frames);
            exit_code = 12;
            break;
        }

        frames++;
        InterlockedExchange(&g_watchdog_frame, frames);
        InterlockedExchange(&g_watchdog_stage, WD_STAGE_FRAME_COMPLETE);
        if (frames == 1)
            lg("frame 1: acquired image %u, submitted and presented OK\n", idx);
        double tn = now_ms();
        if (tn - t_last_report > 2000.0) {
            lg("  %ld frames, %.1f fps\n", frames, frames * 1000.0 / (tn - t_start));
            t_last_report = tn;
        }
        if (want_frames >= 0 && frames >= want_frames) break;
    }

    double elapsed = now_ms() - t_start;
    lg("\nframes rendered: %ld in %.0f ms (%.1f fps average)\n",
       frames, elapsed, frames > 0 ? frames * 1000.0 / elapsed : 0.0);

    if (exit_code == 0 && want_frames >= 0 && frames < want_frames) {
        lg("FAIL: asked for %ld frames, rendered %ld before the loop ended\n",
           want_frames, frames);
        exit_code = 13;
    }
    if (exit_code == 0)
        lg("OK\n");

    pfn_vkDeviceWaitIdle(g_dev);
    destroy_swap(&sw);
    pfn_vkDestroySemaphore(g_dev, acquired, NULL);
    pfn_vkDestroyPipeline(g_dev, pipe, NULL);
    pfn_vkDestroyShaderModule(g_dev, vs, NULL);
    pfn_vkDestroyShaderModule(g_dev, fs, NULL);
    pfn_vkDestroyRenderPass(g_dev, g_rp, NULL);
    pfn_vkDestroyDevice(g_dev, NULL);
    pfn_vkDestroySurfaceKHR(g_inst, surf, NULL);
    pfn_vkDestroyInstance(g_inst, NULL);
    if (g_log) fclose(g_log);
    return exit_code;
}
