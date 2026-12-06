// 직접 저장은 종료 결과와 컨테이너 구조를, 구형 세션은 블랙박스와 보관 상태를 읽어 종료 요약을 만든다.
// 구조 집계와 이전 검증 결과 인용을 구분하며 영상 디코딩/픽셀 검증을 새로 수행하지 않는다.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

struct SessionSummaryFile {
    std::string source_file, archive_file;
    bool source_exists = false, archive_exists = false;
    std::int64_t recorded_frames = 0;
    std::string archive_state = "unknown";
    std::optional<std::int64_t> declared_verified_frames;
};

struct SessionSummaryData {
    std::string codec, stop_reason, postprocess_state = "unknown", postprocess_reported_state, archive_provenance, postprocess_error;
    std::string recording_pipeline, counts_scope, verification_state;
    bool summary_inspected_blackbox = true;
    std::optional<std::int64_t> frames_submitted, frames_encoded, frames_muxed;
    std::optional<std::int64_t> target_bitrate_mbps, start_unix_us, end_unix_us, elapsed_us;
    std::int64_t recorded_frames = 0, registered_events = 0, completed_events = 0;
    std::int64_t known_capture_dropped_frames = 0;
    std::int64_t capture_gaps = 0;
    std::optional<std::int64_t> known_queue_overflow_frames;
    bool known_capture_loss_count_complete = true;
    std::optional<std::int64_t> declared_stop_frames, declared_archive_verified_frames;
    bool log_valid = false, collection_complete = false, incomplete_marker = false, archive_pending_marker = false;
    // 드라이버가 보고하지 않은 장비 내부 누락은 이 요약으로 셀 수 없다.
    bool device_loss_known = false;
    std::vector<SessionSummaryFile> files;
    std::vector<std::string> warnings;
};

struct SessionSummaryResult {
    // success는 요약 파일 저장 성공이다. 촬영/로그/영상 검증 성공과는 별개이다.
    bool success = false, cancelled = false;
    SessionSummaryData data;
    std::filesystem::path json_path, text_path;
    std::string text, error;
};

// 호출 스레드에서 순차 처리한다. 프레임 전체를 메모리에 모으지 않고 파일별 합계만 유지한다.
// recording-summary.json/txt는 각 파일을 임시 파일 작성 후 원자적으로 교체한다.
// 같은 이름의 사용자 파일이나 reparse point는 덮어쓰지 않으며 취소 시 기존 요약을 유지한다.
SessionSummaryResult write_session_summary(const std::filesystem::path& session,
                                           const std::function<bool()>& cancelled = {});
