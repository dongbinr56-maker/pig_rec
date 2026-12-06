// 녹화 작업 스레드 하나가 소유하는 세션 API이다. 호출 간 동시 접근은 호출자가 막는다.
// frame은 세션 전체, file_frame은 분할 파일 내부의 0부터 시작하는 번호이다.
// 새 세션은 H.264 MKV를 직접 기록·마감하고, 기존 staging 경로만 별도 H.264 후처리를 사용한다.
// PNG 내보내기와 독립 영상 검증은 사용자가 명시적으로 요청하는 별도 단계이다.

#ifndef PIGREC_RECORDER_H
#define PIGREC_RECORDER_H

#include "app.h"
#include "options.h"
#include "mjpeg_mkv.h"
#include "realtime_h264.h"
#include <opencv2/core.hpp>
#include <opencv2/videoio.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

// UTC는 사람에게 보여 줄 등록/수집 시각, steady는 경과 시간과 이벤트 판정용이다.
// 이는 호스트 수신 시각이며 센서 노출 시각을 뜻하지 않는다.
struct FrameTime {
    std::chrono::steady_clock::time_point steady;
    std::int64_t unix_us;
    static FrameTime now();
};

struct FrameQC {
    bool brightness_drift = false, saturation_drift = false;
    bool focus_loss = false, glare = false, motion = false;
};

class Recorder {
public:
    // free는 볼륨 전체 여유 공간, available은 현재 사용자 할당량까지 반영한 쓰기 가능량이다.
    struct StorageSpace { std::uint64_t total = 0, free = 0, available = 0; };
    using StorageQuery = std::function<bool(const std::filesystem::path&, StorageSpace&)>;
    // An injected query lets tests exercise storage failures without filling a real volume.
    explicit Recorder(StorageQuery storage_query = {});
    ~Recorder();
    // started는 세션 전체의 고정 단조 시계 원점이다. 시험에서는 기다리지 않고 경계를 재현할 수 있다.
    bool start(const AppConfig& config, cv::Size frame_size, const std::string& camera_backend,
               const ControlRanges& ranges, const SettingsSnapshot& initial,
               FrameTime started = FrameTime::now());
    bool write_frame(const cv::Mat& frame, FrameTime arrived, const SettingsSnapshot& settings);
    bool write_jpeg(const cv::Mat& jpeg, FrameTime arrived, const SettingsSnapshot& settings,
                    const cv::Mat& analysis = {});
    bool stop();
    bool is_recording() const;
    bool check_storage(bool force = false); // Call periodically even with no frames; force bypasses only the query cadence.
    bool add_event(const std::string& title, const std::string& description, double duration_seconds,
                   FrameTime registered = FrameTime::now());
    bool log_event(const std::string& type, const std::string& message);
    int64_t frames_written() const { return frame_counter_; }
    int64_t frames_encoded() const;
    // 실제 파일에 완전히 존재하는 영상 블록 수이다. fsync/정전 내구성 보장은 아니다.
    int64_t frames_muxed() const;
    bool poll_encoder(); // 새 입력 없이도 파이프 진행과 완성된 영상 블록을 확인한다.
    struct PerformanceStats {
        std::uint64_t frames = 0;
        double video_write_ms = 0, qc_ms = 0, log_write_ms = 0;
    };
    // 녹화 작업 스레드가 측정한 호출 경과 시간 누계이며 GPU의 순수 실행 시간이 아니다.
    PerformanceStats performance_stats() const { return performance_; }
    bool direct_h264() const { return direct_h264_; }
    void set_progress_pulse(std::function<void()> pulse) { progress_pulse_ = std::move(pulse); }
    // A policy stop is an explanatory notice, not an output-finalization error.
    const std::string& error() const { return error_.empty() ? stop_reason_ : error_; }
    const std::filesystem::path& session_directory() const { return session_dir_; }
    FrameQC last_qc() const { return last_qc_; }
    // incomplete는 정상 종료 여부, video_valid는 원본 영상/로그의 일치 여부이다.
    // 점검에 성공해도 H.264 픽셀 무손실 검증이나 손상 파일의 수정이 수행된 것은 아니다.
    struct RecoveryReport {
        bool incomplete = false, video_valid = false, cancelled = false;
        // 원본이 없고 검증 가능한 최종 보관본도 없음을 나타낸다. 원본 삭제 자체는 손상이 아니다.
        bool source_unavailable = false;
        std::int64_t logged_frames = 0, recovered_frames = 0;
        std::string summary;
        std::filesystem::path report_path;
    };
    static RecoveryReport inspect_session(const std::filesystem::path& session, bool write_report = true,
                                          const std::function<bool()>& cancelled = {},
                                          const std::filesystem::path& ffprobe_exe = {});

private:
    using Clock = std::chrono::steady_clock;
    // 분할 파일 하나에 실제 포함된 이벤트 프레임 범위를 누적한다.
    // last는 포함되는 마지막 프레임 번호이고 end_pts_us는 재생 구간의 제외 끝점이다.
    struct EventSpan {
        std::string file;
        int64_t first = 0, last = 0, first_session = 0, last_session = 0, count = 0;
        int64_t first_elapsed_us = 0, last_elapsed_us = 0;
        int64_t first_pts_us = 0, last_pts_us = 0, end_pts_us = 0;
    };
    struct Event {
        int64_t id = 0, matched = 0, spans = 0;
        Clock::time_point begin, end;
        EventSpan span;
    };
    void open_segment();
    void close_segment();
    bool video_open() const { return direct_h264_ ? realtime_writer_.is_open() : writer_.is_open(); }
    int64_t video_duration() const { return direct_h264_ ? realtime_writer_.duration_us() : writer_.duration_us(); }
    void write_direct_result(FrameTime ended, int64_t duration);
    bool fail(const std::string& message);
    bool stop_for_policy(const std::string& policy, const std::string& reason);
    bool append_blackbox(const std::string& line, bool flush = false);
    void write_video_mapping(std::ostream& output, const std::string& source) const;
    void write_bucket(std::ostream& output) const;
    void write_span(Event& event);
    void finish_event(Event& event, Clock::time_point at, bool stopped);
    FrameQC check_qc(const cv::Mat& frame);
    bool write_packet(const cv::Mat& jpeg, FrameTime arrived, const SettingsSnapshot& settings,
                      const cv::Mat& analysis, bool encoded_by_app);

