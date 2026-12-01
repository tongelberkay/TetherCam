#include "tray.h"

#include <windows.h>
#include <shellapi.h>

#include <vector>

namespace {

constexpr UINT kTrayMsg = WM_APP + 1;
constexpr UINT_PTR kTimer = 1;

enum MenuId : UINT {
    kIdTorch = 100,
    kIdCenterStage,
    kIdInstall,
    kIdAppStart,
    kIdAppStop,
    kIdScreenOn,
    kIdScreenOff,
    kIdReboot,
    kIdPowerOff,
    kIdIdleStandby,
    kIdIdleStopApp,
    kIdLog,
    kIdExit,
};

const TrayActions* g_actions = nullptr;
const std::function<bool()>* g_quit = nullptr;
NOTIFYICONDATAW g_nid{};
HICON g_icon = nullptr;
int g_iconKind = -1;
std::wstring g_tip;

// Small camera glyph tinted by state, drawn at runtime so the app needs no .ico file.
HICON MakeIcon(COLORREF color) {
    const int s = GetSystemMetrics(SM_CXSMICON);
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), s, -s, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP color32 = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HBITMAP old = static_cast<HBITMAP>(SelectObject(dc, color32));

    HBRUSH body = CreateSolidBrush(color);
    HBRUSH lens = CreateSolidBrush(RGB(30, 30, 30));
    HPEN none = static_cast<HPEN>(GetStockObject(NULL_PEN));
    SelectObject(dc, none);
    SelectObject(dc, body);
    RoundRect(dc, s / 16, s * 4 / 16, s * 12 / 16, s * 14 / 16, s / 4, s / 4);   // body
    POINT tri[] = {{s * 11 / 16, s * 9 / 16}, {s, s * 5 / 16}, {s, s * 13 / 16}};  // video "horn"
    Polygon(dc, tri, 3);
    SelectObject(dc, lens);
    Ellipse(dc, s * 3 / 16, s * 6 / 16, s * 9 / 16, s * 12 / 16);
    // GDI leaves alpha at 0; mark every drawn pixel opaque.
    auto px = static_cast<DWORD*>(bits);
    for (int i = 0; i < s * s; ++i)
        if (px[i] & 0x00FFFFFF) px[i] |= 0xFF000000;

    SelectObject(dc, old);
    std::vector<BYTE> zeros(size_t((s + 15) / 16) * 2 * s);  // all-opaque AND mask; alpha decides
    HBITMAP mask = CreateBitmap(s, s, 1, 1, zeros.data());
    ICONINFO ii{TRUE, 0, 0, mask, color32};
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color32);
    DeleteObject(body);
    DeleteObject(lens);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    return icon;
}

