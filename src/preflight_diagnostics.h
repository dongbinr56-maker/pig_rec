// 사전 촬영 판정의 작은 진단만 영속 보관한다. 시험 영상/프레임/전체 blackbox는 복사하지 않는다.
// 호출자는 임시 후보 폴더가 삭제되기 전에 stderr tail을 수집하고 성공/실패 모두 save_report를 호출한다.
// UI/카메라/인코더를 조작하지 않으며 저장 실패가 원래 촬영 판정 오류를 가리지 않도록 값으로 반환한다.
#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace pigrec_preflight {
namespace fs = std::filesystem;
struct LogTail {
    std::string relative_path, tail, error;
    std::uint64_t bytes = 0;
    bool truncated = false;
};
struct Candidate {
    std::string encoder, preset, stage, state, error;
    std::map<std::string, double> metrics;
    std::vector<LogTail> logs;
};
struct Report {
    int width = 0, height = 0, target_bitrate_mbps = 0;
    double required_fps = 0;
    bool success = false;
    std::string error;
    std::vector<Candidate> candidates;
};
struct SaveResult { fs::path path; std::string error; bool success = false; };

namespace detail {
constexpr std::size_t tail_limit = 4096, log_limit = 8, report_limit = 512 * 1024;
inline void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
inline bool reparse(const fs::path& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}
// stderr가 UTF-8 경계 중간에서 잘리거나 드라이버가 잘못된 바이트를 써도 올바른 UTF-8 JSON을 만든다.
inline std::string normalized(const std::string& value, std::size_t limit) {
    const auto count = static_cast<int>((std::min)(value.size(), limit)); if (!count) return {};
    const int wide_count = MultiByteToWideChar(CP_UTF8, 0, value.data(), count, nullptr, 0);
    require(wide_count > 0, "Cannot normalize diagnostic UTF-8");
    std::wstring wide(static_cast<std::size_t>(wide_count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), count, wide.data(), wide_count);
    const int output_count = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_count, nullptr, 0, nullptr, nullptr);
    require(output_count > 0, "Cannot encode diagnostic UTF-8");
    std::string out(static_cast<std::size_t>(output_count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_count, out.data(), output_count, nullptr, nullptr); return out;
}
inline std::string quote(const std::string& value, std::size_t limit = 4096) {
    static const char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (const unsigned char c : normalized(value, limit)) {
        if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); }
        else if (c < 32) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += static_cast<char>(c);
    }
    return out + '"';
}
inline std::uint64_t unix_us() {
    FILETIME time{}; GetSystemTimeAsFileTime(&time); ULARGE_INTEGER value{};
    value.LowPart = time.dwLowDateTime; value.HighPart = time.dwHighDateTime;
    return value.QuadPart / 10 - 11644473600000000ULL;
}
inline void number(std::ostream& out, double value) { if (std::isfinite(value)) out << value; else out << "null"; }
inline std::string serialize(const Report& report, std::uint64_t timestamp) {
    std::ostringstream out; out.imbue(std::locale::classic()); out << std::setprecision(17);
    out << "{\"schema_version\":1,\"recording_pipeline\":\"direct_h264\",\"created_unix_us\":" << timestamp
        << ",\"process_id\":" << GetCurrentProcessId() << ",\"success\":" << (report.success ? "true" : "false")
        << ",\"width\":" << report.width << ",\"height\":" << report.height << ",\"target_bitrate_mbps\":" << report.target_bitrate_mbps
        << ",\"required_fps\":"; number(out, report.required_fps);
    out << ",\"error\":" << quote(report.error) << ",\"media_preserved\":false,\"log_tail_limit_bytes\":4096,\"encoder_log_limit\":8"
        << ",\"candidates_truncated\":" << (report.candidates.size() > 8 ? "true" : "false") << ",\"candidates\":[";
    const auto count = (std::min)(report.candidates.size(), std::size_t(8));
    std::size_t total_logs = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& candidate = report.candidates[i]; if (i) out << ',';
        out << "{\"encoder\":" << quote(candidate.encoder, 64) << ",\"preset\":" << quote(candidate.preset, 64)
            << ",\"stage\":" << quote(candidate.stage, 128) << ",\"state\":" << quote(candidate.state, 32)
            << ",\"error\":" << quote(candidate.error, 2048) << ",\"metrics\":{";
        std::size_t metrics = 0;
        for (const auto& item : candidate.metrics) {
            if (metrics >= 64) break;
            if (item.first.empty() || item.first.size() > 64 || item.first.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != std::string::npos) continue;
            if (metrics++) out << ',';
            out << quote(item.first, 128) << ':'; number(out, item.second);
        }
        const auto logs_to_save = (std::min)(candidate.logs.size(), log_limit - total_logs);
        out << "},\"logs_truncated\":" << (candidate.logs.size() > logs_to_save ? "true" : "false") << ",\"encoder_logs\":[";
        for (std::size_t j = 0; j < logs_to_save; ++j, ++total_logs) {
            const auto& log = candidate.logs[j]; if (j) out << ',';
            out << "{\"relative_path\":" << quote(log.relative_path, 1024) << ",\"original_bytes\":" << log.bytes
                << ",\"truncated\":" << (log.truncated || log.tail.size() > tail_limit ? "true" : "false")
                << ",\"tail\":" << quote(log.tail, tail_limit) << ",\"read_error\":" << quote(log.error, 1024) << '}';
        }
        out << "]}";
    }
    out << "]}\n"; auto text = out.str(); require(text.size() <= report_limit, "Preflight diagnostic exceeded 512 KiB limit"); return text;
}
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    void close() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); value = INVALID_HANDLE_VALUE; }
};
} // namespace detail

