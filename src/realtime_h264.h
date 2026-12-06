// 수집 프레임을 디스크 중간 원본 없이 소유한 FFmpeg 자식의 stdin으로 전달한다.
// 호출은 녹화 작업 스레드에서 순차 수행한다. 상위 수집 큐와 별개로 이 객체 안에는 프레임 큐가 없으며 파이프가 역압을 건다.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <opencv2/core.hpp>
#include <string>

struct RealtimeH264Options {
    // 새 저장은 .mkv(1ms 시간 단위)이다. 명시적인 .mp4는 기존 µs fragmented MP4 호환 경로다.
    std::filesystem::path ffmpeg_exe, output_path, diagnostic_log;
    cv::Size size;
    double nominal_fps = 30.0;
    int target_bitrate_mbps = 100;
    // 실제 하드웨어 지원 여부는 같은 옵션의 사전 촬영 시험으로 확인한다. 자동 대체하지 않는다.
    std::string encoder = "libx264", preset = "veryfast";
    int write_timeout_ms = 2000, finish_timeout_ms = 15000;
    // 대기 중 최대 약 100ms 간격으로 호출하며 재진입/write 호출은 금지한다.
    std::function<void()> pulse;
};

struct RealtimeH264Stats {
    std::uint64_t submitted_frames = 0, encoded_frames = 0;
    // 실제 파일 EOF 안에 완성된 MKV Cluster의 Block 또는 MP4 fragment의 sample 수.
    // 디코딩/디스크 fsync 보장은 아니며 fragments는 MKV에서는 완성 Cluster 수이다.
    std::uint64_t muxed_frames = 0, fragments = 0;
    std::uint64_t input_bytes = 0, output_bytes = 0;
    std::uint64_t encoder_working_set_bytes = 0, encoder_peak_working_set_bytes = 0;
    bool progress_complete = false;
};

struct FragmentedMp4Inspection {
    std::uint64_t muxed_frames = 0, fragments = 0, bytes = 0, complete_bytes = 0;
    bool complete = false;
};
// 영상 payload는 읽지 않고 MP4 박스, sample 크기/오프셋과 실제 EOF를 대조한다.
// final=true는 미완성/범위를 벗어난 박스에 예외를 던진다. 원본 픽셀 진위/디코딩 검사는 아니다.
FragmentedMp4Inspection inspect_fragmented_mp4(const std::filesystem::path& path, bool final = true);
using DirectH264Inspection = FragmentedMp4Inspection;
// 확장자 .mkv/.mp4로 분기한다. MKV는 단일 H264 트랙·no-lacing·완전한 Block 경계를 검사한다.
// final=true는 알려진 Segment 크기와 EOF가 일치하는 정상 마감 구조도 요구한다. 픽셀 디코딩은 하지 않는다.
DirectH264Inspection inspect_direct_h264_file(const std::filesystem::path& path, bool final = true);
// FFmpeg 9.1 Matroska의 1ms 반올림(AV_ROUND_NEAR_INF). 원수신 µs는 별도 로그에 보존한다.
// 음수/overflow는 예외이며 같은 ms로 반올림된 연속 입력은 writer가 명시적으로 거절한다.
std::int64_t h264_mkv_pts_us(std::int64_t source_pts_us);

class RealtimeH264Writer {
public:
    RealtimeH264Writer();
    ~RealtimeH264Writer();
    RealtimeH264Writer(const RealtimeH264Writer&) = delete;
    RealtimeH264Writer& operator=(const RealtimeH264Writer&) = delete;
    // 기존 출력/진단 파일을 덮어쓰지 않는다. 첫 PTS는 0이며 이후 PTS는 엄격히 증가해야 한다.
    void open(const RealtimeH264Options& options, bool raw_bgr = false);
    // 성공은 전체 패킷의 파이프 전달 완료이다. 그 프레임의 파일 저장/전원 장애 내구성 보장은 아니다.
    void write(const cv::Mat& jpeg, std::int64_t pts_us);
    void write_bgr(const cv::Mat& bgr, std::int64_t pts_us);
    void poll();
    void flush() { poll(); }
    // EOF 이후 제한 시간 동안 drain한다. 정상 종료+progress=end+인코딩/파일 Block 수 일치를 요구한다.
    void close(const std::function<bool()>& cancel = {});
    // 자기 자식만 중단하며 이미 생성된 영상/진단 파일을 삭제하지 않는다.
    void abort() noexcept;
    bool is_open() const noexcept;
    RealtimeH264Stats stats() const;
    // 원수신 마지막 PTS + 명목 한 프레임의 길이. 파일 Duration을 읽은 값이나 정확한 센서 노출 구간이 아니다.
    std::int64_t duration_us() const noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