    // 원본 영상과 세 가지 로그의 수명은 이 객체가 함께 관리한다.
    // 프레임 기록 실패 시 하나의 출력만 열린 채 다음 세션으로 넘어가지 않도록 모두 닫는다.
    MjpegMkvWriter writer_;
    RealtimeH264Writer realtime_writer_;
    RealtimeH264Options realtime_options_;
    std::function<void()> progress_pulse_;
    struct DirectFile { std::string video; int64_t submitted=0,encoded=0,muxed=0,duration=0; std::uint64_t bytes=0; bool finalized=false; };
    std::vector<DirectFile> direct_files_;
    bool direct_h264_=false, loss_count_complete_=true;
    // 현재 분할의 인코더를 아직 열지 못했을 때 이전 분할 stats를 새 파일 누계에 재사용하지 않는다.
    bool direct_segment_pending_=false, direct_encoder_attempted_=false;
    int64_t encoded_closed_=0, muxed_closed_=0, events_registered_=0, events_completed_=0;
    PerformanceStats performance_;
    int64_t known_dropped_=0, known_queue_=0, capture_gaps_=0, start_unix_us_=0;
    std::uint64_t closed_video_bytes_=0;
    StorageQuery storage_query_;
    std::ofstream csv_, jsonl_, blackbox_;
    std::filesystem::path session_dir_;
    std::string video_name_, codec_, error_, stop_reason_;
    cv::Size size_;
    double fps_ = 0;
    int segment_seconds_ = 0, stop_percent_ = 95;
    Clock::time_point session_start_, segment_start_, last_received_, next_storage_check_, next_storage_log_, next_flush_;
    Clock::time_point file_first_received_, next_qc_, last_qc_time_, storage_rate_since_;
    cv::Size qc_size_;
    std::uint64_t encoded_bytes_ = 0, storage_rate_bytes_ = 0;
    double byte_rate_ = 0;
    int64_t frame_counter_ = 0, file_frame_ = 0, segment_index_ = 0, next_event_id_ = 1;
    bool active_ = false, baseline_set_ = false;
    bool lossless_archive_ = false, raw_stage_ = false, hourly_layout_ = false;
    double baseline_brightness_ = 0.0, baseline_saturation_ = 0.0;
    std::vector<Event> events_;
    FrameQC last_qc_;
};
#endif
