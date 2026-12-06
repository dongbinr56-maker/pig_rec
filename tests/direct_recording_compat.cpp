// 실제 장비 없이 독립 생성 MP4/로그 fixture를 기존 점검·검증 CLI·PNG 내보내기에 연결한다.
#include "direct_verify.h"
#include "archive_dispatch.h"
#include "recorder.h"
#include "restore.h"
#include <iostream>
#include <stdexcept>

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc < 4) throw std::runtime_error("direct_recording_compat verify|inspect|archive|restore|cancel SESSION FFMPEG [OUTPUT]");
        const std::wstring action = argv[1]; const std::filesystem::path session = argv[2], ffmpeg = argv[3];
        if (action == L"verify" || action == L"cancel") {
            const auto result = verify_direct_recording(session, ffmpeg, false, [=] { return action == L"cancel"; });
            if (action == L"cancel") { if (!result.cancelled || result.success) throw std::runtime_error("Cancellation was not reported"); return 0; }
            std::cout << "FRAMES=" << result.frames_verified << " LOGGED=" << result.logged_frames << '\n';
            if (!result.success) throw std::runtime_error(result.error);
        } else if (action == L"inspect") {
            const auto result = Recorder::inspect_session(session, false, {}, ffmpeg.parent_path() / "ffprobe.exe");
            if (!result.video_valid || result.incomplete) throw std::runtime_error(result.summary);
        } else if (action == L"archive") {
            const auto result = archive_recording_session(session, ffmpeg);
            if (!result.success) throw std::runtime_error(result.error);
        } else if (action == L"restore") {
            if (argc != 5) throw std::runtime_error("Output path is required");
            RestoreOptions options{session, argv[4], ffmpeg, false};
            options.storage_query = [](const std::filesystem::path&, std::uint64_t& total, std::uint64_t& free, std::uint64_t& available) {
                total = free = available = 1000000000000ULL; return true;
            };
            const auto result = restore_session(options);
            if (!result.verified || result.pixel_lossless) throw std::runtime_error(result.error);
        } else throw std::runtime_error("Unsupported compatibility test operation");
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
