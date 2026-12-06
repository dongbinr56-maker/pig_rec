// 완료된 H.264 보관본에서 프레임을 내보낸다. 구형 무손실은 압축 전 기준 픽셀과 비교한다.
// 손실 세션은 최초 검증 때 보존한 '압축 후 디코딩 픽셀'과 비교하며 원래 픽셀 복원으로 표시하지 않는다.
// recovery의 손상 원본 점검과 구분되며, 기준 해시가 없으면 보관본에서 기준을 새로 만들어 성공시키지 않는다.
// PNG 파일 자체의 압축 바이트가 아니라 다시 읽은 BGR 픽셀이 기준과 같은지 검사한다.
// 출력은 새 폴더에만 기록하고 성공 전까지 미완료 표시를 유지한다. 원본 메타데이터도 함께 보존한다.

#include "restore.h"
#include "direct_verify.h"
#include "ffmpeg_process.h"
#include "json_record.h"
#include <windows.h>
#include <bcrypt.h>
#include <opencv2/imgcodecs.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace {
namespace fs=std::filesystem;
using pigrec_json::JsonRecord;
std::string json_quote(const std::string& text){return pigrec_json::quoted(text);}
struct Cancelled : std::runtime_error { Cancelled():std::runtime_error("Restoration cancelled; originals are unchanged"){} };
// 보관 변환과 같은 잠금 파일을 사용하여 같은 세션을 변환 중에 복원하지 못하게 한다.
struct SessionLock {
    HANDLE handle=INVALID_HANDLE_VALUE;
    explicit SessionLock(const fs::path& session){handle=CreateFileW((session/L"archive.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);if(handle==INVALID_HANDLE_VALUE)throw std::runtime_error("Cannot acquire session lock; another archive/restore operation may be active");}
    ~SessionLock(){if(handle!=INVALID_HANDLE_VALUE)CloseHandle(handle);}
};
void check_cancel(const std::function<bool()>& callback) { if(callback&&callback())throw Cancelled(); }
void demand(bool condition,const std::string& error) { if(!condition)throw std::runtime_error(error); }
std::string trim(std::string s) {
    const auto first=s.find_first_not_of(" \t\r\n");if(first==std::string::npos)return {};
    return s.substr(first,s.find_last_not_of(" \t\r\n")-first+1);
}
std::int64_t integer(const std::string& raw) {
    const auto text=trim(raw);std::int64_t n=0;
    const auto result=std::from_chars(text.data(),text.data()+text.size(),n);
    demand(!text.empty()&&result.ec==std::errc{}&&result.ptr==text.data()+text.size(),"Invalid integer in reference frame hash");return n;
}
std::string digest_text(std::string value) {
    demand(value.size()==64,"Missing or invalid SHA256 reference");
    for(auto& c:value){if(c>='A'&&c<='F')c=static_cast<char>(c-'A'+'a');demand((c>='0'&&c<='9')||(c>='a'&&c<='f'),"Invalid SHA256 reference");}return value;
}
class Sha256 {
    BCRYPT_ALG_HANDLE algorithm_=nullptr;
    BCRYPT_HASH_HANDLE hash_=nullptr;
    std::vector<unsigned char> object_;
    static void ok(NTSTATUS status){demand(status>=0,"Windows SHA256 operation failed");}
public:
    Sha256(){
        try{ok(BCryptOpenAlgorithmProvider(&algorithm_,BCRYPT_SHA256_ALGORITHM,nullptr,0));DWORD size=0,received=0;
            ok(BCryptGetProperty(algorithm_,BCRYPT_OBJECT_LENGTH,reinterpret_cast<PUCHAR>(&size),sizeof(size),&received,0));object_.resize(size);
            ok(BCryptCreateHash(algorithm_,&hash_,object_.data(),size,nullptr,0,0));
        }catch(...){if(hash_)BCryptDestroyHash(hash_);if(algorithm_)BCryptCloseAlgorithmProvider(algorithm_,0);throw;}
    }
    ~Sha256(){if(hash_)BCryptDestroyHash(hash_);if(algorithm_)BCryptCloseAlgorithmProvider(algorithm_,0);}
    Sha256(const Sha256&)=delete;Sha256& operator=(const Sha256&)=delete;
    void update(const void* data,std::size_t size){auto p=static_cast<const unsigned char*>(data);while(size){const auto count=static_cast<ULONG>(std::min<std::size_t>(size,std::numeric_limits<ULONG>::max()));ok(BCryptHashData(hash_,const_cast<PUCHAR>(p),count,0));p+=count;size-=count;}}
    std::string finish(){std::array<unsigned char,32> bytes{};ok(BCryptFinishHash(hash_,bytes.data(),static_cast<ULONG>(bytes.size()),0));static constexpr char hex[]="0123456789abcdef";std::string out;for(auto b:bytes){out+=hex[b>>4];out+=hex[b&15];}return out;}
};
std::string read_small(const fs::path& path){demand(fs::file_size(path)<=1024*1024,"Metadata record is too large");std::ifstream in(path,std::ios::binary);demand(static_cast<bool>(in),"Missing metadata: "+path.filename().u8string());return std::string((std::istreambuf_iterator<char>(in)),{});}
// 메타데이터의 파일명은 세션 내부 일반 파일로 제한한다. 절대 경로/상위 폴더 이동을 허용하지 않는다.
fs::path inside(const fs::path& root,const std::string& name){
    const auto relative=fs::u8path(name);demand(!name.empty()&&!relative.has_root_path(),"Metadata file name must stay inside the session");
    auto path=root;
    for(const auto& part:relative){
        const auto text=part.u8string();demand(!text.empty()&&text!="."&&text!=".."&&text.find(':')==std::string::npos,"Invalid metadata path component");
        path/=part;const auto attributes=GetFileAttributesW(path.c_str());
        demand(attributes!=INVALID_FILE_ATTRIBUTES&&!(attributes&FILE_ATTRIBUTE_REPARSE_POINT),"Session metadata is missing or passes through a reparse point");
    }
    demand(fs::is_regular_file(path),"Required session file is missing: "+name);return path;
}
bool child_of(const fs::path& parent,const fs::path& path){auto a=parent.begin(),b=path.begin();for(;a!=parent.end();++a,++b){if(b==path.end()||CompareStringOrdinal(a->c_str(),-1,b->c_str(),-1,TRUE)!=CSTR_EQUAL)return false;}return true;}
// 복원 목적지의 볼륨 사용률과 사용자 할당량을 확인한다. 원본이 있는 볼륨과 다를 수 있다.
void storage_guard(const RestoreOptions& options,const fs::path& output,std::uint64_t reserve){
    std::uint64_t total=0,free=0,available=0;
    if(options.storage_query)demand(options.storage_query(output,total,free,available),"Cannot inspect restoration output storage");
    else{ULARGE_INTEGER a{},t{},f{};demand(GetDiskFreeSpaceExW(output.c_str(),&a,&t,&f)!=FALSE,"Cannot inspect restoration output storage");total=t.QuadPart;free=f.QuadPart;available=a.QuadPart;}
    demand(total>0&&free<=total,"Restoration output volume reports invalid capacity");
    demand(static_cast<long double>(free)>static_cast<long double>(total)*.05L,"Restoration stopped because destination volume is at least 95% full");
    demand(available>reserve,"Restoration stopped to preserve free space for pending output and finalization");
}
// 원본 JSONL을 재작성하지 않고 복사하여 UTC/촬영 옵션/이벤트 정보를 그대로 남긴다.
// 큰 파일도 조각 단위로 취소와 저장 공간을 확인한다.
void copy_metadata(const fs::path& from,const fs::path& to,const std::function<bool()>& cancel,const std::function<void()>& pulse){
    std::ifstream in(from,std::ios::binary);std::ofstream out(to,std::ios::binary);demand(in&&out,"Cannot copy session metadata");std::array<char,65536> buffer{};
    while(in){check_cancel(cancel);if(pulse)pulse();in.read(buffer.data(),buffer.size());out.write(buffer.data(),in.gcount());demand(static_cast<bool>(out),"Metadata output write failed");}
    demand(in.eof(),"Metadata input read failed");out.close();demand(static_cast<bool>(out),"Metadata output finalization failed");
}
std::string file_digest(const fs::path& path,const std::function<bool()>& cancel){std::ifstream in(path,std::ios::binary);demand(static_cast<bool>(in),"Cannot read original metadata for SHA256 verification");Sha256 hash;std::array<char,65536> bytes{};while(in){check_cancel(cancel);in.read(bytes.data(),bytes.size());hash.update(bytes.data(),static_cast<std::size_t>(in.gcount()));}demand(in.eof(),"Original metadata hash read failed");return hash.finish();}
struct HashFrame {std::int64_t pts=0,size=0;std::string hash;};
// SHA256, packed BGR 바이트 수, 해상도, 마이크로초 시간축을 엄격히 확인한다.
// PTS 순서가 바뀌거나 기준 행 수가 맞지 않으면 복원 성공으로 처리하지 않는다.
class HashRows {
    std::ifstream input_;
    bool hash_=false,timebase_=false,raw_=false,dimensions_=false,started_=false;
    std::int64_t previous_=-1;
    int width_,height_;
public:
    HashRows(const fs::path& file,int width,int height):input_(file,std::ios::binary),width_(width),height_(height){demand(static_cast<bool>(input_),"Independent reference/decoded hash file is missing: "+file.filename().u8string());}
    bool next(HashFrame& frame){
        std::string line;
        while(std::getline(input_,line)){
            demand(line.size()<8192,"Oversize frame hash record");line=trim(line);if(line.empty())continue;
            if(line[0]=='#'){
                const auto header=[&](const std::string& prefix){return line.rfind(prefix,0)==0;};
                if(header("#hash:")){demand(!started_&&trim(line.substr(6))=="SHA256","Reference hash must be SHA256");hash_=true;}
                if(header("#tb 0:")){demand(!started_&&trim(line.substr(6))=="1/1000000","Reference timestamps must use exact microseconds");timebase_=true;}
                if(header("#codec_id 0:")){demand(!started_&&trim(line.substr(12))=="rawvideo","Reference hash must describe raw pixel bytes");raw_=true;}
                if(header("#dimensions 0:")){demand(!started_&&trim(line.substr(14))==std::to_string(width_)+"x"+std::to_string(height_),"Reference dimensions disagree with the archive manifest");dimensions_=true;}
                continue;
            }
            demand(hash_&&timebase_&&raw_&&dimensions_,"Missing required reference hash headers");started_=true;
            std::vector<std::string> fields;std::istringstream row(line);std::string field;while(std::getline(row,field,','))fields.push_back(trim(field));
            demand(fields.size()==6,"Invalid frame hash column count");
            demand(integer(fields[0])==0,"Unexpected stream in frame hash");integer(fields[1]);
            frame.pts=integer(fields[2]);demand(frame.pts>=0&&frame.pts>previous_,"Frame hash timestamps are out of order");previous_=frame.pts;
            demand(integer(fields[3])>=0,"Negative reference frame duration");frame.size=integer(fields[4]);
            demand(frame.size==static_cast<std::int64_t>(width_)*height_*3,"Reference bytes are not packed BGR24");frame.hash=digest_text(fields[5]);return true;
        }
        demand(input_.eof(),"Cannot read frame hash sidecar");demand(hash_&&timebase_&&raw_&&dimensions_,"Incomplete frame hash headers");return false;
    }
};
struct SourceRows {
    std::int64_t first=0,count=0;
    std::unique_ptr<Sha256> hash=std::make_unique<Sha256>();
    std::string digest;
};
struct Segment {
    fs::path manifest,archive,reference,frames;
    std::string source,archive_name;
    int width=0,height=0;
    std::int64_t count=0;
    std::string declared_log_hash;
};
// 한글 경로는 파일 스트림으로 읽고 imdecode로 해석한다. 압축 PNG 바이트 대신 BGR 픽셀을 해시한다.
std::string png_hash(const fs::path& path,int width,int height){
    std::ifstream input(path,std::ios::binary);demand(static_cast<bool>(input),"Expected restored PNG is missing");
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(input)),{});demand(input.eof()||!input.fail(),"Cannot read restored PNG");
    const auto image=cv::imdecode(bytes,cv::IMREAD_COLOR|cv::IMREAD_IGNORE_ORIENTATION);
    demand(!image.empty()&&image.type()==CV_8UC3&&image.cols==width&&image.rows==height,"Restored PNG dimensions or pixel format differ");
    Sha256 hash;if(image.isContinuous())hash.update(image.data,image.total()*3);else for(int y=0;y<image.rows;++y)hash.update(image.ptr(y),static_cast<std::size_t>(width)*3);return hash.finish();
}
fs::path adjacent_ffmpeg(){std::wstring module(32768,L'\0');const DWORD size=GetModuleFileNameW(nullptr,module.data(),static_cast<DWORD>(module.size()));demand(size&&size<module.size(),"Cannot locate the executable directory");module.resize(size);return fs::path(module).parent_path()/L"ffmpeg.exe";}

// 직접 저장에는 촬영 당시 원본 픽셀 기준 해시가 없다. 현재 MKV/기존 MP4의 디코딩/PTS/로그를 확인하고
// 그 디코딩 픽셀과 출력 PNG의 일치만 검사한다. 기존 무손실 복원 계약을 흉내 내지 않는다.
RestoreReport restore_direct(const RestoreOptions& options,const std::function<bool()>& cancelled,
                             const std::function<void(std::int64_t)>& progress) {
    RestoreReport result; result.pixel_lossless=false; bool created=false; fs::path output;
    try {
        check_cancel(cancelled);const auto session=fs::canonical(options.session);
        const auto requested=fs::absolute(options.output);const auto attributes=GetFileAttributesW(requested.c_str());
        demand(attributes==INVALID_FILE_ATTRIBUTES||!(attributes&FILE_ATTRIBUTE_REPARSE_POINT),"Restoration output cannot be a reparse point");
        output=fs::weakly_canonical(requested);demand(!child_of(session,output),"Restoration output must be outside the source session");
        if(fs::exists(output))demand(fs::is_directory(output)&&fs::is_empty(output),"Restoration output must be an empty directory");
        const auto ffmpeg=options.ffmpeg.empty()?adjacent_ffmpeg():fs::absolute(options.ffmpeg);
        demand(fs::is_regular_file(ffmpeg),"FFmpeg executable is missing");
        // checked의 read_guard가 내보내기가 끝날 때까지 영상/프레임/블랙박스 쓰기와 교체를 차단한다.
        const auto checked=verify_direct_recording(session,ffmpeg,false,cancelled);
        if(checked.cancelled)throw Cancelled();demand(checked.success,"Direct recording verification failed: "+checked.error);
        const auto state=read_direct_recording_result(session);
        fs::create_directories(output);created=true;result.report_path=output/"restore-report.json";
        const auto reserve=64ULL*1024*1024+static_cast<std::uint64_t>(state.width)*state.height*9;
        auto next_space=std::chrono::steady_clock::time_point{};
        const auto pulse=[&]{check_cancel(cancelled);const auto now=std::chrono::steady_clock::now();if(now>=next_space){storage_guard(options,output,reserve);next_space=now+std::chrono::milliseconds(250);}};
        pulse();fs::create_directories(output/"metadata");fs::create_directories(output/"verification");
        std::ofstream marker(output/"restore-incomplete.marker",std::ios::binary);marker<<"Direct H264 export has not completed.\n";marker.close();demand(bool(marker),"Cannot write restore incomplete marker");
        for(const auto* name:{"recording-start.json","recording-result.json","blackbox.jsonl"})copy_metadata(inside(session,name),output/"metadata"/name,cancelled,pulse);
        std::ofstream events(output/"events.jsonl",std::ios::binary);std::ifstream log(inside(session,"blackbox.jsonl"),std::ios::binary);std::string line;
        while(std::getline(log,line)){pulse();const JsonRecord row(line);if(row.get("event").rfind("event_",0)==0)events<<line<<'\n';}
        demand(log.eof(),"Cannot read direct event metadata");events.close();demand(bool(events),"Cannot write direct event metadata");
        std::ofstream mapping(output/"frames.jsonl",std::ios::binary);demand(bool(mapping),"Cannot create direct PNG mapping");
        for(const auto& file:state.files){
            pulse();const auto video=inside(session,file.video_file);const auto relative=fs::u8path(file.video_file);
            const auto verification=output/"verification"/relative.parent_path();fs::create_directories(verification);
            const auto decoded_hash=verification/(relative.stem().wstring()+L".decoded-at-export.sha256");
            const auto directory=output/"frames"/relative.parent_path()/relative.stem();if(!options.verify_only)fs::create_directories(directory);
            std::vector<std::wstring> args{L"-hide_banner",L"-nostdin",L"-v",L"error",L"-xerror",L"-y",L"-nostats",L"-err_detect",L"explode",L"-i",video.wstring()};
            if(!options.verify_only){const std::vector<std::wstring> png{L"-map",L"0:v:0",L"-c:v",L"png",L"-pix_fmt",L"rgb24",L"-compression_level",L"3",L"-fps_mode",L"passthrough",L"-enc_time_base",L"1:1000000",L"-start_number",L"0",(directory/L"frame-%09d.png").wstring()};args.insert(args.end(),png.begin(),png.end());}
            const std::vector<std::wstring> hash{L"-map",L"0:v:0",L"-vf",L"format=bgr24",L"-c:v",L"rawvideo",L"-pix_fmt",L"bgr24",L"-fps_mode",L"passthrough",L"-enc_time_base",L"1:1000000",L"-hash",L"SHA256",L"-f",L"framehash",decoded_hash.wstring()};args.insert(args.end(),hash.begin(),hash.end());
            const auto encoded=run_ffmpeg(ffmpeg,args,verification/(relative.stem().wstring()+L".export.log"),cancelled,{},pulse);
            if(encoded.cancelled)throw Cancelled();demand(encoded.exit_code==0&&encoded.error.empty(),"Direct PNG decoding failed: "+encoded.error);
            auto frames_path=video;frames_path.replace_extension(".frames.jsonl");std::ifstream frames(frames_path,std::ios::binary);
            HashRows hashes(decoded_hash,state.width,state.height);HashFrame decoded;
            std::int64_t local=0;
            while(hashes.next(decoded)){
                pulse();demand(std::getline(frames,line).good()||(!line.empty()&&frames.eof()),"Direct frame metadata ended before decoded output");const JsonRecord row(line);
                demand(local<file.frames_encoded&&row.get("event")=="frame"&&row.get("video_file")==file.video_file&&row.integer("frame")==result.frames&&row.integer("file_frame")==local&&row.integer("file_pts_us")==decoded.pts,"Direct PNG/video frame identity or PTS mismatch");
                const auto event_ids=row.raw("event_ids");demand(!event_ids.empty()&&event_ids.front()=='[',"Direct frame event membership is missing");
                std::ostringstream name;name<<"frame-"<<std::setw(9)<<std::setfill('0')<<local<<".png";const auto png=directory/fs::u8path(name.str());
                std::string pixels;if(!options.verify_only){pixels=png_hash(png,state.width,state.height);demand(pixels==decoded.hash,"Exported PNG differs from decoded direct H264 pixels");}
                mapping<<"{\"frame\":"<<result.frames<<",\"file_frame\":"<<local<<",\"source_video_file\":"<<json_quote(file.video_file)<<",\"archive_file\":"<<json_quote(file.video_file)
                    <<",\"png_file\":"<<(options.verify_only?"null":json_quote(fs::relative(png,output).generic_u8string()))<<",\"capture_unix_us\":"<<row.integer("capture_unix_us")
                    <<",\"elapsed_us\":"<<row.integer("elapsed_us")<<",\"file_pts_us\":"<<decoded.pts
                    <<",\"source_file_pts_us\":"<<(row.get("source_file_pts_us").empty()?row.integer("file_pts_us"):row.integer("source_file_pts_us"))
                    <<",\"event_ids\":"<<event_ids
                    <<",\"width\":"<<state.width<<",\"height\":"<<state.height<<",\"decoded_sha256\":"<<json_quote(decoded.hash)<<",\"png_sha256\":"<<(options.verify_only?"null":json_quote(pixels))
                    <<",\"pixel_lossless\":false,\"original_pixels_reconstructed\":false,\"historical_pixel_hash_verified\":false,\"reference_scope\":\"decoded_direct_h264_at_export\",\"verified\":true}\n";
                demand(bool(mapping),"Cannot write direct PNG mapping");++local;++result.frames;if(progress)progress(result.frames);
            }
            demand(local==file.frames_encoded&&!std::getline(frames,line)&&frames.eof(),"Direct frame count differs from decoded PNG output");
            const auto metadata=output/"metadata"/relative.parent_path();fs::create_directories(metadata);
            copy_metadata(frames_path,metadata/frames_path.filename(),cancelled,pulse);
            auto csv=video;csv.replace_filename(video.stem().wstring()+L"_log.csv");copy_metadata(csv,metadata/csv.filename(),cancelled,pulse);
        }
        mapping.close();demand(bool(mapping)&&result.frames==state.frames_encoded,"Direct restoration count or mapping finalization failed");check_cancel(cancelled);result.verified=true;
    }catch(const Cancelled& error){result.cancelled=true;result.error=error.what();}
    catch(const std::exception& error){result.error=error.what();}
    if(created){
        try{
            std::ofstream report(result.report_path,std::ios::binary);report<<std::boolalpha<<"{\"schema_version\":2,\"pipeline\":\"direct_h264\",\"verified\":"<<result.verified<<",\"cancelled\":"<<result.cancelled
                <<",\"verified_frames\":"<<result.frames<<",\"verify_only\":"<<options.verify_only<<",\"pixel_lossless\":false,\"original_pixels_reconstructed\":false,\"historical_pixel_hash_verified\":false,\"originals_modified\":false,\"video_reencoded\":false,\"reference_scope\":\"decoded_direct_h264_at_export\",\"verification_scope\":\"decoded_count_pts_dimensions_frame_logs_and_export_pixels\",\"error\":"<<json_quote(result.error)<<"}\n";
            report.close();demand(bool(report),"Cannot write direct restore report");
            if(result.verified){std::error_code error;fs::remove(output/"restore-incomplete.marker",error);demand(!error,"Cannot remove direct restore incomplete marker");}
        }catch(const std::exception& error){result.verified=false;result.error=error.what();}
    }
    return result;
}
}

