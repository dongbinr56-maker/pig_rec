#include "archive_dispatch.h"
#include "h264_archive.h"
#include "direct_verify.h"
#include "json_record.h"
#include <fstream>
#include <stdexcept>

LosslessArchiveResult archive_recording_session(const std::filesystem::path& session,
    const std::filesystem::path& ffmpeg, const std::function<bool()>& cancelled,
    const std::function<void(const LosslessArchiveProgress&)>& progress) {
    try {
        if (is_direct_h264_session(session)) {
            const auto checked = verify_direct_recording(session, ffmpeg, true, cancelled, [&](std::int64_t frames) {
                if (progress) progress({"직접 저장 영상 검사 · 재인코딩 없음", 0, 0, frames, 0});
            });
            LosslessArchiveResult result; result.success = checked.success; result.cancelled = checked.cancelled;
            result.frames_verified = checked.frames_verified; result.error = checked.error;
            result.manifest_path = checked.report_path; result.archives = checked.videos; return result;
        }
        const auto path = session / "recording-start.json";
        if (std::filesystem::file_size(path) > 1024 * 1024)
            throw std::runtime_error("Recording start metadata is too large");
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("Recording start metadata is missing");
        const std::string text((std::istreambuf_iterator<char>(input)), {});
        const pigrec_json::JsonRecord record(text);
        if (record.get("codec") == "H264")
            return h264_archive_session(session, ffmpeg, {}, cancelled, progress);
        // 이전 MJPG/무손실 세션은 기존 픽셀 일치 검증을 그대로 사용한다.
        if (record.get("codec") == "H264_LOSSLESS" || record.get("codec") == "MJPG")
            return lossless_archive_session(session, ffmpeg, cancelled, progress);
        throw std::runtime_error("Unsupported recording codec in session metadata");
    } catch (const std::exception& error) {
        LosslessArchiveResult result;
        result.error = error.what();
        return result;
    }
}
