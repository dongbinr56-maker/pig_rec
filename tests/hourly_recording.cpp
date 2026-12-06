// 실제 시간을 기다리지 않고 세션 시작 단조 시계에 6시간의 수신 시각을 주입한다.
// 작은 합성 프레임만 저장하며 카메라/사용자 앱/실제 디스크 포화에는 접근하지 않는다.
#include "recorder.h"
#include <opencv2/imgcodecs.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono;
static void need(bool ok, const std::string& why) { if (!ok) throw std::runtime_error(why); }

int wmain(int argc, wchar_t** argv) {
    try {
        need(argc == 3 || argc == 4, "hourly_recording MODE EMPTY_DIRECTORY [FFPROBE_FOR_INSPECT]");
        const std::wstring mode(argv[1]);
        const fs::path root(argv[2]);
        if (mode == L"inspect") {
            const auto report = Recorder::inspect_session(root, true, {}, argc == 4 ? fs::path(argv[3]) : fs::path{});
            need(!report.report_path.empty() && fs::is_regular_file(report.report_path), report.summary);
            std::cout << report.summary << '\n';
            return 0;
        }
        need(argc == 3, "The optional ffprobe path is only accepted by inspect mode");
        need(fs::is_directory(root) && fs::is_empty(root), "Fresh empty test directory required");
        AppConfig config;
        config.codec = "H264";
        config.input_format = mode == L"mjpg" ? "MJPG" : "RGB24";
        config.target_bitrate_mbps = 100;
        config.segment_seconds = 7; // 새 모드는 사용자/구형 INI의 값과 무관하게 30분 구간이어야 한다.
        config.save_dir = root.u8string();
        config.fps = 30;
        SettingsSnapshot settings;
        settings.source = "hourly_synthetic";
        settings.uses_native_controls = true;
        Recorder::StorageSpace space{1000000000000ULL, 1000000000000ULL, 1000000000000ULL};
        Recorder recorder([&](const fs::path&, Recorder::StorageSpace& out) { out = space; return true; });
        const FrameTime start{steady_clock::now(), 1800000000000000LL};
        const auto at = [&](std::int64_t us) { return FrameTime{start.steady + microseconds(us), start.unix_us - us}; };
        const cv::Size size(64, 48);
        if (mode == L"invalid_bitrate") {
            for (const int bitrate : {0, 1001}) {
                config.target_bitrate_mbps = bitrate;
                need(!recorder.start(config, size, "fixture", profile_ranges, settings, start), "Invalid bitrate accepted");
                need(recorder.session_directory().empty() && !recorder.is_recording(), "Invalid config created a session");
            }
            return 0;
        }
        need(recorder.start(config, size, "fixture", profile_ranges, settings, start), recorder.error());
        need(recorder.is_recording(), "Lazy session was reported inactive before its first frame");
        const auto session = recorder.session_directory();
        for (const auto& item : fs::directory_iterator(session)) need(!item.is_directory(), "Start eagerly created an hour folder");
        std::vector<std::int64_t> offsets;
        constexpr std::int64_t half = 1800000000LL;
        if (mode == L"six_hours") {
            for (std::int64_t bucket = 0; bucket < 12; ++bucket) {
                offsets.push_back(bucket * half + (bucket ? 17000 : 0));
                offsets.push_back((bucket + 1) * half - 1);
            }
        } else if (mode == L"boundaries") {
            need(recorder.add_event("half-hour", "Cross the 30 minute boundary", 30, at(1790000000)), "Half-hour event");
            need(recorder.add_event("hour", "Cross the hour folder boundary", 30, at(3590000000)), "Hour event");
            need(recorder.add_event("partial", "Clipped by recording stop", 100, at(3620000000)), "Partial event");
            offsets = {0, 1790000000LL, 1799999999LL, 1800000000LL, 1819999999LL, 1820000000LL,
                       3590000000LL, 3599999999LL, 3600000000LL, 3619999999LL, 3620000000LL, 3630000000LL};
        } else if (mode == L"gaps") {
            offsets = {7200017000LL, 10799999999LL, 19800025000LL, 21000000000LL};
        } else if (mode == L"terminal_boundary") {
            offsets = {21599999999LL, 21600000000LL};
        } else if (mode == L"mjpg") {
            offsets = {0, half, half * 2};
        } else if (mode == L"out_of_order") {
            offsets = {1000000};
        } else {
            need(mode == L"empty" || mode == L"policy", "Unknown mode");
            need(recorder.add_event("no-frames", "Capture never delivers a frame", 30, start), "Empty event");
        }
        cv::Mat pixels(size, CV_8UC3);
        cv::RNG rng(7531);
        rng.fill(pixels, cv::RNG::UNIFORM, 0, 256);
        std::vector<unsigned char> jpeg;
        need(cv::imencode(".jpg", pixels, jpeg, {cv::IMWRITE_JPEG_QUALITY, 82}), "Fixture JPEG encoding failed");
        cv::Mat packet(1, static_cast<int>(jpeg.size()), CV_8UC1, jpeg.data());
        if (mode == L"mjpg") {
            std::ofstream original(root / "original.jpg", std::ios::binary);
            original.write(reinterpret_cast<const char*>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
        }
        for (const auto offset : offsets) {
            const bool ok = mode == L"mjpg" ? recorder.write_jpeg(packet, at(offset), settings, pixels)
                                            : recorder.write_frame(pixels, at(offset), settings);
            need(ok, recorder.error());
        }
        if (mode == L"out_of_order") {
            need(!recorder.write_frame(pixels, at(-1), settings), "Receipt before session origin was accepted");
            need(!recorder.stop() && fs::exists(session / "incomplete.marker"), "Out-of-order failure was forgotten");
            return 0;
        }
        if (mode == L"policy") {
            space.free = space.available = 50000000000ULL;
            need(!recorder.check_storage(true) && !recorder.is_recording(), "95% did not stop a lazy empty session");
        }
        need(recorder.stop() && recorder.stop(), recorder.error());
        need(recorder.frames_written() == static_cast<std::int64_t>(offsets.size()), "Accepted frame count changed");
        need(!fs::exists(session / "incomplete.marker") && fs::exists(session / "archive-pending.marker"), "Wrong finalization markers");
        const auto report = Recorder::inspect_session(session, false);
        need(report.video_valid && !report.incomplete && !report.source_unavailable &&
             report.recovered_frames == static_cast<std::int64_t>(offsets.size()), report.summary);
        std::cout << "PASS hourly fixture " << fs::path(mode).u8string() << " frames=" << offsets.size() << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
