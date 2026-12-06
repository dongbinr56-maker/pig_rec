// 카메라/기존 세션에 접근하지 않는다. 작은 합성 영상과 자기 EXE의 가짜 자식 모드로 파이프 수명도 검사한다.
#include "realtime_h264.h"
#include "mjpeg_mkv.h"
#include <windows.h>
#include <opencv2/imgcodecs.hpp>
#include <chrono>
#include <cmath>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono;
static void need(bool ok, const std::string& why) { if (!ok) throw std::runtime_error(why); }
static std::string ascii_option(const wchar_t* value) {
    std::string result;
    for (const auto c : std::wstring(value)) { need(c <= 127, "Encoder option must be ASCII"); result += static_cast<char>(c); }
    return result;
}
static fs::path executable() {
    std::wstring path(32768, L'\0'); const auto count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    need(count > 0 && count < path.size(), "test executable path unavailable"); path.resize(count); return path;
}
using Bytes = std::vector<unsigned char>;
static void u32(Bytes& out, std::uint32_t value) { for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<unsigned char>(value >> shift)); }
static Bytes box(const char* type, const Bytes& payload) {
    Bytes out; u32(out, static_cast<std::uint32_t>(payload.size() + 8)); out.insert(out.end(), type, type + 4); out.insert(out.end(), payload.begin(), payload.end()); return out;
}
static void append(Bytes& out, const Bytes& part) { out.insert(out.end(), part.begin(), part.end()); }
static Bytes words(std::initializer_list<std::uint32_t> values) { Bytes out; for (auto value : values) u32(out, value); return out; }
// 큰 파일을 만들지 않고 과장된 mdat 선언, 허위 진행 수치와 실제 sample 수의 불일치를 재현한다.
static Bytes synthetic_mp4(unsigned samples, bool truncate) {
    Bytes out = box("ftyp", words({0x69736f6d, 0}));
    Bytes movie = box("trak", {}); append(movie, box("mvex", box("trex", words({0, 1, 1, 33333, 4, 0})))); append(out, box("moov", movie));
    Bytes traf = box("tfhd", words({0x020010, 1, 4})); append(traf, box("tfdt", words({0, 0})));
    append(traf, box("trun", words({1, samples, 0})));
    Bytes fragment = box("mfhd", words({0, 1})); append(fragment, box("traf", traf));
    auto moof = box("moof", fragment); const auto offset = static_cast<std::uint32_t>(moof.size() + 8);
    // trun data_offset는 이 fixture의 마지막 4바이트이다.
    for (unsigned i = 0; i < 4; ++i) moof[moof.size() - 4 + i] = static_cast<unsigned char>(offset >> (24 - i * 8));
    append(out, moof); Bytes data(samples * 4, 0xaa); append(out, box("mdat", data));
    if (truncate) {
        const auto data_header = out.size() - data.size() - 8;
        // 사용자 장애의 2GiB+ 선언을 작은 실제 파일에 재현한다.
        const std::uint32_t declared = 0xc8000000U;
        for (unsigned i = 0; i < 4; ++i) out[data_header + i] = static_cast<unsigned char>(declared >> (24 - i * 8));
    }
    return out;
}
static void binary_file(const fs::path& path, const Bytes& bytes) {
    std::ofstream out(path, std::ios::binary); out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}
