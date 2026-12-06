#include "direct_verify.h"
#include "ffmpeg_process.h"
#include "json_record.h"
#include "realtime_h264.h"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using pigrec_json::JsonRecord;
void need(bool value, const std::string& message) { if (!value) throw std::runtime_error(message); }
struct Cancelled : std::runtime_error { Cancelled() : std::runtime_error("Direct recording verification cancelled; videos unchanged") {} };
void pulse(const std::function<bool()>& cancelled) { if (cancelled && cancelled()) throw Cancelled(); }
bool plain(const fs::path& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto error = GetLastError();
        need(error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND, "Cannot inspect path: " + path.u8string());
        return false;
    }
    need(!(attributes & FILE_ATTRIBUTE_REPARSE_POINT), "Direct recording path uses a reparse point");
    return true;
}
fs::path inside(const fs::path& root, const std::string& name) {
    const auto relative = fs::u8path(name);
    need(!name.empty() && !relative.has_root_path() && name.find('\\') == std::string::npos &&
         name.find(':') == std::string::npos && relative.generic_u8string() == name, "Invalid direct recording relative path");
    fs::path current = root;
    for (const auto& part : relative) {
        need(part != L"." && part != L".." && !part.empty(), "Direct recording path escapes session");
        current /= part; plain(current);
    }
    return current;
}
std::string read_small(const fs::path& file) {
    need(plain(file) && fs::is_regular_file(file) && fs::file_size(file) <= 4 * 1024 * 1024, "Missing/oversize direct recording metadata: " + file.filename().u8string());
    std::ifstream input(file, std::ios::binary);
    need(bool(input), "Cannot read direct recording metadata");
    return std::string((std::istreambuf_iterator<char>(input)), {});
}
std::int64_t nonnegative(const JsonRecord& row, const char* key) {
    const auto value = row.integer(key); need(value >= 0, std::string("Negative direct recording field: ") + key); return value;
}
bool parse_boolean(const JsonRecord& row, const char* key) {
    const auto value = row.get(key); need(value == "true" || value == "false", std::string("Invalid boolean: ") + key); return value == "true";
}
std::int64_t integer(const std::string& text) {
    std::int64_t result = 0; const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, result);
    need(parsed.ec == std::errc{} && parsed.ptr == end, "Invalid exact integer in frame metadata"); return result;
}
void add(std::int64_t& total, std::int64_t value) {
    need(value >= 0 && total <= (std::numeric_limits<std::int64_t>::max)() - value, "Direct recording count overflow"); total += value;
}
bool numbered(const std::string& text, const std::string& prefix, size_t minimum) {
    return text.rfind(prefix, 0) == 0 && text.size() >= prefix.size() + minimum &&
        std::all_of(text.begin() + static_cast<std::ptrdiff_t>(prefix.size()), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}
bool video_name(const std::string& name) {
    const auto split = name.find('/');
    if (split == std::string::npos || name.find('/', split + 1) != std::string::npos || name.size() < 4 ||
        (name.substr(name.size() - 4) != ".mp4" && name.substr(name.size() - 4) != ".mkv")) return false;
    return numbered(name.substr(0, split), "hour-", 4) && integer(name.substr(5, split - 5)) > 0 &&
        numbered(name.substr(split + 1, name.size() - split - 5), "video-", 6);
}
// JsonRecord가 전체 배열의 JSON 문법을 먼저 검사한 후, 최상위 객체들의 경계만 찾아 복사한다.
std::vector<std::string> objects(const std::string& array) {
    need(!array.empty() && array.front() == '[' && array.back() == ']', "Direct result files must be an array");
    std::vector<std::string> out; size_t begin = 0; int depth = 0; bool quoted = false, escaped = false;
    for (size_t i = 1; i + 1 < array.size(); ++i) {
        const char c = array[i];
        if (quoted) { if (escaped) escaped = false; else if (c == '\\') escaped = true; else if (c == '"') quoted = false; continue; }
        if (c == '"') { need(depth > 0, "Invalid direct file array member"); quoted = true; }
        else if (c == '{') { if (depth++ == 0) begin = i; }
        else if (c == '}') { need(depth > 0, "Invalid direct file object"); if (--depth == 0) out.push_back(array.substr(begin, i - begin + 1)); }
        else if (depth == 0) need(c == ',' || c == ' ' || c == '\r' || c == '\n' || c == '\t', "Direct files array contains a non-object");
    }
    need(depth == 0 && !quoted, "Truncated direct file object"); return out;
}
bool next_line(std::ifstream& input, std::string& line) {
    line.clear(); char c = 0;
    while (input.get(c)) { if (c == '\n') { if (!line.empty() && line.back() == '\r') line.pop_back(); return true; } line += c; need(line.size() <= 1024 * 1024, "Oversize direct recording JSONL row"); }
    need(input.eof(), "Direct recording metadata read failed");
    need(line.empty(), "Truncated direct recording metadata row"); return false;
}
class Sha256 {
    BCRYPT_ALG_HANDLE algorithm_ = nullptr; BCRYPT_HASH_HANDLE hash_ = nullptr;
public:
    Sha256() { need(BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0, "SHA256 unavailable");
        if (BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, 0) != 0) { BCryptCloseAlgorithmProvider(algorithm_, 0); algorithm_ = nullptr; throw std::runtime_error("SHA256 initialization failed"); } }
    ~Sha256() { if (hash_) BCryptDestroyHash(hash_); if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0); }
    Sha256(const Sha256&) = delete; Sha256& operator=(const Sha256&) = delete;
    void row(const std::string& line) { need(line.size() <= (std::numeric_limits<ULONG>::max)(), "Oversize SHA256 input");
        need(BCryptHashData(hash_, reinterpret_cast<PUCHAR>(const_cast<char*>(line.data())), static_cast<ULONG>(line.size()), 0) == 0, "SHA256 update failed");
        UCHAR newline = '\n'; need(BCryptHashData(hash_, &newline, 1, 0) == 0, "SHA256 update failed"); }
    std::string finish() { std::array<UCHAR, 32> bytes{}; need(BCryptFinishHash(hash_, bytes.data(), static_cast<ULONG>(bytes.size()), 0) == 0, "SHA256 finish failed");
        std::ostringstream out; out << std::hex << std::setfill('0'); for (auto b : bytes) out << std::setw(2) << static_cast<unsigned>(b); return out.str(); }
};
struct ReadGuard {
    std::vector<HANDLE> handles;
    ~ReadGuard() { for (const auto handle : handles) CloseHandle(handle); }
    void lock(const fs::path& root) {
        const auto path = inside(root, "archive.lock");
        const auto handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        need(handle != INVALID_HANDLE_VALUE, "Another archive/restore/verification operation holds this session"); handles.push_back(handle);
    }
    void protect(const fs::path& file) {
        need(plain(file) && fs::is_regular_file(file), "Direct recording input is missing");
        const auto handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        need(handle != INVALID_HANDLE_VALUE, "Direct recording input is being modified or is unreadable"); handles.push_back(handle);
    }
};
fs::path adjacent_ffmpeg() {
    std::wstring module(32768, L'\0'); const DWORD n = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    need(n && n < module.size(), "Cannot locate FFmpeg runtime"); module.resize(n); return fs::path(module).parent_path() / L"ffmpeg.exe";
}
struct TemporaryLog {
    fs::path file;
    TemporaryLog() { wchar_t directory[MAX_PATH]{}, path[MAX_PATH]{}; need(GetTempPathW(MAX_PATH, directory) && GetTempFileNameW(directory, L"prv", 0, path), "Cannot create verification diagnostic"); file = path; }
    ~TemporaryLog() { std::error_code error; fs::remove(file, error); }
};
struct FileRows {
    std::int64_t count = 0, first = 0;
    std::unique_ptr<Sha256> digest = std::make_unique<Sha256>();
    std::string hash;
};
} // namespace

