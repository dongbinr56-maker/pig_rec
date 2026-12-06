// 구형 schema 4의 손실 H.264 MP4 후처리 경로. 현재 MKV 직접 저장과 RGB 무손실 보관 경로는 별도이다.
// 독립 디코딩/메타데이터 검증이 끝난 결과만 공개하고, 확정 정책에 따라 수집 MKV를 제거한다.
#include "h264_archive.h"
#include <cmath>
#include <regex>
#include <set>
#include "ffmpeg_process.h"
#include "json_record.h"
#include <algorithm>
#include <array>
#include <windows.h>

#include <bcrypt.h>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <sstream>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using pigrec_json::JsonRecord;
using Clock = std::chrono::steady_clock;
struct Cancelled : std::runtime_error {
    Cancelled() : std::runtime_error("H.264 finalization cancelled; source staging preserved") {}
};
// 같은 archive.lock을 사용하는 변환/복원 작업을 세션 단위로 직렬화한다.
// 파일 존재 여부가 아닌 Windows 배타적 핸들로 소유권을 판정한다.
struct SessionLock {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~SessionLock() {
        if (handle != INVALID_HANDLE_VALUE)
            CloseHandle(handle);
    }
    void acquire(const fs::path &path) {
        handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            throw std::runtime_error(
                "Another finalization/restoration already owns this session, or the session is not writable");
    }
};
void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}
void no_reparse(const fs::path& path);
void flush_file(const fs::path& path) {
    no_reparse(path);
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(handle != INVALID_HANDLE_VALUE, "Cannot flush verified archive metadata/output");
    const bool ok = FlushFileBuffers(handle) != 0;
    CloseHandle(handle);
    require(ok, "Cannot durably flush archive metadata/output");
}
std::string read_text(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "Cannot read " + path.u8string());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
// 임시 파일을 완전히 닫은 후 교체하여 상태 문서가 쓰다 만 JSON으로 공개되지 않게 한다.
void atomic_json(const fs::path &path, const std::string &text) {
    const fs::path temp = path.wstring() + L".tmp";
    no_reparse(path); no_reparse(temp);
    std::ofstream out(temp, std::ios::binary);
    out << text << '\n';
    out.close();
    require(bool(out), "Cannot write " + temp.u8string());
    flush_file(temp);
    require(MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0,
            "Cannot publish " + path.u8string());
}
std::int64_t integer(const std::string &text) {
    std::int64_t value = 0;
    const auto first = text.find_first_not_of(" \t\r\n"), last = text.find_last_not_of(" \t\r\n");
    require(first != std::string::npos, "Empty framehash integer");
    const auto parsed = std::from_chars(text.data() + first, text.data() + last + 1, value);
    require(parsed.ec == std::errc{} && parsed.ptr == text.data() + last + 1, "Invalid framehash integer");
    return value;
}
std::string trimmed(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}
struct HashRow {
    std::int64_t pts = 0, bytes = 0;
    std::string sha;
};
// 출력 디코딩 해시와 함께 rawvideo/해상도/마이크로초 시간축을 검사한다.
// 이 해시는 손실 압축 전 원본 픽셀의 기준 해시가 아니다.
class HashRows {
    std::ifstream in_;
    bool timebase_ = false;
    bool sha256_ = false, rawvideo_ = false, dimensions_ = false;
    int width_, height_;

