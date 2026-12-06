// 수집 세션의 상태와 영상/CSV/JSONL 기록을 관리하는 구현이다.
// 호출자는 녹화 작업 스레드 하나로 접근을 직렬화한다. 카메라 열기와 UI 조작은 이 모듈의 책임이 아니다.
// 프레임 기록 성공은 인코더 파이프(기존 경로는 MKV)와 로그에 전달됐다는 뜻이며, 정전 내구성을 뜻하지 않는다.
// 새 H264 경로는 촬영 중 최종 MKV를 쓰고 마감 시 출력 프레임 수를 확인한다. 전체 디코딩 검사는 별도 요청이다.
// 이전 세션/회귀 도구의 staging 경로는 MKV 수집과 후처리 계약을 그대로 유지한다.

#include "recorder.h"
#include "json_record.h"
#include <opencv2/imgproc.hpp>
#include <opencv2/imgcodecs.hpp>
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace fs = std::filesystem;
using namespace std::chrono;
namespace {
struct MeasureElapsed {
    double& total;
    steady_clock::time_point begin = steady_clock::now();
    ~MeasureElapsed() { total += duration<double, std::milli>(steady_clock::now() - begin).count(); }
};
void add_capture_count(int64_t& total,int64_t value) {
    if(value<0||total<0||total>(std::numeric_limits<int64_t>::max)()-value)
        throw std::runtime_error("Invalid or overflowing capture loss count");
    total+=value;
}
std::string json_string(const std::string& text) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        if (c < 0x20) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += static_cast<char>(c);
    }
    return out + '"';
}
std::string nullable(const std::optional<long>& v) { return v ? std::to_string(*v) : "null"; }
const char* nullable(const std::optional<bool>& v) { return !v ? "null" : (*v ? "true" : "false"); }
std::ostringstream json_stream() {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << std::boolalpha << std::setprecision(12);
    return os;
}
// 설정 요청/관측/적용 결과를 구분해 직렬화한다. 미지원·미조회 네이티브 값은 임의 기본값으로 채우지 않는다.
// 비동기 조회 결과는 여러 프레임에 재사용될 수 있으며 센서의 프레임별 하드웨어 메타데이터가 아니다.
void write_settings(std::ostream& os, const SettingsSnapshot& s) {
    const auto& r = s.requested;
    const auto& o = s.observed;
    const auto& a = s.set_ok;
    const auto& n = s.requested_native;
    os << std::boolalpha << "{\"requested\":{\"exposure\":" << (s.uses_native_controls ? nullable(n.exposure) : std::to_string(r.exposure))
       << ",\"gain\":" << (s.uses_native_controls ? nullable(n.gain) : std::to_string(r.gain))
       << ",\"white_balance\":" << (s.uses_native_controls ? nullable(n.white_balance) : std::to_string(r.white_balance))
       << ",\"auto_exposure\":" << (s.uses_native_controls ? nullable(n.auto_exposure) : (r.auto_exposure ? "true" : "false"))
       << ",\"auto_wb\":" << (s.uses_native_controls ? nullable(n.auto_wb) : (r.auto_wb ? "true" : "false"))
       << ",\"auto_focus\":" << (s.uses_native_controls ? nullable(n.auto_focus) : (r.auto_focus ? "true" : "false"))
       << "},\"observed\":{\"exposure\":" << nullable(o.exposure) << ",\"gain\":" << nullable(o.gain)
       << ",\"white_balance\":" << nullable(o.white_balance) << ",\"focus\":" << nullable(o.focus)
       << ",\"auto_exposure\":" << nullable(o.auto_exposure) << ",\"auto_wb\":" << nullable(o.auto_wb)
       << ",\"auto_focus\":" << nullable(o.auto_focus)
       << "},\"set_ok\":{\"exposure\":" << nullable(a.exposure) << ",\"gain\":" << nullable(a.gain)
       << ",\"white_balance\":" << nullable(a.white_balance) << ",\"focus\":" << nullable(a.focus)
       << "},\"source\":" << json_string(s.source)
       << ",\"observation_policy\":" << json_string(s.observation_policy)
       << ",\"observation_error\":" << json_string(s.observation_error)
       << ",\"poll_begin_unix_us\":" << (s.poll_begin_unix_us ? std::to_string(s.poll_begin_unix_us) : "null")
       << ",\"poll_end_unix_us\":" << (s.poll_end_unix_us ? std::to_string(s.poll_end_unix_us) : "null")
       << ",\"hardware_per_frame_telemetry\":false,\"controls\":[";
    bool comma = false;
    for (const auto& c : s.controls) {
        if (comma) os << ',';
        comma = true;
        os << "{\"key\":" << json_string(c.key) << ",\"name\":" << json_string(c.name)
           << ",\"requested\":" << nullable(c.requested) << ",\"observed\":" << nullable(c.observed)
           << ",\"set_ok\":" << nullable(c.set_ok) << ",\"manual_supported\":" << c.manual_supported
           << ",\"observed_auto\":" << nullable(c.observed_auto) << '}';
    }
    os << "]}";
}
// 같은 시각의 중복 시작도 기존 세션을 덮어쓰지 않도록 새 폴더 생성을 원자적으로 시도한다.
fs::path new_session(const fs::path& root, int64_t unix_us) {
    fs::create_directories(root);
    const auto prefix = "recording-" + std::to_string(unix_us);
    for (int64_t suffix = 0; ; ++suffix) {
        const auto path = root / (suffix ? prefix + "-" + std::to_string(suffix) : prefix);
        std::error_code ec;
        if (fs::create_directory(path, ec)) return path;
        if (ec && ec != std::errc::file_exists) throw fs::filesystem_error("create session", path, ec);
    }
}
void open_log(std::ofstream& os, const fs::path& path) {
    os.clear();
    os.imbue(std::locale::classic());
    os.open(path, std::ios::binary | std::ios::out);
    if (!os) throw std::runtime_error("Cannot open " + path.u8string());
}
int64_t elapsed_us(steady_clock::time_point a, steady_clock::time_point b) {
    return duration_cast<microseconds>(a - b).count();
}
constexpr int64_t half_hour_us = 1800LL * 1000000;
std::string hourly_stem(int64_t bucket) {
    auto name = json_stream();
    name << "hour-" << std::setfill('0') << std::setw(4) << bucket / 2 + 1
         << "/video-" << std::setw(6) << bucket;
    return name.str();
}
}
// UTC는 외부 기록 대조용, steady_clock은 경과시간·PTS·이벤트 포함 판정용으로 함께 채집한다.
FrameTime FrameTime::now() {
    return {steady_clock::now(), duration_cast<microseconds>(system_clock::now().time_since_epoch()).count()};
}
Recorder::~Recorder() { stop(); }
Recorder::Recorder(StorageQuery storage_query) : storage_query_(std::move(storage_query)) {
    if (!storage_query_) storage_query_ = [](const fs::path& path, StorageSpace& space) {
        ULARGE_INTEGER available{}, total{}, free{};
        if (!GetDiskFreeSpaceExW(path.c_str(), &available, &total, &free)) return false;
        space = {total.QuadPart, free.QuadPart, available.QuadPart};
        return true;
    };
}

