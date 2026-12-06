// 정상 종료된 구형 수집 원본을 RGB 무손실 H.264 MP4로 변환하고 독립 디코딩으로 검증한다.
// 기준 픽셀은 고정 FFmpeg 버전이 해석한 packed BGR24이다. 카메라 JPEG의 기존 손실을 되돌리는 기능이 아니다.
// 기준 해시와 보관본 재디코딩 해시, 프레임 수, 마이크로초 PTS가 모두 맞아야 완료를 발행한다.
// 원본 MKV/로그는 성공 후에도 보존한다. 취소·실패 시 보관 미완료 상태를 남겨 재실행할 수 있게 한다.

#include "lossless_archive.h"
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
    Cancelled() : std::runtime_error("Lossless finalization cancelled; source staging preserved") {}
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
std::string read_text(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "Cannot read " + path.u8string());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
// 임시 파일을 완전히 닫은 후 교체하여 상태 문서가 쓰다 만 JSON으로 공개되지 않게 한다.
void atomic_json(const fs::path &path, const std::string &text) {
    const fs::path temp = path.wstring() + L".tmp";
    std::ofstream out(temp, std::ios::binary);
    out << text << '\n';
    out.close();
    require(bool(out), "Cannot write " + temp.u8string());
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
// 프레임 해시만 비교하지 않고 SHA256/rawvideo/해상도/1:1000000 시간축 헤더도 확인한다.
// 기준 파일과 보관본 해시 파일에 같은 형식 계약을 적용한다.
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
// 이 해시는 개별 BGR 프레임의 기준 해시와 목적이 다르다.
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
    require(in.eof(), "Read failed while hashing " + path.u8string());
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
    void run(std::vector<std::wstring> args, const fs::path &log, std::string *capture = nullptr) {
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
        const auto result = run_ffmpeg(exe, args, log, child_cancel, consumer);
        if (requested_cancel)
            throw Cancelled();
        if (!storage_error.empty())
            throw std::runtime_error(storage_error);
        require(!result.cancelled && result.exit_code == 0,
                result.error.empty() ? "FFmpeg failed; inspect " + log.u8string() : result.error);
        pulse();
    }
};
// video-10이 video-2보다 앞서지 않도록 파일명 숫자를 기준으로 분할 순서를 복원한다.
std::vector<fs::path> source_videos(const fs::path &session) {
    std::vector<std::pair<std::int64_t, fs::path>> indexed;
    for (const auto &item : fs::directory_iterator(session)) {
        if (!item.is_regular_file() || item.path().extension() != L".mkv")
            continue;
        const auto stem = item.path().stem().u8string();
        if (stem.rfind("video-", 0) != 0)
            continue;
        indexed.emplace_back(integer(stem.substr(6)), item.path());
    }
    std::sort(indexed.begin(), indexed.end());
    std::vector<fs::path> paths;
    for (const auto &item : indexed)
        paths.push_back(item.second);
    return paths;
}
// 기준 BGR 해시, 독립 재디코딩 해시, 수집 JSONL을 같은 프레임 순서로 대조한다.
// 파일 내부 번호는 0부터 시작하며 누락/추가 프레임이나 PTS 변경도 실패로 처리한다.
std::int64_t validate_hashes(const fs::path &reference, const fs::path &restored, const fs::path &frames,
                             const std::string &video, int width, int height, Context &context) {
    HashRows source(reference, width, height), decoded(restored, width, height);
    std::ifstream metadata(frames, std::ios::binary);
    require(bool(metadata), "Missing authoritative frame JSONL");
    std::string line;
    HashRow a, b;
    std::int64_t count = 0;
    while (source.next(a)) {
        context.pulse();
        require(decoded.next(b), "Restored H.264 contains too few frames");
        require(a.sha == b.sha && a.bytes == b.bytes && a.pts == b.pts,
                "H.264 decoded frame hash/PTS differs from canonical source");
        require(a.bytes == static_cast<std::int64_t>(width) * height * 3,
                "Canonical frame is not packed BGR24");
        require(bool(std::getline(metadata, line)), "Reference contains more frames than capture log");
        const JsonRecord record(line);
        require(record.get("event") == "frame" && record.get("video_file") == video &&
                    record.integer("file_frame") == count && record.integer("file_pts_us") == a.pts,
                "Reference hash/frame log identity or timestamp mismatch");
        ++count;
        context.progress.frames_done = count;
    }
    require(!decoded.next(b), "H.264 contains unexpected extra frames");
    require(!std::getline(metadata, line), "Capture log has frames missing from reference hashes");
    return count;
}
// 손상 영상의 오류 은폐 결과를 기준 픽셀로 채택하지 않도록 디코더 오류를 즉시 실패로 취급한다.
std::vector<std::wstring> base_args() {
    return {L"-hide_banner", L"-nostdin", L"-y",       L"-xerror",   L"-err_detect", L"explode",
            L"-loglevel",    L"warning",  L"-nostats", L"-progress", L"pipe:1"};
}
void append(std::vector<std::wstring> &out, std::initializer_list<std::wstring> values) {
    out.insert(out.end(), values.begin(), values.end());
}
void publish(const fs::path &temporary, const fs::path &final) {
    require(MoveFileExW(temporary.c_str(), final.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0,
            "Cannot publish verified archive output: " + final.u8string());
}
} // namespace