  public:
    explicit HashRows(const fs::path &path, int width, int height)
        : in_(path, std::ios::binary), width_(width), height_(height) {
        require(bool(in_), "Cannot read frame hashes: " + path.u8string());
    }
    bool next(HashRow &row) {
        std::string line;
        while (std::getline(in_, line)) {
            if (line.empty())
                continue;
            if (line[0] == '#') {
                if (line.rfind("#hash:", 0) == 0)
                    sha256_ = trimmed(line.substr(line.find(':') + 1)) == "SHA256";
                if (line.rfind("#codec_id 0:", 0) == 0)
                    rawvideo_ = trimmed(line.substr(line.find(':') + 1)) == "rawvideo";
                if (line.rfind("#dimensions 0:", 0) == 0)
                    dimensions_ = trimmed(line.substr(line.find(':') + 1)) ==
                                  std::to_string(width_) + "x" + std::to_string(height_);
                if (line.rfind("#tb ", 0) == 0) {
                    std::string compact;
                    for (char c : line)
                        if (c != ' ' && c != '\t' && c != '\r')
                            compact += c;
                    require(compact == "#tb0:1/1000000", "Framehash timebase must be 1/1000000");
                    timebase_ = true;
                }
                continue;
            }
            require(timebase_ && sha256_ && rawvideo_ && dimensions_,
                    "Framehash format, dimensions or timebase invalid/missing");
            std::istringstream fields(line);
            std::vector<std::string> cells;
            std::string cell;
            while (std::getline(fields, cell, ','))
                cells.push_back(trimmed(cell));
            require(cells.size() == 6 && integer(cells[0]) == 0, "Invalid framehash row");
            row.pts = integer(cells[2]);
            row.bytes = integer(cells[4]);
            row.sha = cells[5];
            require(row.sha.size() == 64 &&
                        row.sha.find_first_not_of("0123456789abcdef") == std::string::npos,
                    "Expected SHA256 framehash");
            return true;
        }
        require(in_.eof() && !in_.bad(), "Read error in decoded frame hash file");
        return false;
    }
};
struct Digest {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<unsigned char> object;
    Digest() {
        require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0,
                "Cannot initialize SHA256");
        DWORD bytes = 0, size = 0;
        require(BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&size),
                                  sizeof(size), &bytes, 0) >= 0,
                "Cannot read SHA256 properties");
        object.resize(size);
        require(BCryptCreateHash(algorithm, &hash, object.data(), size, nullptr, 0, 0) >= 0,
                "Cannot create SHA256 hash");
    }
    ~Digest() {
        if (hash)
            BCryptDestroyHash(hash);
        if (algorithm)
            BCryptCloseAlgorithmProvider(algorithm, 0);
    }
    void add(const unsigned char *data, ULONG size) {
        require(BCryptHashData(hash, const_cast<PUCHAR>(data), size, 0) >= 0, "SHA256 update failed");
    }
    std::string finish() {
        std::array<unsigned char, 32> bytes{};
        require(BCryptFinishHash(hash, bytes.data(), static_cast<ULONG>(bytes.size()), 0) >= 0,
                "SHA256 finish failed");
        std::ostringstream out;
        out << std::hex << std::setfill('0');
        for (auto c : bytes)
            out << std::setw(2) << static_cast<unsigned>(c);
        return out.str();
    }
};
// 재시작 시 같은 수집 원본과 같은 프레임 메타데이터인지 확인하는 파일 SHA256이다.
// 출력 파일 해시와 수집 원본 출처 해시는 서로 다른 무결성 목적을 가진다.
std::string file_hash(const fs::path &path, const std::function<void()> &pulse) {
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "Cannot hash " + path.u8string());
    Digest digest;
    std::vector<unsigned char> buffer(1024 * 1024);
    while (in) {
        if (pulse)
            pulse();
        in.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto count = in.gcount();
        if (count > 0)
            digest.add(buffer.data(), static_cast<ULONG>(count));
    }
    require(in.eof() && !in.bad(), "Read failed while hashing " + path.u8string());
    return digest.finish();
}
// 취소, 저장 공간 감시, 진행 알림을 해시 계산과 FFmpeg 실행에 공통 적용한다.
struct Context {
    fs::path session, exe;
    std::function<bool()> cancel;
    std::function<void(const LosslessArchiveProgress &)> callback;
    LosslessArchiveProgress progress;
    Clock::time_point next_space{}, next_progress{};
    std::uint64_t reserve = 256ULL * 1024 * 1024;
    bool requested_cancel = false;
    std::string storage_error;
    // 취소는 호출마다, 저장 공간은 주기적으로 확인한다.
    // 진행 콜백은 완료 후부터 간격을 계산하여 느린 미리보기 콜백이 해시 작업을 계속 막지 않게 한다.
    void pulse() {
        if (cancel && cancel()) {
            requested_cancel = true;
            throw Cancelled();
        }
        const auto now = Clock::now();
        if (now >= next_space) {
            next_space = now + std::chrono::milliseconds(250);
            ULARGE_INTEGER free{}, total{}, available{};
            if (!GetDiskFreeSpaceExW(session.c_str(), &available, &total, &free) || !total.QuadPart)
                storage_error = "Cannot query archive volume storage";
            else if (static_cast<long double>(free.QuadPart) * 100 <=
                     static_cast<long double>(total.QuadPart) * 5)
                storage_error = "Archive stopped: volume reached 95% usage; source staging preserved";
            else if (available.QuadPart <= reserve)
                storage_error = "Archive stopped: available capacity/quota below safe finalization reserve; "
                                "source staging preserved";
            if (!storage_error.empty())
                throw std::runtime_error(storage_error);
        }
        if (callback && now >= next_progress) {
            callback(progress);
            // A callback may itself wait for a camera preview frame. Count the
            // throttle interval after it returns to avoid starving hashing/I/O.
            next_progress = Clock::now() + std::chrono::milliseconds(100);
        }
    }
    // 표준 출력 조각을 줄 단위로 모아 진행량을 읽는다. 대량 출력은 제한하고 취소 사유를 보존한다.
    void run(std::vector<std::wstring> args, const fs::path &log, std::string *capture = nullptr,
             const fs::path &program = {}) {
        no_reparse(log);
        std::string pending;
        const auto child_cancel = [&] {
            try {
                pulse();
                return false;
            } catch (...) {
                return true;
            }
        };
        const auto consumer = [&](const unsigned char *bytes, size_t size) {
            if (capture) {
                require(capture->size() + size < 1024 * 1024, "Unexpected excessive FFmpeg stdout");
                capture->append(reinterpret_cast<const char *>(bytes), size);
                return;
            }
            pending.append(reinterpret_cast<const char *>(bytes), size);
            size_t end = 0;
            while ((end = pending.find('\n')) != std::string::npos) {
                auto line = trimmed(pending.substr(0, end));
                pending.erase(0, end + 1);
                if (line.rfind("frame=", 0) == 0)
                    progress.frames_done = integer(line.substr(6));
            }
            require(pending.size() < 65536, "Unexpected oversized FFmpeg progress line");
        };
        const auto result = run_ffmpeg(program.empty() ? exe : program, args, log, child_cancel, consumer);
        if (requested_cancel)
            throw Cancelled();
        if (!storage_error.empty())
            throw std::runtime_error(storage_error);
        require(!result.cancelled && result.exit_code == 0,
                result.error.empty() ? "FFmpeg failed; inspect " + log.u8string() : result.error);
        pulse();
    }
};