// 이전 실패 세션의 자원을 먼저 닫고 새 세션 상태를 초기화한다.
// incomplete.marker는 수집 마감까지 유지한다. archive-pending.marker는 구형 staging 후처리 경로만 사용한다.
bool Recorder::start(const AppConfig& config, cv::Size frame_size, const std::string& camera_backend,
                     const ControlRanges& ranges, const SettingsSnapshot& initial, FrameTime started) {
    // Always release every prior resource, including a failed inactive session.
    stop();
    error_.clear();
    stop_reason_.clear();
    frame_counter_ = file_frame_ = segment_index_ = 0;
    next_event_id_ = 1;
    events_.clear();
    baseline_set_ = false;
    last_qc_ = {};
    next_qc_ = {}; last_qc_time_ = {}; qc_size_ = {};
    encoded_bytes_ = storage_rate_bytes_ = 0; byte_rate_ = 0;
    session_dir_.clear();
    video_name_.clear();
    hourly_layout_ = config.codec == "H264";
    direct_h264_ = hourly_layout_ && config.realtime_h264;
    direct_files_.clear(); encoded_closed_=muxed_closed_=events_registered_=events_completed_=0;
    performance_ = {};
    direct_segment_pending_=direct_encoder_attempted_=false;
    known_dropped_=known_queue_=capture_gaps_=0;closed_video_bytes_=0;loss_count_complete_=true;
    start_unix_us_=started.unix_us;
    try {
        if (config.save_dir.empty() || !std::isfinite(static_cast<double>(config.fps)) || config.fps <= 0 ||
            (!hourly_layout_ && config.segment_seconds <= 0) ||
            (config.codec != "MJPG" && config.codec != "H264_LOSSLESS" && !hourly_layout_) ||
            frame_size.width <= 0 || frame_size.height <= 0)
            return fail("A save directory, valid image size, positive FPS/segment length and supported codec are required");
        if (hourly_layout_ && (config.target_bitrate_mbps < 1 || config.target_bitrate_mbps > 1000))
            return fail("H.264 target bitrate must be between 1 and 1000 Mbps");
        lossless_archive_ = config.codec == "H264_LOSSLESS";
        raw_stage_ = (lossless_archive_ || hourly_layout_) && config.input_format != "MJPG";
        if(direct_h264_){
            realtime_options_={};realtime_options_.size=frame_size;realtime_options_.nominal_fps=config.fps;
            realtime_options_.encoder=config.h264_encoder;realtime_options_.preset=config.h264_preset;
            realtime_options_.target_bitrate_mbps=config.target_bitrate_mbps;realtime_options_.pulse=progress_pulse_;
            if(!config.ffmpeg_executable.empty())realtime_options_.ffmpeg_exe=fs::u8path(config.ffmpeg_executable);
            else{std::wstring exe(32768,L'\0');const auto n=GetModuleFileNameW(nullptr,exe.data(),static_cast<DWORD>(exe.size()));if(!n||n>=exe.size())throw std::runtime_error("Cannot locate recording encoder");exe.resize(n);realtime_options_.ffmpeg_exe=fs::path(exe).parent_path()/"ffmpeg.exe";}
        }
        size_ = frame_size;
        fps_ = config.fps;
        segment_seconds_ = hourly_layout_ ? 1800 : config.segment_seconds;
        stop_percent_ = std::clamp(config.auto_stop_threshold_percent, 1, 95);
        codec_ = config.codec;
        const auto start = started;
        session_start_ = segment_start_ = last_received_ = start.steady;
        storage_rate_since_ = start.steady;
        next_storage_check_ = next_storage_log_ = next_flush_ = {};
        session_dir_ = new_session(fs::absolute(fs::u8path(config.save_dir)), start.unix_us);
        std::ofstream marker(session_dir_ / "incomplete.marker", std::ios::binary);
        marker << "Session is incomplete until a clean recording_stop and all outputs are finalized.\n";
        marker.close(); if (!marker) return fail("Cannot create incomplete session marker");
        if (lossless_archive_ || (hourly_layout_&&!direct_h264_)) {
            std::ofstream pending(session_dir_ / "archive-pending.marker", std::ios::binary);
            pending << (hourly_layout_
                ? "Capture staging is preserved. Target-bitrate H.264 finalization and verification are pending.\n"
                : "Capture staging is preserved. H.264 RGB lossless finalization and hash verification are pending.\n");
            pending.close(); if (!pending) return fail("Cannot create archive pending marker");
        }
        open_log(blackbox_, session_dir_ / "blackbox.jsonl");
        active_ = true;
        auto os = json_stream();
        os << "{\"event\":\"recording_start\",\"schema_version\":" << (direct_h264_ ? 6 : hourly_layout_ ? 4 : 3)
           << ",\"start_unix_us\":" << start.unix_us
           << ",\"camera_backend\":" << json_string(camera_backend) << ",\"camera_index\":" << config.camera_index
           << ",\"camera_id\":" << json_string(config.camera_id) << ",\"camera_name\":" << json_string(config.camera_name)
           << ",\"input_format\":" << json_string(config.input_format)
           << ",\"writer_fps\":" << fps_ << ",\"width\":" << size_.width << ",\"height\":" << size_.height
           << ",\"codec\":" << json_string(codec_) << ",\"segment_seconds\":" << segment_seconds_
           << ",\"storage_stop_used_percent\":" << stop_percent_
           << ",\"rosc_time_input\":" << json_string(config.rosc_time)
           << ",\"capture_time_source\":\"host_frame_receipt\",\"file_pts_mode\":\"host_receipt_vfr\""
           << ",\"muxer\":" << json_string(direct_h264_?"ffmpeg_matroska":"native_matroska_timestamped") << ",\"capture_codec\":" << json_string(direct_h264_?"H264":raw_stage_ ? "BGR24_RAW" : "MJPG")
           << ",\"lossless_archive_pending\":" << lossless_archive_
           << ",\"qc_policy\":" << json_string(direct_h264_&&!raw_stage_?"not_measured_native_mjpg_direct":"max_640_pixels_2Hz_sample_and_hold")
           << ",\"event_interval\":\"registration_forward_half_open\",\"frame_numbering\":\"zero_based\""
           << ",\"legacy_csv_settings\":\"requested\"";
        if (hourly_layout_)
            os << ",\"layout\":\"hourly_v1\",\"group_seconds\":3600,\"bucket_origin\":\"recording_start_monotonic\""
               << ",\"bucket_interval\":\"half_open\",\"empty_buckets\":\"omitted\",\"path_base\":\"session_relative\""
               << ",\"pixel_lossless\":false,\"target_bitrate_mbps\":" << config.target_bitrate_mbps
               << ",\"archive_pending\":" << !direct_h264_ << ",\"archive_format\":" << json_string(direct_h264_?"h264_mkv":"h264_mp4")
               << ",\"retain_sources\":false,\"source_retention\":" << json_string(direct_h264_?"no_staging_video":"delete_after_verified_h264");
        if(direct_h264_)os<<",\"recording_pipeline\":\"direct_h264\",\"staging_video\":false,\"post_stop_reencode\":false"
            <<",\"container\":\"matroska\",\"output_timestamp_unit_us\":1000,\"output_timestamp_rounding\":\"nearest_ties_away_from_zero\""
            <<",\"encoder\":"<<json_string(realtime_options_.encoder)<<",\"preset\":"<<json_string(realtime_options_.preset)
            <<",\"frame_record_commit\":\"encoder_pipe_accepted\",\"finalization_verification\":\"encoder_and_container_counts\"";
        os << ",\"ranges\":{";
        const char* names[] = {"exposure", "gain", "white_balance"};
        for (size_t i = 0; i < ranges.size(); ++i) {
            const auto& r = ranges[i];
            if (i) os << ',';
            os << '"' << names[i] << "\":{\"min\":" << r.min << ",\"max\":" << r.max
               << ",\"step\":" << r.step << ",\"driver_reported\":" << r.driver_reported << '}';
        }
        os << "},\"settings\":";
        write_settings(os, initial);
        os << '}';
        std::ofstream manifest;
        open_log(manifest, session_dir_ / "recording-start.json");
        manifest << os.str() << '\n';
        manifest.close();
        if (!manifest) return fail("Could not finalize recording-start.json");
        if (!append_blackbox(os.str(), true)) return fail("Could not write recording start to blackbox");
        if (!check_storage()) return false;
        // 새 시간 폴더는 실제 첫 프레임이 있을 때만 만든다. 구형 평면 세션의 동작은 유지한다.
        if (!hourly_layout_) open_segment();
        return true;
    } catch (const std::exception& e) { return fail(e.what()); }
}