bool is_direct_h264_session(const std::filesystem::path& session) {
    const auto path = session / "recording-start.json";
    if (!plain(path)) return false;
    const auto text = read_small(path); const JsonRecord start(text);
    return start.get("recording_pipeline") == "direct_h264" || start.get("schema_version") == "5" || start.get("schema_version") == "6";
}

DirectRecordingState read_direct_recording_result(const std::filesystem::path& session) {
    need(plain(session) && fs::is_directory(session), "Direct session folder is missing/unsafe");
    const auto start_text = read_small(inside(session, "recording-start.json")); const JsonRecord start(start_text);
    const auto schema = start.integer("schema_version");
    const bool matroska = schema == 6;
    need((schema == 5 || matroska) && start.get("recording_pipeline") == "direct_h264" &&
         start.get("codec") == "H264" && start.get("staging_video") == "false" && start.get("post_stop_reencode") == "false" &&
         start.get("layout") == "hourly_v1" && start.integer("segment_seconds") == 1800 && start.integer("group_seconds") == 3600,
         "Unsupported direct recording start contract");
    DirectRecordingState state;
    state.start_schema_version = schema;
    state.container = matroska ? "matroska" : "mp4";
    state.output_timestamp_unit_us = matroska ? 1000 : 1;
    if(matroska)need(start.get("container") == state.container && start.get("muxer") == "ffmpeg_matroska" &&
        start.get("archive_format") == "h264_mkv" && start.integer("output_timestamp_unit_us") == state.output_timestamp_unit_us &&
        start.get("output_timestamp_rounding") == "nearest_ties_away_from_zero", "Unsupported direct Matroska time/container contract");
    const auto width = start.integer("width"), height = start.integer("height");
    need(width > 0 && height > 0 && width <= INT_MAX && height <= INT_MAX, "Invalid direct recording dimensions");
    state.width = static_cast<int>(width); state.height = static_cast<int>(height);
    const auto text = read_small(inside(session, "recording-result.json")); const JsonRecord result(text);
    const auto pipeline = result.get("recording_pipeline").empty() ? result.get("pipeline") : result.get("recording_pipeline");
    need(result.integer("schema_version") == (matroska ? 2 : 1) && pipeline == "direct_h264" && result.get("codec") == "H264" &&
         (result.get("pipeline").empty() || result.get("pipeline") == pipeline), "Unsupported direct recording result contract");
    if(matroska)need(result.get("container") == state.container && result.integer("output_timestamp_unit_us") == state.output_timestamp_unit_us,
        "Direct result/start container or time unit differs");
    state.state = result.get("state"); need(state.state == "finalized" || state.state == "incomplete", "Unknown direct recording result state");
    state.codec = result.get("codec"); state.encoder = result.get("encoder"); state.stop_reason = result.get("stop_reason"); state.error = result.get("error");
    state.verification_state = result.get("verification_state");
    const bool container_counts = state.verification_state == "encoder_and_container_counts";
    need(container_counts || state.verification_state == "encoder_counts_only", "Unsupported direct recording verification declaration");
    state.target_bitrate_mbps = nonnegative(result, "target_bitrate_mbps");
    need(state.target_bitrate_mbps >= 1 && state.target_bitrate_mbps <= 1000 && state.target_bitrate_mbps == start.integer("target_bitrate_mbps"), "Direct result/start bitrate differs");
    state.start_unix_us = result.integer("start_unix_us"); need(state.start_unix_us == start.integer("start_unix_us"), "Direct result/start time differs");
    state.end_unix_us = result.integer("end_unix_us"); state.elapsed_us = nonnegative(result, "elapsed_us");
    state.frames_submitted = nonnegative(result, "frames_submitted"); state.frames_encoded = nonnegative(result, "frames_encoded");
    if (!result.get("frames_logged").empty()) state.frames_logged = nonnegative(result, "frames_logged");
    if (container_counts || !result.get("frames_muxed").empty()) state.frames_muxed = nonnegative(result, "frames_muxed");
    if (!result.get("width").empty()) need(result.integer("width") == state.width && result.integer("height") == state.height, "Direct result/start dimensions differ");
    state.events_registered = nonnegative(result, "events_registered"); state.events_completed = nonnegative(result, "events_completed");
    need(state.events_completed <= state.events_registered, "Completed direct event count exceeds registered events");
    state.known_capture_dropped_frames = nonnegative(result, "known_capture_dropped_frames"); state.capture_gaps = nonnegative(result, "capture_gaps");
    if (result.get("known_queue_overflow_frames") != "null") state.known_queue_overflow_frames = nonnegative(result, "known_queue_overflow_frames");
    state.known_capture_loss_count_complete = parse_boolean(result, "known_capture_loss_count_complete");
    std::set<std::string> names; std::int64_t submitted = 0, encoded = 0, muxed = 0;
    for (const auto& object : objects(result.raw("files"))) {
        const JsonRecord row(object); DirectRecordingFile file; file.video_file = row.get("video_file");
        need(video_name(file.video_file) && fs::u8path(file.video_file).extension() == (matroska ? L".mkv" : L".mp4") &&
            names.insert(file.video_file).second, "Invalid/duplicate direct video path"); inside(session, file.video_file);
        file.frames_submitted = nonnegative(row, "frames_submitted"); file.frames_encoded = nonnegative(row, "frames_encoded");
        if (container_counts || !row.get("frames_muxed").empty()) file.frames_muxed = nonnegative(row, "frames_muxed");
        file.bytes = nonnegative(row, "bytes"); file.playback_duration_us = nonnegative(row, "playback_duration_us");
        file.finalized = parse_boolean(row, "finalized"); file.encoder = row.get("encoder");
        if (state.state == "finalized") need(file.finalized && file.frames_submitted == file.frames_encoded, "Finalized direct file has incomplete encoder counts");
        if (file.finalized) {
            // 새 MKV와 이전 MP4 모두 정상 마감 선언만 신뢰하지 않고 실제 영상 블록 범위를 대조한다.
            const auto actual = inspect_direct_h264_file(inside(session, file.video_file));
            need(actual.complete && actual.bytes == static_cast<std::uint64_t>(file.bytes) &&
                 actual.muxed_frames == static_cast<std::uint64_t>(file.frames_encoded), "Direct video structure/size/frame count differs from its finalization record");
            need(!file.frames_muxed || static_cast<std::uint64_t>(*file.frames_muxed) == actual.muxed_frames, "Direct video muxed count differs from its finalization record");
            file.frames_muxed = static_cast<std::int64_t>(actual.muxed_frames);
        }
        if (file.frames_muxed) add(muxed, *file.frames_muxed);
        add(submitted, file.frames_submitted); add(encoded, file.frames_encoded); state.files.push_back(std::move(file));
    }
    need(submitted == state.frames_submitted && encoded == state.frames_encoded, "Direct result file/global counts differ");
    if (state.frames_muxed) need(muxed == *state.frames_muxed, "Direct result file/global muxed counts differ");
    if (state.state == "finalized") { need(muxed == encoded, "Finalized direct result has missing video samples"); state.frames_muxed = muxed; }
    if (state.state == "finalized") need(submitted == encoded && (!state.frames_logged || *state.frames_logged == encoded) && state.events_registered == state.events_completed && state.error.empty(), "Finalized direct result is incomplete");
    return state;
}

