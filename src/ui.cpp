#include "ui.h"
#include <commctrl.h>
#include <shlobj.h>
#include <algorithm>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <chrono>
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace {
constexpr int sliders[] = {6, 8, 10};
constexpr const wchar_t* captions[] = {L"노출", L"게인", L"화이트밸런스"};
HMENU child_id(int id) { return reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)); }
std::wstring field_text(HWND field) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(field)) + 1, L'\0');
    const int n = GetWindowTextW(field, text.data(), static_cast<int>(text.size()));
    text.resize(n);
    return text;
}
std::wstring utf8_text(const std::string& text) {
    return std::filesystem::u8path(text).wstring();
}
}

MainWindow::MainWindow(HINSTANCE hInstance, int nCmdShow, AppConfig& config)
    : hInst_(hInstance), show_cmd_(nCmdShow), config_(config) {}

MainWindow::~MainWindow() {
    if (recorder_.is_recording()) recorder_.stop();
    camera_.close();
}

int MainWindow::run() {
    WNDCLASSEXW wcx = {};
    wcx.cbSize = sizeof(wcx);
    wcx.lpfnWndProc = wnd_proc;
    wcx.hInstance = hInst_;
    wcx.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wcx.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wcx.lpszClassName = L"PigRecMain";
    RegisterClassExW(&wcx);

    hwnd_ = CreateWindowExW(0, L"PigRecMain",
        L"Pig Rec - 돼지 뇌겉질 현미경 24시간 녹화",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1400, 800,
        nullptr, nullptr, hInst_, this);
    if (!hwnd_) return 1;

    ShowWindow(hwnd_, show_cmd_);
    UpdateWindow(hwnd_);

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK MainWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_CREATE) {
        CREATESTRUCTW* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        MainWindow* self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->on_create(hwnd);
        return 0;
    }
    MainWindow* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);
    return self->handle_message(msg, wParam, lParam);
}

LRESULT MainWindow::handle_message(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: on_create(hwnd_); return 0;
        case WM_DESTROY: on_destroy(); PostQuitMessage(0); return 0;
        case WM_TIMER:
            if (wParam == 1) on_timer();
            if (wParam == 2) update_rates();
            return 0;
        case WM_HSCROLL:
            if (lParam) {
                const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lParam));
                if (id == 6 || id == 8 || id == 10) update_options(LOWORD(wParam) != TB_THUMBTRACK);
            }
            return 0;
        case WM_DRAWITEM:
            if (wParam == 21) {
                paint_preview(*reinterpret_cast<const DRAWITEMSTRUCT*>(lParam));
                return TRUE;
            }
            return DefWindowProcW(hwnd_, msg, wParam, lParam);
        case WM_COMMAND:
            if (LOWORD(wParam) == 2 && HIWORD(wParam) == CBN_SELCHANGE && !recording_) open_selected_camera();
            if (LOWORD(wParam) >= 11 && LOWORD(wParam) <= 13 && HIWORD(wParam) == BN_CLICKED) update_options(true);
            if (LOWORD(wParam) == 16 && !recording_) choose_directory();
            if (LOWORD(wParam) == 1001) on_start_recording();
            if (LOWORD(wParam) == 1002) on_stop_recording();
            return 0;
        default: return DefWindowProcW(hwnd_, msg, wParam, lParam);
    }
}

