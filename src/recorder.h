#ifndef PIGREC_RECORDER_H
#define PIGREC_RECORDER_H

#include "app.h"
#include "options.h"
#include <opencv2/core.hpp>
#include <opencv2/videoio.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

// Sample immediately after a frame is received on the host; not a sensor timestamp.
struct FrameTime {
    std::chrono::steady_clock::time_point steady;
    std::int64_t unix_us;
    static FrameTime now();
};

// 프레임별 QC 상태 플래그
struct FrameQC {
    bool brightness_drift = false;
    bool saturation_drift = false;
    bool focus_loss = false;
    bool glare = false;
    bool motion = false;
};

class Recorder {
public:
    ~Recorder();
    bool start(const AppConfig& config, cv::Size frame_size, const std::string& camera_backend,
               const ControlRanges& ranges, const SettingsSnapshot& initial);
    bool write_frame(const cv::Mat& frame, FrameTime arrived, const SettingsSnapshot& settings);
    bool stop();
    bool is_recording() const;
    int64_t frames_written() const { return frame_counter_; }
    const std::string& error() const { return error_; }
    FrameQC last_qc() const { return last_qc_; }

private:
    void open_segment();
    bool fail(const std::string& message);
    FrameQC check_qc(const cv::Mat& frame);

    cv::VideoWriter writer_;
    std::ofstream csv_, jsonl_;
    std::filesystem::path session_dir_;
    std::string video_name_, codec_, error_;
    cv::Size size_;
    int fps_ = 0, segment_seconds_ = 0;
    std::chrono::steady_clock::time_point session_start_, segment_start_;
    int64_t frame_counter_ = 0, file_frame_ = 0, segment_index_ = 0;

    // QC 기준선 (첫 번째 프레임 기준)
    bool baseline_set_ = false;
    double baseline_brightness_ = 0.0;
    double baseline_saturation_ = 0.0;

    FrameQC last_qc_;
};

#endif // PIGREC_RECORDER_H
