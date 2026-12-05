#include "recorder.h"
#include <opencv2/imgproc.hpp>
#include <iomanip>
#include <locale>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace std::chrono;

namespace {
std::string json_string(const std::string& text) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        if (c < 0x20) {
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 15];
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + '"';
}

std::string nullable(const std::optional<long>& v) { return v ? std::to_string(*v) : "null"; }
const char* nullable(const std::optional<bool>& v) { return !v ? "null" : (*v ? "true" : "false"); }

void write_settings(std::ostream& os, const SettingsSnapshot& s) {
    const auto& r = s.requested;
    const auto& o = s.observed;
    const auto& a = s.set_ok;
    os << std::boolalpha << "{\"requested\":{\"exposure\":" << r.exposure << ",\"gain\":" << r.gain
       << ",\"white_balance\":" << r.white_balance << ",\"auto_exposure\":" << r.auto_exposure
       << ",\"auto_wb\":" << r.auto_wb << ",\"auto_focus\":" << r.auto_focus
       << "},\"observed\":{\"exposure\":" << nullable(o.exposure) << ",\"gain\":" << nullable(o.gain)
       << ",\"white_balance\":" << nullable(o.white_balance) << ",\"focus\":" << nullable(o.focus)
       << ",\"auto_exposure\":" << nullable(o.auto_exposure) << ",\"auto_wb\":" << nullable(o.auto_wb)
       << ",\"auto_focus\":" << nullable(o.auto_focus)
       << "},\"set_ok\":{\"exposure\":" << nullable(a.exposure) << ",\"gain\":" << nullable(a.gain)
       << ",\"white_balance\":" << nullable(a.white_balance) << ",\"focus\":" << nullable(a.focus)
       << "},\"source\":" << json_string(s.source)
       << ",\"poll_begin_unix_us\":" << (s.poll_begin_unix_us ? std::to_string(s.poll_begin_unix_us) : "null")
       << ",\"poll_end_unix_us\":" << (s.poll_end_unix_us ? std::to_string(s.poll_end_unix_us) : "null")
       << ",\"hardware_per_frame_telemetry\":false}";
}

fs::path new_session(const fs::path& root, int64_t unix_us) {
    fs::create_directories(root);
    const auto prefix = "recording-" + std::to_string(unix_us);
    for (int64_t suffix = 0; ; ++suffix) {
        const auto path = root / (suffix ? prefix + "-" + std::to_string(suffix) : prefix);
        std::error_code ec;
        if (fs::create_directory(path, ec)) return path;  // only use a directory we won
        if (ec && ec != std::errc::file_exists) throw fs::filesystem_error("create session", path, ec);
    }
}

void open_log(std::ofstream& os, const fs::path& path) {
    os.imbue(std::locale::classic());
    os.open(path, std::ios::binary | std::ios::out);  // native wide path on Windows
    if (!os) throw std::runtime_error("Cannot open " + path.u8string());
}
} // namespace

FrameTime FrameTime::now() {
    return {steady_clock::now(), duration_cast<microseconds>(system_clock::now().time_since_epoch()).count()};
}

Recorder::~Recorder() { stop(); }