void MainWindow::on_create(HWND hwnd) {
    hwnd_ = hwnd;  // WM_CREATE arrives before CreateWindowExW returns.
    INITCOMMONCONTROLSEX cc{sizeof(cc), ICC_BAR_CLASSES};
    InitCommonControlsEx(&cc);

    // 왼쪽 컨트롤 패널
    int cx = 20, cy = 20, cw = 360, ch = 30;

    CreateWindowW(L"STATIC", L"카메라", WS_VISIBLE | WS_CHILD,
        cx, cy, cw, ch, hwnd_, (HMENU)1, hInst_, nullptr);
    hwnd_cam_list_ = CreateWindowW(L"COMBOBOX", nullptr,
        WS_VISIBLE | WS_CHILD | WS_BORDER | CBS_DROPDOWNLIST,
        cx, cy + 30, cw, 200, hwnd_, (HMENU)2, hInst_, nullptr);

    // 카메라 열거 및 콤보 채우기
    auto cams = enumerate_cameras();
    int selected = 0;
    for (size_t i = 0; i < cams.size(); ++i) {
        std::wstring item = std::wstring(cams[i].name.begin(), cams[i].name.end())
            + L" (" + std::to_wstring(cams[i].width) + L"x" + std::to_wstring(cams[i].height)
            + L" @" + std::to_wstring(static_cast<int>(cams[i].fps)) + L"fps)";
        const auto row = SendMessageW(hwnd_cam_list_, CB_ADDSTRING, 0, (LPARAM)item.c_str());
        if (row >= 0) {
            SendMessageW(hwnd_cam_list_, CB_SETITEMDATA, row, cams[i].index);
            if (cams[i].index == config_.camera_index) selected = static_cast<int>(row);
        }
    }
    if (!cams.empty()) {
        SendMessageW(hwnd_cam_list_, CB_SETCURSEL, selected, 0);
    }

    // 해상도/프레임
    CreateWindowW(L"STATIC", L"카메라 요청 모드 / 수신 해상도", WS_VISIBLE | WS_CHILD,
        cx, cy + 67, cw, 22, hwnd_, (HMENU)3, hInst_, nullptr);
    CreateWindowW(L"STATIC", L"", WS_VISIBLE | WS_CHILD,
        cx, cy + 92, cw, 45, hwnd_, (HMENU)4, hInst_, nullptr);

    // 촬영 옵션 (수동 고정)
    cy += 145;
    for (const int id : sliders) {
        CreateWindowW(L"STATIC", L"", WS_VISIBLE | WS_CHILD,
            cx, cy, 158, ch, hwnd_, child_id(id - 1), hInst_, nullptr);
        CreateWindowW(TRACKBAR_CLASSW, L"", WS_VISIBLE | WS_CHILD | WS_TABSTOP | TBS_NOTICKS,
            cx + 158, cy, cw - 158, ch, hwnd_, child_id(id), hInst_, nullptr);
        cy += 34;
    }
    cy += 6;
    HWND hwnd_auto_exp = CreateWindowW(L"BUTTON", L"자동 노출", WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX,
        cx, cy, 100, ch, hwnd_, (HMENU)11, hInst_, nullptr);
    SendMessageW(hwnd_auto_exp, BM_SETCHECK, config_.auto_exposure ? BST_CHECKED : BST_UNCHECKED, 0);

    HWND hwnd_auto_wb = CreateWindowW(L"BUTTON", L"자동 WB", WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX,
        cx + 120, cy, 100, ch, hwnd_, (HMENU)12, hInst_, nullptr);
    SendMessageW(hwnd_auto_wb, BM_SETCHECK, config_.auto_wb ? BST_CHECKED : BST_UNCHECKED, 0);

    HWND hwnd_auto_focus = CreateWindowW(L"BUTTON", L"자동 포커스", WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX,
        cx + 240, cy, 100, ch, hwnd_, (HMENU)13, hInst_, nullptr);
    SendMessageW(hwnd_auto_focus, BM_SETCHECK, config_.auto_focus ? BST_CHECKED : BST_UNCHECKED, 0);

    // 저장 경로
    cy += 55;
    CreateWindowW(L"STATIC", L"저장 경로", WS_VISIBLE | WS_CHILD,
        cx, cy, cw, ch, hwnd_, (HMENU)14, hInst_, nullptr);
    CreateWindowW(L"EDIT", utf8_text(config_.save_dir).c_str(),
        WS_VISIBLE | WS_CHILD | WS_BORDER, cx, cy + 30, cw - 80, ch, hwnd_, (HMENU)15, hInst_, nullptr);
    CreateWindowW(L"BUTTON", L"찾아보기", WS_VISIBLE | WS_CHILD,
        cx + cw - 80, cy + 30, 70, ch, hwnd_, (HMENU)16, hInst_, nullptr);

    // ROSC 기준 시간
    cy += 80;
    CreateWindowW(L"STATIC", L"ROSC 시각 (YYYY-MM-DD HH:MM:SS)", WS_VISIBLE | WS_CHILD,
        cx, cy, cw, ch, hwnd_, (HMENU)17, hInst_, nullptr);
    hwnd_rosc_edit_ = CreateWindowW(L"EDIT",
        std::wstring(config_.rosc_time.begin(), config_.rosc_time.end()).c_str(),
        WS_VISIBLE | WS_CHILD | WS_BORDER, cx, cy + 30, cw, ch, hwnd_, (HMENU)18, hInst_, nullptr);

    // 시작/중지 버튼
    cy += 80;
    hwnd_start_btn_ = CreateWindowW(L"BUTTON", L"녹화 시작", WS_VISIBLE | WS_CHILD,
        cx, cy, 160, 40, hwnd_, (HMENU)1001, hInst_, nullptr);
    hwnd_stop_btn_ = CreateWindowW(L"BUTTON", L"녹화 중지", WS_VISIBLE | WS_CHILD,
        cx + 180, cy, 160, 40, hwnd_, (HMENU)1002, hInst_, nullptr);
    EnableWindow(hwnd_stop_btn_, FALSE);

    // QC 상태 표시
    cy += 60;
    CreateWindowW(L"STATIC", L"QC 상태", WS_VISIBLE | WS_CHILD,
        cx, cy, cw, ch, hwnd_, (HMENU)19, hInst_, nullptr);
    hwnd_qc_text_ = CreateWindowW(L"STATIC", L"대기 중",
        WS_VISIBLE | WS_CHILD, cx, cy + 30, cw, 60, hwnd_, (HMENU)20, hInst_, nullptr);

    // 오른쪽 프리뷰 영역
    CreateWindowW(L"STATIC", L"", WS_VISIBLE | WS_CHILD, 400, 14, 265, 27, hwnd_, (HMENU)22, hInst_, nullptr);
    CreateWindowW(L"STATIC", L"", WS_VISIBLE | WS_CHILD, 670, 14, 650, 27, hwnd_, (HMENU)23, hInst_, nullptr);
    hwnd_preview_ = CreateWindowW(L"STATIC", L"카메라 미리보기",
        WS_VISIBLE | WS_CHILD | SS_OWNERDRAW | WS_BORDER,
        400, 45, 928, 696, hwnd_, (HMENU)21, hInst_, nullptr);

    open_selected_camera();
    set_capture_timer();
    SetTimer(hwnd_, 2, 250, nullptr);
    update_rates(true);
}