// 같은 세션 파일에 한 JSON 객체씩 순서대로 추가한다. 전체 JSON 배열을 매 프레임 다시 쓰지 않는다.
bool Recorder::append_blackbox(const std::string& line, bool flush) {
    if (!blackbox_.is_open()) return false;
    blackbox_ << line << '\n';
    if (flush) blackbox_.flush();
    if (!blackbox_) {
        if (error_.empty()) error_ = "Blackbox write failed";
        return false;
    }
    return true;
}
void Recorder::write_video_mapping(std::ostream& output, const std::string& source) const {
    if (!hourly_layout_) return;
    auto archive = fs::u8path(source);
    if(!direct_h264_)archive.replace_extension(L".mp4");
    output << ",\"source_file\":" << json_string(source)
           << ",\"archive_file\":" << json_string(archive.generic_u8string());
}
void Recorder::write_bucket(std::ostream& output) const {
    if (!hourly_layout_) return;
    output << ",\"segment_index\":" << segment_index_ << ",\"hour_index\":" << segment_index_ / 2
           << ",\"planned_begin_elapsed_us\":" << segment_index_ * half_hour_us
           << ",\"planned_end_elapsed_us_exclusive\":" << (segment_index_ + 1) * half_hour_us;
}
// 실제 기록 오류는 원인을 보존한 뒤 모든 출력을 마감한다. 마감 실패를 정상 정책 중지로 숨기지 않는다.
bool Recorder::fail(const std::string& message) {
    if (error_.empty()) error_ = message;
    if (blackbox_.is_open()) {
        const auto t = FrameTime::now();
        append_blackbox("{\"event\":\"error\",\"unix_us\":" + std::to_string(t.unix_us) +
            ",\"message\":" + json_string(error_) + "}", true);
    }
    stop();
    return false;
}
// 용량 임계치 도달은 예상된 정책 중지다. 출력 마감이 성공하면 clean=true이고 이후 변환 재개가 가능하다.
bool Recorder::stop_for_policy(const std::string& policy, const std::string& reason) {
    stop_reason_ = reason;
    auto os = json_stream();
    os << "{\"event\":\"automatic_stop\",\"policy\":" << json_string(policy)
       << ",\"unix_us\":" << FrameTime::now().unix_us << ",\"reason\":" << json_string(reason) << '}';
    if (!append_blackbox(os.str(), true)) return fail("Could not log automatic storage stop");
    // Reaching the configured threshold is expected control flow. Only an
    // actual writer/log close error makes this session incomplete.
    stop();
    return false;
}
// 어느 한 스트림의 마감 실패도 다른 스트림 close를 건너뛰게 하지 않는다.
// 파일 경계를 넘는 이벤트는 여기서 현재 파일 범위를 기록한 뒤 다음 파일에서 새 범위를 시작한다.
void Recorder::close_segment() {
    // 인코더 오류가 먼저 자식을 닫아도 남은 영상 파일과 마지막 누계는 종료 결과에 포함한다.
    const bool had_video = direct_h264_ ? direct_segment_pending_ : writer_.is_open();
    auto remember = [this](const std::string& message) { if (error_.empty()) error_ = message; };
    try { if(direct_h264_){if(direct_encoder_attempted_)realtime_writer_.close();}else writer_.close(); } catch (const std::exception& e) { remember(e.what()); }
    if(direct_h264_&&had_video){
        const auto stats=direct_encoder_attempted_?realtime_writer_.stats():RealtimeH264Stats{};
        std::error_code ec;const auto bytes=fs::file_size(session_dir_/fs::u8path(video_name_),ec);
        if(ec||!bytes)remember("Direct H.264 output is missing, empty or its size cannot be read");
        const bool finalized=error_.empty()&&direct_encoder_attempted_&&stats.progress_complete&&stats.submitted_frames==static_cast<std::uint64_t>(file_frame_)&&stats.encoded_frames==stats.submitted_frames&&stats.muxed_frames==stats.submitted_frames;
        if(!finalized)remember("H.264 submitted/encoded/muxed/logged frame counts do not match");
        direct_files_.push_back({video_name_,static_cast<int64_t>(stats.submitted_frames),static_cast<int64_t>(stats.encoded_frames),static_cast<int64_t>(stats.muxed_frames),direct_encoder_attempted_?realtime_writer_.duration_us():0,ec?0:bytes,finalized});
        encoded_closed_+=static_cast<int64_t>(stats.encoded_frames);
        muxed_closed_+=static_cast<int64_t>(stats.muxed_frames);if(!ec)closed_video_bytes_+=bytes;
        direct_segment_pending_=direct_encoder_attempted_=false;
    }
    // A failure in one stream must never skip another stream's close().
    for (auto* stream : {&csv_, &jsonl_}) {
        if (!stream->is_open()) continue;
        stream->close();
        if (!*stream) remember(stream == &csv_ ? "Could not finalize CSV" : "Could not finalize frame JSONL");
    }
    if (had_video) {
        for (auto& event : events_) {
            try { write_span(event); } catch (const std::exception& e) { remember(e.what()); }
        }
        auto os = json_stream();
        os << "{\"event\":\"segment_closed\",\"video_file\":" << json_string(video_name_);
        write_video_mapping(os, video_name_);
        write_bucket(os);
        os << ",\"frames\":" << file_frame_ << ",\"playback_duration_sec\":" << (direct_h264_?direct_files_.back().duration:video_duration()) / 1000000.0;
        if(direct_h264_)os<<",\"encoder_reported_frames\":"<<direct_files_.back().encoded<<",\"muxed_frames\":"<<direct_files_.back().muxed<<",\"finalized\":"<<direct_files_.back().finalized<<",\"verification_state\":\"encoder_and_container_counts\"";
        os<<'}';
        if (!append_blackbox(os.str(), true)) remember("Blackbox segment close failed");
    }
    if (!error_.empty()) throw std::runtime_error(error_);
}
// 중복 호출해도 자원을 다시 열거나 종료 행을 중복 기록하지 않는다.
// 정상 마감 뒤에만 incomplete.marker를 지운다. 직접 저장은 재인코딩 대기 표시를 만들지 않는다.
// 구형 staging 세션의 archive-pending.marker는 기존 후처리/검증을 위해 그대로 남긴다.
bool Recorder::stop() {
    if (!active_ && !video_open() && !blackbox_.is_open() && !csv_.is_open() && !jsonl_.is_open()) return error_.empty();
    const auto now = FrameTime::now();
    auto remember = [this](const std::string& message) { if (error_.empty()) error_ = message; };
    try { close_segment(); } catch (const std::exception& e) { remember(e.what()); }
    const auto end = std::max(now.steady, last_received_);
    for (auto& event : events_) {
        try { finish_event(event, end, true); } catch (const std::exception& e) { remember(e.what()); }
    }
    events_.clear();
    if (blackbox_.is_open()) {
        try {
            auto os = json_stream();
            os << "{\"event\":\"recording_stop\",\"unix_us\":" << now.unix_us
               << ",\"elapsed_us\":" << elapsed_us(end, session_start_) << ",\"frames\":" << frame_counter_
               << ",\"clean\":" << error_.empty() << ",\"reason\":"
               << json_string(!error_.empty() ? error_ : !stop_reason_.empty() ? stop_reason_ : "user_or_application_stop") << '}';
            if (!append_blackbox(os.str(), true)) remember("Could not write recording stop");
        } catch (const std::exception& e) { remember(e.what()); }
        blackbox_.close();
        if (!blackbox_) remember("Could not finalize blackbox.jsonl");
    }
    active_ = false;
    if(direct_h264_&&!session_dir_.empty())try{write_direct_result(now,elapsed_us(end,session_start_));}catch(const std::exception& e){remember(e.what());}
    if (error_.empty() && !session_dir_.empty()) {
        std::error_code ec;
        fs::remove(session_dir_ / "incomplete.marker", ec);
        if (ec) remember("Outputs finalized but incomplete marker could not be removed: " + ec.message());
    }
    return error_.empty();
}
bool Recorder::is_recording() const {
    if (!active_ || !blackbox_.is_open()) return false;
    if (hourly_layout_ && video_name_.empty()) return true;
    return video_open() && csv_.is_open() && jsonl_.is_open();
}
int64_t Recorder::frames_encoded() const {
    if(!direct_h264_)return frame_counter_;
    return encoded_closed_+(realtime_writer_.is_open()?static_cast<int64_t>(realtime_writer_.stats().encoded_frames):0);
}
int64_t Recorder::frames_muxed() const {
    if(!direct_h264_)return frame_counter_;
    return muxed_closed_+(realtime_writer_.is_open()?static_cast<int64_t>(realtime_writer_.stats().muxed_frames):0);
}
bool Recorder::poll_encoder() {
    if(!is_recording())return false;
    if(direct_h264_&&realtime_writer_.is_open())try{realtime_writer_.poll();}catch(const std::exception& e){return fail(e.what());}
    return true;
}
// 종료 직후 거대한 blackbox를 재순회하지 않고 동일 소유자의 누계를 원자적으로 발행한다.
// 인코더 마감/개수 확인과 독립 디코딩 검증을 구분하며 영상이 완성돼도 정전 내구성을 보장하지 않는다.
void Recorder::write_direct_result(FrameTime ended,int64_t duration) {
    int64_t submitted=0;for(const auto& file:direct_files_)submitted+=file.submitted;
    auto out=json_stream();out<<"{\"schema_version\":2,\"recording_pipeline\":\"direct_h264\",\"pipeline\":\"direct_h264\",\"state\":"<<json_string(error_.empty()?"finalized":"incomplete")
       <<",\"container\":\"matroska\",\"output_timestamp_unit_us\":1000"
       <<",\"codec\":\"H264\",\"target_bitrate_mbps\":"<<realtime_options_.target_bitrate_mbps<<",\"encoder\":"<<json_string(realtime_options_.encoder)
       <<",\"preset\":"<<json_string(realtime_options_.preset)<<",\"width\":"<<size_.width<<",\"height\":"<<size_.height
       <<",\"start_unix_us\":"<<start_unix_us_<<",\"end_unix_us\":"<<ended.unix_us<<",\"elapsed_us\":"<<duration
       <<",\"frames_submitted\":"<<submitted<<",\"frames_encoded\":"<<encoded_closed_<<",\"frames_muxed\":"<<muxed_closed_<<",\"frames_logged\":"<<frame_counter_
       <<",\"events_registered\":"<<events_registered_<<",\"events_completed\":"<<events_completed_
       <<",\"known_capture_dropped_frames\":"<<known_dropped_<<",\"known_queue_overflow_frames\":"<<known_queue_<<",\"capture_gaps\":"<<capture_gaps_
       <<",\"known_capture_loss_count_complete\":"<<(loss_count_complete_&&error_.empty())
       <<",\"stop_reason\":"<<json_string(!error_.empty()?error_:stop_reason_.empty()?"user_or_application_stop":stop_reason_)<<",\"error\":"<<json_string(error_)
       <<",\"verification_state\":\"encoder_and_container_counts\",\"files\":[";
    bool comma=false;for(const auto& file:direct_files_){if(comma)out<<',';comma=true;out<<"{\"video_file\":"<<json_string(file.video)
        <<",\"frames_submitted\":"<<file.submitted<<",\"frames_encoded\":"<<file.encoded<<",\"frames_muxed\":"<<file.muxed<<",\"finalized\":"<<file.finalized
        <<",\"bytes\":"<<file.bytes<<",\"playback_duration_us\":"<<file.duration
        <<",\"playback_duration_basis\":\"source_last_pts_plus_nominal_frame_duration_estimate\",\"encoder\":"<<json_string(realtime_options_.encoder)<<'}';}out<<"]}";
    const auto path=session_dir_/"recording-result.json",temp=session_dir_/"recording-result.json.tmp";
    std::ofstream file(temp,std::ios::binary|std::ios::trunc);file<<out.str()<<'\n';file.close();
    if(!file||!MoveFileExW(temp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))throw std::runtime_error("Could not save direct recording result");
}

