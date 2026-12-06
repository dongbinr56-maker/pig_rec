// native JPEG 보존, 가변 수신 PTS, 출력 스트림 오류 후 재시작, 프로세스 중단을 재현하는 fixture이다.
// 외부 장비 없이 고정 난수 JPEG를 사용하며 원본 바이트는 Python의 독립 MKV 판독과 대조한다.
// 강제 종료 시험은 프로세스 충돌 범위만 다루며 전원 장애 내구성을 보증하지 않는다.

// Deterministic native-packet, timestamp, abrupt-exit and stream fault fixture.
#include "app.h"
#include "mjpeg_mkv.h"
#include "options.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/videoio.hpp>
#include <string>
#include <vector>
// 테스트에서만 내부 스트림 badbit를 주입한다. 제품 API에 오류 주입 경로를 추가하지 않는다.
#define private public
#include "recorder.h"
#undef private
#include <cstdlib>
#include <iostream>
#include <stdexcept>
namespace fs = std::filesystem;
static void need(bool value, const std::string &message) {
    if (!value)
        throw std::runtime_error(message);
}
int wmain(int argc, wchar_t **argv) {
    try {
        need(argc == 3, "recorder_resilience MODE DIRECTORY");
        const std::wstring mode(argv[1]);
        const fs::path root(argv[2]);
        if (mode == L"inspect") {
            auto report = Recorder::inspect_session(root);
            need(fs::exists(report.report_path), report.summary);
            std::cout << report.summary << '\n';
            return 0;
        }
        need(fs::is_directory(root) && fs::is_empty(root), "fresh empty test directory required");
        AppConfig config; config.codec = "MJPG";
        config.save_dir = root.u8string();
        config.fps = 30;
        config.segment_seconds = 3600;
        SettingsSnapshot settings;
        settings.uses_native_controls = true;
        settings.source = "synthetic-native";
        const cv::Size size(1280, 720);
        cv::Mat frame(size, CV_8UC3);
        cv::RNG rng(61723);
        rng.fill(frame, cv::RNG::UNIFORM, 0, 256);
        std::vector<unsigned char> bytes;
        need(cv::imencode(".jpg", frame, bytes, {cv::IMWRITE_JPEG_QUALITY, 37}), "JPEG encode");
        cv::Mat packet(1, static_cast<int>(bytes.size()), CV_8UC1, bytes.data());
        std::ofstream packet_file(root / "original.jpg", std::ios::binary);
        packet_file.write(reinterpret_cast<const char *>(bytes.data()),
                          static_cast<std::streamsize>(bytes.size()));
        packet_file.close();
        Recorder recorder;
        need(recorder.start(config, size, "synthetic", profile_ranges, settings), recorder.error());
        const auto session = recorder.session_directory();
        const auto base = FrameTime::now();
        settings.observation_policy = "async_latest_completed_driver_poll";
        settings.poll_end_steady = base.steady - std::chrono::milliseconds(25);
        // 한 출력만 실패해도 영상/모든 로그 핸들을 닫고 미완료 표시를 남겨야 한다.
        // 같은 Recorder 객체를 다시 시작했을 때 이전 실패 상태나 열린 핸들이 새 세션을 오염시키면 안 된다.
        if (mode == L"csv_failure" || mode == L"json_failure" || mode == L"blackbox_failure") {
            need(recorder.add_event("active", "must not prevent resource cleanup", 30, base),
                 "event registration");
            need(recorder.write_jpeg(packet, base, settings), recorder.error());
            if (mode == L"csv_failure")
                recorder.csv_.setstate(std::ios::badbit);
            if (mode == L"json_failure")
                recorder.jsonl_.setstate(std::ios::badbit);
            if (mode == L"blackbox_failure")
                recorder.blackbox_.setstate(std::ios::badbit);
            need(!recorder.write_jpeg(
                     packet, {base.steady + std::chrono::milliseconds(40), base.unix_us + 40000}, settings),
                 "fault did not fail write");
            need(!recorder.writer_.is_open() && !recorder.csv_.is_open() && !recorder.jsonl_.is_open() &&
                     !recorder.blackbox_.is_open(),
                 "failure left output handle open");
            need(fs::exists(session / "incomplete.marker"), "failed session lost incomplete marker");
            const auto failure = Recorder::inspect_session(session);
            need(!failure.video_valid && failure.incomplete, "fault incorrectly verified clean");
            need(recorder.start(config, size, "synthetic", profile_ranges, settings),
                 "restart after failure: " + recorder.error());
            need(recorder.write_jpeg(packet, FrameTime::now(), settings), recorder.error());
            need(recorder.stop(), recorder.error());
            const auto restarted = Recorder::inspect_session(recorder.session_directory());
            need(restarted.video_valid && !restarted.incomplete && restarted.recovered_frames == 1,
                 restarted.summary);
            return 0;
        }
        // 의도적 _Exit(77)은 소멸자와 정상 stop을 건너뛴다. 부모 시험이 이 종료 코드를 기대한다.
        // 받아들였다고 보고한 19개 패킷/로그가 점검 가능한 접두 구간으로 남는지 확인한다.
        if (mode == L"crash") {
            for (int i = 0; i < 19; ++i)
                need(recorder.write_jpeg(
                         packet, {base.steady + std::chrono::milliseconds(i * 40), base.unix_us + i * 40000},
                         settings),
                     recorder.error());
            std::cout << "accepted=" << recorder.frames_written() << '\n' << std::flush;
            std::_Exit(77);
        }
        need(mode == L"native", "unknown test mode");
        // 3초에 걸쳐 5프레임만 넣어 명목 30FPS로 시간을 압축하거나 빈 구간을 복제하는 회귀를 잡는다.
        const std::int64_t offsets[] = {0, 33333, 333333, 1000000, 3000000};
        need(recorder.add_event("gap", "variable timestamp event", 1.5, base), "event registration");
        for (auto offset : offsets)
            need(recorder.write_jpeg(packet,
                                     {base.steady + std::chrono::microseconds(offset), base.unix_us + offset},
                                     settings),
                 recorder.error());
        need(recorder.stop(), recorder.error());
        need(!fs::exists(session / "incomplete.marker"), "clean stop marker not removed");
        const auto scan = MjpegMkvWriter::inspect(session / "video-0.mkv");
        need(scan.native && scan.complete &&
                 scan.pts_us == std::vector<std::int64_t>(std::begin(offsets), std::end(offsets)),
             "native scan timestamps");
        // 자체 판독기뿐 아니라 OpenCV/FFmpeg 디코더도 같은 해상도와 수신 PTS를 읽는지 확인한다.
        cv::VideoCapture decoded((session / "video-0.mkv").u8string(), cv::CAP_FFMPEG);
        need(decoded.isOpened(), "FFmpeg cannot open native Matroska");
        int count = 0;
        cv::Mat pixels;
        while (decoded.read(pixels)) {
            need(count < 5 && pixels.size() == size, "decoded frame identity");
            need(std::abs(decoded.get(cv::CAP_PROP_POS_MSEC) * 1000.0 - offsets[count]) < 100.0,
                 "decoder presentation timestamp differs");
            ++count;
        }
        need(count == 5, "decoder frame count");
        const auto report = Recorder::inspect_session(session);
        need(!report.incomplete && report.video_valid && report.logged_frames == 5 &&
                 report.recovered_frames == 5,
             report.summary);
        // 긴 점검의 취소는 완전한 패킷 경계에서 반환하고 새 보고서나 원본 변경을 남기지 않아야 한다.
        unsigned callbacks = 0;
        const auto cancelled_scan =
            MjpegMkvWriter::inspect(session / "video-0.mkv", true, [&] { return ++callbacks >= 8; });
        need(cancelled_scan.cancelled && !cancelled_scan.complete && !cancelled_scan.pts_us.empty() &&
                 cancelled_scan.pts_us.size() < 5,
             "packet scan did not cancel at a complete prefix");
        callbacks = 0;
        const auto files_before = std::distance(fs::directory_iterator(session), fs::directory_iterator{});
        const auto cancelled_report =
            Recorder::inspect_session(session, true, [&] { return ++callbacks >= 5; });
        need(cancelled_report.cancelled && !cancelled_report.video_valid &&
                 cancelled_report.report_path.empty(),
             "inspection did not return clean cancellation");
        need(files_before == std::distance(fs::directory_iterator(session), fs::directory_iterator{}),
             "cancelled inspection created an output");
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
