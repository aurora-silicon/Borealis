/* Continuous GDI repaint window: a DEPENDABLE compositing load.
 *
 * The PowerShell/WinForms spinner used before kept exiting on its own, which
 * left the desktop idle and made every "CDD_PRESENT entry=0" reading useless
 * (an idle desktop is not evidence about the display path).  This is a plain
 * Win32 app with no runtime dependencies: it owns a visible window and repaints
 * it on every tick for a bounded number of seconds, then exits cleanly.
 *
 * GDI on purpose: it drives the CDD blt path, which is what the source-alias
 * probe hooks.  It does NOT generate GPU command submission -- use a D3D load
 * for that.
 *
 * usage: spinwin.exe [seconds]   (default 30)
 */
#include <windows.h>

static ULONGLONG g_deadline;
static unsigned g_frame;

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        HBRUSH brush;

        GetClientRect(hwnd, &rc);
        /* Cycle colours so every frame differs: a static fill can be elided
         * upstream and would not prove the pixels moved. */
        brush = CreateSolidBrush(RGB((g_frame * 7u) & 0xff,
                                     (g_frame * 3u) & 0xff,
                                     (g_frame * 11u) & 0xff));
        FillRect(dc, &rc, brush);
        DeleteObject(brush);
        EndPaint(hwnd, &ps);
        g_frame++;
        return 0;
    }
    case WM_TIMER:
        if (GetTickCount64() >= g_deadline) {
            PostQuitMessage(0);
            return 0;
        }
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    WNDCLASSEXW wc;
    HWND hwnd;
    MSG msg;
    unsigned seconds = 30u;

    (void)prev;
    (void)show;
    if (cmd != NULL && cmd[0] != L'\0') {
        unsigned parsed = 0u;
        const WCHAR *p = cmd;

        while (*p >= L'0' && *p <= L'9')
            parsed = parsed * 10u + (unsigned)(*p++ - L'0');
        if (parsed != 0u)
            seconds = parsed;
    }
    g_deadline = GetTickCount64() + (ULONGLONG)seconds * 1000ull;

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"AuroraSpinWin";
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    if (RegisterClassExW(&wc) == 0)
        return 1;

    hwnd = CreateWindowExW(WS_EX_TOPMOST, L"AuroraSpinWin", L"aurora-spin",
                           WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           40, 40, 1200, 800, NULL, NULL, inst, NULL);
    if (hwnd == NULL)
        return 1;
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    /* ~60 Hz. USER_TIMER_MINIMUM keeps this honest if the system clamps. */
    SetTimer(hwnd, 1, 16, NULL);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
