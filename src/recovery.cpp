// 현재 H.264 MKV, 기존 MP4 또는 구형 수집 원본을 세션 형식에 맞게 읽어 영상/로그의 일관성을 점검한다.
// 원본 영상이나 로그를 수정하지 않으며 요청 시 별도 recovery-report 파일만 작성한다.
// 구형 수집 원본은 완전한 패킷 접두 구간도 확인한다. 손상 바이트 수리나 손실된 픽셀 복원 기능은 아니다.
// PNG 내보내기와 독립 기준 SHA256 검증은 restore 모듈의 책임이다.

#include "recorder.h"
#include "json_record.h"
#include "ffmpeg_process.h"
#include "direct_verify.h"
#include <algorithm>
#include <array>
#include <bcrypt.h>
#include <cctype>
#include <charconv>
#include <climits>
#include <cmath>
#include <iomanip>
#include <locale>
#include <map>
#include <opencv2/videoio.hpp>
#include <set>
#include <sstream>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using pigrec_json::JsonRecord;
struct SegmentReport {
    std::string file, issue;
    std::int64_t logged = 0, recovered = 0;
    bool valid = true, native = false, archived = false;
};
bool numbered_name(const std::string& name, const std::string& prefix, int width, std::int64_t& number) {
    if (name.size() < prefix.size() + static_cast<size_t>(width) || name.rfind(prefix, 0) != 0) return false;
    const auto first = name.data() + prefix.size(), last = name.data() + name.size();
    const auto value = std::from_chars(first, last, number);
    if (value.ec != std::errc{} || value.ptr != last || number < 0) return false;
    std::ostringstream canonical;
    canonical.imbue(std::locale::classic());
    canonical << prefix << std::setfill('0') << std::setw(width) << number;
    return canonical.str() == name;
}
bool hourly_source(const std::string& name) {
    const auto slash = name.find('/');
    if (slash == std::string::npos || name.find('/', slash + 1) != std::string::npos ||
        name.size() < 4 || name.substr(name.size() - 4) != ".mkv") return false;
    std::int64_t hour = 0, bucket = 0;
    return numbered_name(name.substr(0, slash), "hour-", 4, hour) && hour > 0 &&
           numbered_name(name.substr(slash + 1, name.size() - slash - 5), "video-", 6, bucket) &&
           hour == bucket / 2 + 1;
}
bool reparse_point(const fs::path& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}
void require(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
std::string small_text(const fs::path& path) {
    require(!reparse_point(path) && fs::is_regular_file(path) && fs::file_size(path) <= 1024 * 1024,
            "Missing, unsafe or oversized archive metadata: " + path.filename().u8string());
    std::ifstream input(path, std::ios::binary);
    require(bool(input), "Cannot open archive metadata");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
std::string file_sha256(const fs::path& path, const std::function<void()>& pulse) {
    struct Digest {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        std::vector<unsigned char> object;
        ~Digest() { if (hash) BCryptDestroyHash(hash); if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); }
    } digest;
    require(!reparse_point(path) && fs::is_regular_file(path), "Missing or unsafe archive verification file");
    require(BCryptOpenAlgorithmProvider(&digest.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0, "Cannot initialize archive SHA256");
    DWORD bytes = 0, object_size = 0;
    require(BCryptGetProperty(digest.algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size), &bytes, 0) >= 0,
            "Cannot read SHA256 properties");
    digest.object.resize(object_size);
    require(BCryptCreateHash(digest.algorithm, &digest.hash, digest.object.data(), object_size, nullptr, 0, 0) >= 0, "Cannot create archive SHA256");
    std::ifstream input(path, std::ios::binary);
    require(bool(input), "Cannot read archive verification file");
    std::array<unsigned char, 65536> buffer{};
    while (input) {
        pulse();
        input.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        require(BCryptHashData(digest.hash, buffer.data(), static_cast<ULONG>(input.gcount()), 0) >= 0, "Archive SHA256 update failed");
    }
    require(input.eof(), "Archive SHA256 read failed");
    std::array<unsigned char, 32> result{};
    require(BCryptFinishHash(digest.hash, result.data(), static_cast<ULONG>(result.size()), 0) >= 0, "Archive SHA256 finish failed");
    // 해시 객체의 backing buffer보다 먼저 해시 핸들을 해제한다.
    BCryptDestroyHash(digest.hash); digest.hash = nullptr;
    std::ostringstream text;
    text << std::hex << std::setfill('0');
    for (auto byte : result) text << std::setw(2) << static_cast<unsigned>(byte);
    return text.str();
}
std::int64_t integer_text(const std::string& text) {
    std::int64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    require(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size(), "Invalid archive frame timestamp");
    return value;
}
fs::path adjacent_ffprobe() {
    std::wstring module(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    require(size && size < module.size(), "Cannot locate bundled ffprobe");
    module.resize(size);
    return fs::path(module).parent_path() / L"ffprobe.exe";
}
struct TemporaryProbeLog {
    fs::path directory, file;
    TemporaryProbeLog() {
        const auto root = fs::temp_directory_path();
        const auto prefix = "pigrec-inspect-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(FrameTime::now().unix_us);
        for (unsigned suffix = 0; ; ++suffix) {
            directory = root / (prefix + "-" + std::to_string(suffix));
            if (fs::create_directory(directory)) break;
        }
        file = directory / "ffprobe.log";
    }
    ~TemporaryProbeLog() {
        std::error_code ignored;
        fs::remove(file, ignored);
        fs::remove(directory, ignored); // 자신이 만든 빈 폴더만 지우며 재귀 삭제하지 않는다.
    }
};
// 구형 후처리 세션에서 삭제된 수집 원본 대신 최종 MP4를 점검한다. verified 선언만으로 성공시키지 않는다.
std::vector<std::int64_t> inspect_archive(const fs::path& session, const std::string& source,
                                        std::int64_t session_frames, const fs::path& probe,
                                        const std::function<void()>& pulse, cv::Size expected_size) {
    require(hourly_source(source), "Unsafe archive source path");
    const auto base = source.substr(0, source.size() - 4);
    const auto folder = (session / fs::u8path(source)).parent_path();
    require(!reparse_point(folder) && fs::is_directory(folder), "Unsafe archive hour directory");
    const auto session_text = small_text(session / "h264-archive.json");
    const JsonRecord status(session_text);
    require(status.integer("schema_version") == 1 && status.get("state") == "complete" &&
            status.integer("frames_verified") == session_frames, "H.264 archive is not complete for this session");
    const auto manifest_name = base + ".h264.json";
    require(status.raw("segments").find(pigrec_json::quoted(manifest_name)) != std::string::npos,
            "Archive segment is absent from the completed session manifest");
    const auto metadata = small_text(session / fs::u8path(manifest_name));
    const JsonRecord manifest(metadata);
    require(manifest.integer("schema_version") == 1 && manifest.get("state") == "verified" &&
            manifest.get("source_file") == source && manifest.get("archive_file") == base + ".mp4" &&
            manifest.get("reference_file") == base + ".decoded.sha256" && manifest.get("time_base") == "1/1000000" &&
            manifest.get("encoder") == "libx264" && manifest.get("pixel_lossless") == "false" &&
            manifest.get("reference_scope") == "decoded_lossy_archive" && manifest.get("source_removed") == "true" &&
            manifest.get("source_preserved") == "false", "Invalid finalized H.264 segment metadata");
    const auto count = manifest.integer("frame_count");
    require(count > 0 && manifest.integer("width") == expected_size.width && manifest.integer("height") == expected_size.height,
            "Empty or incorrectly sized finalized H.264 segment");
    const auto archive = session / fs::u8path(base + ".mp4");
    require(file_sha256(archive, pulse) == manifest.get("archive_sha256"), "Final H.264 archive SHA256 mismatch");
    require(file_sha256(session / fs::u8path(base + ".frames.jsonl"), pulse) == manifest.get("source_frames_jsonl_sha256"),
            "Original frame metadata SHA256 differs from finalized archive");
    require(file_sha256(session / fs::u8path(base + ".decoded.sha256"), pulse) == manifest.get("reference_sha256"),
            "Decoded archive reference SHA256 mismatch");
    const auto executable = probe.empty() ? adjacent_ffprobe() : probe;
    require(fs::is_regular_file(executable), "Bundled ffprobe executable is missing; final archive timestamps cannot be verified");
    TemporaryProbeLog diagnostic;
    std::vector<std::int64_t> pts;
    std::string pending;
    bool stream_seen = false;
    const auto consume_line = [&](std::string line) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) return;
        std::istringstream cells(line);
        std::string kind, cell;
        std::getline(cells, kind, '|');
        std::map<std::string, std::string> values;
        while (std::getline(cells, cell, '|')) {
            const auto equals = cell.find('=');
            if (cell == "side_data") continue;
            require(equals != std::string::npos, "Unexpected ffprobe frame output");
            values.emplace(cell.substr(0, equals), cell.substr(equals + 1));
        }
        if (kind == "frame") {
            require(pts.size() < static_cast<std::uint64_t>(count), "Final archive has unexpected extra decoded frames");
            const auto value = integer_text(values["pts"]);
            require(value >= 0 && (pts.empty() || value >= pts.back()), "Final archive presentation frame order changed");
            pts.push_back(value);
        } else if (kind == "stream") {
            require(!stream_seen && values["codec_name"] == "h264" && values["time_base"] == "1/1000000" &&
                    integer_text(values["width"]) == manifest.integer("width") &&
                    integer_text(values["height"]) == manifest.integer("height"), "Final archive video track format differs");
            stream_seen = true;
        } else throw std::runtime_error("Unexpected ffprobe record");
    };
    bool interrupted = false;
    const auto result = run_ffmpeg(executable,
        // B-frame 패킷은 디코딩 순서로 저장된다. 프레임을 디코딩한 표시 순서의 PTS를 대조한다.
        {L"-v", L"error", L"-select_streams", L"v:0", L"-show_frames", L"-show_entries",
         L"stream=codec_name,width,height,time_base:frame=pts", L"-of", L"compact=p=1:nk=0", archive.wstring()},
        diagnostic.file, [&] { try { pulse(); return false; } catch (...) { interrupted = true; return true; } },
        [&](const unsigned char* bytes, std::size_t size) {
            pending.append(reinterpret_cast<const char*>(bytes), size);
            size_t end = 0;
            while ((end = pending.find('\n')) != std::string::npos) {
                pulse(); consume_line(pending.substr(0, end)); pending.erase(0, end + 1);
            }
            require(pending.size() < 65536, "Oversized ffprobe output line");
        });
    if (interrupted) throw std::runtime_error("Inspection cancelled; originals unchanged");
    require(result.exit_code == 0 && !result.cancelled && result.error.empty(), result.error.empty() ? "Final archive timestamp inspection failed" : result.error);
    if (!pending.empty()) consume_line(pending);
    require(stream_seen && pts.size() == static_cast<std::uint64_t>(count), "Final archive decoded frame count differs from verified metadata");
    return pts;
}
// 같은 프레임 기록이 블랙박스와 분할 JSONL에 존재하는지 비교하는 비암호학적 누적 해시이다.
// 무손실 보관/복원의 BGR 픽셀 SHA256과 혼동하지 않는다.
std::uint64_t record_hash(std::uint64_t hash, const std::string &line) {
    for (unsigned char value : line) {
        hash ^= value;
        hash *= 1099511628211ULL;
    }
    // Separate records even if a corruption moves a field across line boundaries.
    return (hash ^ 10U) * 1099511628211ULL;
}
} // namespace
// 읽기 순회 중 취소를 확인하고 원본은 항상 보존한다. 보고서 작성 여부는 호출자가 선택한다.
// 일부 프레임을 읽어도 정상 종료 또는 모든 로그의 일치가 확인되지 않으면 그 상태를 별도로 보고한다.
Recorder::RecoveryReport Recorder::inspect_session(const fs::path &session, bool write_report,
                                                   const std::function<bool()> &cancelled, const fs::path& ffprobe_exe) {
    RecoveryReport result;
    result.incomplete = true;
    std::vector<SegmentReport> segments;
    std::vector<std::string> issues;
    bool clean_stop = false;
    bool hourly_layout = false;
    cv::Size session_size;
    std::int64_t stop_frames = -1, blackbox_frames = 0;
    std::map<std::string, std::uint64_t> blackbox_hashes;
    std::set<std::string> declared_sources;
    std::set<std::int64_t> pending_events;
    struct EventRange {
        std::string file;
        std::int64_t first, last;
    };
    std::vector<EventRange> ranges;
    const auto check_cancelled = [&] {
        if (cancelled && cancelled()) {
            result.cancelled = true;
            throw std::runtime_error("Inspection cancelled; originals unchanged");
        }
    };
    try {
        check_cancelled();
        if (is_direct_h264_session(session)) {
            const auto checked = verify_direct_recording(session,
                ffprobe_exe.empty() ? fs::path{} : ffprobe_exe.parent_path() / "ffmpeg.exe", write_report, cancelled);
            result.incomplete = checked.incomplete; result.cancelled = checked.cancelled;
            result.video_valid = checked.success; result.logged_frames = checked.logged_frames;
            result.recovered_frames = checked.frames_verified; result.report_path = checked.report_path;
            result.summary = checked.success ? "Direct H264 decoded frame count, presentation PTS, dimensions and frame logs agree; no original pixel hash comparison"
                                             : "Direct H264 inspection failed: " + checked.error;
            return result;
        }
        if (!fs::is_directory(session))
            throw std::runtime_error("Session directory does not exist");
        std::ifstream blackbox(session / "blackbox.jsonl", std::ios::binary);
        std::string line;
        if (!blackbox)
            issues.push_back("blackbox.jsonl is missing or unreadable");
        while (std::getline(blackbox, line)) {
            check_cancelled();
            try {
                JsonRecord record(line);
                const auto type = record.get("event");
                if (type == "recording_start" && record.get("codec") == "H264") {
                    if (record.integer("schema_version") != 4 || record.get("layout") != "hourly_v1")
                        throw std::runtime_error("Unsupported hourly recording schema/layout");
                    hourly_layout = true;
                    const auto width = record.integer("width"), height = record.integer("height");
                    if (width <= 0 || height <= 0 || width > INT_MAX || height > INT_MAX)
                        throw std::runtime_error("Invalid hourly capture dimensions");
                    session_size = cv::Size(static_cast<int>(width), static_cast<int>(height));
                }
                if (hourly_layout && (type == "frame" || type == "segment_opened" || type == "segment_closed" ||
                                      type == "event_segment")) {
                    const auto source = record.get("video_file");
                    if (!hourly_source(source) || record.get("source_file") != source ||
                        record.get("archive_file") != source.substr(0, source.size() - 4) + ".mp4")
                        throw std::runtime_error("Invalid hourly source/archive path mapping");
                    declared_sources.insert(source);
                }
                if (type == "frame") {
                    if (record.integer("frame") != blackbox_frames)
                        throw std::runtime_error("session frame order mismatch");
                    auto &hash = blackbox_hashes[record.get("video_file")];
                    hash = record_hash(hash, line);
                    ++blackbox_frames;
                } else if (type == "recording_stop") {
                    clean_stop = record.get("clean") == "true";
                    stop_frames = record.integer("frames");
                } else if (type == "event_registered")
                    pending_events.insert(record.integer("event_id"));
                else if (type == "event_completed")
                    pending_events.erase(record.integer("event_id"));
                else if (type == "event_segment")
                    ranges.push_back({record.get("video_file"), record.integer("first_frame"),
                                      record.integer("last_frame_inclusive")});
            } catch (const std::exception &e) {
                issues.push_back(std::string("Invalid blackbox tail/record: ") + e.what());
                break;
            }
        }
        // 미완료 표시와 정상 recording_stop 기록을 함께 확인한다. 종료 표시는 영상 가독성과 별개이다.
        result.incomplete = fs::exists(session / "incomplete.marker") || !clean_stop;
        std::map<std::string, std::int64_t> decoded_counts;
        std::map<std::string, std::vector<std::int64_t>> archive_pts;
        std::vector<fs::path> videos;
        for (const auto &entry : fs::directory_iterator(session)) {
            check_cancelled();
            if (!hourly_layout) {
                if (entry.is_regular_file() && entry.path().extension() == L".mkv") videos.push_back(entry.path());
                continue;
            }
            // 임의 재귀 탐색 대신 생성 규칙에 맞는 시간 폴더 한 단계만 검사한다. 링크를 따라가지 않는다.
            std::int64_t hour = 0;
            if (!numbered_name(entry.path().filename().u8string(), "hour-", 4, hour) || hour <= 0) continue;
            if (reparse_point(entry.path()) || !entry.is_directory()) {
                issues.push_back("Unsafe hourly recording directory: " + entry.path().filename().u8string());
                continue;
            }
            for (const auto& file : fs::directory_iterator(entry.path())) {
                check_cancelled();
                const auto relative = entry.path().filename().generic_u8string() + "/" + file.path().filename().generic_u8string();
                if (file.path().extension() != L".mkv") continue;
                if (!hourly_source(relative) || reparse_point(file.path()) || !file.is_regular_file()) {
                    issues.push_back("Unsafe or unexpected hourly capture file: " + relative);
                    continue;
                }
                videos.push_back(file.path());
            }
        }
        std::sort(videos.begin(), videos.end());
        if (hourly_layout) {
            std::set<std::string> present;
            for (const auto& video : videos) present.insert(video.lexically_relative(session).generic_u8string());
            for (const auto& source : declared_sources) if (!present.count(source)) {
                try {
                    auto pts = inspect_archive(session, source, blackbox_frames, ffprobe_exe, check_cancelled, session_size);
                    const auto archive = source.substr(0, source.size() - 4) + ".mp4";
                    archive_pts.emplace(archive, std::move(pts));
                    videos.push_back(session / fs::u8path(archive));
                } catch (const std::exception& error) {
                    if (result.cancelled) throw;
                    result.source_unavailable = true;
                    issues.push_back("Capture staging unavailable; archive/retention status is not verified: " + source + "; " + error.what());
                }
            }
        }
        std::sort(videos.begin(), videos.end());
        // 이 구형 수집 분기의 자체 MKV는 패킷/시간 정보를 직접 검사한다. 현재 H.264 MKV는 위의 direct_verify 분기다.
        for (const auto &video : videos) {
            check_cancelled();
            SegmentReport segment;
            std::uint64_t segment_hash = 0;
            segment.file = hourly_layout ? video.lexically_relative(session).generic_u8string() : video.filename().u8string();
            segment.archived = hourly_layout && video.extension() == L".mp4";
            MjpegMkvWriter::Scan scan;
            if (segment.archived) {
                scan.pts_us = archive_pts.at(segment.file);
                segment.file = segment.file.substr(0, segment.file.size() - 4) + ".mkv";
            } else scan = MjpegMkvWriter::inspect(video, true, cancelled);
            if (scan.cancelled) {
                result.cancelled = true;
                throw std::runtime_error("Inspection cancelled; originals unchanged");
            }
            segment.native = scan.native;
            if (scan.native) {
                segment.recovered = static_cast<std::int64_t>(scan.pts_us.size());
                segment.valid = scan.complete;
                segment.issue = scan.issue;
            } else {
                cv::VideoCapture decoded(video.u8string(), cv::CAP_FFMPEG);
                segment.valid = decoded.isOpened();
                if (!segment.valid)
                    segment.issue = segment.archived ? "Final H.264 video cannot be opened" : "Legacy video cannot be opened";
                cv::Mat frame;
                while (decoded.isOpened() && decoded.read(frame)) {
                    check_cancelled();
                    if (segment.archived && frame.size() != session_size) {
                        segment.valid = false;
                        segment.issue = "Final archive decoded dimensions differ from capture";
                    }
                    ++segment.recovered;
                }
                if (segment.archived && segment.recovered != static_cast<std::int64_t>(scan.pts_us.size())) {
                    segment.valid = false;
                    segment.issue += "; final archive decoders disagree on frame count";
                }
            }
            const auto log_parent = hourly_layout ? video.parent_path() : session;
            const auto frames_path = log_parent / (video.stem().u8string() + ".frames.jsonl");
            const auto csv_path = log_parent / (video.stem().u8string() + "_log.csv");
            if (hourly_layout && (reparse_point(frames_path) || reparse_point(csv_path))) {
                segment.valid = false;
                segment.issue = "Hourly frame metadata is missing or uses an unsafe link";
                result.recovered_frames += segment.recovered;
                decoded_counts[segment.file] = segment.recovered;
                segments.push_back(std::move(segment));
                continue;
            }
            std::ifstream frames(frames_path, std::ios::binary);
            if (!frames) {
                segment.valid = false;
                segment.issue += "; frame JSONL missing";
            }
            std::ifstream csv(csv_path, std::ios::binary);
            std::string csv_line;
            if (!std::getline(csv, csv_line) ||
                csv_line.rfind(
                    "frame,session_elapsed_sec,rosc_elapsed_sec,video_file,file_frame,file_pts_sec,", 0) !=
                    0) {
                segment.valid = false;
                segment.issue += "; CSV header missing";
            }
            // 영상 PTS, CSV, 분할 JSONL, 세션 블랙박스가 같은 프레임을 가리키는지 대조한다.
            while (std::getline(frames, line)) {
                check_cancelled();
                try {
                    JsonRecord record(line);
                    if (record.get("event") != "frame" || record.get("video_file") != segment.file ||
                        record.integer("file_frame") != segment.logged)
                        throw std::runtime_error("frame identity/order mismatch");
                    if (hourly_layout && (record.get("source_file") != segment.file ||
                        record.get("archive_file") != segment.file.substr(0, segment.file.size() - 4) + ".mp4"))
                        throw std::runtime_error("hourly source/archive mapping mismatch");
                    if ((scan.native || segment.archived) && segment.logged < static_cast<std::int64_t>(scan.pts_us.size()) &&
                        record.integer("file_pts_us") != scan.pts_us[static_cast<size_t>(segment.logged)])
                        throw std::runtime_error("video/log timestamp mismatch");
                    if (!std::getline(csv, csv_line))
                        throw std::runtime_error("CSV frame missing");
                    std::istringstream fields(csv_line);
                    std::vector<std::string> columns;
                    std::string cell;
                    while (std::getline(fields, cell, ','))
                        columns.push_back(cell);
                    if (columns.size() < 6 || columns[0] != record.get("frame") ||
                        columns[3] != segment.file || columns[4] != record.get("file_frame"))
                        throw std::runtime_error("CSV/JSON frame identity mismatch");
                    std::istringstream pts(columns[5]);
                    pts.imbue(std::locale::classic());
                    double csv_pts = 0;
                    pts >> csv_pts;
                    if (!pts ||
                        ((scan.native || segment.archived) && std::abs(csv_pts * 1000000.0 -
                                                 static_cast<double>(record.integer("file_pts_us"))) > 0.01))
                        throw std::runtime_error("CSV/JSON timestamp mismatch");
                    segment_hash = record_hash(segment_hash, line);
                    ++segment.logged;
                } catch (const std::exception &e) {
                    segment.valid = false;
                    segment.issue += "; " + std::string(e.what());
                    break;
                }
            }
            if (std::getline(csv, csv_line)) {
                segment.valid = false;
                segment.issue += "; unexpected CSV frame tail";
            }
            if (segment.logged != segment.recovered) {
                segment.valid = false;
                segment.issue += "; logged/decodable frame counts differ";
            }
            if (segment_hash != blackbox_hashes[segment.file]) {
                segment.valid = false;
                segment.issue += "; blackbox/per-file frame record content differs";
            }
            result.logged_frames += segment.logged;
            result.recovered_frames += segment.recovered;
            decoded_counts[segment.file] = segment.recovered;
            segments.push_back(std::move(segment));
        }
        if (stop_frames >= 0 && stop_frames != blackbox_frames)
            issues.push_back("Recording stop and blackbox frame counts differ");
        if (!result.source_unavailable && blackbox_frames != result.logged_frames)
            issues.push_back("Session blackbox and per-file frame counts differ");
        for (const auto &range : ranges) {
            check_cancelled();
            auto file = decoded_counts.find(range.file);
            if (result.source_unavailable && file == decoded_counts.end()) continue;
            if (file == decoded_counts.end() || range.first < 0 || range.last < range.first ||
                range.last >= file->second)
                issues.push_back("Event range references unavailable frames in " + range.file);
        }
        if (!pending_events.empty())
            issues.push_back(std::to_string(pending_events.size()) +
                             " events have no completion marker; frame rows retain membership but event "
                             "summaries need review");
        result.video_valid =
            (!segments.empty() || (hourly_layout && clean_stop && blackbox_frames == 0)) && issues.empty() &&
            std::all_of(segments.begin(), segments.end(), [](const auto &s) { return s.valid; });
        result.summary =
            std::string(result.incomplete ? "Incomplete session" : "Closed session") + ": " +
            std::to_string(result.recovered_frames) + " decodable frames / " +
            std::to_string(result.logged_frames) + " logged frames; " +
            (result.video_valid ? "video/log consistency verified" : result.source_unavailable
                 ? "capture staging unavailable; final archive/retention status requires separate verification"
                 : "review recovery report for mismatches");
        // 원본 옆에 새 시각 이름의 보고서를 쓴다. 쓰기 권한이나 최종 경로 길이 문제도 점검 실패로 반환된다.
        if (write_report) {
            check_cancelled();
            result.report_path =
                session / ("recovery-report-" + std::to_string(FrameTime::now().unix_us) + ".json");
            std::ofstream out(result.report_path, std::ios::binary);
            out.imbue(std::locale::classic());
            out << std::boolalpha << "{\"incomplete\":" << result.incomplete
                << ",\"video_valid\":" << result.video_valid << ",\"source_unavailable\":" << result.source_unavailable
                << ",\"logged_frames\":" << result.logged_frames
                << ",\"recovered_frames\":" << result.recovered_frames
                << ",\"originals_modified\":false,\"summary\":" << pigrec_json::quoted(result.summary) << ",\"issues\":[";
            bool comma = false;
            for (const auto &issue : issues) {
                if (comma)
                    out << ',';
                comma = true;
                out << pigrec_json::quoted(issue);
            }
            out << "],\"segments\":[";
            comma = false;
            for (const auto &s : segments) {
                if (comma)
                    out << ',';
                comma = true;
                out << "{\"file\":" << pigrec_json::quoted(s.file) << ",\"native_timestamp_mux\":" << s.native
                    << ",\"final_archive_checked\":" << s.archived
                    << ",\"logged_frames\":" << s.logged << ",\"decodable_frames\":" << s.recovered
                    << ",\"consistent\":" << s.valid << ",\"issue\":" << pigrec_json::quoted(s.issue) << '}';
            }
            out << "]}\n";
            out.close();
            if (!out)
                throw std::runtime_error("Could not write separate recovery report");
        }
    } catch (const std::exception &e) {
        result.video_valid = false;
        result.summary = result.cancelled ? e.what() : std::string("Recovery inspection failed: ") + e.what();
    }
    return result;
}