// 부모가 전달한 FFmpeg argv를 그대로 받는다. 다른 프로세스/PID를 검색하지 않는다.
static int fake_child(int argc, wchar_t** argv) {
    const auto mode = fs::path(argv[argc - 1]).stem().wstring();
    if (mode == L"stall") { Sleep(20000); return 0; }
    if (mode == L"early") return 17;
    if (mode == L"eofonly" || mode == L"resume") {
        binary_file(fs::path(argv[argc - 1]), box("ftyp", words({0x69736f6d, 0})));
        const std::string progress = "frame=3\nprogress=continue\n"; DWORD written = 0;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), progress.data(), static_cast<DWORD>(progress.size()), &written, nullptr);
    }
    char buffer[8192]; DWORD count = 0;
    while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), buffer, sizeof(buffer), &count, nullptr) && count) {}
    if (mode == L"hangclose" || mode == L"cancel") { Sleep(20000); return 0; }
    if (mode == L"mismatch") {
        const std::string progress = "frame=99\nprogress=end\n"; DWORD written = 0;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), progress.data(), static_cast<DWORD>(progress.size()), &written, nullptr); return 0;
    }
    if (mode == L"truncated" || mode == L"forged" || mode == L"headeronly" || mode == L"eofonly" || mode == L"resume") {
        binary_file(fs::path(argv[argc - 1]), mode == L"headeronly" ? box("ftyp", words({0x69736f6d, 0})) :
            synthetic_mp4(mode == L"forged" ? 2 : mode == L"eofonly" || mode == L"resume" ? 3 : 1, mode == L"truncated"));
        const std::string progress = std::string("frame=") + (mode == L"eofonly" || mode == L"resume" ? "3" : "1") + "\nprogress=end\n"; DWORD written = 0;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), progress.data(), static_cast<DWORD>(progress.size()), &written, nullptr); return 0;
    }
    return 19;
}
static cv::Mat pixels(int frame, cv::Size size) {
    cv::Mat padded(size.height + 4, size.width + 8, CV_8UC3), roi = padded(cv::Rect(3, 2, size.width, size.height));
    for (int y = 0; y < size.height; ++y) for (int x = 0; x < size.width; ++x)
        roi.at<cv::Vec3b>(y, x) = {static_cast<unsigned char>((x * 3 + frame * 7) % 256),
            static_cast<unsigned char>((y * 5 + frame * 2) % 256), static_cast<unsigned char>((x + y + frame * 9) % 256)};
    return roi;
}
static RealtimeH264Options options(const fs::path& root, const fs::path& ffmpeg, const std::wstring& name) {
    RealtimeH264Options value; value.ffmpeg_exe = ffmpeg; value.output_path = root / (name + L".mp4");
    value.diagnostic_log = root / (name + L".ffmpeg.log"); value.size = {320, 240};
    value.target_bitrate_mbps = 4; value.write_timeout_ms = 3000; value.finish_timeout_ms = 8000; return value;
}
static std::vector<cv::Mat> jpeg_samples(const fs::path& directory, cv::Size size) {
    // QA가 별도 추출한 정확히 3개 JPEG만 읽으며 원래 세션/영상은 열지 않는다.
    std::vector<fs::path> files;
    for (const auto& item : fs::directory_iterator(directory))
        if (item.is_regular_file() && (item.path().extension() == L".jpg" || item.path().extension() == L".jpeg")) files.push_back(item.path());
    std::sort(files.begin(), files.end()); need(files.size() == 3, "Exactly three JPEG sample files required");
    std::vector<cv::Mat> samples;
    for (const auto& file : files) {
        const auto length = fs::file_size(file); need(length > 0 && length <= 64ULL * 1024 * 1024, "Invalid JPEG sample size");
        std::ifstream input(file, std::ios::binary); std::vector<unsigned char> bytes(static_cast<size_t>(length));
        input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())); need(bool(input), "JPEG sample read failed");
        const cv::Mat jpeg(bytes); need(MjpegMkvWriter::jpeg_size(jpeg) == size, "JPEG sample dimensions differ"); samples.push_back(jpeg.clone());
    }
    return samples;
}
static void normal(RealtimeH264Writer& writer, RealtimeH264Options value, bool raw, int frames = 90, bool abort = false) {
    const auto begin = steady_clock::now(); writer.open(value, raw);
    std::ofstream timestamps(value.output_path.parent_path() / (value.output_path.stem().wstring() + L".pts"));
    for (int frame = 0; frame < frames; ++frame) {
        // 입력 공백과 1µs 비정규 간격을 포함하여 명목 FPS로 재작성되면 실패하도록 한다.
        const std::int64_t pts = frame * 33333LL + (frame >= 25 ? 250007LL : 0);
        auto bgr = pixels(frame, value.size); need(!bgr.isContinuous(), "ROI fixture must have row padding");
        if (value.output_path.stem().wstring().rfind(L"color_", 0) == 0) {
            bgr(cv::Rect(0, 0, 160, 120)).setTo(cv::Scalar(0, 0, 0));
            bgr(cv::Rect(160, 0, 160, 120)).setTo(cv::Scalar(255, 255, 255));
            bgr(cv::Rect(0, 120, 80, 120)).setTo(cv::Scalar(32, 32, 32));
            bgr(cv::Rect(80, 120, 80, 120)).setTo(cv::Scalar(128, 128, 128));
            bgr(cv::Rect(160, 120, 80, 120)).setTo(cv::Scalar(224, 224, 224));
            bgr(cv::Rect(240, 120, 80, 120)).setTo(cv::Scalar(0, 0, 255));
        }
        if (raw) writer.write_bgr(bgr, pts);
        else { std::vector<unsigned char> bytes; need(cv::imencode(".jpg", bgr, bytes), "JPEG fixture encoding failed"); writer.write(cv::Mat(bytes), pts); }
        timestamps << pts << '\n';
    }
    timestamps.close();
    if (abort) {
        const auto until = steady_clock::now() + seconds(2);
        while (writer.stats().encoded_frames < 60 && steady_clock::now() < until) { writer.poll(); Sleep(25); }
        need(writer.stats().encoded_frames >= 30, "No encoded prefix before controlled abort"); writer.abort();
    } else writer.close();
    const auto state = writer.stats();
    need(!writer.is_open() && state.submitted_frames == static_cast<std::uint64_t>(frames), "Submitted count/lifetime changed");
    if (!abort) {
        need(state.encoded_frames == state.submitted_frames && state.progress_complete, "Encoder close did not confirm all submitted frames");
        need(state.muxed_frames == state.submitted_frames && state.fragments > 0, "On-disk sample count was not confirmed");
        writer.close(); // 정상 종료 뒤 재호출해도 새 프로세스/추가 행이 생기지 않는다.
    }
    std::ofstream summary(value.output_path.parent_path() / (value.output_path.stem().wstring() + L".json"));
    summary << "{\"submitted_frames\":" << state.submitted_frames << ",\"encoded_frames\":" << state.encoded_frames
            << ",\"muxed_frames\":" << state.muxed_frames << ",\"fragments\":" << state.fragments
            << ",\"output_bytes\":" << state.output_bytes << ",\"input_bytes\":" << state.input_bytes
            << ",\"duration_us\":" << writer.duration_us() << ",\"elapsed_seconds\":"
            << duration<double>(steady_clock::now() - begin).count() << '}';
}
int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wstring(argv[1]) == L"-hide_banner") return fake_child(argc, argv);
    try {
        need(argc == 4 || argc == 9 || argc == 10, "realtime_h264 MODE EMPTY_DIRECTORY FFMPEG [ENCODER PRESET WIDTH HEIGHT FRAMES [JPEG_SAMPLE_DIRECTORY]]");
        const std::wstring mode(argv[1]); const fs::path root(argv[2]), ffmpeg(argv[3]);
        if (mode == L"inspect") {
            const auto result = inspect_fragmented_mp4(root);
            std::cout << "{\"muxed_frames\":" << result.muxed_frames << ",\"fragments\":" << result.fragments << ",\"bytes\":" << result.bytes << "}\n"; return 0;
        }
        need(fs::is_directory(root) && fs::is_empty(root), "Fresh empty test directory required");
        RealtimeH264Writer writer; writer.close();
        if (mode == L"live" || mode == L"live-amf") {
            auto value = options(root, ffmpeg, mode); value.target_bitrate_mbps = 100;
            if (mode == L"live-amf") { value.encoder = "h264_amf"; value.preset = "quality"; }
            if (argc >= 9) { value.encoder = ascii_option(argv[4]); value.preset = ascii_option(argv[5]); value.size = {std::stoi(argv[6]), std::stoi(argv[7])}; }
            const int frames = argc >= 9 ? std::stoi(argv[8]) : 180;
            need(frames >= 120 && frames <= 1800 && value.size.width > 0 && value.size.width <= 4096 && value.size.height > 0 && value.size.height <= 2160,
                "Live fixture must span four to sixty seconds within supported dimensions");
            value.write_timeout_ms = 5000; value.finish_timeout_ms = 15000;
            std::vector<cv::Mat> samples;
            if (argc == 10) samples = jpeg_samples(fs::path(argv[9]), value.size);
            else for (int n = 0; n < 3; ++n) { std::vector<unsigned char> bytes; cv::imencode(".jpg", pixels(n * 11, value.size), bytes); samples.push_back(cv::Mat(bytes).clone()); }
            writer.open(value); const auto begin = steady_clock::now(); std::ofstream timestamps(root / (mode + L".pts"));
            std::ofstream observations(root / L"live-observations.jsonl");
            std::uint64_t first_muxed = 0, last_muxed = 0, baseline_memory = 0, max_memory_growth = 0, prefix_frames = 0; unsigned growths = 0;
            for (int n = 0; n < frames; ++n) {
                const auto pts = static_cast<std::int64_t>(std::llround(n * 1000000.0 / 30));
                std::this_thread::sleep_until(begin + microseconds(pts)); writer.write(samples[n % 3], pts); writer.poll(); timestamps << pts << '\n';
                const auto state = writer.stats();
                if (state.muxed_frames > last_muxed) { ++growths; if (!first_muxed) first_muxed = state.muxed_frames; last_muxed = state.muxed_frames; }
                if (n == 60) baseline_memory = state.encoder_working_set_bytes;
                if (n > 60 && state.encoder_working_set_bytes > baseline_memory) max_memory_growth = (std::max)(max_memory_growth, state.encoder_working_set_bytes - baseline_memory);
                if (n % 15 == 0) observations << "{\"input\":" << n + 1 << ",\"encoded\":" << state.encoded_frames << ",\"muxed\":" << state.muxed_frames << ",\"bytes\":" << state.output_bytes
                    << ",\"working_set\":" << state.encoder_working_set_bytes << ",\"peak_working_set\":" << state.encoder_peak_working_set_bytes << "}\n";
                if (n == frames - 15) {
                    need(state.muxed_frames > 0 && state.output_bytes > 1024, "No on-disk MP4 prefix before EOF");
                    // 진행 중 파일을 복사한 스냅샷을 독립 ffprobe가 검사한다. 원래 자식에는 아직 EOF를 보내지 않았다.
                    fs::copy_file(value.output_path, root / L"before-eof.mp4");
                    const auto prefix = inspect_fragmented_mp4(root / L"before-eof.mp4", false); prefix_frames = prefix.muxed_frames;
                    fs::resize_file(root / L"before-eof.mp4", prefix.complete_bytes);
                    need(prefix_frames >= 30, "Live prefix did not contain a complete fragment");
                }
            }
            need(growths >= 2 && first_muxed > 0, "MP4 fragment count did not grow while input remained open");
            need(max_memory_growth < 512ULL * 1024 * 1024, "Live encoder working set grew by more than 512 MiB after warm-up");
            const auto before = writer.stats(); writer.close(); const auto after = writer.stats(); const auto elapsed = duration<double>(steady_clock::now() - begin).count();
            need(after.muxed_frames == static_cast<std::uint64_t>(frames) && after.encoded_frames == after.muxed_frames, "Final live sample counts disagree");
            std::ofstream(root / L"live-result.json") << "{\"muxed_before_eof\":" << before.muxed_frames << ",\"prefix_frames\":" << prefix_frames
                << ",\"growths\":" << growths << ",\"max_memory_growth\":" << max_memory_growth << ",\"peak_working_set\":" << after.encoder_peak_working_set_bytes
                << ",\"muxed_frames\":" << after.muxed_frames << ",\"fragments\":" << after.fragments << ",\"elapsed_seconds\":" << elapsed
                << ",\"encoder\":\"" << value.encoder << "\",\"input_scene\":\"" << (argc == 10 ? "three_repeated_recorded_jpegs_with_test_timestamps" : "three_repeated_synthetic_patterns") << "\"}";
        } else if (mode == L"benchmark" || mode == L"benchmark-jpeg") {
            const bool recorded_samples = mode == L"benchmark-jpeg";
            need(argc == (recorded_samples ? 10 : 9), "Benchmark requires encoder/preset/dimensions/frame count and optional JPEG directory");
            auto value = options(root, ffmpeg, mode);
            value.encoder = ascii_option(argv[4]); value.preset = ascii_option(argv[5]);
            value.size = {std::stoi(argv[6]), std::stoi(argv[7])}; const auto frames = std::stoi(argv[8]);
            need(frames >= 30 && frames <= 600 && value.size.width > 0 && value.size.width <= 4096 && value.size.height > 0 && value.size.height <= 2160,
                 "Synthetic benchmark limits exceeded");
            value.target_bitrate_mbps = 100; value.write_timeout_ms = 5000; value.finish_timeout_ms = 15000;
            std::vector<cv::Mat> samples;
            if (recorded_samples) {
                samples = jpeg_samples(fs::path(argv[9]), value.size);
            } else for (int n = 0; n < 3; ++n) { std::vector<unsigned char> bytes; cv::imencode(".jpg", pixels(n * 11, value.size), bytes); samples.push_back(cv::Mat(bytes).clone()); }
            const auto begin = steady_clock::now(); writer.open(value); std::ofstream timestamps(root / L"benchmark.pts");
            for (int n = 0; n < frames; ++n) { const auto pts = static_cast<std::int64_t>(std::llround(n * 1000000.0 / value.nominal_fps)); writer.write(samples[n % samples.size()], pts); timestamps << pts << '\n'; }
            const auto close_begin = steady_clock::now(); writer.close(); const auto end = steady_clock::now();
            const auto state = writer.stats();
            std::ofstream(root / L"benchmark.json") << "{\"submitted_frames\":" << state.submitted_frames << ",\"encoded_frames\":" << state.encoded_frames
                << ",\"output_bytes\":" << state.output_bytes << ",\"input_bytes\":" << state.input_bytes
                << ",\"source_jpeg_bytes\":[" << samples[0].total() << ',' << samples[1].total() << ',' << samples[2].total()
                << "],\"input_scene\":\"" << (recorded_samples ? "three_repeated_recorded_jpegs_with_test_timestamps" : "three_repeated_synthetic_patterns")
                << "\",\"seconds\":" << duration<double>(end - begin).count()
                << ",\"finish_seconds\":" << duration<double>(end - close_begin).count() << ",\"throughput_fps\":" << frames / duration<double>(end - begin).count() << '}';
        } else if (mode == L"jpeg" || mode == L"raw" || mode == L"single" || mode == L"abort" || mode == L"color_raw" || mode == L"color_jpeg")
            normal(writer, options(root, ffmpeg, mode), mode == L"raw" || mode == L"color_raw", mode == L"single" ? 1 : mode.rfind(L"color_", 0) == 0 ? 3 : 90, mode == L"abort");
        else if (mode == L"overwrite") {
            auto value = options(root, ffmpeg, mode);
            { std::ofstream existing(value.output_path); existing << "user-owned"; }
            bool rejected = false; try { writer.open(value); } catch (...) { rejected = true; }
            need(rejected && !writer.is_open(), "Existing output was accepted");
        } else if (mode == L"badpts") {
            auto value = options(root, ffmpeg, mode); writer.open(value, true); const auto image = pixels(0, value.size);
            writer.write_bgr(image, 0); bool rejected = false;
            try { writer.write_bgr(image, 0); } catch (...) { rejected = true; }
            need(rejected && !writer.is_open(), "Duplicate timestamp was silently changed");
            normal(writer, options(root, ffmpeg, L"restart"), true, 2);
        } else {
            auto value = options(root, executable(), mode); value.write_timeout_ms = 250; value.finish_timeout_ms = 250;
            unsigned pulses = 0; value.pulse = [&] { ++pulses; }; const auto begin = steady_clock::now();
            bool rejected = false, resumed_grace = false; std::string error;
            try {
                writer.open(value, true); writer.write_bgr(pixels(0, value.size), 0);
                if (mode == L"eofonly" || mode == L"resume") {
                    writer.write_bgr(pixels(1, value.size), 2000000); writer.write_bgr(pixels(2, value.size), 4000000);
                    if (mode == L"resume") {
                        const auto pause_until = steady_clock::now() + milliseconds(5500);
                        while (steady_clock::now() < pause_until) { writer.poll(); Sleep(25); }
                    }
                    const auto until = steady_clock::now() + seconds(7);
                    const auto resumed_at = steady_clock::now();
                    std::int64_t pts = 4100000;
                    while (steady_clock::now() < until) {
                        writer.write_bgr(pixels(3, value.size), pts); pts += 100000; writer.poll();
                        if (steady_clock::now() - resumed_at >= milliseconds(500)) resumed_grace = true;
                        Sleep(100);
                    }
                    throw std::runtime_error("EOF-only child escaped watchdog");
                }
                writer.close(mode == L"cancel" ? std::function<bool()>([] { return true; }) : std::function<bool()>{});
            } catch (const std::exception& caught) { rejected = true; error = caught.what(); }
            need(rejected && !writer.is_open(), "Failure fixture was accepted");
            need(duration<double>(steady_clock::now() - begin).count() < (mode == L"resume" ? 13 : mode == L"eofonly" ? 7 : 5), "Failure cleanup was not bounded");
            if (mode == L"stall") need(pulses > 0 && error.find("timed out") != std::string::npos, "Stalled input timeout/pulse missing");
            if (mode == L"hangclose") need(error.find("timed out") != std::string::npos, "Child drain timeout missing");
            if (mode == L"mismatch") need(error.find("mismatch") != std::string::npos, "Encoded count mismatch missing");
            if (mode == L"cancel") need(error.find("cancelled") != std::string::npos, "Cancellation missing");
            if (mode == L"eofonly" || mode == L"resume") need(error.find("no complete on-disk fragment") != std::string::npos, "EOF-only output was not stopped before close");
            if (mode == L"resume") need(resumed_grace, "Input resume incorrectly inherited the earlier idle interval as an output stall");
            if (mode == L"truncated" || mode == L"headeronly") need(error.find("MP4 incomplete") != std::string::npos, "Truncated container accepted forged progress=end");
            if (mode == L"forged") need(error.find("container sample count mismatch") != std::string::npos, "Forged progress was not checked against actual samples");
            std::ofstream(root / L"expected-error.txt") << error;
            normal(writer, options(root, ffmpeg, L"restart"), true, 2);
        }
        std::cout << "PASS\n"; return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