// 경로가 속한 볼륨 사용률과 사용자에게 실제로 쓸 수 있는 할당량을 별도로 확인한다.
// force는 검사 주기만 우회한다. 주기 사이 외부 쓰기나 I/O 정체로 임계치 관측이 늦어질 수 있다.
bool Recorder::check_storage(bool force) {
    if (!active_) return false;
    const auto now = Clock::now();
    if (!force && now < next_storage_check_) return true;
    next_storage_check_ = now + seconds(1);
    // 카메라 공백 중에도 자식 종료/인코더 오류를 다음 프레임까지 숨기지 않는다.
    if(direct_h264_&&realtime_writer_.is_open())try{realtime_writer_.poll();}catch(const std::exception& e){return fail(e.what());}
    StorageSpace space;
    if (!storage_query_(session_dir_, space) || !space.total || space.free > space.total)
        return fail("Cannot query recording volume free space");
    const double used = 100.0 * (1.0 - static_cast<double>(space.free) / static_cast<double>(space.total));
    // Reserve room for encoded data already buffered plus container/log finalization, including user quotas.
    const double rate_seconds = duration<double>(now - storage_rate_since_).count();
    if (rate_seconds >= 0.5) {
        byte_rate_ = std::max(byte_rate_ * 0.8, (encoded_bytes_ - storage_rate_bytes_) / rate_seconds);
        storage_rate_bytes_ = encoded_bytes_; storage_rate_since_ = now;
    }
    const auto reserve = std::max<ULONGLONG>(64ULL * 1024 * 1024,
        static_cast<ULONGLONG>(std::min(byte_rate_ * 2.0 + 16.0 * 1024 * 1024, static_cast<double>(UINT64_MAX))));
    if (force || now >= next_storage_log_) {
        auto os = json_stream();
        os << "{\"event\":\"storage_status\",\"unix_us\":" << FrameTime::now().unix_us
           << ",\"total_bytes\":" << space.total << ",\"free_bytes\":" << space.free
           << ",\"available_bytes\":" << space.available << ",\"used_percent\":" << used << '}';
        if (!append_blackbox(os.str(), true)) return fail("Storage status log failed");
        next_storage_log_ = now + seconds(30);
    }
    // Compare remaining capacity directly to avoid rounding at the exact threshold.
    if (static_cast<long double>(space.free) * 100 <= static_cast<long double>(space.total) * (100 - stop_percent_))
        return stop_for_policy("storage_usage_limit", "Automatic stop: recording volume reached the storage usage limit (" + std::to_string(stop_percent_) + "%)");
    if (space.available <= reserve) return stop_for_policy("storage_available_limit", "Automatic stop: available storage/quota is too small to finalize safely");
    return true;
}
// 영상·파일별 로그·CSV를 같은 번호로 열고 파일 내부 프레임 번호와 PTS 원점을 새로 설정한다.
void Recorder::open_segment() {
    const auto stem = hourly_layout_ ? hourly_stem(segment_index_) : "video-" + std::to_string(segment_index_);
    video_name_ = stem + ".mkv";
    file_frame_ = 0; file_first_received_ = {};
    if(direct_h264_){direct_segment_pending_=true;direct_encoder_attempted_=false;}
    if (hourly_layout_) fs::create_directories((session_dir_ / fs::u8path(stem)).parent_path());
    open_log(csv_, session_dir_ / (stem + "_log.csv"));
    open_log(jsonl_, session_dir_ / (stem + ".frames.jsonl"));
    csv_ << "frame,session_elapsed_sec,rosc_elapsed_sec,video_file,file_frame,file_pts_sec,"
            "exposure,gain,white_balance,auto_exposure,auto_wb,"
            "qc_brightness_drift,qc_saturation_drift,qc_focus_loss,qc_glare,qc_motion\n" << std::flush;
    if (!csv_) throw std::runtime_error("Could not write CSV header for " + video_name_);
    if(direct_h264_){realtime_options_.output_path=session_dir_/fs::u8path(video_name_);realtime_options_.diagnostic_log=session_dir_/fs::u8path(stem+".encoder.log");direct_encoder_attempted_=true;realtime_writer_.open(realtime_options_,raw_stage_);}
    else writer_.open(session_dir_ / video_name_, size_, fps_, raw_stage_);
    auto os = json_stream();
    os << "{\"event\":\"segment_opened\",\"video_file\":" << json_string(video_name_);
    write_video_mapping(os, video_name_);
    write_bucket(os);
    os << ",\"first_session_frame\":" << frame_counter_ << ",\"elapsed_us\":" << elapsed_us(segment_start_, session_start_) << '}';
    if (!append_blackbox(os.str(), true)) throw std::runtime_error("Blackbox segment open failed");
}