// 정상 보관 상태/출력 위치/원본 메타데이터를 먼저 확인한 후 보관본을 디코딩한다.
// 프레임별 기준 해시와 시간/이벤트 대응을 확인하고 마지막 보고서 저장까지 성공해야 verified가 된다.
RestoreReport restore_session(const RestoreOptions& options,const std::function<bool()>& cancelled,const std::function<void(std::int64_t)>& progress){
    try { if(is_direct_h264_session(options.session))return restore_direct(options,cancelled,progress); }
    catch(const std::exception& error){RestoreReport result;result.pixel_lossless=false;result.error=error.what();return result;}
    RestoreReport result;bool created=false;fs::path output;std::unique_ptr<SessionLock> session_lock;
    try{
        check_cancel(cancelled);const auto session=fs::canonical(options.session);demand(fs::is_directory(session),"Session directory does not exist");
        session_lock=std::make_unique<SessionLock>(session);
        const auto requested_output=fs::absolute(options.output);const auto requested_attributes=GetFileAttributesW(requested_output.c_str());
        demand(requested_attributes==INVALID_FILE_ATTRIBUTES||!(requested_attributes&FILE_ATTRIBUTE_REPARSE_POINT),"Restoration output cannot be a reparse point");
        output=fs::weakly_canonical(requested_output);demand(!child_of(session,output),"Restoration output must be outside the source session");
        if(fs::exists(output)){
            const auto attributes=GetFileAttributesW(output.c_str());
            demand(fs::is_directory(output)&&fs::is_empty(output)&&attributes!=INVALID_FILE_ATTRIBUTES&&!(attributes&FILE_ATTRIBUTE_REPARSE_POINT),"Restoration output must be an empty directory without a reparse point");
        }
        const auto ffmpeg=options.ffmpeg.empty()?adjacent_ffmpeg():fs::absolute(options.ffmpeg);
        demand(fs::is_regular_file(ffmpeg),"Bundled FFmpeg executable is missing");
        fs::create_directories(output);created=true;result.report_path=output/"restore-report.json";
        std::uint64_t reserve=64ULL*1024*1024;auto next_space=std::chrono::steady_clock::time_point{};
        const auto pulse=[&]{const auto now=std::chrono::steady_clock::now();if(now>=next_space){storage_guard(options,output,reserve);next_space=now+std::chrono::milliseconds(250);}};
        pulse();
        fs::create_directories(output/"metadata");fs::create_directories(output/"verification");
        std::ofstream marker(output/"restore-incomplete.marker");marker<<"Verification has not completed. Consult restore-report.json.\n";marker.close();demand(static_cast<bool>(marker),"Cannot create restore marker");
        const bool lossy=fs::exists(session/"h264-archive.json");result.pixel_lossless=!lossy;
        const auto session_manifest=inside(session,lossy?"h264-archive.json":"lossless-archive.json");const auto session_text=read_small(session_manifest);JsonRecord archive_state(session_text);
        demand(archive_state.get("state")=="complete","Archival is incomplete; verified archives are required");
        copy_metadata(session_manifest,output/"metadata"/session_manifest.filename(),cancelled,pulse);
        const auto blackbox=inside(session,"blackbox.jsonl");std::ifstream log(blackbox,std::ios::binary);
        std::ofstream events(output/"events.jsonl",std::ios::binary);demand(log&&events,"Cannot open session event metadata");
        std::map<std::string,SourceRows> sources;std::vector<std::string> order;std::int64_t logged=0,stopped=-1;bool clean=false;std::string last_source,line;
        // 전체 세션 순서와 파일별 프레임 범위를 블랙박스에서 다시 구성한다.
        // 이벤트 레코드는 원문 그대로 복사하고 프레임 메타데이터는 파일별 해시로 교차 확인한다.
        while(std::getline(log,line)){
            check_cancel(cancelled);pulse();JsonRecord record(line);const auto type=record.get("event");
            if(type=="frame"){
                demand(record.integer("frame")==logged,"Session frame sequence is inconsistent");const auto file=record.get("video_file");
                if(file!=last_source){demand(sources.find(file)==sources.end(),"Session revisits a closed segment");order.push_back(file);sources[file].first=logged;last_source=file;}
                auto& source=sources[file];demand(record.integer("file_frame")==source.count,"Source frame sequence is inconsistent");
                source.hash->update(line.data(),line.size());source.hash->update("\n",1);++source.count;++logged;
            }else if(type=="recording_stop"){clean=record.get("clean")=="true";stopped=record.integer("frames");}
            if(type.rfind("event_",0)==0)events<<line<<'\n';
        }
        demand(log.eof()&&events,"Cannot read/write event metadata");events.close();
        demand(clean&&stopped==logged&&logged>0&&!fs::exists(session/"incomplete.marker"),"Source session is incomplete; full restoration cannot be verified");
        for(auto& source:sources)source.second.digest=source.second.hash->finish();
        copy_metadata(blackbox,output/"metadata"/blackbox.filename(),cancelled,pulse);
        if(fs::is_regular_file(session/"recording-start.json"))copy_metadata(session/"recording-start.json",output/"metadata"/"recording-start.json",cancelled,pulse);
        std::map<std::string,Segment> segments;
        for(const auto& file:fs::recursive_directory_iterator(session)){
            check_cancel(cancelled);const auto name=fs::relative(file.path(),session).generic_u8string();const std::string suffix=lossy?".h264.json":".lossless.json";
            if(name.size()<suffix.size()||name.compare(name.size()-suffix.size(),suffix.size(),suffix)!=0)continue;
            if(!lossy&&file.path().parent_path()!=session)continue;
            const auto text=read_small(inside(session,name));JsonRecord manifest(text);
            demand(manifest.integer("schema_version")==1&&manifest.get("state")=="verified"&&manifest.get("reference_pixel_format")=="bgr24"&&manifest.get("time_base")=="1/1000000","Unsupported or unverified segment manifest");
            if(lossy)demand(manifest.get("encoder")=="libx264"&&manifest.get("pixel_lossless")=="false"&&manifest.get("reference_scope")=="decoded_lossy_archive","Lossy archive reference scope is invalid");
            else demand(manifest.get("encoder")=="libx264rgb"&&manifest.integer("qp")==0,"Unsupported lossless encoder contract");
            Segment segment;segment.manifest=inside(session,name);segment.source=manifest.get("source_file");segment.archive_name=manifest.get("archive_file");
            demand(sources.find(segment.source)!=sources.end(),"Archive refers to a source absent from the original frame log");
            segment.archive=inside(session,segment.archive_name);segment.reference=inside(session,manifest.get("reference_file"));
            const auto source_path=fs::u8path(segment.source);demand(!source_path.has_root_path()&&(lossy||source_path.filename()==source_path),"Invalid source segment file name");
            segment.frames=inside(session,(source_path.parent_path()/(source_path.stem().u8string()+".frames.jsonl")).generic_u8string());
            if(lossy){
                // 파일 해시로 최초 검증 이후의 변경을 먼저 확인하고 아래에서 디코딩 결과도 다시 검사한다.
                demand(file_digest(segment.archive,cancelled)==digest_text(manifest.get("archive_sha256")),"Lossy archive file integrity failed");
                demand(file_digest(segment.reference,cancelled)==digest_text(manifest.get("reference_sha256")),"Lossy decoded reference integrity failed");
            }
            const auto width=manifest.integer("width"),height=manifest.integer("height");
            demand(width>0&&height>0&&width<=std::numeric_limits<int>::max()&&height<=std::numeric_limits<int>::max()&&width<=std::numeric_limits<std::int64_t>::max()/height/9,"Invalid reference dimensions");
            segment.width=static_cast<int>(width);segment.height=static_cast<int>(height);segment.count=manifest.integer("frame_count");
            demand(segment.count==sources.at(segment.source).count,"Archive frame count differs from the original session");
            segment.declared_log_hash=digest_text(manifest.get("source_frames_jsonl_sha256"));
            demand(segment.declared_log_hash==sources.at(segment.source).digest,"Original blackbox differs from archival metadata");
            demand(file_digest(segment.frames,cancelled)==segment.declared_log_hash,"Per-file frame metadata differs from independent archival/blackbox record");
            demand(segments.emplace(segment.source,std::move(segment)).second,"Duplicate archive for a source segment");
        }
        demand(segments.size()==sources.size(),"A source segment has no verified archive/reference hashes");
        std::ofstream mapping(output/"frames.jsonl",std::ios::binary);demand(static_cast<bool>(mapping),"Cannot create restoration frame manifest");
        // 세션 순서대로 한 분할씩 처리한다. verify_only도 동일한 디코딩 해시/PTS 검증을 거친다.
        for(const auto& source_name:order){
            check_cancel(cancelled);const auto& segment=segments.at(source_name);const auto& source=sources.at(source_name);const auto source_path=fs::u8path(source_name);const auto stem=source_path.stem();
            reserve=64ULL*1024*1024+static_cast<std::uint64_t>(segment.width)*segment.height*9;next_space={};pulse();
            const auto verification=output/"verification"/source_path.parent_path();fs::create_directories(verification);
            const auto decoded_hash=verification/(stem.wstring()+L".decoded.sha256");const auto directory=output/"frames"/source_path.parent_path()/stem;
            if(!options.verify_only)fs::create_directories(directory);
            std::vector<std::wstring> args{L"-hide_banner",L"-nostdin",L"-v",L"error",L"-xerror",L"-y",L"-progress",L"pipe:1",L"-nostats",L"-err_detect",L"explode",L"-i",segment.archive.wstring()};
            if(!options.verify_only){const std::vector<std::wstring> png{L"-map",L"0:v:0",L"-c:v",L"png",L"-pix_fmt",L"rgb24",L"-compression_level",L"3",L"-fps_mode",L"passthrough",L"-enc_time_base",L"1:1000000",L"-start_number",L"0",(directory/L"frame-%09d.png").wstring()};args.insert(args.end(),png.begin(),png.end());}
            const std::vector<std::wstring> hash{L"-map",L"0:v:0",L"-vf",L"format=bgr24",L"-c:v",L"rawvideo",L"-pix_fmt",L"bgr24",L"-fps_mode",L"passthrough",L"-enc_time_base",L"1:1000000",L"-hash",L"SHA256",L"-f",L"framehash",decoded_hash.wstring()};args.insert(args.end(),hash.begin(),hash.end());
            std::string pending;const auto before=result.frames;
            const auto process=run_ffmpeg(ffmpeg,args,verification/(stem.wstring()+L".ffmpeg.log"),cancelled,[&](const unsigned char* data,std::size_t count){
                pending.append(reinterpret_cast<const char*>(data),count);demand(pending.size()<65536,"Unexpected FFmpeg progress output");std::size_t end=0;
                while((end=pending.find('\n'))!=std::string::npos){const auto row=trim(pending.substr(0,end));pending.erase(0,end+1);if(progress&&row.rfind("frame=",0)==0)progress(before+std::min(segment.count,std::max<std::int64_t>(0,integer(row.substr(6)))));}
            },pulse);
            if(process.cancelled)throw Cancelled();demand(process.exit_code==0&&process.error.empty(),process.error.empty()?"Archive decode failed":process.error);
            HashRows reference(segment.reference,segment.width,segment.height),decoded(decoded_hash,segment.width,segment.height);
            std::ifstream records(segment.frames,std::ios::binary);demand(static_cast<bool>(records),"Original per-frame metadata is missing");Sha256 rows_hash;
            for(std::int64_t index=0;index<segment.count;++index){
                check_cancel(cancelled);pulse();HashFrame expected,actual;demand(reference.next(expected)&&decoded.next(actual),"Reference/archive frame count is shorter than the original session");
                demand(std::getline(records,line).good()||(!line.empty()&&records.eof()),"Original per-frame metadata ended early");JsonRecord record(line);
                demand(record.get("event")=="frame"&&record.get("video_file")==source_name&&record.integer("file_frame")==index&&record.integer("frame")==source.first+index,"Restoration frame identity is inconsistent");
                const auto pts=record.integer("file_pts_us");demand(pts==expected.pts&&pts==actual.pts,"Archive/reference timestamp differs from the original microsecond timestamp");
                demand(expected.hash==actual.hash&&expected.size==actual.size,"Restored archive pixels differ from independent reference SHA256");
                const auto event_ids=record.raw("event_ids");demand(!event_ids.empty()&&trim(event_ids).front()=='[',"Original event membership is missing");
                std::ostringstream filename;filename<<"frame-"<<std::setw(9)<<std::setfill('0')<<index<<".png";const auto png=directory/fs::u8path(filename.str());
                std::string png_digest;if(!options.verify_only){png_digest=png_hash(png,segment.width,segment.height);demand(png_digest==expected.hash,"Exported PNG pixels differ from independent reference SHA256");}
                rows_hash.update(line.data(),line.size());rows_hash.update("\n",1);
                mapping<<"{\"frame\":"<<record.integer("frame")<<",\"file_frame\":"<<index<<",\"source_video_file\":"<<json_quote(source_name)<<",\"archive_file\":"<<json_quote(segment.archive_name)
                    <<",\"png_file\":"<<(options.verify_only?"null":json_quote(fs::relative(png,output).generic_u8string()))<<",\"capture_unix_us\":"<<record.integer("capture_unix_us")
                    <<",\"elapsed_us\":"<<record.integer("elapsed_us")<<",\"file_pts_us\":"<<pts<<",\"event_ids\":"<<event_ids
                    <<",\"width\":"<<segment.width<<",\"height\":"<<segment.height<<",\"reference_pixel_format\":\"bgr24\",\"reference_sha256\":"<<json_quote(expected.hash)
                    <<",\"decoded_sha256\":"<<json_quote(actual.hash)<<",\"png_sha256\":"<<(options.verify_only?"null":json_quote(png_digest))<<",\"pixel_lossless\":"<<(lossy?"false":"true")<<",\"reference_scope\":"<<json_quote(lossy?"decoded_lossy_archive":"decoded_capture_pixels")<<",\"verified\":true}\n";
                demand(static_cast<bool>(mapping),"Cannot write restored frame mapping");++result.frames;if(progress)progress(result.frames);
            }
            HashFrame extra;demand(!reference.next(extra)&&!decoded.next(extra),"Unexpected additional reference/archive frames");demand(!std::getline(records,line),"Unexpected additional source metadata frames");demand(records.eof(),"Original frame metadata read failed");
            demand(rows_hash.finish()==source.digest,"Per-file frame metadata differs from the original blackbox");
            for(const auto& item:{segment.manifest,segment.reference,segment.frames}){const auto destination=output/"metadata"/fs::relative(item,session);fs::create_directories(destination.parent_path());copy_metadata(item,destination,cancelled,pulse);}
        }
        mapping.close();demand(static_cast<bool>(mapping),"Cannot finalize restore frame manifest");demand(result.frames==logged,"Restoration did not cover all source frames");check_cancel(cancelled);result.verified=true;
    }catch(const Cancelled& e){result.cancelled=true;result.error=e.what();}
    catch(const std::exception& e){result.error=e.what();}
    catch(...){result.error="Unknown restoration error";}
    // 출력이 일부 생성된 실패/취소도 결과 보고서를 남긴다. 성공이 확정될 때만 미완료 표시를 지운다.
    if(created){
        try{std::ofstream report(result.report_path,std::ios::binary);report<<std::boolalpha<<"{\"schema_version\":1,\"verified\":"<<result.verified<<",\"cancelled\":"<<result.cancelled<<",\"verified_frames\":"<<result.frames
            <<",\"verify_only\":"<<options.verify_only<<",\"reference_pixel_format\":\"bgr24\",\"pixel_lossless\":"<<result.pixel_lossless<<",\"original_pixels_reconstructed\":"<<(result.verified&&result.pixel_lossless)<<",\"reference_scope\":"<<json_quote(result.pixel_lossless?"decoded_capture_pixels":"decoded_lossy_archive")<<",\"originals_modified\":false,\"sensor_or_jpeg_bytes_reconstructed\":false,\"error\":"<<json_quote(result.error)<<"}\n";report.close();demand(static_cast<bool>(report),"Cannot write restoration report");
            if(result.verified){std::error_code ec;fs::remove(output/"restore-incomplete.marker",ec);demand(!ec,"Cannot remove restoration incomplete marker");}
        }catch(const std::exception& e){result.verified=false;result.error=e.what();
            std::ofstream failed(result.report_path,std::ios::binary);failed<<"{\"schema_version\":1,\"verified\":false,\"cancelled\":"<<(result.cancelled?"true":"false")<<",\"verified_frames\":"<<result.frames<<",\"originals_modified\":false,\"error\":"<<json_quote(result.error)<<"}\n";
        }
    }
    return result;
}

// CLI에서는 성공/실패/취소를 종료 코드로 바꾸고 예외가 실행 경계 밖으로 나오지 않게 한다.
int run_restore(const std::filesystem::path& session,const std::filesystem::path& output,const std::filesystem::path& ffmpeg,const std::function<bool()>& cancelled) noexcept{
    try{const auto result=restore_session({session,output,ffmpeg,false},cancelled);if(!result.report_path.empty())std::cout<<"Frame export report: "<<result.report_path.u8string()<<'\n';if(!result.verified)std::cerr<<result.error<<'\n';else std::cout<<(result.pixel_lossless?"Verified lossless restored frames: ":"Verified decoded H.264 frames (compression losses are not reconstructed): ")<<result.frames<<'\n';return result.verified?0:result.cancelled?3:1;}catch(...){return 1;}
}
