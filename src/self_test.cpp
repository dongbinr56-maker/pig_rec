// 설치 진단용 합성 영상 시험이다. 실제 카메라, UI, 사용자 녹화 데이터에는 접근하지 않는다.
// 새 직접 H.264 저장·PNG 내보내기와 이전 RGB 무손실 세션 복원을 별도로 확인한다.
// 장비의 실제 FPS나 장시간 안정성 시험은 아니다. 진단 루트는 추가 하위 파일명을 감당할 짧은 경로를 사용한다.

#include "self_test.h"
#include "recorder.h"
#include "h264_archive.h"
#include "lossless_archive.h"
#include "restore.h"
#include "direct_verify.h"
#include <opencv2/imgproc.hpp>
#include <fstream>
#include <iostream>
#include <set>

// 예외를 종료 코드와 JSON 결과로 바꿔 설치 스크립트가 성공/실패를 일관되게 판정하게 한다.
int run_self_test(const std::filesystem::path& directory) noexcept {
    namespace fs = std::filesystem;
    bool ok=false, no_staging=true;
    std::string failure;
    int decoded=0, h264_decoded=0, legacy_decoded=0;
    std::int64_t h264_verified=0, h264_exported=0, legacy_restored=0;
    try {
        if(!directory.is_absolute())throw std::runtime_error("Self-test directory must be absolute");
        fs::create_directories(directory);
        std::wstring executable(32768,L'\0');const auto length=GetModuleFileNameW(nullptr,executable.data(),static_cast<DWORD>(executable.size()));
        if(!length||length>=executable.size())throw std::runtime_error("Cannot locate the application runtime");executable.resize(length);
        const auto ffmpeg=fs::path(executable).parent_path()/"ffmpeg.exe";
        // 모든 자료는 호출자가 지정한 진단 폴더 아래에 생성한다. 두 코덱의 입력/출력도 서로 분리한다.
        const auto capture = [&](const char* name, const char* codec) {
            AppConfig config;config.save_dir=(directory/name).u8string();config.width=64;config.height=48;config.fps=30;config.min_free_gb=0;
            config.codec=codec;config.target_bitrate_mbps=AppConfig::default_target_bitrate_mbps;
            config.realtime_h264=std::string(codec)=="H264";
            SettingsSnapshot settings;settings.source="self_test_fixture";settings.uses_native_controls=true;
            settings.controls.push_back({"gain","Gain",0,0,true,true,false});settings.requested_native.gain=0;
            // 작은 설치 진단에 사용자 촬영 볼륨의 95% 정책을 적용하지 않는다.
            // 일반 녹화와 달리 실제 사용 가능한 바이트만 독립된 진단 예산으로 쓴다.
            Recorder recorder([](const fs::path& path,Recorder::StorageSpace& space){
                std::error_code ec;const auto disk=fs::space(path,ec);if(ec)return false;
                space.total=space.free=space.available=disk.available;return disk.available>64ULL*1024*1024;
            });
            if(!recorder.start(config,{64,48},"self_test_no_camera",profile_ranges,settings))throw std::runtime_error(recorder.error());
            const auto first=FrameTime::now();
            for(const int ms:{0,40,250}) {
                cv::Mat frame(48,64,CV_8UC3,cv::Scalar(20+ms%100,40,60));
                cv::rectangle(frame,{10,10,30,20},{230,230,230},2);
                if(!recorder.write_frame(frame,{first.steady+std::chrono::milliseconds(ms),first.unix_us+ms*1000},settings))throw std::runtime_error(recorder.error());
            }
            if(!recorder.stop())throw std::runtime_error(recorder.error());
            return recorder.session_directory();
        };
        const auto decode = [](const fs::path& session,const wchar_t* extension) {
            int count=0;
            for(const auto& item:fs::recursive_directory_iterator(session))if(item.is_regular_file()&&item.path().extension()==extension) {
                cv::VideoCapture video(item.path().u8string(),cv::CAP_FFMPEG);if(!video.isOpened())throw std::runtime_error("Video backend could not decode the sample");
                cv::Mat frame;while(video.read(frame)){if(frame.size()!=cv::Size(64,48))throw std::runtime_error("Decoded sample dimensions are incorrect");++count;}
            }
            return count;
        };
        const auto inspect = [](const fs::path& session,int count) {
            // 구조를 검사하되 별도의 긴 recovery-report 파일명은 이 진단에 필요하지 않다.
            const auto report=Recorder::inspect_session(session,false);
            if(count!=3||report.recovered_frames!=3||report.logged_frames!=3||report.incomplete||!report.video_valid)
                throw std::runtime_error("Sample log/video consistency failed: "+report.summary);
        };
        const auto h264_session=capture("h264","H264");
        decoded=h264_decoded=decode(h264_session,L".mkv");inspect(h264_session,decoded);
        const auto direct=read_direct_recording_result(h264_session);
        if(direct.state!="finalized"||direct.frames_encoded!=3||direct.frames_submitted!=3||direct.frames_muxed!=3)throw std::runtime_error("Direct H.264 finalization counts differ");
        auto checked=verify_direct_recording(h264_session,ffmpeg);
        if(!checked.success||checked.frames_verified!=3)throw std::runtime_error("Direct H.264 self-test failed: "+checked.error);
        h264_verified=checked.frames_verified;
        // 다음 PNG 내보내기가 같은 세션의 읽기 잠금을 새로 취득한다.
        checked.read_guard.reset();
        if(h264_decoded!=3)throw std::runtime_error("H.264 decoded sample count is incorrect");
        // MKV는 이제 최종 영상이다. 확장자만 보고 임시 원본이라고 판단하지 않는다.
        std::set<fs::path> final_videos;
        for(const auto& file:direct.files)final_videos.insert((h264_session/fs::u8path(file.video_file)).lexically_normal());
        no_staging=direct.container=="matroska"&&!fs::exists(h264_session/"archive-pending.marker");
        for(const auto& item:fs::recursive_directory_iterator(h264_session))
            if(item.is_regular_file()&&(item.path().extension()==L".mkv"||item.path().extension()==L".mp4")&&
               !final_videos.count(item.path().lexically_normal()))no_staging=false;
        if(!no_staging)throw std::runtime_error("Direct H.264 created a staging video");
        const auto exported=restore_session({h264_session,directory/"decoded",ffmpeg,false});
        h264_exported=exported.frames;
        if(!exported.verified||exported.pixel_lossless||h264_exported!=3)throw std::runtime_error("H.264 decoded-frame export self-test failed: "+exported.error);

        // 기존 무손실 세션은 새 기본 코덱에 의존하지 않고 명시적으로 만들어 호환성을 확인한다.
        const auto legacy_session=capture("legacy","H264_LOSSLESS");
        legacy_decoded=decode(legacy_session,L".mkv");inspect(legacy_session,legacy_decoded);
        const auto legacy_archive=lossless_archive_session(legacy_session,ffmpeg);
        if(!legacy_archive.success||legacy_archive.frames_verified!=3)throw std::runtime_error("Legacy lossless H.264 self-test failed: "+legacy_archive.error);
        const auto legacy=restore_session({legacy_session,directory/"legacy-png",ffmpeg,false});
        legacy_restored=legacy.frames;
        if(!legacy.verified||!legacy.pixel_lossless||legacy_restored!=3)throw std::runtime_error("Legacy lossless restoration self-test failed: "+legacy.error);
        ok=true;
    }catch(const std::exception& e){failure=e.what();}catch(...){failure="Unknown self-test failure";}
    try {
        std::ofstream report(directory/"self-test.json",std::ios::binary|std::ios::trunc);
        report<<"{\"ok\":"<<(ok?"true":"false")<<",\"schema_version\":4,\"recording_codec\":\"H264\",\"recording_pipeline\":\"direct_h264\",\"container\":\"matroska\",\"target_bitrate_mbps\":"<<AppConfig::default_target_bitrate_mbps
            <<",\"pixel_lossless\":false,\"decoded_frames\":"<<decoded<<",\"h264_verified_frames\":"<<h264_verified<<",\"h264_decoded_frames\":"<<h264_decoded
            <<",\"h264_exported_frames\":"<<h264_exported<<",\"h264_no_staging_video\":"<<(no_staging?"true":"false")<<",\"post_stop_reencode\":false,\"legacy_decoded_frames\":"<<legacy_decoded
            <<",\"legacy_lossless_verified_frames\":"<<legacy_restored<<",\"lossless_verified_frames\":"<<legacy_restored<<",\"error\":\"";
        for(const unsigned char ch:failure){if(ch=='"'||ch=='\\')report<<'\\'<<ch;else if(ch>=32)report<<ch;else report<<' ';}
        report<<"\"}\n";report.flush();if(!report)ok=false;
    }catch(...){ok=false;}
    if(!failure.empty())std::cerr<<failure<<'\n';
    return ok?0:1;
}