// H264_LOSSLESS의 raw 경로는 BGR 바이트를 보존하고, JPEG 경로는 BGR 입력을 재압축하지 않고 거부한다.
bool Recorder::write_frame(const cv::Mat& frame, FrameTime arrived, const SettingsSnapshot& settings) {
    try {
        if (frame.empty() || frame.size() != size_ || frame.type() != CV_8UC3)
            return fail("Camera frame size or pixel format changed during recording");
        if (raw_stage_) return write_packet(frame, arrived, settings, frame, false);
        if (lossless_archive_) return fail("Expected native JPEG camera packet for lossless MJPG staging; decoded BGR must not be JPEG re-encoded");
        if (hourly_layout_) return fail("Expected native JPEG camera packet for MJPG staging; decoded BGR input does not match the selected camera format");
        std::vector<unsigned char> packet;
        if (!cv::imencode(".jpg", frame, packet, {cv::IMWRITE_JPEG_QUALITY, 90})) return fail("JPEG encoding failed");
        return write_packet(cv::Mat(1, static_cast<int>(packet.size()), CV_8UC1, packet.data()), arrived, settings, frame, true);
    } catch (const std::exception& e) { return fail(e.what()); }
}
// 카메라의 압축 JPEG 버퍼를 원본으로 취급한다. 선택된 수집 형식과 실제 입력이 다르면 세션을 중지한다.
bool Recorder::write_jpeg(const cv::Mat& jpeg, FrameTime arrived, const SettingsSnapshot& settings, const cv::Mat& analysis) {
    if (raw_stage_) return fail("Camera supplied JPEG while raw BGR staging was selected");
    return write_packet(jpeg, arrived, settings, analysis, false);
}
// 공통 처리 순서: 입력/시각 확인 → 용량 검사 → 분할 → 제한된 QC → 영상 패킷 → 이벤트/로그 → flush.
// 프레임 성공 반환 전 모든 로그를 flush한다. 실제 프레임 수를 FPS로 추정하거나 입력 공백을 복제 프레임으로 채우지 않는다.
bool Recorder::write_packet(const cv::Mat& jpeg, FrameTime arrived, const SettingsSnapshot& settings,
                            const cv::Mat& analysis, bool encoded_by_app) {
    if (!is_recording()) return fail("No open recording");
    try {
        if (raw_stage_ ? (jpeg.type()!=CV_8UC3 || jpeg.size()!=size_) : (MjpegMkvWriter::jpeg_size(jpeg)!=size_))
            return fail("Camera frame size or format changed during recording");
        if (arrived.steady < last_received_) return fail("Out-of-order frame receipt time");
        if (!check_storage()) return false;
        if (hourly_layout_) {
            // 매 도착 프레임에서 고정 원점의 정수 구간을 계산하여 지연 누적과 빈 파일 생성을 막는다.
            const auto bucket = elapsed_us(arrived.steady, session_start_) / half_hour_us;
            if (!video_open() || bucket != segment_index_) {
                close_segment();
                segment_index_ = bucket;
                segment_start_ = session_start_ + microseconds(bucket * half_hour_us);
                open_segment();
            }
        } else if (duration<double>(arrived.steady - segment_start_).count() >= segment_seconds_) {
            close_segment();
            ++segment_index_;
            segment_start_ = arrived.steady;
            open_segment();
        }
        if (!file_frame_) file_first_received_ = arrived.steady;
        const auto source_pts_us = elapsed_us(arrived.steady, file_first_received_);
        // FFmpeg 9.1의 Matroska 타임베이스는 1ms다. 실제 재생 PTS와 원수신 시각을
        // 분리해 기록하여 이벤트/PNG 내보내기가 저장 영상과 같은 시간을 사용하게 한다.
        const auto pts_us = direct_h264_ ? h264_mkv_pts_us(source_pts_us) : source_pts_us;
        // MJPG 직접 녹화는 압축 JPEG를 FFmpeg에 그대로 전달한다. 이 저장 스레드에서
        // 부가 QC를 위한 세 번째 JPEG 디코딩을 하지 않으며 미측정값은 null로 남긴다.
        const bool qc_available = !direct_h264_ || raw_stage_;
        const bool qc_sampled = qc_available && (!baseline_set_ || arrived.steady >= next_qc_);
        if (qc_sampled) {
            MeasureElapsed measured{performance_.qc_ms};
            cv::Mat small;
            if (!analysis.empty()) {
                const double scale = std::min({1.0, 640.0 / analysis.cols, 640.0 / analysis.rows});
                cv::resize(analysis, small, {}, scale, scale, cv::INTER_AREA);
            } else {
                const int edge = std::max(size_.width, size_.height);
                const int mode = edge > 2560 ? cv::IMREAD_REDUCED_COLOR_8 : edge > 1280 ? cv::IMREAD_REDUCED_COLOR_4 : edge > 640 ? cv::IMREAD_REDUCED_COLOR_2 : cv::IMREAD_COLOR;
                small = cv::imdecode(jpeg, mode);
                if (small.empty()) return fail("JPEG analysis decode failed");
                if (std::max(small.cols, small.rows) > 640) {
                    const double scale = 640.0 / std::max(small.cols, small.rows);
                    cv::resize(small, small, {}, scale, scale, cv::INTER_AREA);
                }
            }
            if (small.type() != CV_8UC3) return fail("QC analysis expects BGR pixels");
            last_qc_ = check_qc(small); qc_size_ = small.size(); last_qc_time_ = arrived.steady;
            next_qc_ = arrived.steady + milliseconds(500);
        }
        {
            MeasureElapsed measured{performance_.video_write_ms};
            if(direct_h264_){if(raw_stage_)realtime_writer_.write_bgr(jpeg,source_pts_us);else realtime_writer_.write(jpeg,source_pts_us);}
            else if (raw_stage_) writer_.write_bgr(jpeg, pts_us); else writer_.write(jpeg, pts_us);
        }
        MeasureElapsed log_measured{performance_.log_write_ms};
        const auto payload_bytes = jpeg.total()*jpeg.elemSize();
        if(direct_h264_)encoded_bytes_=std::max(encoded_bytes_,closed_video_bytes_+realtime_writer_.stats().output_bytes+static_cast<std::uint64_t>(frame_counter_)*4096);
        else encoded_bytes_ += payload_bytes;
        const auto elapsed = elapsed_us(arrived.steady, session_start_);
        const auto observation_age = settings_observation_age_us(settings);
        auto os = json_stream();
        os << "{\"event\":\"frame\",\"frame\":" << frame_counter_ << ",\"file_frame\":" << file_frame_
           << ",\"video_file\":" << json_string(video_name_);
        write_video_mapping(os, video_name_);
        write_bucket(os);
        os << ",\"capture_unix_us\":" << arrived.unix_us
           << ",\"elapsed_us\":" << elapsed << ",\"file_pts_us\":" << pts_us << ",\"file_pts_sec\":" << pts_us / 1000000.0
           << ",\"source_file_pts_us\":" << source_pts_us
           << ",\"file_origin_elapsed_us\":" << elapsed_us(file_first_received_, session_start_)
           << ",\"payload_bytes\":" << payload_bytes << ",\"stage_format\":" << json_string(raw_stage_ ? "bgr24_raw" : "mjpeg")
           << ",\"jpeg_bytes\":" << (raw_stage_ ? 0 : payload_bytes) << ",\"jpeg_encoded_by_app\":" << encoded_by_app
           << ",\"settings_observation_age_at_write_us\":"
           << (observation_age ? std::to_string(*observation_age) : "null")
           << ",\"settings_observation_age_clock\":\"monotonic\""
           << ",\"settings\":";
        write_settings(os, settings);
        if(qc_available)os << ",\"qc\":{\"brightness_drift\":" << last_qc_.brightness_drift
           << ",\"saturation_drift\":" << last_qc_.saturation_drift << ",\"focus_loss\":" << last_qc_.focus_loss
           << ",\"glare\":" << last_qc_.glare << ",\"motion\":null,\"sampled_this_frame\":" << qc_sampled
           << ",\"sample_age_us\":" << elapsed_us(arrived.steady, last_qc_time_)
           << ",\"analysis_width\":" << qc_size_.width << ",\"analysis_height\":" << qc_size_.height
           << ",\"sample_max_hz\":2}";
        else os << ",\"qc\":{\"measured\":false,\"reason\":\"native_mjpg_forwarded_without_analysis_decode\","
            "\"brightness_drift\":null,\"saturation_drift\":null,\"focus_loss\":null,\"glare\":null,\"motion\":null,"
            "\"sampled_this_frame\":false,\"sample_age_us\":null,\"analysis_width\":null,\"analysis_height\":null}";
        os << ",\"event_ids\":[";
        const auto playback_time = [this](int64_t source) { return direct_h264_ ? h264_mkv_pts_us(source) : source; };
        bool comma = false;
        for (auto it = events_.begin(); it != events_.end();) {
            if (it->span.count && it->span.file == video_name_)
                it->span.end_pts_us = std::min(pts_us, playback_time(elapsed_us(it->end, file_first_received_)));
            if (arrived.steady >= it->end) { finish_event(*it, arrived.steady, false); it = events_.erase(it); continue; }
            if (arrived.steady >= it->begin) {
                if (comma) os << ',';
                comma = true;
                os << it->id;
                auto& span = it->span;
                if (!span.count) {
                    span.file = video_name_; span.first = file_frame_; span.first_session = frame_counter_;
                    span.first_elapsed_us = elapsed;
                    span.first_pts_us = pts_us;
                }
                span.last = file_frame_; span.last_session = frame_counter_; span.last_elapsed_us = elapsed;
                span.last_pts_us = pts_us;
                span.end_pts_us = std::min(pts_us + playback_time(static_cast<int64_t>(std::llround(1000000.0 / fps_))), playback_time(elapsed_us(it->end, file_first_received_)));
                ++span.count; ++it->matched;
            }
            ++it;
        }
        os << "]}";
        const auto line = os.str();
        jsonl_ << line << '\n';
        if (!jsonl_ || !append_blackbox(line)) return fail("Frame JSON log write failed for " + video_name_);
        const auto& r = settings.requested;
        const auto& n = settings.requested_native;
        const auto csv_native = [](const auto& v) { return v ? std::to_string(*v) : std::string{}; };
        csv_ << frame_counter_ << ',' << std::fixed << std::setprecision(6) << elapsed / 1000000.0 << ",," << video_name_
             << ',' << file_frame_ << ',' << std::setprecision(9) << pts_us / 1000000.0 << ','
             << (settings.uses_native_controls ? csv_native(n.exposure) : std::to_string(r.exposure)) << ','
             << (settings.uses_native_controls ? csv_native(n.gain) : std::to_string(r.gain)) << ','
             << (settings.uses_native_controls ? csv_native(n.white_balance) : std::to_string(r.white_balance)) << ','
             << (settings.uses_native_controls ? csv_native(n.auto_exposure) : std::to_string(r.auto_exposure)) << ','
             << (settings.uses_native_controls ? csv_native(n.auto_wb) : std::to_string(r.auto_wb)) << ',';
        if(qc_available)csv_ << last_qc_.brightness_drift << ',' << last_qc_.saturation_drift << ',' << last_qc_.focus_loss << ',' << last_qc_.glare << ",\n";
        else csv_ << ",,,,\n";
        if (!csv_) return fail("CSV write failed for " + video_name_);
        // A successful return means the complete video packet and each log row
        // have left their C++ buffers. This is not a power-loss durability claim.
        csv_.flush(); jsonl_.flush(); blackbox_.flush();
        if (!csv_ || !jsonl_ || !blackbox_) return fail("Could not flush frame logs");
        ++frame_counter_; ++file_frame_; ++performance_.frames;
        last_received_ = arrived.steady;
        return true;
    } catch (const std::exception& e) { return fail(e.what()); }
}

