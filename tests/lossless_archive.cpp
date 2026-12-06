// 수집 원본부터 RGB 무손실 H.264와 검증된 PNG까지 연결하는 카메라 없는 통합 회귀 시험이다.
// native JPEG와 원시 BGR을 나눠 확인하며 재시작/배타 잠금/취소/공간 정책/손상 거부도 포함한다.
// JPEG의 기준은 디코딩 BGR이며 원시 BGR만 수집 입력 픽셀과 직접 비교한다.

#include "recorder.h"
#include "lossless_archive.h"
#include "restore.h"
#include "ffmpeg_process.h"
#include <opencv2/imgcodecs.hpp>
#include <fstream>
#include <iostream>
#include <stdexcept>
namespace fs = std::filesystem;
static void need(bool yes, const std::string &message) {
    if (!yes)
        throw std::runtime_error(message);
}
static std::string text(const fs::path &path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
int wmain(int argc, wchar_t **argv) {
    try {
        need(argc == 4, "lossless_archive_test raw|mjpg EMPTY_DIR FFMPEG_EXE");
        const bool raw = std::wstring(argv[1]) == L"raw";
        const fs::path root = argv[2], ffmpeg = argv[3];
        need(fs::is_empty(root), "Empty test directory required");
        AppConfig config;
        config.codec = "H264_LOSSLESS";
        config.input_format = raw ? "RGB24" : "MJPG";
        config.save_dir = root.u8string();
        config.fps = 30;
        config.segment_seconds = 1;
        Recorder recorder;
        SettingsSnapshot settings;
        // 홀수 해상도와 패딩 있는 ROI를 사용하여 짝수 크기 가정, 행 stride, 상하 반전, 채널 변환 오류를 드러낸다.
        const cv::Size size(97, 65);
        need(recorder.start(config, size, "test", profile_ranges, settings), recorder.error());
        const auto session = recorder.session_directory();
        need(fs::exists(session / "archive-pending.marker"), "No pending archive marker");
        const auto base = FrameTime::now();
        need(recorder.add_event("hash-test", "跨 segment", 1.07, base), "Event registration");
        // 불규칙 마이크로초 PTS와 분할 경계를 포함하여 프레임 번호/이벤트 대응이 후처리에서도 유지되어야 한다.
        const std::int64_t ticks[] = {0, 32035, 63986, 1000000, 1077777};
        std::vector<cv::Mat> originals;
        for (int i = 0; i < 5; ++i) {
            cv::Mat padded(67, 103, CV_8UC3);
            cv::Mat frame = padded(cv::Rect(2, 1, size.width, size.height));
            cv::RNG rng(937 + i);
            rng.fill(frame, cv::RNG::UNIFORM, 0, 256);
            originals.push_back(frame.clone());
            const FrameTime time{base.steady + std::chrono::microseconds(ticks[i]), base.unix_us + ticks[i]};
            if (raw)
                need(recorder.write_frame(frame, time, settings), recorder.error());
            else {
                std::vector<unsigned char> bytes;
                cv::imencode(".jpg", frame, bytes, {cv::IMWRITE_JPEG_QUALITY, 91});
                cv::Mat packet(1, static_cast<int>(bytes.size()), CV_8UC1, bytes.data());
                need(recorder.write_jpeg(packet, time, settings), recorder.error());
            }
        }
        need(recorder.stop(), recorder.error());
        const auto original_box = text(session / "blackbox.jsonl");
        const auto before = Recorder::inspect_session(session, false);
        need(before.video_valid && before.recovered_frames == 5, before.summary);
        if (raw) {
            int count = 0;
            for (int seg = 0; seg < 2; ++seg) {
                cv::VideoCapture cap((session / ("video-" + std::to_string(seg) + ".mkv")).u8string(),
                                     cv::CAP_FFMPEG);
                need(cap.isOpened(), "Raw stage cannot be decoded");
                cv::Mat frame;
                while (cap.read(frame)) {
                    need(cv::norm(frame, originals[static_cast<size_t>(count)], cv::NORM_INF) == 0,
                         "Raw BGR staging changed pixels/stride/orientation");
                    ++count;
                }
            }
            need(count == 5, "Raw staging frame count");
        }
        int pulses = 0;
        const auto archived = lossless_archive_session(session, ffmpeg, {}, [&](const auto &) { ++pulses; });
        need(archived.success && archived.frames_verified == 5, archived.error);
        need(pulses > 0, "No progress pulses");
        need(!fs::exists(session / "archive-pending.marker"), "Verified session stayed pending");
        need(text(session / "blackbox.jsonl") == original_box, "Finalization changed original metadata");
        const auto restored = restore_session({session, root / L"restored", ffmpeg, false});
        need(restored.verified && restored.frames == 5, restored.error);
        if (raw) {
            for (int i = 0; i < 5; ++i) {
                const int seg = i < 3 ? 0 : 1, local = i < 3 ? i : i - 3;
                std::ostringstream name;
                name << "frame-" << std::setfill('0') << std::setw(9) << local << ".png";
                const auto frame =
                    cv::imread((root / L"restored" / "frames" / ("video-" + std::to_string(seg)) / name.str())
                                   .u8string());
                need(cv::norm(frame, originals[static_cast<size_t>(i)], cv::NORM_INF) == 0,
                     "Restored PNG differs from original camera BGR pixels");
            }
        }
        // 재실행은 기존 결과를 다시 검증하되 원본이 같은 검증 완료 MP4를 불필요하게 재인코딩하지 않아야 한다.
        const auto archive_time = fs::last_write_time(session / "video-0.lossless.mp4");
        const auto resumed = lossless_archive_session(session, ffmpeg);
        need(resumed.success && resumed.frames_verified == 5, resumed.error);
        need(fs::last_write_time(session / "video-0.lossless.mp4") == archive_time,
             "Resumption unnecessarily reencoded verified source");
        // 이미 다른 작업이 잠금을 잡은 경우 상태 문서도 변경하지 않아야 한다.
        const auto manifest = text(session / "lossless-archive.json");
        const HANDLE lock = CreateFileW((session / "archive.lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        need(lock != INVALID_HANDLE_VALUE, "Test lock");
        const auto blocked = lossless_archive_session(session, ffmpeg);
        CloseHandle(lock);
        need(!blocked.success && text(session / "lossless-archive.json") == manifest,
             "Concurrent archive changed manifest");
        const auto cancelled = lossless_archive_session(session, ffmpeg, [] { return true; });
        need(cancelled.cancelled && !cancelled.success && text(session / "blackbox.jsonl") == original_box,
             "Cancellation damaged source");
        need(lossless_archive_session(session, ffmpeg).success, "Resume after cancellation");
        // 60초짜리 자식 작업을 실제로 띄운 뒤 빠르게 취소해 소유 프로세스 정리와 응답 시간을 확인한다.
        const auto now = std::chrono::steady_clock::now();
        const auto killed =
            run_ffmpeg(ffmpeg,
                       {L"-hide_banner", L"-v", L"error", L"-re", L"-f", L"lavfi", L"-i",
                        L"color=size=16x16:rate=30", L"-t", L"60", L"-f", L"null", L"NUL"},
                       root / "cancel-child.log", [&] {
                           return std::chrono::steady_clock::now() - now > std::chrono::milliseconds(150);
                       });
        need(killed.cancelled && std::chrono::steady_clock::now() - now < std::chrono::seconds(5),
             "Owned FFmpeg process did not promptly cancel");
        // 정상 종료 표시가 없거나 수집 원본이 잘린 복사본은 완성된 무손실 보관본으로 승인하면 안 된다.
        fs::path corrupt = root / "corrupt-copy";
        fs::copy(session, corrupt, fs::copy_options::recursive);
        std::ofstream marker(corrupt / "incomplete.marker");
        marker << "test incomplete";
        marker.close();
        need(!lossless_archive_session(corrupt, ffmpeg).success,
             "Incomplete capture was finalized as complete");
        fs::remove(corrupt / "incomplete.marker");
        fs::resize_file(corrupt / "video-0.mkv", fs::file_size(corrupt / "video-0.mkv") / 2);
        const auto rejected = lossless_archive_session(corrupt, ffmpeg);
        need(!rejected.success, "Truncated capture was accepted as verified lossless");
        // JPEG 원문을 기대하는 무손실 경로에 BGR을 넣었을 때 몰래 손실 JPEG로 바꾸는 우회 경로를 막는다.
        AppConfig guarded = config;
        guarded.input_format = "MJPG";
        guarded.save_dir = (root / "guard").u8string();
        Recorder guard;
        need(guard.start(guarded, size, "test", profile_ranges, settings), guard.error());
        need(!guard.write_frame(originals[0], FrameTime::now(), settings) && guard.frames_written() == 0,
             "Lossless MJPG path silently JPEG encoded decoded BGR");
        // 녹화 중 95%/할당량 정책 중지는 두 프레임과 이벤트를 정상 종료 상태로 남겨야 한다.
        // 가상 여유 공간 복원 후 보관/PNG 복원까지 성공하는지 확인하여 영구 미완료 표시 회귀를 잡는다.
        if (raw) for (const auto* policy : {"usage95", "quota"}) {
            Recorder::StorageSpace space{1000000000000ULL,1000000000000ULL,1000000000000ULL};
            Recorder limited([&](const fs::path&,Recorder::StorageSpace& result){result=space;return true;});
            AppConfig constrained=config;constrained.input_format="RGB24";
            constrained.save_dir=(root/policy).u8string();
            need(limited.start(constrained,size,"test",profile_ranges,settings),limited.error());
            const auto at=FrameTime::now();
            need(limited.add_event("capacity-stop","event must finalize on policy stop",30,at),"Capacity event");
            for(int i=0;i<2;++i)need(limited.write_frame(originals[static_cast<size_t>(i)],
                {at.steady+std::chrono::microseconds(i*33333),at.unix_us+i*33333},settings),limited.error());
            const auto directory=limited.session_directory();
            if(std::string(policy)=="usage95")space.free=space.available=50000000000ULL;
            else space.available=64ULL*1024*1024;
            need(!limited.check_storage(true)&&!limited.is_recording(),"Capacity policy did not stop capture");
            need(!limited.error().empty()&&limited.stop()&&limited.stop(),"Clean policy stop did not stay idempotently successful");
            need(limited.frames_written()==2&&!fs::exists(directory/"incomplete.marker")&&
                 fs::exists(directory/"archive-pending.marker"),"Policy stop lost frames or left false incomplete state");
            const auto inspected=Recorder::inspect_session(directory,false);
            need(inspected.video_valid&&!inspected.incomplete&&inspected.recovered_frames==2,inspected.summary);
            // Restore simulated capacity without filling any real disk; finalization uses this test volume.
            space.free=space.available=space.total;
            const auto finalized=lossless_archive_session(directory,ffmpeg);
            need(finalized.success&&finalized.frames_verified==2,finalized.error);
            const auto recovered=restore_session({directory,root/(std::string(policy)+"-restored"),ffmpeg,false});
            need(recovered.verified&&recovered.frames==2,recovered.error);
            need(!fs::exists(directory/"archive-pending.marker"),"Completed policy-stop archive stayed pending");
        }
        std::cout << "PASS " << (raw ? "raw" : "mjpg")
                  << ": exact staging+H264+PNG, timing, events, resume, exclusive lock, cancel, "
                     "corrupt-source rejection\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
