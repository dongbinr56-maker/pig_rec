// Runs the actual hidden Win32 window with a deterministic input instead of camera.cpp.
#include "ui.h"
#include <commctrl.h>
#include <cstdio>
#include <filesystem>

static int phase = 0, captures = 0, result = 1;
static bool session_test = false, stalled = false, camera_open = false;
static int accepted = 0, pixel = 0;
static CameraOptions requested;
std::vector<CameraInfo> enumerate_cameras() { return {{3, "fixture", 17, 9, 30}}; }
CameraDevice::CameraDevice() = default;
CameraDevice::~CameraDevice() = default;
bool CameraDevice::open(int index, int, int, int) { return camera_open = index == 3; }
void CameraDevice::close() { camera_open = false; }
bool CameraDevice::is_open() const { return camera_open; }
void CameraDevice::apply_settings(int e, int g, int w, bool ae, bool aw, bool af) { requested = {e,g,w,ae,aw,af}; }
ControlRanges CameraDevice::ranges() const {
    auto r = profile_ranges;
    r[1] = {0, 200, 2, true}; // exercise discrete driver steps, not just unit ticks.
    return r;
}
std::string CameraDevice::backend() const { return "fixture"; }
SettingsSnapshot CameraDevice::snapshot() {
    SettingsSnapshot s;
    s.requested = requested;
    s.observed.exposure = requested.exposure;
    s.observed.gain = requested.gain + 3; // intentional difference from requested
    s.observed.focus = pixel; // independently check alignment against decoded video content
    s.observed.auto_exposure = requested.auto_exposure;
    s.observed.auto_focus = requested.auto_focus;
    s.set_ok.gain = true;
    s.source = "test_fixture";
    s.poll_begin_unix_us = FrameTime::now().unix_us;
    s.poll_end_unix_us = FrameTime::now().unix_us;
    return s;
}
bool CameraDevice::capture(cv::Mat& frame) {
    ++captures;
    if (session_test) {
        if (stalled || (g_config.recording && captures % 7 == 0)) return false;
        pixel = 30 + (captures % 45) * 4;
        frame = cv::Mat(120, 160, CV_8UC3, cv::Scalar(pixel,pixel,pixel));
        if (g_config.recording) ++accepted;
        return true;
    }
    if (phase == 2) return false;
    const cv::Size size = phase == 0 ? cv::Size(17, 9) : (phase == 1 ? cv::Size(3840, 2160) : cv::Size(640, 480));
    cv::Mat padded(size.height, size.width + 3, CV_8UC3, cv::Scalar(255, 0, 0));
    frame = padded(cv::Rect(1, 0, size.width, size.height)); // including non-packed rows
    frame.rowRange(0, size.height / 2).setTo(phase == 1 ? cv::Scalar(0, 255, 0) : cv::Scalar(0, 0, 255));
    return true;
}

static BOOL CALLBACK find_test_window(HWND window, LPARAM out) {
    if (!GetDlgItem(window, 21)) return TRUE;
    *reinterpret_cast<HWND*>(out) = window;
    return FALSE;
}

static void CALLBACK check(HWND, UINT, UINT_PTR timer, DWORD) {
    KillTimer(nullptr, timer);
    HWND main = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), find_test_window, reinterpret_cast<LPARAM>(&main));
    if (!main) { std::puts("Preview panel not found"); PostQuitMessage(1); return; }
    HWND panel = GetDlgItem(main, 21);
    bool controls = true;
    for (const int id : {6, 8, 10}) {
        wchar_t cls[64]{};
        GetClassNameW(GetDlgItem(main, id), cls, 64);
        if (wcscmp(cls, TRACKBAR_CLASSW) != 0) {
            std::printf("FAIL: control %d is not a slider\n", id);
            controls = false;
        }
    }
    if (controls) {
        HWND exposure = GetDlgItem(main, 6);
        SendMessageW(exposure, TBM_SETPOS, TRUE, SendMessageW(exposure, TBM_GETRANGEMIN, 0, 0));
        SendMessageW(main, WM_HSCROLL, TB_ENDTRACK, reinterpret_cast<LPARAM>(exposure));
        controls = g_config.exposure == -11;
        SendDlgItemMessageW(main, 11, BM_CLICK, 0, 0);
        controls = controls && g_config.auto_exposure && !IsWindowEnabled(exposure);
        SendDlgItemMessageW(main, 11, BM_CLICK, 0, 0);
        controls = controls && !g_config.auto_exposure && IsWindowEnabled(exposure);
    }
    if (!GetDlgItem(main, 22) || !GetDlgItem(main, 23)) {
        std::puts("FAIL: missing separate preview/recording FPS displays");
        controls = false;
    }
    RECT rc{};
    GetClientRect(panel, &rc);
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), rc.right, -rc.bottom, 1, 32, BI_RGB};
    void* pixels = nullptr;
    HBITMAP image = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &pixels, nullptr, 0);
    HGDIOBJ old = SelectObject(dc, image);
    const auto rgb = [&](int y) { return GetPixel(dc, rc.right / 2, y); };
    bool ok = dc && image && old && controls;
    for (phase = 0; phase < 4; ++phase) {
        const int before = captures;
        SendMessageW(main, WM_TIMER, 1, 0);
        // Ask this test process's child control to paint twice without reading another frame.
        for (int repaint = 0; repaint < 2; ++repaint) {
            PatBlt(dc, 0, 0, rc.right, rc.bottom, WHITENESS);
            SendMessageW(panel, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
            const COLORREF top = rgb(rc.bottom / 3), bottom = rgb(2 * rc.bottom / 3), bar = rgb(2);
            const COLORREF expected = phase == 2 ? RGB(0, 0, 0) : (phase == 1 ? RGB(0, 255, 0) : RGB(255, 0, 0));
            std::printf("phase=%d repaint=%d top=%06lx bottom=%06lx bar=%06lx\n", phase, repaint, top, bottom, bar);
            ok = ok && top == expected && bottom == (phase == 2 ? RGB(0, 0, 0) : RGB(0, 0, 255))
                    && bar == (phase == 3 ? expected : RGB(0, 0, 0)) && captures == before + 1;
        }
    }
    SelectObject(dc, old); DeleteObject(image); DeleteDC(dc);
    result = ok ? 0 : 1;
    DestroyWindow(main);
}