// 세션과 모든 기존 조상/대상을 검사한다. 상대경로의 .., 드라이브, ADS 및 재분석 지점은 거부한다.
// 생성 경로는 검증된 video_file에서만 도출하며 외부 파일을 보관 대상으로 따라가지 않는다.
void no_reparse(const fs::path& path) {
    fs::path current;
    for (const auto& component : fs::absolute(path).lexically_normal()) {
        current /= component;
        const auto attrs = GetFileAttributesW(current.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES)
            require((attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0, "Reparse-point archive path is not supported");
    }
}
fs::path inside(const fs::path& session, const std::string& relative) {
    const auto part = fs::u8path(relative);
    require(!relative.empty() && !part.is_absolute() && !part.has_root_name() &&
            relative.find(':') == std::string::npos && relative.find('\\') == std::string::npos,
            "Unsafe archive relative path");
    for (const auto& component : part)
        require(component != L".." && component != L".", "Unsafe archive traversal");
    const auto result = (session / part).lexically_normal();
    no_reparse(result);
    return result;
}
fs::path suffix(const fs::path& path, const std::wstring& extension) {
    return path.parent_path() / (path.stem().wstring() + extension);
}
std::string relative_name(const fs::path& session, const fs::path& path) {
    return path.lexically_relative(session).generic_u8string();
}
double number(const std::string& text) {
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    double value = 0;
    require(bool(in >> value) && in.peek() == std::char_traits<char>::eof() && std::isfinite(value),
            "Invalid numeric archive option");
    return value;
}
void append(std::vector<std::wstring>& out, std::initializer_list<std::wstring> values) {
    out.insert(out.end(), values.begin(), values.end());
}
std::vector<std::wstring> base_args() {
    return {L"-hide_banner", L"-nostdin", L"-y", L"-xerror", L"-err_detect", L"explode",
            L"-loglevel", L"warning", L"-nostats", L"-progress", L"pipe:1"};
}
void publish(const fs::path& temporary, const fs::path& final) {
    no_reparse(temporary); no_reparse(final);
    flush_file(temporary);
    require(MoveFileExW(temporary.c_str(), final.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0,
            "Cannot publish verified H.264 output: " + final.u8string());
}
struct Segment {
    std::string source;
    fs::path video, frames, archive, reference, manifest;
    std::int64_t count = 0;
};
// 원본을 읽는 동안 외부 쓰기/삭제를 막고 같은 핸들로만 삭제한다.
// 경로 교체 경쟁과 다른 경로의 하드링크를 실수로 정리 대상으로 삼는 것을 차단한다.
struct SourceLease {
    HANDLE handle = INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION original{};
    ~SourceLease() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    void open(const fs::path& path) {
        no_reparse(path);
        handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(handle != INVALID_HANDLE_VALUE, "Cannot exclusively read/clean capture staging source");
        require(GetFileInformationByHandle(handle, &original) != 0 && original.nNumberOfLinks == 1 &&
                !(original.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)),
                "Capture staging must be a regular nonlinked file");
    }
    void remove(const fs::path& path, const std::string& expected_sha, const std::function<void()>& pulse) {
        // FFmpeg/CRT의 공유 열기와 호환되도록 변환 중 핸들은 READ만 가진다.
        // 삭제 직전 DELETE 권한으로 다시 열고 파일 식별자·내용을 다시 검사한 같은 핸들을 삭제한다.
        CloseHandle(handle); handle = INVALID_HANDLE_VALUE;
        no_reparse(path);
        handle = CreateFileW(path.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(handle != INVALID_HANDLE_VALUE, "Verified archive exists but capture source cannot be locked for cleanup");
        BY_HANDLE_FILE_INFORMATION current{};
        require(GetFileInformationByHandle(handle, &current) != 0 && current.nNumberOfLinks == 1 &&
                current.dwVolumeSerialNumber == original.dwVolumeSerialNumber &&
                current.nFileIndexHigh == original.nFileIndexHigh && current.nFileIndexLow == original.nFileIndexLow &&
                !(current.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)),
                "Capture source identity changed before cleanup");
        Digest digest; std::vector<unsigned char> buffer(1024 * 1024);
        for (;;) {
            pulse(); DWORD count = 0;
            require(ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) != 0,
                    "Cannot recheck capture source before cleanup");
            if (!count) break;
            digest.add(buffer.data(), count);
        }
        require(digest.finish() == expected_sha, "Capture source changed before cleanup; source retained");
        FILE_DISPOSITION_INFO disposition{TRUE};
        require(SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition)) != 0,
                "Verified H.264 is safe, but source staging cleanup failed");
        require(CloseHandle(handle) != 0, "Cannot close removed capture source");
        handle = INVALID_HANDLE_VALUE;
        require(!fs::exists(path), "Source staging cleanup did not complete");
    }
};