bool Recorder::start(const AppConfig& config, cv::Size frame_size, const std::string& camera_backend,
                     const ControlRanges& ranges, const SettingsSnapshot& initial) {
    if (is_recording() && !stop()) return false;
    error_.clear();
    frame_counter_ = segment_index_ = 0;
    last_qc_ = {};
    try {
        if (config.save_dir.empty() || config.fps <= 0 || config.segment_seconds <= 0 || config.codec.size() != 4)
            return fail("A save directory, positive writer FPS and segment length, and four-character codec are required");
        size_ = frame_size;
        fps_ = config.fps;
        segment_seconds_ = config.segment_seconds;
        codec_ = config.codec;
        const auto start = FrameTime::now();
        session_start_ = segment_start_ = start.steady;
        session_dir_ = new_session(fs::absolute(fs::u8path(config.save_dir)), start.unix_us);
        open_segment();

        std::ofstream os;
        open_log(os, session_dir_ / "recording-start.json");
        os << "{\"event\":\"recording_start\",\"start_unix_us\":" << start.unix_us
           << ",\"camera_backend\":" << json_string(camera_backend) << ",\"camera_index\":" << config.camera_index
           << ",\"writer_fps\":" << fps_ << ",\"width\":" << size_.width << ",\"height\":" << size_.height
           << ",\"codec\":" << json_string(codec_) << ",\"segment_seconds\":" << segment_seconds_
           << ",\"rosc_time_input\":" << json_string(config.rosc_time)
           << ",\"capture_time_source\":\"host_frame_receipt\",\"file_pts_mode\":\"nominal_cfr\""
           << ",\"legacy_csv_settings\":\"requested\",\"ranges\":{";
        const char* names[] = {"exposure", "gain", "white_balance"};
        for (size_t i = 0; i < ranges.size(); ++i) {
            const auto& r = ranges[i];
            if (i) os << ',';
            os << '"' << names[i] << "\":{\"min\":" << r.min << ",\"max\":" << r.max
               << ",\"step\":" << r.step << ",\"driver_reported\":" << std::boolalpha << r.driver_reported << '}';
        }
        os << "},\"settings\":";
        write_settings(os, initial);
        os << "}\n";
        os.close();  // flush and check before start() can publish a recording session
        if (!os) return fail("Could not finalize recording-start.json");
        return true;
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

bool Recorder::fail(const std::string& message) {
    if (error_.empty()) error_ = message;
    stop();
    return false;
}

bool Recorder::stop() {
    try {
        writer_.release();
    } catch (const std::exception& e) {
        if (error_.empty()) error_ = std::string("Video finalization failed: ") + e.what();
    }
    auto close = [this](std::ofstream& os, const char* kind) {
        if (!os.is_open()) return;
        os.close(); // close() flushes the stream and sets failbit on error
        if (!os && error_.empty()) error_ = std::string("Could not finalize ") + kind + " for " + video_name_;
    };
    close(csv_, "CSV");
    close(jsonl_, "JSONL");
    return error_.empty();
}

bool Recorder::is_recording() const { return writer_.isOpened() && csv_.is_open() && jsonl_.is_open(); }

void Recorder::open_segment() {
    const auto stem = "video-" + std::to_string(segment_index_);
    video_name_ = stem + ".mkv";
    const auto video = session_dir_ / video_name_;
    open_log(csv_, session_dir_ / (stem + "_log.csv"));
    open_log(jsonl_, session_dir_ / (stem + ".frames.jsonl"));
    csv_ << "frame,session_elapsed_sec,rosc_elapsed_sec,video_file,file_frame,file_pts_sec,"
            "exposure,gain,white_balance,auto_exposure,auto_wb,"
            "qc_brightness_drift,qc_saturation_drift,qc_focus_loss,qc_glare,qc_motion\n" << std::flush;
    if (!csv_) throw std::runtime_error("Could not write CSV header for " + video_name_);
    const int fourcc = cv::VideoWriter::fourcc(codec_[0], codec_[1], codec_[2], codec_[3]);
    if (!writer_.open(video.u8string(), cv::CAP_FFMPEG, fourcc, fps_, size_, true))
        throw std::runtime_error("Could not open video (" + codec_ + "): " + video.u8string());
    file_frame_ = 0;
    baseline_set_ = false;
}

bool Recorder::write_frame(const cv::Mat& frame, FrameTime arrived, const SettingsSnapshot& settings) {
    if (!is_recording()) return fail("No open recording");
    try {
        const auto seg_elapsed = duration<double>(arrived.steady - segment_start_).count();
        if (seg_elapsed >= segment_seconds_) {
            if (!stop()) return false;
            ++segment_index_;
            open_segment();
            segment_start_ = arrived.steady;
        }
        writer_.write(frame);
        last_qc_ = check_qc(frame);
        const auto elapsed = duration<double>(arrived.steady - session_start_).count();
        const auto& r = settings.requested;
        csv_ << frame_counter_ << ',' << std::fixed << std::setprecision(3) << elapsed << ",," << video_name_
             << ',' << frame_counter_ << ',' << seg_elapsed << ',' << r.exposure << ',' << r.gain << ','
             << r.white_balance << ',' << r.auto_exposure << ',' << r.auto_wb << ',' << last_qc_.brightness_drift
             << ',' << last_qc_.saturation_drift << ',' << last_qc_.focus_loss << ',' << last_qc_.glare << ",0\n";
        if (!csv_) return fail("CSV write failed for " + video_name_);
        ++frame_counter_;
        return true;
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

FrameQC Recorder::check_qc(const cv::Mat& frame) {
    FrameQC qc;

    cv::Mat gray, hsv;
    cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);
    cv::cvtColor(frame, hsv, cv::COLOR_BGR2HSV);

    double brightness = cv::mean(gray)[0];
    double saturation = cv::mean(hsv)[1];
    cv::Mat laplacian;
    cv::Scalar stddev;
    cv::Laplacian(gray, laplacian, CV_64F);
    cv::meanStdDev(laplacian, cv::noArray(), stddev);
    double focus = stddev[0] * stddev[0];

    // 기준선 설정 (첫 프레임)
    if (!baseline_set_) {
        baseline_brightness_ = brightness;
        baseline_saturation_ = saturation;
        baseline_set_ = true;
    }

    // 드리프트 임계값 (±15%)
    double bright_ratio = brightness / baseline_brightness_;
    double sat_ratio = saturation / baseline_saturation_;
    qc.brightness_drift = (bright_ratio < 0.85 || bright_ratio > 1.15);
    qc.saturation_drift = (sat_ratio < 0.85 || sat_ratio > 1.15);

    // 초점 임계값 (경험적)
    qc.focus_loss = (focus < 100.0);

    // 과노출/반사광: 255에 가까운 픽셀 비율이 5% 초과
    cv::Mat thresh;
    cv::threshold(gray, thresh, 250, 255, cv::THRESH_BINARY);
    double saturated_ratio = cv::countNonZero(thresh) / (double)(gray.rows * gray.cols);
    qc.glare = (saturated_ratio > 0.05);

    return qc;
}