void MainWindow::on_destroy() {
    if (timer_id_) KillTimer(hwnd_, timer_id_);
    KillTimer(hwnd_, 2);
    recorder_.stop();
    camera_.close();
}

void MainWindow::on_timer() {
    cv::Mat frame;
    if (!camera_.is_open() || !camera_.capture(frame)) frame.release();
    const auto arrived = FrameTime::now(); // timestamp the host read, before driver polls or image processing.
    if (frame.size() != last_size_) {
        last_size_ = frame.size();
        show_mode();
    }
    if (recording_ && !frame.empty()) {
        const auto settings = camera_.snapshot();
        if (!recorder_.write_frame(frame, arrived, settings)) {
            const auto why = utf8_text(recorder_.error());
            on_stop_recording();
            SetWindowTextW(hwnd_qc_text_, (L"녹화 오류로 중지: " + why).c_str());
        } else {
            ++record_rate_.count;
            update_qc_display();
        }
    } else if (recording_ && frame.empty()) {
        SetWindowTextW(hwnd_qc_text_, L"영상 수신 대기 — 이 구간은 녹화되지 않습니다.");
    }
    if (!recording_ || frame.empty() || arrived.steady >= next_preview_) {
        update_preview(frame);
        if (!frame.empty())
            next_preview_ = arrived.steady + std::chrono::microseconds(1000000 / std::clamp(config_.preview_max_fps, 1, 1000));
    }
}

