// 구형 수집 세션을 검증된 RGB 무손실 H.264 MP4로 후처리하는 호환 API이다. 새 MKV 직접 저장에는 호출하지 않는다.
// 작업과 콜백은 호출 스레드에서 수행되므로 UI는 별도 작업 스레드에서 호출한다.
// 파일이 존재하는지만으로 완료를 판단하지 말고 success 및 검증 결과를 확인해야 한다.

#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// segment_index는 사용자 표시용 1부터 시작하는 번호이다.
// frames_done은 현재 단계의 진행량이므로 인코딩에서 검증 단계로 바뀌면 다시 시작할 수 있다.
struct LosslessArchiveProgress {
    std::string phase;
    int segment_index = 0, segment_count = 0;
    std::int64_t frames_done = 0, total_frames = 0;
};
// success는 전체 세션의 픽셀 해시/프레임 수/PTS 검증 및 완료 문서 발행까지 성공했음을 뜻한다.
// 취소나 실패 시 원본은 보존되며 이미 검증한 분할 파일은 다음 실행에서 재확인 후 재사용한다.
struct LosslessArchiveResult {
    bool success = false, cancelled = false;
    std::int64_t frames_verified = 0;
    std::string error;
    std::filesystem::path manifest_path;
    std::vector<std::filesystem::path> archives;
};
// Native MJPG is decoded by the pinned FFmpeg binary to packed BGR24.
// Raw BGR staging preserves the application's received BGR pixels exactly.
// All source files remain intact; only independently verified archives are marked ready.
LosslessArchiveResult
lossless_archive_session(const std::filesystem::path &session, const std::filesystem::path &ffmpeg_exe,
                         const std::function<bool()> &cancelled = {},
                         const std::function<void(const LosslessArchiveProgress &)> &progress = {});

// 짧은 샘플의 최종 MP4 용량과 처리 속도 추정값이다. 24시간 촬영의 확정 용량이 아니다.
// 실제 저장 공간 계획에는 보존되는 수집 원본과 변환 중 임시 파일도 별도로 포함해야 한다.
struct LosslessEstimate {
    bool success = false, cancelled = false;
    double bytes_per_frame = 0, encoding_fps = 0;
    std::int64_t frames = 0;
    std::string error;
};
// Encode and verify a small completed Recorder sample session. Caller owns/removes
// the sample directory after consuming the result; no original capture is deleted.
LosslessEstimate estimate_lossless(const std::filesystem::path &sample_session,
                                   const std::filesystem::path &ffmpeg_exe,
                                   const std::function<bool()> &cancelled = {},
                                   const std::function<void(const LosslessArchiveProgress &)> &progress = {});