// 이벤트는 등록 시각부터 지정 기간까지의 [시작, 끝) 구간이다. UI에서 넘긴 실제 등록 시각을 보존한다.
// 이론 프레임 수는 참고값이고 실제 대응 프레임은 수신 시각을 통해 나중에 결정한다.
bool Recorder::add_event(const std::string& title, const std::string& description, double duration_seconds, FrameTime registered) {
    if (!is_recording() || title.empty() || title.size() > 4096 || description.size() > 65536 ||
        !std::isfinite(duration_seconds) || duration_seconds <= 0 || duration_seconds > 604800 ||
        registered.steady < session_start_ || events_.size() >= 128) return false;
    Event event;
    event.id = next_event_id_++;
    event.begin = registered.steady;
    event.end = event.begin + duration_cast<Clock::duration>(duration<double>(duration_seconds));
    auto os = json_stream();
    os << "{\"event\":\"event_registered\",\"event_id\":" << event.id << ",\"title\":" << json_string(title)
       << ",\"description\":" << json_string(description) << ",\"registered_unix_us\":" << registered.unix_us
       << ",\"begin_elapsed_us\":" << elapsed_us(event.begin, session_start_)
       << ",\"end_elapsed_us_exclusive\":" << elapsed_us(event.end, session_start_)
       << ",\"duration_seconds\":" << duration_seconds << ",\"nominal_frame_count\":" << duration_seconds * fps_
       << ",\"mapping_basis\":\"actual_host_receipt_time\"}";
    if (!append_blackbox(os.str(), true)) return fail("Could not record event registration");
    ++events_registered_;
    events_.push_back(event);
    return true;
}
// 한 이벤트가 현재 분할 파일에서 실제로 포함한 첫/마지막 프레임과 재생 구간을 기록한다.
void Recorder::write_span(Event& event) {
    auto& s = event.span;
    if (!s.count) return;
    auto os = json_stream();
    os << "{\"event\":\"event_segment\",\"event_id\":" << event.id << ",\"video_file\":" << json_string(s.file);
    write_video_mapping(os, s.file);
    os << ",\"first_frame\":" << s.first << ",\"last_frame_inclusive\":" << s.last
       << ",\"first_session_frame\":" << s.first_session << ",\"last_session_frame_inclusive\":" << s.last_session
       << ",\"matched_frames\":" << s.count << ",\"playback_begin_sec\":" << s.first_pts_us / 1000000.0
       << ",\"playback_last_frame_sec\":" << s.last_pts_us / 1000000.0
       << ",\"playback_end_sec_exclusive\":" << s.end_pts_us / 1000000.0
       << ",\"first_capture_elapsed_us\":" << s.first_elapsed_us << ",\"last_capture_elapsed_us\":" << s.last_elapsed_us << '}';
    if (!append_blackbox(os.str(), true)) throw std::runtime_error("Could not record event frame mapping");
    ++event.spans;
    s = {};
}
// 등록 기간이 끝났거나 녹화가 먼저 끝난 이벤트를 마감한다. 끝나지 않은 기간은 truncated_by_stop으로 구분한다.
void Recorder::finish_event(Event& event, Clock::time_point at, bool stopped) {
    write_span(event);
    auto os = json_stream();
    os << "{\"event\":\"event_completed\",\"event_id\":" << event.id << ",\"matched_frames\":" << event.matched
       << ",\"segment_count\":" << event.spans << ",\"truncated_by_stop\":" << (stopped && at < event.end)
       << ",\"recording_covered_until_elapsed_us\":" << elapsed_us(std::min(at, event.end), session_start_) << '}';
    if (!append_blackbox(os.str(), true)) throw std::runtime_error("Could not finalize event mapping");
    ++events_completed_;
}
bool Recorder::log_event(const std::string& type, const std::string& message) {
    if (!active_) return false;
    const auto t = FrameTime::now();
    auto os = json_stream();
    os << "{\"event\":\"diagnostic\",\"type\":" << json_string(type) << ",\"message\":" << json_string(message)
       << ",\"unix_us\":" << t.unix_us << ",\"elapsed_us\":" << elapsed_us(t.steady, session_start_) << '}';
    if (!append_blackbox(os.str(), true)) return fail("Diagnostic log write failed");
    if(type=="stop_requested")stop_reason_=message;
    if(type=="capture_gap")++capture_gaps_;
    if(type=="capture_dropped_v2")try{
        const pigrec_json::JsonRecord row(message);const auto lost=row.integer("dropped_frames_delta"),queue=row.integer("queue_overflows_delta");
        int64_t components=0;add_capture_count(components,queue);
        for(const auto* field:{"invalid_buffers_delta","decode_failures_delta","copy_failures_delta"})add_capture_count(components,row.integer(field));
        if(lost<0||components!=lost)throw std::runtime_error("Capture loss components do not match the total");
        auto dropped=known_dropped_,queued=known_queue_;add_capture_count(dropped,lost);add_capture_count(queued,queue);
        known_dropped_=dropped;known_queue_=queued;
    }catch(...){loss_count_complete_=false;}
    else if(type=="capture_dropped")loss_count_complete_=false;
    return true;
}
// 호출자가 축소·빈도 제한한 영상의 QC를 계산한다. 세션 첫 표본을 기준으로 밝기/채도 변화를 비교한다.
// 초점 손실·과노출 표시는 보조 지표이며 연구 조건별 보정이 필요하다. 움직임은 여기서 측정하지 않는다.
FrameQC Recorder::check_qc(const cv::Mat& frame) {
    FrameQC qc;
    cv::Mat gray, hsv;
    cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);
    cv::cvtColor(frame, hsv, cv::COLOR_BGR2HSV);
    const double brightness = cv::mean(gray)[0], saturation = cv::mean(hsv)[1];
    cv::Mat laplacian;
    cv::Scalar stddev;
    cv::Laplacian(gray, laplacian, CV_64F);
    cv::meanStdDev(laplacian, cv::noArray(), stddev);
    if (!baseline_set_) {
        baseline_brightness_ = brightness; baseline_saturation_ = saturation; baseline_set_ = true;
    }
    // A one-level floor avoids undefined 0/0 for black or monochrome baselines.
    qc.brightness_drift = std::abs(brightness - baseline_brightness_) > std::max(1.0, baseline_brightness_ * .15);
    qc.saturation_drift = std::abs(saturation - baseline_saturation_) > std::max(1.0, baseline_saturation_ * .15);
    qc.focus_loss = stddev[0] * stddev[0] < 100.0;
    cv::Mat mask;
    cv::threshold(gray, mask, 250, 255, cv::THRESH_BINARY);
    qc.glare = cv::countNonZero(mask) / static_cast<double>(gray.total()) > .05;
    return qc;
}