static cv::Size fit_preview(cv::Size image, int width, int height) {
    const double scale = std::min(double(width) / image.width, double(height) / image.height);
    return {std::max(1, cvRound(image.width * scale)), std::max(1, cvRound(image.height * scale))};
}

void MainWindow::update_preview(const cv::Mat& frame) {
    if (frame.empty() || (frame.type() != CV_8UC1 && frame.type() != CV_8UC3 && frame.type() != CV_8UC4)) {
        if (preview_bgra_.empty()) return;
        preview_bgra_.release(); // Do not present a stale frame as live.
    } else {
        RECT box{};
        if (!GetClientRect(hwnd_preview_, &box) || !box.right || !box.bottom) return;
        cv::Mat small;
        if (frame.cols > box.right || frame.rows > box.bottom)
            cv::resize(frame, small, fit_preview(frame.size(), box.right, box.bottom), 0, 0, cv::INTER_LINEAR);
        const cv::Mat& src = small.empty() ? frame : small;
        if (src.channels() == 4) src.copyTo(preview_bgra_);
        else cv::cvtColor(src, preview_bgra_, src.channels() == 3 ? cv::COLOR_BGR2BGRA : cv::COLOR_GRAY2BGRA);
        ++preview_number_;
    }
    InvalidateRect(hwnd_preview_, nullptr, FALSE);
}

void MainWindow::paint_preview(const DRAWITEMSTRUCT& item) {
    RECT box = item.rcItem;
    const int w = box.right - box.left, h = box.bottom - box.top;
    if (w <= 0 || h <= 0) return;
    const int saved = SaveDC(item.hDC);
    if (!saved) return;
    HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    if (preview_bgra_.empty()) {
        FillRect(item.hDC, &box, black);
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, RGB(230, 230, 230));
        DrawTextW(item.hDC, L"카메라 영상 대기 중", -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        RestoreDC(item.hDC, saved);
        return;
    }
    const cv::Size fit = fit_preview(preview_bgra_.size(), w, h);
    const int x = box.left + (w - fit.width) / 2, y = box.top + (h - fit.height) / 2;
    BITMAPINFO bi{}; // top-down, DWORD-aligned BGRA for Win32, also for odd input widths.
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), preview_bgra_.cols, -preview_bgra_.rows, 1, 32, BI_RGB};
    SetStretchBltMode(item.hDC, COLORONCOLOR);
    const int lines = StretchDIBits(item.hDC, x, y, fit.width, fit.height, 0, 0, preview_bgra_.cols, preview_bgra_.rows,
                                   preview_bgra_.data, &bi, DIB_RGB_COLORS, SRCCOPY);
    // Count a distinct frame once on the real panel, not a repaint, screenshot or minimized window.
    if (lines > 0 && painted_number_ != preview_number_ && WindowFromDC(item.hDC) == hwnd_preview_
        && IsWindowVisible(hwnd_preview_) && !IsIconic(hwnd_)) {
        painted_number_ = preview_number_;
        ++preview_rate_.count;
    }
    // Clear only the letterbox; don't flash black underneath each live frame.
    ExcludeClipRect(item.hDC, x, y, x + fit.width, y + fit.height);
    FillRect(item.hDC, &box, black);
    RestoreDC(item.hDC, saved);
}