// 세션 소유권과 정상 종료를 확인한 뒤 원본/메타데이터 검사, 인코딩, 재디코딩 비교 순으로 진행한다.
// 기존 검증 파일도 원본 해시와 버전을 확인하고 다시 디코딩해 비교한 후에만 재사용한다.
LosslessArchiveResult
lossless_archive_session(const fs::path &session, const fs::path &ffmpeg_exe,
                         const std::function<bool()> &cancelled,
                         const std::function<void(const LosslessArchiveProgress &)> &progress) {
    LosslessArchiveResult result;
    Context context;
    context.session = fs::absolute(session);
    context.exe = fs::absolute(ffmpeg_exe);
    context.cancel = cancelled;
    context.callback = progress;
    std::vector<std::string> completed;
    std::string version;
    SessionLock session_lock;
    const auto write_session = [&](const std::string &state) {
        if (session_lock.handle == INVALID_HANDLE_VALUE)
            return;
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << "{\"schema_version\":1,\"state\":" << pigrec_json::quoted(state)
            << ",\"method\":\"staged_capture_then_verified_h264_rgb_lossless\",\"source_preserved\":true,"
               "\"reference_pixel_format\":\"bgr24\",\"time_base\":\"1/1000000\",\"frames_verified\":"
            << result.frames_verified << ",\"error\":" << pigrec_json::quoted(result.error)
            << ",\"segments\":[";
        bool comma = false;
        for (const auto &name : completed) {
            if (comma)
                out << ',';
            comma = true;
            out << pigrec_json::quoted(name);
        }
        out << "]}";
        atomic_json(context.session / "lossless-archive.json", out.str());
        result.manifest_path = context.session / "lossless-archive.json";
    };
    try {
        require(fs::is_directory(context.session) && fs::is_regular_file(context.exe),
                "Session directory or pinned FFmpeg executable is missing");
        session_lock.acquire(context.session / "archive.lock");
        context.progress.phase = "checking_encoder";
        context.pulse();
        context.run({L"-hide_banner", L"-version"}, context.session / "archive-version.log", &version);
        version = trimmed(version.substr(0, version.find('\n')));
        require(version.rfind("ffmpeg version 9.1-", 0) == 0,
                "Lossless reference requires the bundled pinned FFmpeg 9.1");
        // 보관 단계의 기준 디코더 버전을 고정하고 원본 수집 해상도를 권위 있는 시작 기록에서 읽는다.
        const auto start_text = read_text(context.session / "recording-start.json");
        const JsonRecord start(start_text);
        const int width = static_cast<int>(start.integer("width")),
                  height = static_cast<int>(start.integer("height"));
        require(width > 0 && height > 0, "Invalid capture dimensions");
        context.reserve = std::max(context.reserve, static_cast<std::uint64_t>(width) * height * 3 * 16);
        const auto videos = source_videos(context.session);
        require(!videos.empty(), "No capture staging videos found");
        context.progress.segment_count = static_cast<int>(videos.size());
        std::ifstream box(context.session / "blackbox.jsonl", std::ios::binary);
        require(bool(box), "Session blackbox is missing");
        std::string line;
        bool stopped = false, clean_stop = false;
        std::int64_t total = 0;
        std::ifstream current_frames;
        std::string current_video;
        std::int64_t local_frame = 0;
        std::set<std::string> visited;
        // 세션 블랙박스와 파일별 프레임 JSONL을 원문 단위로 대조한다.
        // 프레임 수만 같고 옵션/UTC/이벤트 정보가 다른 메타데이터도 통과시키지 않는다.
        while (std::getline(box, line)) {
            context.pulse();
            const JsonRecord row(line);
            if (row.get("event") == "frame") {
                require(row.integer("frame") == total, "Session frame order mismatch");
                const auto file = row.get("video_file");
                require(fs::u8path(file).filename().u8string() == file, "Unsafe frame video filename");
                if (file != current_video) {
                    std::string extra;
                    require(!current_frames.is_open() || !std::getline(current_frames, extra),
                            "Per-file frame log has rows missing from blackbox");
                    require(visited.insert(file).second, "Noncontiguous segment frames in blackbox");
                    current_frames.close();
                    current_frames.clear();
                    current_frames.open(context.session /
                                            (fs::u8path(file).stem().u8string() + ".frames.jsonl"),
                                        std::ios::binary);
                    require(bool(current_frames), "Missing per-file frame metadata");
                    current_video = file;
                    local_frame = 0;
                }
                std::string matching;
                require(bool(std::getline(current_frames, matching)) && matching == line,
                        "Blackbox/per-file frame content mismatch");
                require(row.integer("file_frame") == local_frame++, "Per-file frame order mismatch");
                ++total;
            }
            if (row.get("event") == "recording_stop") {
                require(row.integer("frames") == total, "Session stop/frame count mismatch");
                stopped = true;
                clean_stop = trimmed(row.raw("clean")) == "true";
            }
        }
        std::string extra;
        require(!current_frames.is_open() || !std::getline(current_frames, extra),
                "Trailing per-file frame metadata missing from blackbox");
        require(
            stopped && clean_stop && total > 0 && !fs::exists(context.session / "incomplete.marker"),
            "Capture must be cleanly stopped, complete and contain at least one frame before finalization");
        context.progress.total_frames = total;
        write_session("finalizing");
        for (size_t index = 0; index < videos.size(); ++index) {
            context.progress.segment_index = static_cast<int>(index) + 1;
            context.progress.frames_done = 0;
            context.progress.phase = "checking_source";
            context.pulse();
            const auto &video = videos[index];
            const auto stem = video.stem().u8string();
            const auto frames = context.session / (stem + ".frames.jsonl");
            const auto archive = context.session / (stem + ".lossless.mp4"),
                       reference = context.session / (stem + ".reference.sha256"),
                       restored = context.session / (stem + ".restored.sha256"),
                       manifest = context.session / (stem + ".lossless.json");
            const auto source_sha = file_hash(video, [&] { context.pulse(); }),
                       frames_sha = file_hash(frames, [&] { context.pulse(); });
            bool reuse = false;
            double encode_seconds = 0;
            if (fs::is_regular_file(manifest) && fs::is_regular_file(archive) &&
                fs::is_regular_file(reference)) {
                const auto old_text = read_text(manifest);
                const JsonRecord old(old_text);
                reuse = old.get("state") == "verified" && old.get("source_sha256") == source_sha &&
                        old.get("source_frames_jsonl_sha256") == frames_sha &&
                        old.get("ffmpeg_version") == version;
                if (reuse) {
                    std::istringstream elapsed(old.get("encoding_seconds"));
                    elapsed.imbue(std::locale::classic());
                    elapsed >> encode_seconds;
                }
            }
            const fs::path part_archive = archive.wstring() + L".partial",
                           part_reference = reference.wstring() + L".partial",
                           part_restored = restored.wstring() + L".partial";
            // 한 번 디코딩한 BGR24를 인코더와 기준 해시 생성으로 분기한다.
            // RGB qp=0을 사용하여 YUV 변환 손실을 피하고 인코더와 MP4 양쪽 시간축을 마이크로초로 지정한다.
            if (!reuse) {
                context.progress.phase = "encoding_reference";
                context.progress.frames_done = 0;
                auto args = base_args();
                append(args, {L"-i",
                              video.wstring(),
                              L"-filter_complex",
                              L"[0:v:0]format=bgr24,split=2[enc][ref]",
                              L"-map",
                              L"[enc]",
                              L"-an",
                              L"-c:v",
                              L"libx264rgb",
                              L"-preset",
                              L"ultrafast",
                              L"-qp",
                              L"0",
                              L"-tune",
                              L"zerolatency",
                              L"-threads",
                              L"6",
                              L"-pix_fmt",
                              L"bgr24",
                              L"-fps_mode",
                              L"passthrough",
                              L"-enc_time_base",
                              L"1:1000000",
                              L"-video_track_timescale",
                              L"1000000",
                              L"-movflags",
                              L"+faststart",
                              L"-f",
                              L"mp4",
                              part_archive.wstring(),
                              L"-map",
                              L"[ref]",
                              L"-an",
                              L"-c:v",
                              L"rawvideo",
                              L"-pix_fmt",
                              L"bgr24",
                              L"-fps_mode",
                              L"passthrough",
                              L"-enc_time_base",
                              L"1:1000000",
                              L"-f",
                              L"framehash",
                              L"-hash",
                              L"sha256",
                              part_reference.wstring()});
                const auto began = Clock::now();
                context.run(std::move(args), context.session / (stem + ".encode.log"));
                encode_seconds = std::chrono::duration<double>(Clock::now() - began).count();
            }
            // 새 보관본 또는 재사용 보관본을 별도 디코딩하여 인코딩 입력과 실제 복원 결과를 비교한다.
            context.progress.phase = "verifying_archive";
            context.progress.frames_done = 0;
            auto args = base_args();
            append(args,
                   {L"-i", (reuse ? archive : part_archive).wstring(), L"-map", L"0:v:0", L"-an", L"-c:v",
                    L"rawvideo", L"-pix_fmt", L"bgr24", L"-fps_mode", L"passthrough", L"-enc_time_base",
                    L"1:1000000", L"-f", L"framehash", L"-hash", L"sha256", part_restored.wstring()});
            context.run(std::move(args), context.session / (stem + ".verify.log"));
            context.progress.phase = "comparing_hashes";
            const auto count = validate_hashes(reuse ? reference : part_reference, part_restored, frames,
                                               video.filename().u8string(), width, height, context);
            require(count > 0, "Empty archive segment is not a valid recording");
            if (!reuse) {
                publish(part_archive, archive);
                publish(part_reference, reference);
            }
            publish(part_restored, restored);
            std::ostringstream out;
            out.imbue(std::locale::classic());
            out << std::setprecision(12) << "{\"schema_version\":1,\"state\":\"verified\",\"source_file\":"
                << pigrec_json::quoted(video.filename().u8string())
                << ",\"archive_file\":" << pigrec_json::quoted(archive.filename().u8string())
                << ",\"reference_file\":" << pigrec_json::quoted(reference.filename().u8string())
                << ",\"restored_hash_file\":" << pigrec_json::quoted(restored.filename().u8string())
                << ",\"source_sha256\":" << pigrec_json::quoted(source_sha)
                << ",\"source_frames_jsonl_sha256\":" << pigrec_json::quoted(frames_sha)
                << ",\"reference_pixel_format\":\"bgr24\",\"reference_definition\":\"pinned_ffmpeg_decoded_"
                   "camera_samples_packed_bgr24\",\"width\":"
                << width << ",\"height\":" << height << ",\"frame_count\":" << count
                << ",\"ffmpeg_version\":" << pigrec_json::quoted(version)
                << ",\"encoder\":\"libx264rgb\",\"preset\":\"ultrafast\",\"qp\":0,\"time_base\":\"1/"
                   "1000000\",\"source_preserved\":true,\"archive_bytes\":"
                << fs::file_size(archive) << ",\"encoding_seconds\":" << encode_seconds
                << ",\"encoding_fps\":" << (encode_seconds > 0 ? count / encode_seconds : 0) << '}';
            atomic_json(manifest, out.str());
            completed.push_back(manifest.filename().u8string());
            result.archives.push_back(archive);
            result.frames_verified += count;
            write_session("finalizing");
        }
        require(result.frames_verified == total, "Finalized frame count differs from session blackbox");
        context.progress.phase = "complete";
        context.progress.frames_done = total;
        context.pulse();
        // 전체 프레임 검증과 완료 문서 발행 뒤에만 pending 표시를 지운다. 원본 수집 파일은 삭제하지 않는다.
        write_session("complete");
        std::error_code ec;
        fs::remove(context.session / "archive-pending.marker", ec);
        require(!ec, "Verified archive could not clear pending marker");
        result.success = true;
    } catch (const Cancelled &error) {
        result.cancelled = true;
        result.error = error.what();
        try {
            write_session("pending");
        } catch (...) {
        }
    } catch (const std::exception &error) {
        result.error = error.what();
        try {
            write_session("failed");
        } catch (...) {
        }
    }
    return result;
}
// 실제 변환/검증을 마친 작은 샘플에서 MP4 바이트/프레임과 인코딩 처리량을 구한다.
// 이 값에는 보존 중인 수집 원본 용량이나 PNG 복원 용량이 포함되지 않는다.
LosslessEstimate estimate_lossless(const fs::path &sample, const fs::path &exe,
                                   const std::function<bool()> &cancel,
                                   const std::function<void(const LosslessArchiveProgress &)> &progress) {
    LosslessEstimate result;
    const auto archive = lossless_archive_session(sample, exe, cancel, progress);
    result.success = archive.success;
    result.cancelled = archive.cancelled;
    result.error = archive.error;
    result.frames = archive.frames_verified;
    if (!result.success)
        return result;
    std::uint64_t bytes = 0;
    double seconds = 0;
    for (const auto &video : archive.archives) {
        bytes += fs::file_size(video);
        const auto text = read_text(video.parent_path() / (video.stem().u8string() + ".json"));
        const JsonRecord manifest(text);
        std::istringstream number(manifest.get("encoding_seconds"));
        number.imbue(std::locale::classic());
        double elapsed = 0;
        number >> elapsed;
        seconds += elapsed;
    }
    result.bytes_per_frame = static_cast<double>(bytes) / result.frames;
    result.encoding_fps = seconds > 0 ? result.frames / seconds : 0;
    return result;
}
