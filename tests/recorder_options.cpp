// Camera-free fixture for recorder_options.py. Pass only a fresh, empty test directory.
#include "recorder.h"
#include <filesystem>
#include <iostream>
#include <locale>
#include <stdexcept>

namespace fs = std::filesystem;

static void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

struct NonJsonPunctuation : std::numpunct<char> {
    char do_decimal_point() const override { return ','; }
    char do_thousands_sep() const override { return '.'; }
    std::string do_grouping() const override { return "\3"; }
};

static fs::path only_session(const fs::path& root) {
    fs::path found;
    for (const auto& entry : fs::directory_iterator(root)) {
        if (!entry.is_directory() || entry.path().filename().u8string().rfind("recording-", 0) != 0) continue;
        require(found.empty(), "unexpected second session");
        found = entry.path();
    }
    require(!found.empty(), "new recording-* child missing");
    return found;
}

int wmain(int argc, wchar_t** argv) {
    try {
        require(argc == 3, "usage: recorder_options MODE EMPTY_TEST_DIRECTORY");
        const std::wstring mode(argv[1]);
        const fs::path root(argv[2]);
        require(fs::is_directory(root) && fs::is_empty(root), "test directory must exist and be empty");
        std::locale::global(std::locale(std::locale::classic(), new NonJsonPunctuation));
        AppConfig config;
        config.save_dir = root.u8string();
        config.fps = 25;
        config.segment_seconds = 1;
        config.rosc_time = u8"raw\t\"ROSC\"\\\n입력";
        const cv::Size size(64, 48);
        auto ranges = profile_ranges;
        ranges[0] = {-12, -3, 3, true};
        SettingsSnapshot s;
        s.source = u8"테스트\x01\r\n\"\\";
        s.requested.auto_focus = true;
        s.observed.exposure = -8;
        s.observed.auto_exposure = false;
        s.set_ok.exposure = false;
        s.set_ok.focus = true;
        s.poll_begin_unix_us = 1700000000000001LL;
        s.poll_end_unix_us = 1700000000000002LL;
        Recorder r;
        require(r.start(config, size, "test-\"backend\"", ranges, s), r.error());
        require(r.is_recording(), "recorder not active after start");
        // This must already be readable before the first frame or any explicit stop.
        const auto session = only_session(root);
        require(fs::file_size(session / "recording-start.json") > 0, "start event not flushed");
        if (mode == L"frames") {
            const auto base = FrameTime::now();
            const int offsets[] = {0, 19000, 1500000, 1730000};
            cv::Mat pixels(size, CV_8UC3);
            for (int i = 0; i < 4; ++i) {
                pixels.setTo(cv::Scalar::all(i % 2 ? 255 : 0));
                s.requested.gain = 32 + i;
                if (i >= 2) { s.observed = {}; s.set_ok = {}; s.poll_begin_unix_us = s.poll_end_unix_us = 0; }
                // Wall clock steps backward; rotation and elapsed time must use the steady sample.
                const FrameTime t{base.steady + std::chrono::microseconds(offsets[i]), 1700000000000900LL - i};
                require(r.write_frame(pixels, t, s), r.error());
                require(r.frames_written() == i + 1, "wrong accepted-frame count");
            }
        } else require(mode == L"start", "unknown test mode");
        require(r.stop(), r.error());
        require(!r.is_recording(), "recorder still active after stop");
        if (mode == L"frames") {
            for (int i = 0; i < 2; ++i) {
                const auto video = session / ("video-" + std::to_string(i) + ".mkv");
                cv::VideoCapture decoded(video.u8string(), cv::CAP_FFMPEG); // a file, never a camera
                require(decoded.isOpened(), "cannot decode recorded segment");
                cv::Mat pixels;
                int n = 0;
                while (decoded.read(pixels)) {
                    require(pixels.size() == size && (cv::mean(pixels)[0] > 127) == (n % 2 != 0), "wrong decoded frame");
                    ++n;
                }
                require(n == 2, "wrong number of decodable frames");
            }
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "recorder test failed: " << e.what() << '\n';
        return 1;
    }
}
