// 카메라 없이 합성 영상과 설정 스냅샷으로 Recorder의 외부 동작을 확인하는 통합 시험이다.
// 새 빈 폴더에만 기록하며 저장 공간 임계값은 주입한 질의로 재현하므로 실제 디스크를 채우지 않는다.
// C++은 API 상태/실제 영상 디코딩을, 함께 실행하는 Python은 CSV/JSONL 상세 의미를 검증한다.

// Camera-free integration fixture. Only writes inside a fresh caller-owned directory.
#include "recorder.h"
#include <filesystem>
#include <iostream>
#include <locale>
#include <stdexcept>

namespace fs = std::filesystem;
static void require(bool ok, const std::string& why) { if (!ok) throw std::runtime_error(why); }
// 전역 숫자 로캘을 일부러 바꿔도 JSON/CSV 직렬화에 소수 쉼표나 천 단위 구분이 섞이지 않아야 한다.
struct NonJsonPunctuation : std::numpunct<char> {
    char do_decimal_point() const override { return ','; }
    char do_thousands_sep() const override { return '.'; }
    std::string do_grouping() const override { return "\3"; }
};
int wmain(int argc, wchar_t** argv) {
    try {
        require(argc == 3, "usage: recorder_options MODE EMPTY_TEST_DIRECTORY");
        const std::wstring mode(argv[1]);
        const fs::path root(argv[2]);
        require(fs::is_directory(root) && fs::is_empty(root), "test directory must exist and be empty");
        std::locale::global(std::locale(std::locale::classic(), new NonJsonPunctuation));
        AppConfig config; config.codec = "MJPG";
        config.save_dir = root.u8string(); config.fps = 25; config.segment_seconds = 1;
        config.rosc_time = u8"raw\t\"ROSC\"\\\n입력";
        const cv::Size size(64, 48);
        auto ranges = profile_ranges;
        ranges[0] = {-12, -3, 3, true};
        // 요청값과 관측값/설정 성공을 다르게 만들고 미지원값을 비워 세 가지 상태가 섞이지 않는지 확인한다.
        SettingsSnapshot s;
        s.source = u8"테스트\x01\r\n\"\\";
        s.requested.auto_focus = true; s.observed.exposure = -8; s.observed.auto_exposure = false;
        s.set_ok.exposure = false; s.set_ok.focus = true;
        s.poll_begin_unix_us = 1700000000000001LL; s.poll_end_unix_us = 1700000000000002LL;
        s.controls.push_back({"camera.focus", u8"초점", 7L, 8L, true, true, false});
        Recorder::StorageSpace fake_space{1000000000000ULL, 1000000000000ULL, 1000000000000ULL};
        bool query_ok = true;
        const bool storage_test = mode.rfind(L"storage_", 0) == 0;
        Recorder::StorageQuery query;
        if (storage_test) query = [&](const fs::path& path, Recorder::StorageSpace& space) {
            require(path.parent_path() == fs::absolute(root), "storage checked on the wrong volume path");
            space = fake_space;
            return query_ok;
        };
        Recorder r(query);
        require(r.start(config, size, "test-\"backend\"", ranges, s), r.error());
        require(r.is_recording(), "recorder not active after start");
        const auto session = r.session_directory();
        require(fs::file_size(session / "recording-start.json") > 0, "start event not flushed");
        require(fs::file_size(session / "blackbox.jsonl") > 0, "blackbox not flushed before first frame");
        const auto base = FrameTime::now();
        // 프레임이 전혀 도착하지 않아도 주기적 공간 감시가 종료와 이벤트 정리를 수행해야 한다.
        // 정확히 95% 및 할당량 중지는 정상 종료, 공간 조회 실패는 오류 종료로 구분한다.
        if (storage_test) {
            require(r.add_event("storage interruption", "No camera frames", 30, base), "storage event registration failed");
            // No frame is written: the periodic monitor must stop even when capture stalls.
            if (mode == L"storage_limit") {
                fake_space.free = fake_space.available = 50100000000ULL; // 94.99% used
                require(r.check_storage(true) && r.is_recording(), "94.99 percent incorrectly stopped recording");
                fake_space.free = fake_space.available = 50000000000ULL; // exactly 95%
            } else if (mode == L"storage_quota") {
                fake_space.available = 64ULL * 1024 * 1024; // plenty of volume free, quota at finalization reserve
            } else if (mode == L"storage_query") {
                query_ok = false;
            } else throw std::runtime_error("unknown storage test mode");
            require(!r.check_storage(true), "storage limit/query failure did not stop recording");
            require(!r.is_recording() && !r.error().empty(), "storage stop did not close recording");
            require(r.stop() == (mode != L"storage_query") && r.frames_written() == 0,
                    "storage policy stop was confused with an I/O failure or invented frames");
            require(fs::exists(session / "incomplete.marker") == (mode == L"storage_query"),
                    "storage policy stop has wrong incomplete marker state");
            return 0;
        } else if (mode == L"frames" || mode == L"events") {
            if (mode == L"events") {
                require(!r.add_event("", "bad", 1, base), "empty event title accepted");
                require(!r.add_event("bad", "bad", -1, base), "negative event duration accepted");
                require(r.add_event(u8"ROCS1", u8"돼지 심정지 발생", 1.6, base), "event registration failed");
                require(r.add_event("long", "truncated on stop", 30, base), "second event registration failed");
                require(r.add_event("boundary", "end excludes frame exactly at 1.5 seconds", 1.5, base), "boundary event registration failed");
                require(r.log_event("capture_gap", "Synthetic interruption; no invented frames"), "gap log failed");
            }
            // 불규칙한 수신 간격과 거꾸로 가는 UTC를 함께 주입한다.
            // 분할/이벤트/PTS는 steady 시간을 따르고 UTC 원문은 그대로 남아야 한다.
            const int offsets[] = {0, 19000, 1500000, 1730000};
            cv::Mat pixels(size, CV_8UC3);
            for (int i = 0; i < 4; ++i) {
                pixels.setTo(cv::Scalar::all(i % 2 ? 255 : 0));
                s.requested.gain = 32 + i;
                if (i >= 2) { s.observed = {}; s.set_ok = {}; s.poll_begin_unix_us = s.poll_end_unix_us = 0; }
                const FrameTime t{base.steady + std::chrono::microseconds(offsets[i]), 1700000000000900LL - i};
                require(r.write_frame(pixels, t, s), r.error());
                require(r.frames_written() == i + 1, "wrong accepted-frame count");
            }
        } else if (mode == L"invalid") {
            require(r.add_event("interrupted", "invalid frame", 30, base), "event registration failed");
            // 잘못된 해상도는 프레임 수를 늘리지 않고 세션 오류를 보존하며 진행 중 이벤트를 마무리해야 한다.
            cv::Mat wrong(10, 10, CV_8UC3, cv::Scalar::all(0));
            require(!r.write_frame(wrong, FrameTime::now(), s), "wrong size accepted");
            require(!r.is_recording() && !r.error().empty(), "failed frame did not stop with error");
            require(!r.stop(), "stop forgot the failure");
            return 0;
        } else require(mode == L"start", "unknown test mode");
        // stop 재호출은 부작용 없이 성공해야 하고 recording_stop을 중복 생성하지 않아야 한다.
        require(r.stop(), r.error());
        require(!r.is_recording(), "recorder still active after stop");
        require(r.stop(), "repeat stop failed");
        if (mode == L"frames" || mode == L"events") {
            // 로그만 믿지 않고 실제 MKV를 디코딩하여 분할별 프레임 수와 흑백 순서를 확인한다.
            for (int i = 0; i < 2; ++i) {
                cv::VideoCapture decoded((session / ("video-" + std::to_string(i) + ".mkv")).u8string(), cv::CAP_FFMPEG);
                require(decoded.isOpened(), "cannot decode recorded segment");
                cv::Mat pixels; int n = 0;
                while (decoded.read(pixels)) {
                    require(pixels.size() == size && (cv::mean(pixels)[0] > 127) == (n % 2 != 0), "wrong decoded frame");
                    ++n;
                }
                require(n == 2, "wrong number of decodable frames");
            }
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "recorder test failed: " << e.what() << '\n'; return 1;
    }
}