// schema 4의 hour 폴더와 고정 30분 버킷을 검증한다. 빈 버킷은 존재할 필요가 없다.
std::vector<Segment> validate_session(Context& context, const std::string& recorded_start) {
    std::ifstream box(inside(context.session, "blackbox.jsonl"), std::ios::binary);
    require(bool(box), "Missing session blackbox");
    std::string line, current_video;
    std::vector<Segment> segments;
    std::set<std::string> visited;
    std::ifstream frames;
    std::int64_t total = 0, previous_bucket = -1, last_pts = -1, last_elapsed = -1;
    bool started = false, stopped = false;
    const std::regex layout("^hour-([0-9]{4,})/video-([0-9]{6,})\\.mkv$");
    while (std::getline(box, line)) {
        context.pulse();
        const JsonRecord row(line);
        if (row.get("event") == "recording_start") {
            require(!started && !stopped && total == 0 && line == trimmed(recorded_start),
                    "Recording-start manifest/blackbox policy mismatch or duplicate start");
            started = true;
        }
        if (row.get("event") == "recording_stop") {
            require(started && !stopped && row.integer("frames") == total && row.raw("clean") == "true",
                    "Capture stop is not clean or its frame count differs");
            stopped = true;
        }
        if (row.get("event") != "frame") continue;
        require(started && !stopped && row.integer("frame") == total, "Blackbox frame order mismatch");
        const auto source = row.get("video_file");
        std::smatch match;
        require(std::regex_match(source, match, layout), "Unsupported H264 hour/segment source path");
        const auto hour = integer(match[1].str()), bucket = integer(match[2].str());
        require(hour == bucket / 2 + 1, "Hour folder does not match 30-minute segment bucket");
        const auto elapsed = row.integer("elapsed_us");
        require(elapsed >= 0 && elapsed >= last_elapsed && elapsed / 1800000000LL == bucket,
                "Frame elapsed time does not match its fixed 30-minute bucket");
        last_elapsed = elapsed;
        if (source != current_video) {
            std::string extra;
            require(!frames.is_open() || !std::getline(frames, extra), "Trailing segment metadata");
            require(!frames.is_open() || (frames.eof() && !frames.bad()), "Cannot read complete segment metadata");
            require(visited.insert(source).second && bucket > previous_bucket,
                    "Reordered or repeated capture segment");
            previous_bucket = bucket;
            Segment segment;
            segment.source = source;
            segment.video = inside(context.session, source);
            segment.frames = suffix(segment.video, L".frames.jsonl");
            segment.archive = suffix(segment.video, L".mp4");
            segment.reference = suffix(segment.video, L".decoded.sha256");
            segment.manifest = suffix(segment.video, L".h264.json");
            for (const auto& path : {segment.video, segment.frames, segment.archive,
                                     segment.reference, segment.manifest}) no_reparse(path);
            require(!fs::exists(segment.video) || fs::is_regular_file(segment.video), "Invalid capture staging video");
            segments.push_back(segment);
            frames.close(); frames.clear(); frames.open(segment.frames, std::ios::binary);
            require(bool(frames), "Missing authoritative segment frame JSONL");
            current_video = source; last_pts = -1;
        }
        auto& segment = segments.back();
        require(row.get("archive_file") == relative_name(context.session, segment.archive),
                "Frame archive path differs from segment destination");
        std::string matching;
        require(bool(std::getline(frames, matching)) && matching == line,
                "Blackbox/per-file frame metadata mismatch");
        const auto pts = row.integer("file_pts_us");
        require(row.integer("file_frame") == segment.count && pts >= 0 &&
                    (segment.count ? pts > last_pts : pts == 0),
                "Per-file frame sequence/PTS mismatch");
        last_pts = pts;
        ++segment.count; ++total;
    }
    std::string extra;
    require(box.eof() && !box.bad(), "Cannot read complete session blackbox");
    require(!frames.is_open() || !std::getline(frames, extra), "Trailing segment frame metadata");
    require(!frames.is_open() || (frames.eof() && !frames.bad()), "Cannot read complete segment frame metadata");
    require(stopped && total > 0 && !fs::exists(inside(context.session, "incomplete.marker")),
            "H.264 finalization requires a cleanly stopped, nonempty complete capture");
    // 참조되지 않은 수집 영상도 묵인하지 않는다. 디렉터리 순회 전에 재분석 지점을 차단한다.
    for (fs::recursive_directory_iterator it(context.session), end; it != end; ++it) {
        no_reparse(it->path());
        if (it->is_regular_file() && it->path().extension() == L".mkv")
            require(visited.count(relative_name(context.session, it->path())) != 0,
                    "Capture video is missing from authoritative blackbox");
    }
    context.progress.total_frames = total;
    context.progress.segment_count = static_cast<int>(segments.size());
    return segments;
}