void Refresh(HWND hwnd, bool force) {
    TrayState st = g_actions->state();
    int kind = st.streaming ? 2 : st.connected ? 1 : 0;
    std::wstring tip = L"Tethercam - " + st.status;
    if (!force && kind == g_iconKind && tip == g_tip) return;

    if (kind != g_iconKind) {
        static const COLORREF colors[] = {RGB(140, 140, 140), RGB(230, 160, 30), RGB(40, 180, 90)};
        if (g_icon) DestroyIcon(g_icon);
        g_icon = MakeIcon(colors[kind]);
        g_iconKind = kind;
    }
    g_tip = tip;
    g_nid.hWnd = hwnd;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    g_nid.hIcon = g_icon;
    lstrcpynW(g_nid.szTip, tip.c_str(), ARRAYSIZE(g_nid.szTip));
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

void ShowMenu(HWND hwnd) {
    TrayState st = g_actions->state();
    UINT adb = st.adb ? 0 : MF_GRAYED;

    HMENU app = CreatePopupMenu();
    AppendMenuW(app, MF_STRING | adb, kIdAppStart, L"Start");
    AppendMenuW(app, MF_STRING | adb, kIdAppStop, L"Stop");
    HMENU screen = CreatePopupMenu();
    AppendMenuW(screen, MF_STRING | adb, kIdScreenOn, L"Wake");
    AppendMenuW(screen, MF_STRING | adb, kIdScreenOff, L"Turn off (keeps streaming)");
    HMENU power = CreatePopupMenu();
    AppendMenuW(power, MF_STRING | adb, kIdReboot, L"Reboot");
    AppendMenuW(power, MF_STRING | adb, kIdPowerOff, L"Power off...");

    HMENU idle = CreatePopupMenu();
    AppendMenuW(idle, MF_STRING | (st.idleStopApp ? 0 : MF_CHECKED), kIdIdleStandby, L"Keep phone app on standby");
    AppendMenuW(idle, MF_STRING | (st.idleStopApp ? MF_CHECKED : 0) | (st.idleStopAvailable ? 0 : MF_GRAYED), kIdIdleStopApp,
                L"Stop phone app (USB only)");

    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, st.status.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    // Only shown while a phone without the app is plugged in.
    if (st.appMissing || st.appOutdated || st.installing) {
        AppendMenuW(m, MF_STRING | (st.installing ? MF_GRAYED : 0), kIdInstall,
                    st.installing ? L"Installing phone app..."
                    : st.appMissing ? L"Install phone app"
                                    : L"Update phone app");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(m, MF_STRING | (st.torch ? MF_CHECKED : 0) | (st.connected ? 0 : MF_GRAYED), kIdTorch, L"Flashlight");
    AppendMenuW(m, MF_STRING | (st.centerStage ? MF_CHECKED : 0) | (st.connected ? 0 : MF_GRAYED), kIdCenterStage,
                L"Center Stage");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_POPUP | adb, reinterpret_cast<UINT_PTR>(app), L"Phone app");
    AppendMenuW(m, MF_POPUP | adb, reinterpret_cast<UINT_PTR>(screen), L"Phone screen");
    AppendMenuW(m, MF_POPUP | adb, reinterpret_cast<UINT_PTR>(power), L"Phone power");
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(idle), L"When idle");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kIdLog, L"Open log");
    AppendMenuW(m, MF_STRING, kIdExit, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);  // required so the menu closes when clicking elsewhere
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(m);  // destroys the submenus too

    const TrayActions& a = *g_actions;
    switch (cmd) {
        case kIdTorch: a.toggleTorch(); break;
        case kIdCenterStage: a.toggleCenterStage(); break;
        case kIdInstall: a.installApp(); break;
        case kIdAppStart: a.startApp(); break;
        case kIdAppStop: a.stopApp(); break;
        case kIdScreenOn: a.screenOn(); break;
        case kIdScreenOff: a.screenOff(); break;
        case kIdReboot: a.reboot(); break;
        case kIdPowerOff:
            if (MessageBoxW(hwnd, L"Power off the phone?\n\nIt can't be turned back on from the PC.", L"Tethercam",
                            MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) == IDOK)
                a.powerOff();
            break;
        case kIdIdleStandby: a.setIdleStopApp(false); break;
        case kIdIdleStopApp: a.setIdleStopApp(true); break;
        case kIdLog: a.openLog(); break;
        case kIdExit: PostQuitMessage(0); break;
    }
    Refresh(hwnd, false);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    static UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (msg == taskbarCreated) {  // Explorer restarted: re-add the icon
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        Refresh(hwnd, true);
        return 0;
    }
    switch (msg) {
        case kTrayMsg:
            if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP) ShowMenu(hwnd);
            return 0;
        case WM_TIMER:
            if ((*g_quit)()) PostQuitMessage(0);
            else Refresh(hwnd, false);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int RunTray(const TrayActions& actions, const std::function<bool()>& quit) {
    g_actions = &actions;
    g_quit = &quit;

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TethercamTray";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"Tethercam", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);

    g_icon = MakeIcon(RGB(140, 140, 140));
    g_iconKind = 0;
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    g_nid.uCallbackMessage = kTrayMsg;
    g_nid.hIcon = g_icon;
    lstrcpynW(g_nid.szTip, L"Tethercam", ARRAYSIZE(g_nid.szTip));
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    SetTimer(hwnd, kTimer, 500, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    DestroyIcon(g_icon);
    DestroyWindow(hwnd);
    return 0;
}
