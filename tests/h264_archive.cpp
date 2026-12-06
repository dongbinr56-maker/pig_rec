// 카메라 없이 작은 합성 RAW/JPEG 세션으로 손실 H.264 계약과 삭제/재시작 안전성을 검사한다.
// 실제 한 시간을 기다리지 않고 단조 시계를 주입한다. 원본 픽셀 동일성은 명시적으로 기대하지 않는다.
#include "recorder.h"
#include "h264_archive.h"
#include "restore.h"
#include "ffmpeg_process.h"
#include "json_record.h"
#include <opencv2/imgcodecs.hpp>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
static void need(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
static std::string text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    need(bool(in), "Cannot read fixture output " + path.u8string());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
static void put(const fs::path& path, const std::string& value) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc); out << value; out.close();
    need(bool(out), "Fixture write failed");
}
static fs::path copy_session(const fs::path& session, const fs::path& destination) {
    fs::copy(session, destination, fs::copy_options::recursive); return destination;
}
int wmain(int argc, wchar_t** argv) {
    try {
        need(argc == 4, "h264_archive_test raw|mjpg EMPTY_DIRECTORY FFMPEG_EXE");
        const bool raw = std::wstring(argv[1]) == L"raw";
        const fs::path root = argv[2], ffmpeg = argv[3];
        need(fs::is_directory(root) && fs::is_empty(root), "Empty fixture directory required");
        AppConfig config; config.codec = "H264"; config.target_bitrate_mbps = 100;
        config.input_format = raw ? "RGB24" : "MJPG"; config.save_dir = root.u8string(); config.fps = 30;
        SettingsSnapshot settings;
        const FrameTime base{std::chrono::steady_clock::now(), 1800000000000000LL};
        const auto at = [&](std::int64_t us) {
            return FrameTime{base.steady + std::chrono::microseconds(us), base.unix_us - us};
        };
        const cv::Size size(98, 66);
        Recorder recorder;
        need(recorder.start(config, size, "synthetic-h264", profile_ranges, settings, base), recorder.error());
        const auto session = recorder.session_directory();
        need(recorder.add_event("boundary", "event crosses segment and hour", 3600.1, base), "Event registration");
        std::vector<std::int64_t> times;
        for (int i = 0; i < 12; ++i) times.push_back(i * 33333 + (i % 3) * 35);
        times.insert(times.end(), {1800000000LL, 1800077777LL, 3600000000LL});
        const auto frame_count = static_cast<int>(times.size());
        std::vector<cv::Mat> original;
        for (int i = 0; i < frame_count; ++i) {
            cv::Mat padded(69, 106, CV_8UC3); auto frame = padded(cv::Rect(2, 1, size.width, size.height));
            // 대부분 같은 질감에 작은 움직임을 넣어 B-frame을 실제 생성한다.
            cv::RNG(200).fill(frame, cv::RNG::UNIFORM, 0, 256);
            frame(cv::Rect(2 + i * 3 % 80, 20, 8, 8)).setTo(cv::Scalar(i * 10, 60, 200));
            original.push_back(frame.clone());
            if (raw) need(recorder.write_frame(frame, at(times[i]), settings), recorder.error());
            else {
                std::vector<unsigned char> jpeg; cv::imencode(".jpg", frame, jpeg, {cv::IMWRITE_JPEG_QUALITY, 92});
                cv::Mat packet(1, static_cast<int>(jpeg.size()), CV_8UC1, jpeg.data());
                need(recorder.write_jpeg(packet, at(times[i]), settings), recorder.error());
            }
        }
        need(recorder.stop(), recorder.error());
        const auto first = fs::path(L"hour-0001/video-000000.mkv"), second = fs::path(L"hour-0001/video-000001.mkv");
        const auto first_mp4 = fs::path(L"hour-0001/video-000000.mp4");
        const auto first_manifest = fs::path(L"hour-0001/video-000000.h264.json");
        const auto first_hash = fs::path(L"hour-0001/video-000000.decoded.sha256");
        const auto original_box = text(session / "blackbox.jsonl");
        const auto untouched = copy_session(session, root / L"untouched");
        const auto mismatch = h264_archive_session(session, ffmpeg, {99, false});
        need(!mismatch.success && fs::exists(session / first), "Bitrate mismatch removed source");
        const auto stopped = h264_archive_session(session, ffmpeg, {}, [] { return true; });
        need(stopped.cancelled && fs::exists(session / first), "Initial cancellation damaged source");
        const auto interrupted = h264_archive_session(session, ffmpeg, {}, [&] {
            return fs::exists(session / L"hour-0001/video-000000.h264-encode.log");
        });
        need(interrupted.cancelled && fs::exists(session / first), "Encoding cancellation removed unverified source");

        // 첫 구간의 삭제가 완료된 순간 취소한다. 재실행은 원본이 없는 첫 구간도 검증 후 계속해야 한다.
        const auto partial = h264_archive_session(session, ffmpeg, {}, [&] { return !fs::exists(session / first); });
        need(partial.cancelled && !fs::exists(session / first) && fs::exists(session / second) &&
             fs::exists(session / "archive-pending.marker"), "Partial cleanup cannot resume safely: " + partial.error);
        const auto first_time = fs::last_write_time(session / first_mp4);
        const auto result = h264_archive_session(session, ffmpeg);
        need(result.success && result.frames_verified == frame_count && result.archives.size() == 3, result.error);
        need(fs::last_write_time(session / first_mp4) == first_time, "Verified absent-source segment reencoded");
        for (const auto& entry : fs::recursive_directory_iterator(session))
            need(entry.path().extension() != L".mkv", "Final-only session retained capture staging video");
        need(!fs::exists(session / "archive-pending.marker") && text(session / "blackbox.jsonl") == original_box,
             "Finalization did not preserve metadata/complete state");
        const auto manifest_text = text(session / first_manifest); const pigrec_json::JsonRecord manifest(manifest_text);
        need(manifest.get("encoder") == "libx264" && manifest.get("preset") == "slow" &&
             manifest.get("pixel_format") == (raw ? "yuv420p" : "yuvj420p") && manifest.get("profile") == "High" &&
             (raw ? (manifest.get("color_range") == "unknown" || manifest.get("color_range") == "tv")
                  : manifest.get("color_range") == "pc") &&
             manifest.get("rate_control") == "abr_vbv" && manifest.integer("target_bitrate_mbps") == 100 &&
             manifest.integer("max_bitrate_mbps") == 100 && manifest.integer("vbv_buffer_mbits") == 200 &&
             manifest.raw("pixel_lossless") == "false" && manifest.raw("source_removed") == "true",
             "Incorrect lossy bitrate/retention manifest contract");
        const auto encoding_log = text(session / L"hour-0001/video-000000.h264-encode.log");
        need(encoding_log.find("bitrate=100000") != std::string::npos &&
             encoding_log.find("vbv_maxrate=100000") != std::string::npos &&
             encoding_log.find("vbv_bufsize=200000") != std::string::npos,
             "Encoder did not receive target 100 Mbit/s and bounded VBV arguments");
        need(h264_archive_session(session, ffmpeg).success && fs::last_write_time(session / first_mp4) == first_time,
             "Completed final-only rerun failed or reencoded");
        const auto completed_journal = text(session / "h264-archive.json");
        need(!h264_archive_session(session, ffmpeg, {99, false}).success &&
             text(session / "h264-archive.json") == completed_journal &&
             !fs::exists(session / "archive-pending.marker"), "Invalid option changed a verified session journal");
        // PNG는 저장된 손실 영상의 픽셀에만 일치한다. RAW 수집 픽셀과 같다고 보고하면 실패한다.
        const auto exported = restore_session({session, root / L"png-export", ffmpeg, false});
        need(exported.verified && exported.frames == frame_count && !exported.pixel_lossless, exported.error);
        const auto verify = restore_session({session, root / L"verify-only", ffmpeg, true});
        need(verify.verified && verify.frames == frame_count && !verify.pixel_lossless, verify.error);
        const auto ffprobe = ffmpeg.parent_path() / L"ffprobe.exe";
        std::string picture_types;
        const auto pictures = run_ffmpeg(ffprobe, {L"-v", L"error", L"-select_streams", L"v:0", L"-show_frames",
            L"-show_entries", L"frame=pict_type", L"-of", L"compact=p=0:nk=0", (session / first_mp4).wstring()},
            root / L"picture-types.log", {}, [&](const unsigned char* data, size_t bytes) {
                picture_types.append(reinterpret_cast<const char*>(data), bytes);
            });
        need(pictures.exit_code == 0 && picture_types.find("pict_type=B") != std::string::npos,
             "Correlated fixture did not actually exercise H.264 B-frame presentation order");
        const auto inspected = Recorder::inspect_session(session, false, {}, ffprobe);
        need(inspected.video_valid && !inspected.incomplete && inspected.recovered_frames == frame_count,
             "Final-only B-frame recovery rejected valid presentation timestamps: " + inspected.summary);
        std::vector<unsigned char> decoded;
        const auto decode = run_ffmpeg(ffmpeg, {L"-v", L"error", L"-i", (session / first_mp4).wstring(),
            L"-frames:v", L"1", L"-f", L"rawvideo", L"-pix_fmt", L"bgr24", L"pipe:1"}, root / L"decode.log", {},
            [&](const unsigned char* data, size_t bytes) { decoded.insert(decoded.end(), data, data + bytes); });
        need(decode.exit_code == 0 && decoded.size() == size.area() * 3, "Cannot independently decode first archive frame");
        const cv::Mat archive_pixels(size, CV_8UC3, decoded.data());
        need(cv::norm(archive_pixels, original[0], cv::NORM_INF) > 0, "Lossy test fixture unexpectedly equals original pixels");
        const auto box_after = text(session / "blackbox.jsonl");
        const HANDLE lock = CreateFileW((session / "archive.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
            0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        need(lock != INVALID_HANDLE_VALUE, "Cannot create test lock");
        const auto locked_manifest = text(session / "h264-archive.json");
        const auto locked = h264_archive_session(session, ffmpeg); CloseHandle(lock);
        need(!locked.success && text(session / "h264-archive.json") == locked_manifest, "Exclusive session lock ignored");

        // 원본이 이미 정리된 상태의 출력/기준 해시 변조는 복원과 재변환 모두 성공으로 오인하면 안 된다.
        const auto bad_mp4 = copy_session(session, root / L"bad-mp4");
        fs::resize_file(bad_mp4 / first_mp4, fs::file_size(bad_mp4 / first_mp4) / 2);
        need(!restore_session({bad_mp4, root / L"bad-mp4-export", ffmpeg, true}).verified,
             "Corrupt H.264 exported as verified");
        need(!h264_archive_session(bad_mp4, ffmpeg).success, "Absent-source corrupt archive accepted");
        need(!Recorder::inspect_session(bad_mp4, false, {}, ffprobe).video_valid,
             "Recovery accepted corrupted final-only H.264");
        const auto bad_hash = copy_session(session, root / L"bad-hash");
        put(bad_hash / first_hash, text(bad_hash / first_hash) + "tamper\n");
        need(!restore_session({bad_hash, root / L"bad-hash-export", ffmpeg, true}).verified &&
             !h264_archive_session(bad_hash, ffmpeg).success, "Modified decoded reference accepted");
        const auto bad_source = copy_session(untouched, root / L"bad-source");
        fs::resize_file(bad_source / first, fs::file_size(bad_source / first) / 2);
        const auto rejected = h264_archive_session(bad_source, ffmpeg);
        need(!rejected.success && fs::exists(bad_source / first) && fs::exists(bad_source / second),
             "Failed source verification deleted capture staging");
        const auto conflicting = copy_session(untouched, root / L"conflicting-policy");
        auto conflicting_start = text(conflicting / "recording-start.json");
        const auto policy_position = conflicting_start.find("\"target_bitrate_mbps\":100");
        need(policy_position != std::string::npos, "Policy fixture target missing");
        conflicting_start.replace(policy_position, 25, "\"target_bitrate_mbps\":99");
        put(conflicting / "recording-start.json", conflicting_start);
        const auto conflicting_result = h264_archive_session(conflicting, ffmpeg);
        need(!conflicting_result.success && conflicting_result.error.find("policy mismatch") != std::string::npos &&
             fs::exists(conflicting / first), "Contradictory recorded policy permitted source cleanup");
        const auto odd = copy_session(untouched, root / L"odd");
        auto odd_start = text(odd / "recording-start.json");
        const auto width_position = odd_start.find("\"width\":98");
        need(width_position != std::string::npos, "Odd fixture start width missing");
        odd_start.replace(width_position, 10, "\"width\":97"); put(odd / "recording-start.json", odd_start);
        const auto odd_result = h264_archive_session(odd, ffmpeg);
        need(!odd_result.success && odd_result.error.find("even width") != std::string::npos && fs::exists(odd / first),
             "Odd source dimensions silently resized or staging deleted");
        const auto linked = copy_session(untouched, root / L"linked-source");
        fs::create_hard_link(linked / first, root / L"external-hardlink.mkv");
        need(!h264_archive_session(linked, ffmpeg).success && fs::exists(linked / first),
             "Hardlinked source accepted for cleanup");
        need(text(session / "blackbox.jsonl") == box_after, "Failure fixtures changed original session");
        std::cout << "PASS " << (raw ? "raw" : "mjpg")
                  << ": lossy H264 100Mbps, exact PTS/count, final-only cleanup/resume, PNG meaning, corruption/cancel/lock guards\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
