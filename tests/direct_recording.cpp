// 직접 H.264의 분할·이벤트·종료 누계를 작은 프레임과 가상 수신 시각으로 검사한다.
#include "recorder.h"
#include "direct_verify.h"
#include "session_summary.h"
#include <opencv2/imgcodecs.hpp>
#include <fstream>
#include <iostream>
#include <stdexcept>
namespace fs=std::filesystem;
using namespace std::chrono;
static void need(bool ok,const std::string& message){if(!ok)throw std::runtime_error(message);}
int wmain(int argc,wchar_t** argv){try{
    need(argc==4,"direct_recording MODE EMPTY_DIRECTORY FFMPEG");
    const std::wstring mode=argv[1];const fs::path root=argv[2];need(fs::is_directory(root)&&fs::is_empty(root),"Empty test directory required");
    AppConfig config;config.realtime_h264=true;config.codec="H264";config.ffmpeg_executable=fs::path(argv[3]).u8string();config.save_dir=root.u8string();config.input_format=mode==L"jpeg"?"MJPG":"RGB24";
    SettingsSnapshot settings;settings.source="direct_fixture";settings.uses_native_controls=true;
    Recorder recorder([](const fs::path&,Recorder::StorageSpace& s){s={1000000000000ULL,1000000000000ULL,1000000000000ULL};return true;});
    const FrameTime start{steady_clock::now(),1800000000000000LL};const auto at=[&](int64_t us){return FrameTime{start.steady+microseconds(us),start.unix_us-us};};
    need(recorder.start(config,{64,48},"fixture",profile_ranges,settings,start),recorder.error());
    std::vector<int64_t> times;constexpr int64_t half=1800000000LL;
    const bool partial_open=mode==L"partial-open",bad_frame=mode==L"bad-frame";
    const bool malformed_loss=mode==L"loss-components"||mode==L"loss-missing"||mode==L"loss-overflow";
    if(mode==L"six_hours")for(int64_t n=0;n<12;++n){times.push_back(n*half);times.push_back((n+1)*half-1);}
    else if(mode==L"empty"){}
    else if(partial_open||bad_frame||malformed_loss)times={0,40000,80000};
    else {times={0,1790000000,1799999999,1800000000,1819999999,1820000000,3599999999,3600000000,3630000000};need(recorder.add_event("boundary","event crosses MP4 files",30,at(1790000000)),"Event registration");}
    cv::Mat pixels(48,64,CV_8UC3,cv::Scalar(30,120,220));std::vector<unsigned char> encoded;cv::imencode(".jpg",pixels,encoded);
    const cv::Mat jpeg(1,static_cast<int>(encoded.size()),CV_8UC1,encoded.data());
    for(const auto time:times){const bool written=mode==L"jpeg"?recorder.write_jpeg(jpeg,at(time),settings):recorder.write_frame(pixels,at(time),settings);need(written,recorder.error());}
    need(recorder.log_event("capture_dropped_v2","{\"dropped_frames_delta\":2,\"queue_overflows_delta\":2,\"invalid_buffers_delta\":0,\"decode_failures_delta\":0,\"copy_failures_delta\":0}"),"Loss log");
    if(malformed_loss){
        const std::string message=mode==L"loss-components"?"{\"dropped_frames_delta\":2,\"queue_overflows_delta\":0,\"invalid_buffers_delta\":2,\"decode_failures_delta\":3,\"copy_failures_delta\":0}":
            mode==L"loss-missing"?"{\"dropped_frames_delta\":1,\"queue_overflows_delta\":1}":
            "{\"dropped_frames_delta\":9223372036854775807,\"queue_overflows_delta\":9223372036854775807,\"invalid_buffers_delta\":0,\"decode_failures_delta\":0,\"copy_failures_delta\":0}";
        need(recorder.log_event("capture_dropped_v2",message),"Malformed diagnostic should remain logged for review");
    }
    need(recorder.log_event("stop_requested","direct fixture stop"),"Stop reason");
    if(partial_open||bad_frame){
        const auto session=recorder.session_directory();
        if(partial_open){
            // 다음 분할의 JSONL 열기만 실패시킨다. 이전 분할의 인코더 stats를 새 파일로 재사용하면 안 된다.
            fs::create_directory(session/L"hour-0001/video-000001.frames.jsonl");
            need(!recorder.write_frame(pixels,at(half),settings),"Metadata open failure was ignored");
        }else need(!recorder.write_frame(cv::Mat(24,32,CV_8UC3),at(120000),settings),"Invalid frame was accepted");
        need(!recorder.stop()&&!recorder.stop(),"Failed session became clean on repeated stop");
        need(fs::exists(session/"incomplete.marker")&&fs::is_regular_file(session/L"hour-0001/video-000000.mp4"),"Failure removed its marker or recorded MP4");
        const auto state=read_direct_recording_result(session);
        need(state.state=="incomplete"&&state.frames_encoded==3&&state.frames_submitted==3&&recorder.frames_encoded()==3,"Failure duplicated or lost previous encoder counts");
        if(partial_open)need(state.files.size()==2&&state.files[1].frames_encoded==0&&state.files[1].frames_submitted==0&&!state.files[1].finalized,"Failed new segment reused previous encoder stats");
        const auto summary=write_session_summary(session);need(summary.success&&!summary.data.collection_complete&&summary.data.recorded_frames==3,summary.error);
        std::cout<<session.u8string()<<'\n';return 0;
    }
    need(recorder.stop()&&recorder.stop(),recorder.error());const auto session=recorder.session_directory();
    need(recorder.frames_encoded()==static_cast<int64_t>(times.size()),"Encoded count mismatch");
    need(!fs::exists(session/"archive-pending.marker")&&!fs::exists(session/"incomplete.marker"),"Unexpected pending marker");
    for(const auto& file:fs::recursive_directory_iterator(session))need(file.path().extension()!=L".mkv","Staging video created");
    const auto state=read_direct_recording_result(session);need(state.state=="finalized"&&state.frames_encoded==static_cast<int64_t>(times.size()),"Quick result count/state");
    need(state.known_capture_dropped_frames==2&&state.known_queue_overflow_frames==2&&state.known_capture_loss_count_complete!=malformed_loss,"Malformed/overflowing loss count was trusted or changed known totals");
    const auto verified=verify_direct_recording(session,argv[3]);need(verified.success&&verified.frames_verified==static_cast<int64_t>(times.size()),verified.error);
    const auto summary=write_session_summary(session);need(summary.success&&summary.data.recorded_frames==static_cast<int64_t>(times.size()),summary.error);
    std::cout<<session.u8string()<<'\n';return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}}
