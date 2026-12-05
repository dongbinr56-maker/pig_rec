#ifndef PIGREC_UI_H
#define PIGREC_UI_H

#include <windows.h>
#include <string>
#include <chrono>
#include <cstdint>
#include <optional>
#include "app.h"
#include "camera.h"
#include "recorder.h"
#include "options.h"

// 메인 윈도우: 카메라 제어, 프리뷰, 녹화 시작/중단, ROSC 기준 시간, QC 상태 표시
class MainWindow {
public:
    MainWindow(HINSTANCE hInstance, int nCmdShow, AppConfig& config);
    ~MainWindow();

    int run();

private:
    HINSTANCE hInst_;
    int show_cmd_;
    HWND hwnd_ = nullptr;
    HWND hwnd_preview_ = nullptr;
    cv::Mat preview_bgra_; // Owned display pixels, independent of the recorder's frame.
    AppConfig& config_;

    CameraDevice camera_;
    Recorder recorder_;
    ControlRanges slider_ranges_ = profile_ranges;
    cv::Size last_size_{};
    using Clock = std::chrono::steady_clock;
    struct Rate {
        Clock::time_point since = Clock::now();
        unsigned count = 0;
        std::optional<double> fps;
        bool sample(Clock::time_point now);
    } preview_rate_, record_rate_;
    uint64_t preview_number_ = 0, painted_number_ = 0;
    Clock::time_point next_preview_{};

    // UI 컨트롤 핸들
    HWND hwnd_cam_list_ = nullptr;
    HWND hwnd_start_btn_ = nullptr;
    HWND hwnd_stop_btn_ = nullptr;
    HWND hwnd_rosc_edit_ = nullptr;
    HWND hwnd_qc_text_ = nullptr;

    bool recording_ = false;
    UINT_PTR timer_id_ = 0;

    // Win32 메시지 핸들러
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handle_message(UINT msg, WPARAM wParam, LPARAM lParam);

    void on_create(HWND hwnd);
    void on_destroy();
    void on_timer();
    void on_start_recording();
    void on_stop_recording();
    void update_preview(const cv::Mat& frame);
    void paint_preview(const DRAWITEMSTRUCT& item);
    void update_qc_display();
    void apply_camera_settings();
    void open_selected_camera();
    void configure_sliders();
    void update_options(bool apply);
    void set_capture_timer();
    void update_rates(bool force = false);
    void show_mode();
    void choose_directory();
};

#endif // PIGREC_UI_H