void MainWindow::on_start_recording() {
    if (recording_) return;
    if (!camera_.is_open() || last_size_.empty()) {
        SetWindowTextW(hwnd_qc_text_, L"시작할 수 없습니다: 카메라에서 수신한 영상이 없습니다.");
        return;
    }
    config_.save_dir = std::filesystem::path(field_text(GetDlgItem(hwnd_, 15))).u8string();
    config_.rosc_time = std::filesystem::path(field_text(hwnd_rosc_edit_)).u8string();
    if (config_.save_dir.empty()) {
        SetWindowTextW(hwnd_qc_text_, L"녹화와 로그를 저장할 폴더를 선택해 주세요.");
        return;
    }
    update_options(true);
    if (!recorder_.start(config_, last_size_, camera_.backend(), slider_ranges_, camera_.snapshot())) {
        SetWindowTextW(hwnd_qc_text_, (L"녹화 시작 실패: " + utf8_text(recorder_.error())).c_str());
        return;
    }
    recording_ = config_.recording = true;
    record_rate_ = {};
    next_preview_ = {};
    set_capture_timer();
    EnableWindow(hwnd_start_btn_, FALSE);
    EnableWindow(hwnd_stop_btn_, TRUE);
    for (int id : {2, 15, 16, 18}) EnableWindow(GetDlgItem(hwnd_, id), FALSE);
    update_rates(true);
    SetWindowTextW(hwnd_qc_text_, L"녹화 중 — 시작 설정 기록 완료");
    if (!g_ini_path.empty()) save_config(g_ini_path);
}

void MainWindow::on_stop_recording() {
    if (!recording_) return;
    const bool flushed = recorder_.stop();
    recording_ = config_.recording = false;
    set_capture_timer();
    EnableWindow(hwnd_start_btn_, TRUE);
    EnableWindow(hwnd_stop_btn_, FALSE);
    for (int id : {2, 15, 16, 18}) EnableWindow(GetDlgItem(hwnd_, id), TRUE);
    if (!g_ini_path.empty()) save_config(g_ini_path);
    update_rates(true);
    const std::wstring status = flushed ? L"녹화 중지됨" : L"로그 마감 오류: " + utf8_text(recorder_.error());
    SetWindowTextW(hwnd_qc_text_, status.c_str());
}

void MainWindow::update_qc_display() {
    const auto& qc = recorder_.last_qc();
    std::wstring status;
    status += qc.brightness_drift ? L"[밝기 드리프트] " : L"";
    status += qc.saturation_drift ? L"[채도 드리프트] " : L"";
    status += qc.focus_loss ? L"[초점 손실] " : L"";
    status += qc.glare ? L"[반사광/과노출] " : L"";
    if (status.empty()) status = L"정상";
    SetWindowTextW(hwnd_qc_text_, status.c_str());
}

void MainWindow::apply_camera_settings() {
    camera_.apply_settings(config_.exposure, config_.gain, config_.white_balance,
        config_.auto_exposure, config_.auto_wb, config_.auto_focus);
}

void MainWindow::open_selected_camera() {
    camera_.close();
    update_preview({});
    last_size_ = {};
    preview_rate_ = {};
    const auto row = SendMessageW(hwnd_cam_list_, CB_GETCURSEL, 0, 0);
    if (row != CB_ERR) {
        config_.camera_index = static_cast<int>(SendMessageW(hwnd_cam_list_, CB_GETITEMDATA, row, 0));
        camera_.open(config_.camera_index, config_.width, config_.height, config_.fps);
    }
    configure_sliders();
    show_mode();
    SetWindowTextW(hwnd_qc_text_, camera_.is_open() ? L"대기 중" : L"카메라 연결을 확인해 주세요.");
}

void MainWindow::configure_sliders() {
    slider_ranges_ = camera_.ranges();
    const int values[] = {config_.exposure, config_.gain, config_.white_balance};
    for (size_t i = 0; i < slider_ranges_.size(); ++i) {
        const auto& r = slider_ranges_[i];
        const HWND bar = GetDlgItem(hwnd_, sliders[i]);
        const int positions = (r.max - r.min) / r.step;
        SendMessageW(bar, TBM_SETRANGEMIN, FALSE, 0);
        SendMessageW(bar, TBM_SETRANGEMAX, FALSE, positions);
        SendMessageW(bar, TBM_SETPAGESIZE, 0, std::max(1, positions / 20));
        SendMessageW(bar, TBM_SETPOS, TRUE, (std::clamp(values[i], r.min, r.max) - r.min) / r.step);
    }
    update_options(true);
}