// 손실 출력의 독립 디코딩 결과를 권위 있는 원본 시각/프레임 번호와 대조한다.
// 출력 픽셀 SHA는 이후 손상 검출/PNG 추출용이며 원본 픽셀과의 동일성 검사가 아니다.
std::int64_t validate_decoded(const fs::path& hashes, const Segment& segment,
                            int width, int height, Context& context) {
    HashRows decoded(hashes, width, height);
    std::ifstream frames(segment.frames, std::ios::binary);
    require(bool(frames), "Missing authoritative frame metadata");
    HashRow row;
    std::string line;
    std::int64_t count = 0;
    while (decoded.next(row)) {
        context.pulse();
        require(row.bytes == static_cast<std::int64_t>(width) * height * 3 &&
                    bool(std::getline(frames, line)), "Decoded dimensions/frame count mismatch");
        const JsonRecord metadata(line);
        require(metadata.get("event") == "frame" && metadata.get("video_file") == segment.source &&
                    metadata.integer("file_frame") == count && metadata.integer("file_pts_us") == row.pts,
                "Decoded H.264 PTS/frame identity differs from capture metadata");
        context.progress.frames_done = ++count;
    }
    require(count == segment.count && !std::getline(frames, line), "Decoded H.264 frame count mismatch");
    require(frames.eof() && !frames.bad(), "Cannot read complete authoritative frame metadata");
    return count;
}
struct StreamProperties { std::string pixel_format, color_range; };
StreamProperties probe_archive(const fs::path& path, int width, int height, Context& context) {
    const auto probe = context.exe.parent_path() / L"ffprobe.exe";
    require(fs::is_regular_file(probe), "Bundled ffprobe.exe is required for archive verification");
    std::string output;
    context.run({L"-v", L"error", L"-select_streams", L"v:0", L"-show_entries",
                 L"stream=codec_name,profile,width,height,pix_fmt,color_range,time_base", L"-of",
                 L"default=noprint_wrappers=1", path.wstring()},
                suffix(path, L".probe.log"), &output, probe);
    std::map<std::string, std::string> properties;
    std::istringstream lines(output);
    for (std::string line; std::getline(lines, line);) {
        const auto equal = line.find('=');
        if (equal != std::string::npos) properties[line.substr(0, equal)] = trimmed(line.substr(equal + 1));
    }
    // JPEG의 full-range 표시가 H.264 VUI에도 유지되면 ffprobe는 같은 8-bit 4:2:0을
    // yuvj420p로 표시한다. 별칭만 보고 실패시키거나 값 변환 없이 range 플래그를 바꾸지 않는다.
    const bool full_range = properties["pix_fmt"] == "yuvj420p" && properties["color_range"] == "pc";
    const bool standard_range = properties["pix_fmt"] == "yuv420p" &&
        (properties["color_range"] == "tv" || properties["color_range"] == "unknown");
    require(properties["codec_name"] == "h264" && (full_range || standard_range) &&
                properties["profile"] == "High" && properties["width"] == std::to_string(width) &&
                properties["height"] == std::to_string(height) && properties["time_base"] == "1/1000000",
            "Encoded stream contract mismatch: codec=" + properties["codec_name"] +
            ", profile=" + properties["profile"] + ", dimensions=" + properties["width"] + "x" + properties["height"] +
            ", pixel_format=" + properties["pix_fmt"] + ", color_range=" + properties["color_range"] +
            ", time_base=" + properties["time_base"]);
    return {properties["pix_fmt"], properties["color_range"]};
}
} // namespace