// 호출자가 소유한 임시 후보 폴더만 전달한다. 재분석 지점/심볼릭 링크를 따라가지 않는다.
inline std::vector<LogTail> collect_encoder_logs(const fs::path& candidate_directory) {
    std::vector<LogTail> result;
    try {
        detail::require(!detail::reparse(candidate_directory), "Diagnostic source directory is a reparse point");
        if (!fs::is_directory(candidate_directory)) return result;
        std::size_t visited = 0;
        for (fs::recursive_directory_iterator it(candidate_directory), end; it != end; ++it) {
            if (++visited > 512 || result.size() >= detail::log_limit) break;
            if (detail::reparse(it->path())) { if (it->is_directory()) it.disable_recursion_pending(); continue; }
            if (it.depth() >= 8 && it->is_directory()) { it.disable_recursion_pending(); continue; }
            const auto name = it->path().filename().wstring();
            if (!it->is_regular_file() || name.size() < 12 || name.substr(name.size() - 12) != L".encoder.log") continue;
            LogTail log; log.relative_path = it->path().lexically_relative(candidate_directory).generic_u8string();
            try {
                std::ifstream input(it->path(), std::ios::binary); detail::require(bool(input), "Cannot read encoder stderr");
                input.seekg(0, std::ios::end); const auto end_position = input.tellg(); detail::require(end_position >= 0, "Cannot measure encoder stderr");
                log.bytes = static_cast<std::uint64_t>(end_position);
                const auto length = (std::min)(log.bytes, std::uint64_t(detail::tail_limit)); log.truncated = log.bytes > length;
                input.seekg(-static_cast<std::streamoff>(length), std::ios::end); log.tail.resize(static_cast<std::size_t>(length));
                input.read(log.tail.data(), static_cast<std::streamsize>(length)); log.tail.resize(static_cast<std::size_t>(input.gcount()));
            } catch (const std::exception& error) { log.error = error.what(); }
            result.push_back(std::move(log));
        }
    } catch (const std::exception& error) { if (result.size() < detail::log_limit) { LogTail log; log.error = error.what(); result.push_back(std::move(log)); } }
    return result;
}

inline fs::path default_directory() {
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    detail::require(length > 1 && length <= 32768, "LOCALAPPDATA is unavailable for preflight diagnostics");
    std::wstring value(length, L'\0'); const DWORD count = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), length);
    detail::require(count > 0 && count < length, "LOCALAPPDATA changed during lookup"); value.resize(count);
    const fs::path path(value); detail::require(path.is_absolute(), "LOCALAPPDATA must be absolute");
    return path / L"PigRec" / L"diagnostics" / L"preflight";
}

// 작은 JSON을 새 임시 파일에 flush한 뒤 새 이름으로 이동한다. 기존 보고서를 덮어쓰거나 제거하지 않는다.
// 전체 보관 개수는 제한하지 않으며, 각 파일은 512KiB 이하이고 전체 후보의 stderr 합계는 최대8*4KiB이다.
inline SaveResult save_report(const Report& report, const fs::path& directory = {}) {
    SaveResult result; fs::path temporary;
    try {
        const auto destination = directory.empty() ? default_directory() : fs::absolute(directory);
        const auto stamp = detail::unix_us(); const auto text = detail::serialize(report, stamp);
        fs::create_directories(destination); detail::require(!detail::reparse(destination), "Diagnostic output directory is a reparse point");
        static std::atomic<unsigned long long> serial{0};
        for (unsigned attempt = 0; attempt < 8; ++attempt) {
            const auto name = L"preflight-" + std::to_wstring(stamp) + L"-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++serial);
            const auto final = destination / (name + L".json"); temporary = destination / (name + L".tmp");
            detail::Handle file; file.value = CreateFileW(temporary.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file.value == INVALID_HANDLE_VALUE) {
                const auto error = GetLastError(); temporary.clear();
                if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) continue;
                throw std::runtime_error("Cannot create preflight diagnostic (Windows error " + std::to_string(error) + ")");
            }
            DWORD written = 0;
            detail::require(WriteFile(file.value, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size(), "Cannot write complete preflight diagnostic");
            detail::require(FlushFileBuffers(file.value) != FALSE, "Cannot flush preflight diagnostic"); file.close();
            if (!MoveFileExW(temporary.c_str(), final.c_str(), MOVEFILE_WRITE_THROUGH)) throw std::runtime_error("Cannot publish preflight diagnostic (Windows error " + std::to_string(GetLastError()) + ")");
            temporary.clear(); result.path = final; result.success = true; return result;
        }
        throw std::runtime_error("Cannot allocate a unique preflight diagnostic filename");
    } catch (const std::exception& error) {
        result.error = error.what();
        if (!temporary.empty()) { std::error_code ignored; fs::remove(temporary, ignored); }
        return result;
    }
}
} // namespace pigrec_preflight