DirectVerificationResult verify_direct_recording(const std::filesystem::path& session,
    const std::filesystem::path& ffmpeg, bool write_report, const std::function<bool()>& cancelled,
    const std::function<void(std::int64_t)>& progress) {
    DirectVerificationResult result;
    try {
        pulse(cancelled); need(plain(session) && fs::is_directory(session), "Direct session folder is missing/unsafe");
        const auto root = fs::canonical(session); auto guard = std::make_shared<ReadGuard>(); guard->lock(root); result.read_guard = guard;
        for (const auto* name : {"recording-start.json", "recording-result.json", "blackbox.jsonl"}) guard->protect(inside(root, name));
        const auto state = read_direct_recording_result(root); result.incomplete = state.state != "finalized" || plain(root / "incomplete.marker");
        need(!result.incomplete, "Direct recording is incomplete; encoder finalization is not confirmed");
        std::map<std::string, FileRows> counts; std::vector<std::string> order;
        std::ifstream blackbox(inside(root, "blackbox.jsonl"), std::ios::binary);
        std::string line, last_file; bool started = false, stopped = false; std::int64_t elapsed = 0, registered = 0, completed = 0;
        std::set<std::int64_t> active_events; std::int64_t last_event = 0;
        struct Range { std::string file; std::int64_t first = 0, last = 0; }; std::vector<Range> ranges;
        while (next_line(blackbox, line)) {
            pulse(cancelled); const JsonRecord row(line); const auto event = row.get("event");
            need(!event.empty() && !stopped, "Missing event or row after direct recording stop");
            if (!started) {
                need(event == "recording_start" && row.integer("schema_version") == state.start_schema_version && row.get("recording_pipeline") == "direct_h264" &&
                     row.get("codec") == "H264" && row.integer("start_unix_us") == state.start_unix_us && row.integer("target_bitrate_mbps") == state.target_bitrate_mbps,
                     "Direct blackbox start differs from session result"); started = true; continue;
            }
            need(event != "recording_start", "Duplicate direct recording start");
            if (event == "frame") {
                const auto file = row.get("video_file"); need(video_name(file) && row.get("source_file") == file && row.get("archive_file") == file, "Invalid direct frame path mapping");
                need(row.integer("frame") == result.logged_frames && row.integer("elapsed_us") >= elapsed, "Direct frame sequence/time changed"); elapsed = row.integer("elapsed_us");
                if (file != last_file) { need(counts.count(file) == 0, "Direct recording revisits a closed file"); counts[file].first = result.logged_frames; order.push_back(file); last_file = file; }
                auto& entry = counts.at(file); need(row.integer("file_frame") == entry.count, "Direct file frame sequence changed"); entry.digest->row(line); ++entry.count; ++result.logged_frames;
            } else if (event == "recording_stop") {
                need(row.get("clean") == "true" && row.integer("frames") == result.logged_frames && row.integer("elapsed_us") >= elapsed, "Direct stop frame count/status mismatch"); stopped = true;
            } else if (event == "event_registered") {
                const auto id = row.integer("event_id"); need(id > last_event && active_events.size() < 128, "Invalid direct event registration"); active_events.insert(id); last_event = id; ++registered;
            } else if (event == "event_completed") { need(active_events.erase(row.integer("event_id")) == 1, "Unregistered direct event completion"); ++completed;
            } else if (event == "event_segment") {
                const auto file = row.get("video_file"); need(row.get("source_file") == file && row.get("archive_file") == file, "Direct event video mapping changed");
                ranges.push_back({file, row.integer("first_frame"), row.integer("last_frame_inclusive")});
            }
        }
        need(started && stopped && active_events.empty() && result.logged_frames == state.frames_encoded && registered == state.events_registered && completed == state.events_completed,
             "Direct blackbox/result final counts or events differ");
        need(order.size() == state.files.size(), "Direct result/file log list differs");
        for (auto& entry : counts) entry.second.hash = entry.second.digest->finish();
        for (const auto& range : ranges) need(counts.count(range.file) && range.first >= 0 && range.last >= range.first && range.last < counts.at(range.file).count, "Direct event range references unavailable frames");
        const auto executable = ffmpeg.empty() ? adjacent_ffmpeg() : ffmpeg; const auto probe = executable.parent_path() / "ffprobe.exe";
        need(fs::is_regular_file(probe), "FFprobe is missing for explicit direct recording verification");
        for (size_t index = 0; index < state.files.size(); ++index) {
            pulse(cancelled); const auto& file = state.files[index]; need(file.video_file == order[index], "Direct result file order differs from frame log");
            const auto& expected = counts.at(file.video_file); need(expected.count == file.frames_encoded, "Direct per-file encoder/frame counts differ");
            const auto video = inside(root, file.video_file); guard->protect(video);
            need(file.bytes > 0 && fs::file_size(video) == static_cast<std::uintmax_t>(file.bytes), "Direct video size differs from finalization record");
            auto frames_path = video; frames_path.replace_extension(".frames.jsonl"); auto csv_path = video; csv_path.replace_filename(video.stem().wstring() + L"_log.csv");
            guard->protect(frames_path); guard->protect(csv_path);
            std::ifstream frames(frames_path, std::ios::binary), csv(csv_path, std::ios::binary);
            std::string csv_line; need(next_line(csv, csv_line) && csv_line.rfind("frame,session_elapsed_sec,rosc_elapsed_sec,video_file,file_frame,file_pts_sec,", 0) == 0, "Direct CSV header is missing");
            std::int64_t decoded = 0, previous_pts = -1; bool stream_seen = false; Sha256 digest; std::string pending;
            const auto consume = [&](const std::string& record) {
                if (record.empty()) return;
                std::istringstream fields(record); std::string kind, cell; std::getline(fields, kind, '|'); std::map<std::string, std::string> values;
                while (std::getline(fields, cell, '|')) { if (cell == "side_data") continue; const auto at = cell.find('='); need(at != std::string::npos, "Invalid direct FFprobe output"); values.emplace(cell.substr(0, at), cell.substr(at + 1)); }
                if (kind == "stream") {
                    need(!stream_seen && values["codec_name"] == "h264" && values["time_base"] == (state.container == "matroska" ? "1/1000" : "1/1000000") && integer(values["width"]) == state.width && integer(values["height"]) == state.height, "Direct H264 stream format differs"); stream_seen = true; return;
                }
                need(kind == "frame" && decoded < expected.count, "Unexpected direct decoded frame");
                const auto ticks = integer(values["pts"]);
                need(ticks >= 0 && ticks <= (std::numeric_limits<std::int64_t>::max)() / state.output_timestamp_unit_us, "Invalid direct decoded timestamp");
                const auto pts = ticks * state.output_timestamp_unit_us;
                need(pts > previous_pts && integer(values["width"]) == state.width && integer(values["height"]) == state.height, "Direct decoded PTS/dimensions differ"); previous_pts = pts;
                std::string frame_line; need(next_line(frames, frame_line), "Direct frame JSONL ended before video"); const JsonRecord row(frame_line);
                need(row.get("event") == "frame" && row.get("video_file") == file.video_file && row.get("source_file") == file.video_file && row.get("archive_file") == file.video_file &&
                     row.integer("file_frame") == decoded && row.integer("frame") == expected.first + decoded && row.integer("file_pts_us") == pts, "Direct video/frame identity or PTS mismatch");
                if(state.container == "matroska"){
                    const auto source_pts = nonnegative(row,"source_file_pts_us"), origin = nonnegative(row,"file_origin_elapsed_us");
                    const auto elapsed_us = nonnegative(row,"elapsed_us");
                    need(elapsed_us >= origin && elapsed_us - origin == source_pts && h264_mkv_pts_us(source_pts) == pts,
                        "Direct Matroska source time/rounded playback PTS mismatch");
                }
                need(next_line(csv, csv_line), "Direct CSV ended before video"); std::istringstream csv_fields(csv_line); std::vector<std::string> columns;
                while (std::getline(csv_fields, cell, ',')) columns.push_back(cell);
                need(columns.size() >= 6 && columns[0] == row.get("frame") && columns[3] == file.video_file && columns[4] == row.get("file_frame"), "Direct CSV/frame identity mismatch");
                std::istringstream time(columns[5]); time.imbue(std::locale::classic()); double seconds = 0; time >> seconds;
                need(bool(time) && std::abs(seconds * 1000000.0 - static_cast<double>(pts)) < 0.01, "Direct CSV/frame PTS mismatch");
                digest.row(frame_line); ++decoded; ++result.frames_verified; if (progress) progress(result.frames_verified);
            };
            TemporaryLog diagnostic;
            const auto process = run_ffmpeg(probe, {L"-v", L"error", L"-err_detect", L"explode", L"-select_streams", L"v:0", L"-show_frames", L"-show_entries",
                L"stream=codec_name,width,height,time_base:frame=pts,width,height", L"-of", L"compact=p=1:nk=0", video.wstring()}, diagnostic.file, cancelled,
                [&](const unsigned char* bytes, size_t size) { pending.append(reinterpret_cast<const char*>(bytes), size); size_t end = 0;
                    while ((end = pending.find('\n')) != std::string::npos) { pulse(cancelled); auto record = pending.substr(0, end); if (!record.empty() && record.back() == '\r') record.pop_back(); consume(record); pending.erase(0, end + 1); }
                    need(pending.size() < 65536, "Oversize direct FFprobe output line"); });
            if (process.cancelled) throw Cancelled();
            need(process.exit_code == 0 && process.error.empty(), "Direct H264 decode/PTS inspection failed: " + process.error);
            if (!pending.empty()) consume(pending);
            need(stream_seen && decoded == expected.count && !next_line(frames, line) && !next_line(csv, csv_line) && digest.finish() == expected.hash,
                 "Direct video/frame/blackbox counts or metadata digest differ");
            result.videos.push_back(video);
        }
        result.success = true;
    } catch (const Cancelled& error) { result.cancelled = true; result.error = error.what(); }
    catch (const std::exception& error) { result.error = error.what(); }
    if (write_report) {
        try {
            const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            result.report_path = session / ("direct-verification-" + std::to_string(stamp) + "-" + std::to_string(GetCurrentProcessId()) + ".json");
            need(!fs::exists(result.report_path), "Direct verification report already exists");
            std::ofstream output(result.report_path, std::ios::binary);
            output << std::boolalpha << "{\"schema_version\":1,\"pipeline\":\"direct_h264\",\"verified\":" << result.success
                << ",\"incomplete\":" << result.incomplete << ",\"cancelled\":" << result.cancelled << ",\"frames_verified\":" << result.frames_verified
                << ",\"logged_frames\":" << result.logged_frames << ",\"verification_scope\":\"decoded_count_pts_dimensions_and_frame_logs\",\"video_reencoded\":false,\"pixel_lossless\":false,\"originals_modified\":false,\"error\":" << pigrec_json::quoted(result.error) << "}\n";
            output.close(); need(bool(output), "Could not write direct verification report");
        } catch (const std::exception& error) { result.success = false; result.error += "; " + std::string(error.what()); }
    }
    return result;
}