H264ArchiveResult h264_archive_session(const fs::path& session, const fs::path& ffmpeg_exe,
                                      const H264ArchiveOptions& options,
                                      const std::function<bool()>& cancelled,
                                      const std::function<void(const H264ArchiveProgress&)>& progress) {
    H264ArchiveResult result;
    Context context;
    context.session = fs::absolute(session).lexically_normal();
    context.exe = fs::absolute(ffmpeg_exe).lexically_normal();
    context.cancel = cancelled; context.callback = progress;
    SessionLock session_lock;
    std::vector<std::string> completed;
    double target = 0;
    bool journal_started = false;
    const auto write_session = [&](const std::string& state) {
        if (session_lock.handle == INVALID_HANDLE_VALUE) return;
        std::ostringstream out; out.imbue(std::locale::classic());
        out << "{\"schema_version\":1,\"state\":" << pigrec_json::quoted(state)
            << ",\"method\":\"staged_capture_then_verified_lossy_h264\",\"pixel_lossless\":false"
            << ",\"reference_scope\":\"decoded_lossy_archive\",\"retain_sources\":" << (options.retain_sources ? "true" : "false")
            << ",\"source_cleanup_complete\":" << (!options.retain_sources && state == "complete" ? "true" : "false")
            << ",\"target_bitrate_mbps\":" << target << ",\"time_base\":\"1/1000000\""
            << ",\"frames_verified\":" << result.frames_verified << ",\"error\":"
            << pigrec_json::quoted(result.error) << ",\"segments\":[";
        for (size_t i = 0; i < completed.size(); ++i) {
            if (i) out << ',';
            out << pigrec_json::quoted(completed[i]);
        }
        out << "]}";
        atomic_json(inside(context.session, "h264-archive.json"), out.str());
        result.manifest_path = context.session / "h264-archive.json";
    };
    const auto pending = [&] {
        atomic_json(inside(context.session, "archive-pending.marker"),
                    "H.264 finalization/verification/cleanup pending; unverified staging remains preserved.");
    };
    try {
        require(fs::is_directory(context.session) && fs::is_regular_file(context.exe),
                "Session directory or bundled FFmpeg is missing");
        no_reparse(context.session);
        session_lock.acquire(inside(context.session, "archive.lock"));
        const auto start_text = read_text(inside(context.session, "recording-start.json"));
        const JsonRecord start(start_text);
        require(start.integer("schema_version") == 4 && start.get("codec") == "H264",
                "Expected a schema 4 H264 capture session");
        require((start.raw("retain_sources") == "true" || start.raw("retain_sources") == "false") &&
                    (start.raw("retain_sources") == "true") == options.retain_sources,
                "Requested source retention differs from recorded session policy");
        target = number(start.get("target_bitrate_mbps"));
        require(target >= 1 && target <= 1000, "Recorded target bitrate must be between 1 and 1000 Mbit/s");
        require(std::isfinite(options.target_bitrate_mbps) && options.target_bitrate_mbps >= 0 &&
                    (options.target_bitrate_mbps == 0 || std::abs(options.target_bitrate_mbps - target) < 0.000001),
                "Requested target bitrate differs from the recorded session policy");
        const auto width64 = start.integer("width"), height64 = start.integer("height");
        require(width64 > 0 && height64 > 0 && width64 <= 32768 && height64 <= 32768,
                "Invalid capture dimensions");
        const int width = static_cast<int>(width64), height = static_cast<int>(height64);
        require(width % 2 == 0 && height % 2 == 0,
                "H.264 High/yuv420p requires even width and height; choose an even camera mode (no resizing applied)");
        context.reserve = std::max(context.reserve, static_cast<std::uint64_t>(width) * height * 3 * 16);
        context.progress.phase = "checking_source";
        auto segments = validate_session(context, start_text);
        journal_started = true;
        pending(); write_session("finalizing");
        std::string version;
        context.progress.phase = "checking_encoder";
        context.run({L"-hide_banner", L"-version"}, inside(context.session, "h264-version.log"), &version);
        version = trimmed(version.substr(0, version.find('\n')));
        require(version.rfind("ffmpeg version 9.1-", 0) == 0, "H.264 archive requires bundled FFmpeg 9.1");
        const auto bitrate = std::to_wstring(static_cast<std::int64_t>(std::llround(target * 1000000)));
        const auto buffer = std::to_wstring(static_cast<std::int64_t>(std::llround(target * 2000000)));
        for (size_t index = 0; index < segments.size(); ++index) {
            const auto& segment = segments[index];
            context.progress.segment_index = static_cast<int>(index) + 1;
            context.progress.frames_done = 0; context.progress.phase = "checking_source";
            const auto pulse = [&] { context.pulse(); };
            SourceLease lease;
            const bool source_exists = fs::is_regular_file(segment.video);
            if (source_exists) lease.open(segment.video);
            const auto frames_sha = file_hash(segment.frames, pulse);
            std::string source_sha = source_exists ? file_hash(segment.video, pulse) : std::string{};
            bool reuse = false;
            double encode_seconds = 0;
            StreamProperties previous_stream;
            if (fs::is_regular_file(segment.manifest) && fs::is_regular_file(segment.archive) &&
                fs::is_regular_file(segment.reference)) {
                const auto text = read_text(segment.manifest); const JsonRecord old(text);
                if (!source_exists) source_sha = old.get("source_sha256");
                reuse = old.integer("schema_version") == 1 && old.get("state") == "verified" &&
                    old.get("source_sha256") == source_sha && source_sha.size() == 64 &&
                    old.get("source_frames_jsonl_sha256") == frames_sha && old.get("ffmpeg_version") == version &&
                    old.get("encoder") == "libx264" && old.get("reference_scope") == "decoded_lossy_archive" &&
                    old.raw("pixel_lossless") == "false" && number(old.get("target_bitrate_mbps")) == target &&
                    old.get("preset") == "slow" && old.get("source_file") == segment.source &&
                    old.get("archive_file") == relative_name(context.session, segment.archive) &&
                    old.get("reference_file") == relative_name(context.session, segment.reference) &&
                    old.integer("frame_count") == segment.count && old.integer("width") == width &&
                    old.integer("height") == height && old.get("time_base") == "1/1000000" &&
                    old.get("archive_sha256") == file_hash(segment.archive, pulse) &&
                    old.get("reference_sha256") == file_hash(segment.reference, pulse);
                if (reuse) {
                    encode_seconds = number(old.get("encoding_seconds"));
                    previous_stream = {old.get("pixel_format"), old.get("color_range")};
                }
            }
            require(source_exists || reuse,
                    "Capture source is absent and existing H.264/reference cannot be independently trusted");
            const fs::path partial_archive = segment.archive.wstring() + L".partial";
            const fs::path partial_reference = segment.reference.wstring() + L".partial";
            no_reparse(partial_archive); no_reparse(partial_reference);
            if (!reuse) {
                context.progress.phase = "encoding_h264";
                auto args = base_args();
                append(args, {L"-loglevel", L"info", L"-i", segment.video.wstring(), L"-map", L"0:v:0", L"-an",
                    L"-c:v", L"libx264", L"-preset", L"slow",
                    L"-profile:v", L"high", L"-pix_fmt", L"yuv420p", L"-threads", L"4",
                    L"-b:v", bitrate, L"-maxrate", bitrate, L"-bufsize", buffer,
                    L"-fps_mode", L"passthrough", L"-enc_time_base", L"1:1000000",
                    L"-video_track_timescale", L"1000000", L"-movflags", L"+faststart",
                    L"-f", L"mp4", partial_archive.wstring()});
                const auto before = Clock::now();
                context.run(args, suffix(segment.video, L".h264-encode.log"));
                encode_seconds = std::chrono::duration<double>(Clock::now() - before).count();
            }
            const auto to_verify = reuse ? segment.archive : partial_archive;
            context.progress.phase = "verifying_h264"; context.progress.frames_done = 0;
            const auto stream = probe_archive(to_verify, width, height, context);
            if (reuse) require(stream.pixel_format == previous_stream.pixel_format &&
                               stream.color_range == previous_stream.color_range,
                               "Previously verified H.264 pixel format/range metadata changed");
            auto args = base_args();
            append(args, {L"-i", to_verify.wstring(), L"-map", L"0:v:0", L"-an",
                          L"-c:v", L"rawvideo", L"-pix_fmt", L"bgr24", L"-threads", L"2",
                          L"-fps_mode", L"passthrough", L"-enc_time_base", L"1:1000000",
                          L"-f", L"framehash", L"-hash", L"sha256", partial_reference.wstring()});
            context.run(args, suffix(segment.video, L".h264-verify.log"));
            const auto count = validate_decoded(partial_reference, segment, width, height, context);
            const auto reference_sha = file_hash(partial_reference, pulse);
            if (reuse) require(reference_sha == file_hash(segment.reference, pulse),
                               "Previously verified H.264 decoded pixels/timestamps changed");
            const auto archive_sha = file_hash(to_verify, pulse);
            if (!reuse) publish(partial_archive, segment.archive);
            publish(partial_reference, segment.reference);
            // 삭제 전에 검증 기록을 먼저 내구성 있게 공개한다. 중간 종료 시 원본이 남거나,
            // 기존 검증 기록으로 원본 없이 재검증할 수 있으므로 재시작이 가능하다.
            const auto write_segment = [&](bool source_present) {
              std::ostringstream manifest; manifest.imbue(std::locale::classic());
              manifest << std::setprecision(15) << "{\"schema_version\":1,\"state\":\"verified\",\"source_file\":"
                << pigrec_json::quoted(segment.source) << ",\"archive_file\":"
                << pigrec_json::quoted(relative_name(context.session, segment.archive)) << ",\"reference_file\":"
                << pigrec_json::quoted(relative_name(context.session, segment.reference))
                << ",\"reference_scope\":\"decoded_lossy_archive\",\"reference_pixel_format\":\"bgr24\""
                << ",\"pixel_lossless\":false,\"original_pixels_reconstructed\":false,\"source_preserved\":"
                << (source_present ? "true" : "false") << ",\"source_removed\":" << (source_present ? "false" : "true")
                << ",\"retain_sources\":" << (options.retain_sources ? "true" : "false")
                << ",\"cleanup_state\":" << pigrec_json::quoted(source_present ? (options.retain_sources ? "retained" : "pending") : "removed")
                << ",\"source_sha256\":" << pigrec_json::quoted(source_sha)
                << ",\"source_frames_jsonl_sha256\":" << pigrec_json::quoted(frames_sha)
                << ",\"archive_sha256\":" << pigrec_json::quoted(archive_sha)
                << ",\"reference_sha256\":" << pigrec_json::quoted(reference_sha)
                << ",\"width\":" << width << ",\"height\":" << height << ",\"frame_count\":" << count
                << ",\"encoder\":\"libx264\",\"preset\":\"slow\",\"profile\":\"High\",\"pixel_format\":"
                << pigrec_json::quoted(stream.pixel_format) << ",\"color_range\":" << pigrec_json::quoted(stream.color_range)
                << ",\"chroma_subsampling\":\"4:2:0\",\"bit_depth\":8"
                << ",\"rate_control\":\"abr_vbv\",\"target_bitrate_mbps\":" << target
                << ",\"max_bitrate_mbps\":" << target << ",\"vbv_buffer_mbits\":" << target * 2
                << ",\"time_base\":\"1/1000000\",\"ffmpeg_version\":" << pigrec_json::quoted(version)
                << ",\"archive_bytes\":" << fs::file_size(segment.archive) << ",\"encoding_seconds\":" << encode_seconds
                << ",\"encoding_fps\":" << (encode_seconds > 0 ? count / encode_seconds : 0) << '}';
              atomic_json(segment.manifest, manifest.str());
            };
            write_segment(source_exists);
            if (source_exists && !options.retain_sources) {
                context.progress.phase = "cleaning_verified_source";
                context.pulse();
                lease.remove(segment.video, source_sha, pulse);
                write_segment(false);
            }
            result.frames_verified += count; result.archives.push_back(segment.archive);
            completed.push_back(relative_name(context.session, segment.manifest));
            write_session("finalizing");
        }
        context.pulse();
        write_session("complete");
        std::error_code error;
        fs::remove(inside(context.session, "archive-pending.marker"), error);
        require(!error, "Cannot remove H.264 pending marker");
        result.success = true;
    } catch (const Cancelled& error) {
        result.cancelled = true; result.error = error.what();
    } catch (const std::exception& error) { result.error = error.what(); }
    if (!result.success && journal_started && session_lock.handle != INVALID_HANDLE_VALUE) {
        try { pending(); write_session(result.cancelled ? "pending" : "failed"); } catch (...) {}
    }
    return result;
}

LosslessEstimate estimate_h264(const fs::path& session, const fs::path& exe,
                              const H264ArchiveOptions& options, const std::function<bool()>& cancel,
                              const std::function<void(const H264ArchiveProgress&)>& progress) {
    LosslessEstimate result;
    const auto archived = h264_archive_session(session, exe, options, cancel, progress);
    result.success = archived.success; result.cancelled = archived.cancelled;
    result.error = archived.error; result.frames = archived.frames_verified;
    if (!result.success) return result;
    std::uint64_t bytes = 0; double seconds = 0;
    for (const auto& video : archived.archives) {
        bytes += fs::file_size(video);
        const auto text = read_text(suffix(video, L".h264.json")); const JsonRecord row(text);
        seconds += number(row.get("encoding_seconds"));
    }
    result.bytes_per_frame = static_cast<double>(bytes) / result.frames;
    result.encoding_fps = seconds > 0 ? result.frames / seconds : 0;
    return result;
}
