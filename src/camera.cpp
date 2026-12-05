#include "camera.h"
#include <chrono>
#include <cmath>
#include <limits>

std::vector<CameraInfo> enumerate_cameras() {
    std::vector<CameraInfo> list;
    for (int i = 0; i < 10; ++i) {
        cv::VideoCapture cap(i);
        if (!cap.isOpened()) continue;
        CameraInfo info;
        info.index = i;
        info.name = "Camera " + std::to_string(i);
        info.width  = static_cast<int>(cap.get(cv::CAP_PROP_FRAME_WIDTH));
        info.height = static_cast<int>(cap.get(cv::CAP_PROP_FRAME_HEIGHT));
        info.fps    = cap.get(cv::CAP_PROP_FPS);
        list.push_back(info);
        cap.release();
    }
    return list;
}

CameraDevice::CameraDevice() {}
CameraDevice::~CameraDevice() { close(); }

bool CameraDevice::open(int index, int width, int height, int fps) {
    close();
    // MSMF 백엔드 우선 시도 (Windows UVC 카메라에 적합)
    cap_.open(index, cv::CAP_MSMF);
    if (!cap_.isOpened()) {
        cap_.open(index);  // 기본 백엔드 fallback
    }
    if (!cap_.isOpened()) return false;

    cap_.set(cv::CAP_PROP_FRAME_WIDTH, width);
    cap_.set(cv::CAP_PROP_FRAME_HEIGHT, height);
    cap_.set(cv::CAP_PROP_FPS, fps);

    opened_ = true;
    return true;
}

void CameraDevice::close() {
    if (opened_) {
        cap_.release();
        opened_ = false;
    }
    controls_.reset();
}

bool CameraDevice::is_open() const { return opened_; }

void CameraDevice::apply_settings(int exposure, int gain, int white_balance,
                                  bool auto_exposure, bool auto_wb, bool auto_focus) {
    controls_.apply(cap_, backend(), {exposure, gain, white_balance, auto_exposure, auto_wb, auto_focus});
}

bool CameraDevice::capture(cv::Mat& frame) {
    if (!opened_) return false;
    return cap_.read(frame);
}

std::string CameraDevice::backend() const { return opened_ && cap_.isOpened() ? cap_.getBackendName() : "none"; }
SettingsSnapshot CameraDevice::snapshot() { return controls_.poll(cap_, backend()); }
// VideoCapture has no range query. Keep UI bounds explicitly separate from driver readings.
ControlRanges CameraDevice::ranges() const { return profile_ranges; }

void camera_detail::Controls::reset() {
    applied_ = false;
    set_ok_ = {};
}

// These mappings and error sentinels were checked against this SDK's cap_msmf.cpp / cap_dshow.cpp.
static constexpr bool audited_videoio = CV_VERSION_MAJOR == 4 && CV_VERSION_MINOR == 12 && CV_VERSION_REVISION == 0;

void camera_detail::Controls::apply(cv::VideoCapture& cap, const std::string& backend, const CameraOptions& next) {
    const CameraOptions old = requested_;
    requested_ = next;
    const bool dshow = backend == "DSHOW";
    if (!audited_videoio || (!dshow && backend != "MSMF")) { reset(); return; }

    const bool exposure_mode = !applied_ || old.auto_exposure != next.auto_exposure;
    if (exposure_mode || old.exposure != next.exposure) {
        set_ok_.exposure.reset();
        if (!next.auto_exposure) {
            // MSMF's value setter selects Manual. DSHOW needs an explicit mode change first.
            set_ok_.exposure = (!dshow || cap.set(cv::CAP_PROP_AUTO_EXPOSURE, 0)) &&
                               cap.set(cv::CAP_PROP_EXPOSURE, next.exposure);
        } else if (exposure_mode) {
            set_ok_.exposure = cap.set(cv::CAP_PROP_AUTO_EXPOSURE, 1);
        }
    }
    if (!applied_ || old.gain != next.gain)
        set_ok_.gain = cap.set(cv::CAP_PROP_GAIN, next.gain);

    const bool wb_mode = !applied_ || old.auto_wb != next.auto_wb;
    if (wb_mode || old.white_balance != next.white_balance) {
        set_ok_.white_balance.reset();
        if (!next.auto_wb) {
            // Both Kelvin setters also select Manual. MSMF has no Auto WB setter.
            const int kelvin = dshow ? cv::CAP_PROP_WHITE_BALANCE_BLUE_U : cv::CAP_PROP_TEMPERATURE;
            set_ok_.white_balance = cap.set(kelvin, next.white_balance);
        } else if (dshow && wb_mode) {
            set_ok_.white_balance = cap.set(cv::CAP_PROP_AUTO_WB, 1);
        }
    }
    if (!applied_ || old.auto_focus != next.auto_focus)
        set_ok_.focus = cap.set(cv::CAP_PROP_AUTOFOCUS, next.auto_focus ? 1 : 0);
    applied_ = true;
}

static std::int64_t unix_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}

static std::optional<long> dshow_value(const cv::VideoCapture& cap, int property) {
    const double v = cap.get(property);
    // cap_dshow returns a Windows LONG, or -1 on failure. Zero is a real value.
    if (!std::isfinite(v) || v == -1 || v != std::trunc(v) ||
        v < std::numeric_limits<long>::lowest() || v > (std::numeric_limits<long>::max)()) return {};
    return static_cast<long>(v);
}

SettingsSnapshot camera_detail::Controls::poll(const cv::VideoCapture& cap, const std::string& backend) const {
    SettingsSnapshot s;
    s.requested = requested_;
    if (backend != "none") s.set_ok = set_ok_;
    s.source = backend == "none" ? backend : "opencv:" + backend;
    s.poll_begin_unix_us = unix_us();
    if (audited_videoio && backend == "DSHOW") {
        auto& v = s.observed;
        v.exposure = dshow_value(cap, cv::CAP_PROP_EXPOSURE);
        v.gain = dshow_value(cap, cv::CAP_PROP_GAIN);
        v.white_balance = dshow_value(cap, cv::CAP_PROP_WHITE_BALANCE_BLUE_U);
        v.focus = dshow_value(cap, cv::CAP_PROP_FOCUS);
        // No DSHOW AE getter. AWB returns a boolean, AF returns IAMCameraControl mode flags.
        const double wb = cap.get(cv::CAP_PROP_AUTO_WB), focus = cap.get(cv::CAP_PROP_AUTOFOCUS);
        if (wb == 0 || wb == 1) v.auto_wb = wb == 1;
        if (focus == 1 || focus == 2) v.auto_focus = focus == 1; // 1 = Auto, 2 = Manual
    } else if (backend != "none") {
        // 4.12.0 cap_msmf.cpp::readComplexPropery unconditionally overwrites Get's value
        // with GetRange's DEFAULT. AE/AF getters also compare that value, not the mode flags.
        // No stable native handle is exposed. Never log these defaults or reopen by index.
        s.source += ":readback-unavailable";
    }
    s.poll_end_unix_us = unix_us();
    return s;
}
