#ifndef PIGREC_CAMERA_H
#define PIGREC_CAMERA_H

#include "options.h"
#include <opencv2/opencv.hpp>
#include <vector>
#include <string>

// 카메라 장치 정보
struct CameraInfo {
    int index;
    std::string name;
    int width;
    int height;
    double fps;
};

// 연결된 카메라 열거 (최대 10개)
std::vector<CameraInfo> enumerate_cameras();

namespace camera_detail {
// Property policy operates on the already-open capture; it never opens a device.
class Controls {
public:
    void apply(cv::VideoCapture& cap, const std::string& backend, const CameraOptions& next);
    SettingsSnapshot poll(const cv::VideoCapture& cap, const std::string& backend) const;
    void reset();
private:
    CameraOptions requested_;
    ApplyResult set_ok_;
    bool applied_ = false;
};
}

// 카메라 핸들: 수동 설정 적용 및 프레임 캡처
class CameraDevice {
public:
    CameraDevice();
    ~CameraDevice();

    bool open(int index, int width, int height, int fps);
    void close();
    bool is_open() const;

    // Requested settings and driver observations are recorded separately.
    void apply_settings(int exposure, int gain, int white_balance,
                        bool auto_exposure, bool auto_wb, bool auto_focus);
    SettingsSnapshot snapshot();
    ControlRanges ranges() const;
    std::string backend() const;

    // 프레임 캡처
    bool capture(cv::Mat& frame);

private:
    cv::VideoCapture cap_;
    bool opened_ = false;
    camera_detail::Controls controls_;
};

#endif // PIGREC_CAMERA_H