static void CALLBACK check_session(HWND, UINT, UINT_PTR timer, DWORD) {
    static std::chrono::steady_clock::time_point start;
    static int stage = 0;
    static double preview = -1, record = -1;
    HWND main = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), find_test_window, reinterpret_cast<LPARAM>(&main));
    if (!main) return;
    const auto now = std::chrono::steady_clock::now();
    const double sec = std::chrono::duration<double>(now-start).count();
    const auto rate = [&](int id) { wchar_t t[150]{}; GetDlgItemTextW(main, id, t, 150); const auto p = wcschr(t,L':'); double d=-1; if(p) swscanf_s(p+1,L"%lf",&d); return d; };
    if (!stage) {
        SendMessageW(main, WM_TIMER, 1, 0); // ensure the actual input size is known
        SendMessageW(main, WM_COMMAND, 1001, 0);
        if (!g_config.recording) { std::puts("FAIL: start did not activate recorder"); KillTimer(nullptr,timer); DestroyWindow(main); return; }
        start=now; stage=1;
    } else if (stage==1 && sec > .65) {
        HWND gain=GetDlgItem(main,8);
        SendMessageW(gain,TBM_SETPOS,TRUE,31); // driver range: 0 + 31*2 = 62
        SendMessageW(main,WM_HSCROLL,TB_ENDTRACK,reinterpret_cast<LPARAM>(gain));
        SendDlgItemMessageW(main,13,BM_CLICK,0,0); // request autofocus mid-session
        stage=2;
    } else if (stage==2 && sec > 2.85) {
        preview=rate(22); record=rate(23); stalled=true; stage=3;
    } else if (stage==3 && sec > 5.65) {
        const double idle_preview=rate(22), idle_record=rate(23);
        stalled=false;
        for (int i=0;i<3;++i) SendMessageW(main,WM_TIMER,1,0);
        SendMessageW(main,WM_COMMAND,1002,0);
        wchar_t t[192]{}; GetDlgItemTextW(main,23,t,192);
        std::printf("ACTIVE_PREVIEW=%.1f ACTIVE_RECORD=%.1f STALL_PREVIEW=%.1f STALL_RECORD=%.1f ACCEPTED=%d\n",preview,record,idle_preview,idle_record,accepted);
        result = preview>0 && preview<=5 && record>preview && idle_preview==0 && idle_record==0 && wcsstr(t,L"대기") && accepted>0 ? 0 : 1;
        KillTimer(nullptr,timer); DestroyWindow(main); return;
    }
    // Duplicate repaints must not increase the number of distinct preview frames.
    HWND panel=GetDlgItem(main,21);
    for (int i=0;i<3;++i) RedrawWindow(panel,nullptr,nullptr,RDW_INVALIDATE|RDW_UPDATENOW);
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && wcscmp(argv[1],L"--decode")==0) {
        cv::VideoCapture in(std::filesystem::path(argv[2]).u8string(),cv::CAP_FFMPEG);
        if (!in.isOpened()) return 2;
        cv::Mat f;
        while (in.read(f)) std::printf("PIXEL=%d\n",cvRound(cv::mean(f)[0]));
        return 0;
    }
    HDESK original=nullptr, isolated=nullptr;
    if (argc == 3 && wcscmp(argv[1],L"--session")==0) {
        session_test=true;
        g_config.width=1024; g_config.height=768; // requests differ from actual 160x120 frames
        g_config.fps=24; g_config.preview_max_fps=4; g_config.segment_seconds=1;
        g_config.save_dir=std::filesystem::path(argv[2]).u8string();
        original=GetThreadDesktop(GetCurrentThreadId());
        auto name=L"PigRecTest-" + std::to_wstring(GetCurrentProcessId());
        isolated=CreateDesktopW(name.c_str(),nullptr,nullptr,0,GENERIC_ALL,nullptr);
        if (!isolated || !SetThreadDesktop(isolated)) return 3; // never activate a test on the user's desktop
    }
    if (!SetTimer(nullptr, 0, session_test?70:100, session_test?check_session:check)) return 1;
    MainWindow window(GetModuleHandleW(nullptr), session_test?SW_SHOWNOACTIVATE:SW_HIDE, g_config);
    const int status = window.run();
    if (isolated) { SetThreadDesktop(original); CloseDesktop(isolated); }
    return status == 0 ? result : status;
}