void MainWindow::update_options(bool apply) {
    int* values[] = {&config_.exposure, &config_.gain, &config_.white_balance};
    for (size_t i = 0; i < slider_ranges_.size(); ++i) {
        const auto& r = slider_ranges_[i];
        const auto index = static_cast<int>(SendDlgItemMessageW(hwnd_, sliders[i], TBM_GETPOS, 0, 0));
        const int value = r.min + index * r.step;
        auto label = std::wstring(captions[i]) + L": " + std::to_wstring(value) + (i == 2 ? L" K" : L"");
        SetDlgItemTextW(hwnd_, sliders[i] - 1, label.c_str());
        if (apply) *values[i] = value;
    }
    if (!apply) return; // a drag previews the selection; release commits it once.
    config_.auto_exposure = IsDlgButtonChecked(hwnd_, 11) == BST_CHECKED;
    config_.auto_wb = IsDlgButtonChecked(hwnd_, 12) == BST_CHECKED;
    config_.auto_focus = IsDlgButtonChecked(hwnd_, 13) == BST_CHECKED;
    EnableWindow(GetDlgItem(hwnd_, 6), !config_.auto_exposure);
    EnableWindow(GetDlgItem(hwnd_, 10), !config_.auto_wb);
    apply_camera_settings();
}

void MainWindow::set_capture_timer() {
    // Poll at the requested capture rate while recording; preview updates have their own cap.
    const int hz = recording_ ? config_.fps : config_.preview_max_fps;
    timer_id_ = SetTimer(hwnd_, 1, 1000 / std::clamp(hz, 1, 1000), nullptr);
}

void MainWindow::show_mode() {
    auto mode = std::to_wstring(config_.width) + L"×" + std::to_wstring(config_.height)
        + L" @ " + std::to_wstring(config_.fps) + L" FPS (요청)\r\n수신: ";
    mode += last_size_.empty() ? L"대기" : std::to_wstring(last_size_.width) + L"×" + std::to_wstring(last_size_.height);
    SetDlgItemTextW(hwnd_, 4, mode.c_str());
}

bool MainWindow::Rate::sample(Clock::time_point now) {
    const double seconds = std::chrono::duration<double>(now - since).count();
    if (seconds < 1.0) return false;
    fps = count / seconds;
    count = 0;
    since = now;
    return true;
}

void MainWindow::update_rates(bool force) {
    const auto now = Clock::now();
    auto rate_text = [](const Rate& r) {
        if (!r.fps) return std::wstring(L"측정 중");
        wchar_t buf[48]{};
        swprintf_s(buf, L"%.1f FPS", *r.fps);
        return std::wstring(buf);
    };
    if (preview_rate_.sample(now) || force) {
        SetDlgItemTextW(hwnd_, 22, (L"미리보기 실측: " + rate_text(preview_rate_)).c_str());
    }
    if ((recording_ && record_rate_.sample(now)) || force) {
        const auto rate = recording_ ? rate_text(record_rate_) : L"대기";
        const auto text = L"녹화 실측: " + rate + L"    |    파일 재생 기준: " + std::to_wstring(config_.fps) + L" FPS";
        SetDlgItemTextW(hwnd_, 23, text.c_str());
    }
}

void MainWindow::choose_directory() {
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd_;
    bi.lpszTitle = L"녹화와 로그를 저장할 상위 폴더를 선택하세요.";
    bi.ulFlags = BIF_RETURNONLYFSDIRS;
    PIDLIST_ABSOLUTE item = SHBrowseForFolderW(&bi);
    if (!item) return;
    wchar_t path[MAX_PATH]{};
    if (SHGetPathFromIDListW(item, path)) SetDlgItemTextW(hwnd_, 15, path);
    CoTaskMemFree(item);
}
