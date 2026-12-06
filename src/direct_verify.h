// 직접 H.264 세션의 빠른 결과 읽기와 사용자가 명시적으로 요청한 정밀 검증을 분리한다.
// read_*는 MKV 블록/기존 MP4 박스와 실제 파일 길이를 확인한다. 영상 디코딩/블랙박스 순회는 verify_*에서 수행한다.
// schema 6은 파일 PTS(1ms 반올림)와 원수신 µs를 구분한다. schema 5 MP4의 기존 µs 계약은 유지한다.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct DirectRecordingFile {
    std::string video_file, encoder;
    std::int64_t frames_submitted = 0, frames_encoded = 0, bytes = 0, playback_duration_us = 0;
    std::optional<std::int64_t> frames_muxed;
    bool finalized = false;
};
struct DirectRecordingState {
    std::string state, codec, encoder, stop_reason, error, verification_state;
    std::string container;
    std::int64_t start_schema_version = 5, output_timestamp_unit_us = 1;
    std::int64_t target_bitrate_mbps = 0, start_unix_us = 0, end_unix_us = 0, elapsed_us = 0;
    std::int64_t frames_submitted = 0, frames_encoded = 0, events_registered = 0, events_completed = 0;
    std::optional<std::int64_t> frames_logged, frames_muxed;
    std::int64_t known_capture_dropped_frames = 0, capture_gaps = 0;
    std::optional<std::int64_t> known_queue_overflow_frames;
    bool known_capture_loss_count_complete = false;
    int width = 0, height = 0;
    std::vector<DirectRecordingFile> files;
};
// 잘못된 직접 세션을 구형 경로로 우회시키지 않도록 선언이 있으면 버전 검사는 read_*에서 수행한다.
bool is_direct_h264_session(const std::filesystem::path& session);
DirectRecordingState read_direct_recording_result(const std::filesystem::path& session);

struct DirectVerificationResult {
    bool success = false, cancelled = false, incomplete = true;
    std::int64_t logged_frames = 0, frames_verified = 0;
    std::string error;
    std::filesystem::path report_path;
    std::vector<std::filesystem::path> videos;
    // 검증 결과를 사용하는 동안 원본 교체/쓰기와 다른 세션 작업을 막는다. 호출자는 결과 수명 안에서 내보낸다.
    std::shared_ptr<void> read_guard;
};
// 재인코딩/원본 정리 없음. FFprobe 디코딩의 프레임 수·표시 PTS·해상도와 JSONL/CSV/이벤트를 대조한다.
// write_report=true일 때만 별도 고유 이름의 보고서를 남긴다. ffmpeg와 같은 폴더의 ffprobe를 사용한다.
DirectVerificationResult verify_direct_recording(const std::filesystem::path& session,
    const std::filesystem::path& ffmpeg = {}, bool write_report = false,
    const std::function<bool()>& cancelled = {},
    const std::function<void(std::int64_t)>& progress = {});
