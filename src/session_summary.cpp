// 직접 저장은 경량 결과/컨테이너 구조를 읽고, 구형 세션의 블랙박스는 한 행씩 집계한다.
// declared_*는 기존 문서의 선언이며 새 영상 디코딩 결과가 아니다.
#include "session_summary.h"
#include "json_record.h"
#include "direct_verify.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <ctime>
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
constexpr const char* generator = "pigrec_session_summary";
constexpr const char* text_signature = "PigRec 녹화 요약\n# generated_by=pigrec_session_summary;schema=1\n";
struct Cancelled : std::runtime_error { Cancelled() : std::runtime_error("요약 생성이 취소되었습니다.") {} };
void require(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
void check_cancel(const std::function<bool()>& cancel) { if (cancel && cancel()) throw Cancelled(); }
void warn(SessionSummaryData& data, const std::string& message) {
    if (data.warnings.size() < 100) data.warnings.push_back(message);
    else if (data.warnings.size() == 100) data.warnings.push_back("추가 경고는 생략했습니다.");
}
bool exists_plain(const fs::path& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto error = GetLastError();
        require(error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND,
                "파일 상태 조회 실패: " + path.filename().u8string());
        return false;
    }
    require(!(attributes & FILE_ATTRIBUTE_REPARSE_POINT), "링크/reparse point는 허용하지 않습니다: " + path.filename().u8string());
    return true;
}
// 존재하는 모든 경로 구성 요소를 검사하고 세션 밖 경로와 ADS를 거부한다.
fs::path inside(const fs::path& root, const std::string& name) {
    const auto relative = fs::u8path(name);
    require(!name.empty() && !relative.has_root_path() && name.find('\\') == std::string::npos &&
            name.find(':') == std::string::npos && relative.generic_u8string() == name, "잘못된 세션 상대 경로: " + name);
    fs::path current = root;
    for (const auto& component : relative) {
        require(!component.empty() && component != L"." && component != L"..", "상위 폴더 경로는 허용하지 않습니다.");
        current /= component; exists_plain(current);
    }
    return current;
}
bool regular(const fs::path& path) { return exists_plain(path) && fs::is_regular_file(path); }
std::string read_small(const fs::path& path) {
    require(regular(path) && fs::file_size(path) <= 1024 * 1024, "없거나 너무 큰 메타데이터: " + path.filename().u8string());
    std::ifstream input(path, std::ios::binary); require(bool(input), "메타데이터 읽기 실패");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
bool next_record(std::ifstream& input, std::string& line) {
    line.clear();
    // streambuf의 읽기 버퍼를 사용해 큰 JSONL에서도 바이트마다 istream sentry를 만들지 않는다.
    auto* buffer = input.rdbuf();
    for (;;) {
        const auto value = buffer->sbumpc();
        if (std::char_traits<char>::eq_int_type(value, std::char_traits<char>::eof())) break;
        const auto c = std::char_traits<char>::to_char_type(value);
        if (c == '\n') return true;
        require(line.size() < 1024 * 1024, "블랙박스 행이 1MiB를 초과합니다.");
        line += c;
    }
    require(!input.bad(), "블랙박스 읽기 오류"); return !line.empty();
}
std::int64_t nonnegative(const std::string& text) {
    std::int64_t value = 0;
    require(!text.empty() && text.front() >= '0' && text.front() <= '9', "0 이상의 정수가 필요합니다.");
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    require(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && value >= 0, "유효하지 않은 정수입니다.");
    return value;
}
void add(std::int64_t& total, std::int64_t amount) {
    require(amount >= 0 && total <= std::numeric_limits<std::int64_t>::max() - amount, "요약 합계 범위를 초과했습니다.");
    total += amount;
}
std::optional<std::int64_t> optional_integer(const JsonRecord& row, const char* key) {
    if (row.get(key).empty() || row.get(key) == "null") return {};
    return row.integer(key);
}
std::string suffix(const std::string& source, const std::string& value) {
    auto path = fs::u8path(source); path.replace_extension(fs::u8path(value)); return path.generic_u8string();
}
// lifetime은 녹화 전 누계일 수 있으므로 합산하지 않고 메시지 선두의 세션 증분만 읽는다.
std::int64_t legacy_dropped(const std::string& message) {
    const auto split = message.find(" dropped");
    require(split != std::string::npos, "수집 손실 메시지 형식을 알 수 없습니다.");
    const auto count = nonnegative(message.substr(0, split));
    const auto tail = message.substr(split + 8);
    if (tail.empty()) return count;
    const std::string prefix = "; lifetime ";
    require(tail.rfind(prefix, 0) == 0, "수집 손실 메시지 접미부가 다릅니다.");
    std::istringstream fields(tail.substr(prefix.size()));
    for (const auto* key : {"queue_overflows", "invalid_buffers", "decode_failures", "copy_failures"}) {
        std::string field; require(bool(fields >> field), "수집 손실 누계 항목이 없습니다.");
        const auto expected = std::string(key) + "=";
        require(field.rfind(expected, 0) == 0, "수집 손실 누계 항목 순서가 다릅니다.");
        nonnegative(field.substr(expected.size()));
    }
    std::string extra; require(!(fields >> extra), "수집 손실 메시지 뒤에 알 수 없는 데이터가 있습니다.");
    return count;
}
std::string state_label(const std::string& state) {
    if (state == "pending") return "대기";
    if (state == "finalizing") return "변환/검증 진행 중";
    if (state == "cancelled") return "취소됨 / 재개 가능";
    if (state == "failed") return "실패 / 확인 필요";
    if (state == "complete") return "완료로 기록됨";
    if (state == "not_applicable") return "후처리 대상 아님";
    if (state == "not_required") return "직접 H.264 저장 · 재인코딩 불필요";
    if (state == "finalized") return "인코더/파일 마감 완료 · 정밀 영상 검사 미수행";
    if (state == "incomplete") return "직접 저장 미완료 · 확인 필요";
    if (state == "inconsistent") return "문서와 현재 상태 불일치";
    if (state == "verified") return "검증됨으로 기록됨";
    return "확인 불가";
}
std::string timestamp(const std::optional<std::int64_t>& value) {
    if (!value) return "기록 없음";
    const auto seconds = static_cast<time_t>(*value / 1000000); tm time{};
    if (gmtime_s(&time, &seconds) != 0) return "Unix us " + std::to_string(*value);
    std::ostringstream output; output << std::put_time(&time, "%Y-%m-%d %H:%M:%S") << " UTC (" << *value << " us)";
    return output.str();
}
std::string optional_number(const std::optional<std::int64_t>& value) { return value ? std::to_string(*value) : "null"; }

// 문서의 완료 선언과 현재 파일 존재 여부가 상충하면 완료로 표시하지 않는다.
void read_archives(const fs::path& root, SessionSummaryData& data, const std::function<bool()>& cancel) {
    std::string name;
    if (data.codec == "H264") name = "h264-archive.json";
    else if (regular(root / "lossless-archive.json") || data.codec == "H264_LOSSLESS") name = "lossless-archive.json";
    const bool expected = !name.empty();
    data.postprocess_state = expected || data.archive_pending_marker ? "pending" : "not_applicable";
    data.archive_provenance = expected ? name + " 없음; 코덱/대기 표시 기준" : "후처리 코덱/보관 문서 없음";
    if (!name.empty() && regular(root / name)) {
        try {
            const auto text = read_small(root / name); const JsonRecord row(text);
            require(row.integer("schema_version") == 1, "지원하지 않는 보관 문서 버전입니다.");
            data.postprocess_reported_state = row.get("state"); data.postprocess_error = row.get("error");
            data.archive_provenance = name + ": state=" + data.postprocess_reported_state;
            const std::set<std::string> states{"pending", "finalizing", "cancelled", "failed", "complete"};
            require(states.count(data.postprocess_reported_state) != 0, "알 수 없는 보관 상태입니다.");
            data.postprocess_state = data.postprocess_reported_state;
            data.declared_archive_verified_frames = optional_integer(row, "frames_verified");
            if (data.declared_archive_verified_frames) require(*data.declared_archive_verified_frames >= 0, "음수 검증 프레임 수입니다.");
            if (data.postprocess_state == "pending" && (row.get("cancelled") == "true" ||
                data.postprocess_error.rfind("H.264 finalization cancelled;", 0) == 0 ||
                data.postprocess_error.rfind("Lossless finalization cancelled;", 0) == 0)) {
                data.postprocess_state = "cancelled";
                data.archive_provenance += "; 취소 필드/생성기의 취소 오류에서 구분";
            }
        } catch (const std::exception& error) { data.postprocess_state = "unknown"; warn(data, name + ": " + error.what()); }
    }
    for (auto& file : data.files) {
        check_cancel(cancel);
        try {
            file.source_exists = regular(inside(root, file.source_file));
            if (file.archive_file.empty() && expected) file.archive_file = suffix(file.source_file, data.codec == "H264" ? ".mp4" : ".lossless.mp4");
            if (!file.archive_file.empty()) file.archive_exists = regular(inside(root, file.archive_file));
            file.archive_state = expected ? "pending" : "not_applicable";
            const auto manifest_name = suffix(file.source_file, data.codec == "H264" ? ".h264.json" : ".lossless.json");
            const auto manifest_path = inside(root, manifest_name);
            if (expected && regular(manifest_path)) {
                const auto text = read_small(manifest_path); const JsonRecord row(text);
                require(row.integer("schema_version") == 1, "지원하지 않는 파일 보관 문서 버전입니다.");
                require(row.get("source_file") == file.source_file && row.get("archive_file") == file.archive_file, "보관 문서의 원본/최종 경로가 다릅니다.");
                file.archive_state = row.get("state"); file.declared_verified_frames = optional_integer(row, "frame_count");
                // 전체 영상 검증은 하지 않지만 값싼 크기/부속 문서 존재 검사는 현재 상태와 비교한다.
                if (file.archive_exists) {
                    const auto bytes = fs::file_size(inside(root, file.archive_file));
                    const auto declared_bytes = optional_integer(row, "archive_bytes");
                    require(bytes > 0 && (!declared_bytes || (*declared_bytes >= 0 && bytes == static_cast<std::uintmax_t>(*declared_bytes))),
                            "최종 영상 크기가 없거나 보관 문서와 다릅니다.");
                }
                if (!row.get("reference_file").empty())
                    require(regular(inside(root, row.get("reference_file"))), "보관 문서가 가리키는 기준 해시 파일이 없습니다.");
                if (!row.get("source_frames_jsonl_sha256").empty())
                    require(regular(inside(root, suffix(file.source_file, ".frames.jsonl"))), "보관 문서가 가리키는 프레임 JSONL이 없습니다.");
                if (file.declared_verified_frames && *file.declared_verified_frames != file.recorded_frames) {
                    file.archive_state = "inconsistent"; warn(data, manifest_name + ": 선언된 프레임 수와 블랙박스 합계가 다릅니다.");
                }
            }
            if (!file.source_exists && !file.archive_exists) warn(data, file.source_file + ": 원본과 최종 영상 모두 없습니다.");
        } catch (const std::exception& error) { file.archive_state = "inconsistent"; warn(data, file.source_file + ": " + error.what()); }
    }
    if (data.postprocess_state == "complete") {
        const bool present = std::all_of(data.files.begin(), data.files.end(), [](const auto& file) {
            return file.archive_exists && file.archive_state == "verified" && file.declared_verified_frames == file.recorded_frames;
        });
        if (!data.collection_complete || data.archive_pending_marker || !present || data.declared_archive_verified_frames != data.recorded_frames) {
            data.postprocess_state = "inconsistent";
            warn(data, "보관 문서는 완료를 선언했지만 수집 상태·대기 표시·파일·프레임 합계가 일치하지 않습니다.");
        }
    }
}

// 직접 저장 종료 화면은 수 GB 블랙박스를 다시 읽지 않는다. 인코더 집계와 MKV/기존 MP4의 영상 블록·실제 파일 길이를 대조한다.
void read_direct_summary(const fs::path& root, SessionSummaryData& data, const std::function<bool()>& cancel) {
    data.recording_pipeline = "direct_h264"; data.counts_scope = "recording_result_and_container_counts";
    data.summary_inspected_blackbox = false; data.log_valid = false; data.known_capture_loss_count_complete = false;
    data.archive_provenance = "recording-result.json 인코더 집계 + 영상 파일 구조/프레임 수/파일 크기 확인; 블랙박스 정밀 검사 미수행";
    try {
        const auto state = read_direct_recording_result(root);
        data.codec = state.codec; data.target_bitrate_mbps = state.target_bitrate_mbps;
        data.start_unix_us = state.start_unix_us; data.end_unix_us = state.end_unix_us; data.elapsed_us = state.elapsed_us;
        data.frames_submitted = state.frames_submitted; data.frames_encoded = state.frames_encoded; data.frames_muxed = state.frames_muxed; data.recorded_frames = state.frames_muxed.value_or(0);
        data.declared_stop_frames = state.frames_logged;
        data.registered_events = state.events_registered; data.completed_events = state.events_completed;
        data.known_capture_dropped_frames = state.known_capture_dropped_frames; data.known_queue_overflow_frames = state.known_queue_overflow_frames;
        data.capture_gaps = state.capture_gaps; data.known_capture_loss_count_complete = state.known_capture_loss_count_complete;
        data.stop_reason = state.stop_reason; data.postprocess_error = state.error; data.verification_state = state.verification_state;
        data.postprocess_reported_state = state.state; data.postprocess_state = state.state == "finalized" ? "not_required" : "incomplete";
        data.collection_complete = state.state == "finalized" && !data.incomplete_marker && !data.archive_pending_marker;
        for (const auto& file : state.files) {
            check_cancel(cancel); SessionSummaryFile entry;
            entry.source_file = entry.archive_file = file.video_file; entry.recorded_frames = file.frames_muxed.value_or(0);
            entry.source_exists = entry.archive_exists = regular(inside(root, file.video_file));
            entry.archive_state = file.finalized ? "finalized" : "incomplete";
            if (!entry.archive_exists || file.bytes <= 0 || fs::file_size(inside(root, file.video_file)) != static_cast<std::uintmax_t>(file.bytes)) {
                entry.archive_state = "inconsistent"; data.collection_complete = false; data.postprocess_state = "inconsistent";
                warn(data, file.video_file + ": 파일 없음/크기가 직접 저장 마감 기록과 다릅니다.");
            }
            data.files.push_back(std::move(entry));
        }
        if (!data.collection_complete) data.known_capture_loss_count_complete = false;
        if (data.incomplete_marker || data.archive_pending_marker) warn(data, "직접 저장 세션에 미완료/대기 표시가 남아 있습니다.");
    } catch (const Cancelled&) { throw; }
    catch (const std::exception& error) {
        data.collection_complete = false; data.postprocess_state = "inconsistent"; data.known_capture_loss_count_complete = false;
        warn(data, std::string("직접 저장 마감 결과를 확인하지 못했습니다: ") + error.what());
    }
}

std::string render_text(const SessionSummaryData& data, const std::string& generation) {
    std::ostringstream out; out.imbue(std::locale::classic());
    out << text_signature << "요약 생성 ID: " << generation << "\n\n"
        << "수집 상태: " << (data.collection_complete ? "정상 마감" : "미완료 또는 확인 필요")
        << "\n블랙박스 형식/순서: " << (!data.summary_inspected_blackbox ? "정밀 검사 미수행 · recording-result.json 및 영상 파일 구조 집계 사용" : data.log_valid ? "읽기 확인" : "불완전 / 유효한 앞부분만 집계")
        << "\n시작: " << timestamp(data.start_unix_us) << "\n종료: " << timestamp(data.end_unix_us) << "\n경과 시간: ";
    if (data.elapsed_us) out << std::fixed << std::setprecision(3) << *data.elapsed_us / 1000000.0 << "초 (단조 시계 기록)";
    else out << "종료 기록 없음";
    out << "\n종료 사유: " << (data.stop_reason.empty() ? "정상 종료 기록 없음" : data.stop_reason)
        << "\n코덱: " << (data.codec.empty() ? "기록 없음" : data.codec);
    if (data.target_bitrate_mbps) out << " / 목표 " << *data.target_bitrate_mbps << " Mbps";
    out << (data.summary_inspected_blackbox ? "\n\n기록된 프레임 행: " : "\n\n영상 파일에 확인된 프레임: ") << data.recorded_frames
        << "\n이벤트: 등록 " << data.registered_events << " / 완료 기록 " << data.completed_events
        << "\n수신 공백 알림: " << data.capture_gaps << "\n로그에 보고된 수집 손실: " << data.known_capture_dropped_frames << "프레임";
    if (!data.known_capture_loss_count_complete) out << " (일부 기록 또는 종료 상태 확인 불가; 확인된 합계)";
    out << "\n그중 큐 초과: " << (data.known_queue_overflow_frames ? std::to_string(*data.known_queue_overflow_frames) + "프레임" : "분리 집계 불가")
        << "\n장비 내부 미보고 누락: 알 수 없음\n미리보기용 의도적 생략: 녹화 손실 합계에 포함하지 않음\n\n"
        << "후처리 상태: " << state_label(data.postprocess_state) << "\n상태 출처: " << data.archive_provenance
        << "\n문서에 선언된 검증 프레임: " << (data.declared_archive_verified_frames ? std::to_string(*data.declared_archive_verified_frames) : "기록 없음")
        << "\n이 요약은 영상 디코딩·해시·픽셀 검증을 새로 수행하지 않았습니다.\n";
    if (!data.postprocess_error.empty()) out << "후처리 오류/취소 원문: " << data.postprocess_error << '\n';
    out << "\n파일 목록 (세션 상대 경로):\n";
    if (data.files.empty()) out << "기록된 영상 파일 없음\n";
    for (const auto& file : data.files) {
        if (data.recording_pipeline == "direct_h264") {
            out << "- 직접 저장: " << file.archive_file << " [" << (file.archive_exists ? "있음" : "없음") << "] / " << file.recorded_frames << "프레임 / " << state_label(file.archive_state) << '\n';
            continue;
        }
        out << "- 원본: " << file.source_file << " [" << (file.source_exists ? "있음" : "없음") << "] / " << file.recorded_frames << "프레임\n";
        if (!file.archive_file.empty()) out << "  최종: " << file.archive_file << " [" << (file.archive_exists ? "있음" : "없음") << "] / " << state_label(file.archive_state) << '\n';
    }
    if (!data.warnings.empty()) out << "\n확인 사항:\n";
    for (const auto& warning : data.warnings) out << "- " << warning << '\n';
    return out.str();
}
std::string render_json(const SessionSummaryData& data, const std::string& generation) {
    const auto quote = [](const std::string& value) { return pigrec_json::quoted(value); };
    std::ostringstream out; out.imbue(std::locale::classic()); out << std::boolalpha;
    out << "{\"generator\":" << quote(generator) << ",\"schema_version\":1,\"generation_id\":" << quote(generation)
        << ",\"summary_performed_video_verification\":false,\"counts_scope\":" << quote(data.counts_scope.empty() ? (data.log_valid ? "blackbox_records" : "valid_blackbox_prefix") : data.counts_scope)
        << ",\"recording_pipeline\":" << quote(data.recording_pipeline) << ",\"summary_inspected_blackbox\":" << data.summary_inspected_blackbox
        << ",\"verification_state\":" << quote(data.verification_state) << ",\"frames_submitted\":" << optional_number(data.frames_submitted) << ",\"frames_encoded\":" << optional_number(data.frames_encoded) << ",\"frames_muxed\":" << optional_number(data.frames_muxed)
        << ",\"codec\":" << quote(data.codec) << ",\"target_bitrate_mbps\":" << optional_number(data.target_bitrate_mbps)
        << ",\"start_unix_us\":" << optional_number(data.start_unix_us) << ",\"end_unix_us\":" << optional_number(data.end_unix_us)
        << ",\"elapsed_us\":" << optional_number(data.elapsed_us) << ",\"stop_reason\":" << quote(data.stop_reason)
        << ",\"recorded_frames\":" << data.recorded_frames << ",\"declared_stop_frames\":" << optional_number(data.declared_stop_frames)
        << ",\"registered_events\":" << data.registered_events << ",\"completed_events\":" << data.completed_events
        << ",\"capture_gaps\":" << data.capture_gaps << ",\"known_capture_dropped_frames\":" << data.known_capture_dropped_frames
        << ",\"known_capture_loss_count_complete\":" << data.known_capture_loss_count_complete
        << ",\"known_queue_overflow_frames\":" << optional_number(data.known_queue_overflow_frames)
        << ",\"device_loss_known\":false,\"preview_skips_counted_as_recording_loss\":false"
        << ",\"log_valid\":" << data.log_valid << ",\"collection_complete\":" << data.collection_complete
        << ",\"incomplete_marker\":" << data.incomplete_marker << ",\"archive_pending_marker\":" << data.archive_pending_marker
        << ",\"postprocess_state\":" << quote(data.postprocess_state) << ",\"postprocess_reported_state\":" << quote(data.postprocess_reported_state)
        << ",\"archive_provenance\":" << quote(data.archive_provenance) << ",\"postprocess_error\":" << quote(data.postprocess_error)
        << ",\"declared_archive_verified_frames\":" << optional_number(data.declared_archive_verified_frames) << ",\"files\":[";
    bool comma = false;
    for (const auto& file : data.files) {
        if (comma) out << ',';
        comma = true;
        out << "{\"source_file\":" << quote(file.source_file) << ",\"archive_file\":" << quote(file.archive_file)
            << ",\"source_exists\":" << file.source_exists << ",\"archive_exists\":" << file.archive_exists
            << ",\"recorded_frames\":" << file.recorded_frames << ",\"archive_state\":" << quote(file.archive_state)
            << ",\"declared_verified_frames\":" << optional_number(file.declared_verified_frames) << '}';
    }
    out << "],\"warnings\":["; comma = false;
    for (const auto& warning : data.warnings) { if (comma) out << ','; comma = true; out << quote(warning); }
    out << "]}\n"; return out.str();
}
// 파일 목록이 길어져도 선두 소유 표식만 읽는다. 사용자가 만든 같은 이름의 파일은 보존한다.
void check_owned_output(const fs::path& path, bool json) {
    if (!exists_plain(path)) return;
    require(fs::is_regular_file(path), "요약 출력 경로가 일반 파일이 아닙니다.");
    std::ifstream input(path, std::ios::binary); std::array<char, 256> prefix{};
    input.read(prefix.data(), static_cast<std::streamsize>(prefix.size()));
    const std::string text(prefix.data(), static_cast<size_t>(input.gcount()));
    const std::string expected = json ? std::string("{\"generator\":\"") + generator + "\",\"schema_version\":1," : text_signature;
    require(text.rfind(expected, 0) == 0, "같은 이름의 사용자 파일을 덮어쓰지 않습니다: " + path.filename().u8string());
}
struct TemporaryOutput {
    fs::path path; HANDLE handle = INVALID_HANDLE_VALUE;
    ~TemporaryOutput() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); if (!path.empty()) { std::error_code ignored; fs::remove(path, ignored); } }
    void create(const fs::path& destination, const std::string& generation, const std::string& text) {
        path = destination.wstring() + L"." + fs::u8path(generation).wstring() + L".tmp";
        handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) { path.clear(); throw std::runtime_error("요약 임시 파일을 만들지 못했습니다."); }
        size_t position = 0;
        while (position < text.size()) {
            const auto count = static_cast<DWORD>(std::min<size_t>(65536, text.size() - position)); DWORD written = 0;
            require(WriteFile(handle, text.data() + position, count, &written, nullptr) && written == count, "요약 쓰기 실패");
            position += written;
        }
        require(FlushFileBuffers(handle) != FALSE, "요약 파일 flush 실패");
        const auto closed = CloseHandle(handle); handle = INVALID_HANDLE_VALUE; require(closed != FALSE, "요약 파일 닫기 실패");
    }
    void publish(const fs::path& destination) {
        require(MoveFileExW(path.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE, "요약 파일 교체 실패");
        path.clear();
    }
};
} // namespace

SessionSummaryResult write_session_summary(const fs::path& session, const std::function<bool()>& cancelled) {
    SessionSummaryResult result; auto& data = result.data;
    try {
        check_cancel(cancelled);
        require(exists_plain(session) && fs::is_directory(session), "세션 폴더가 없습니다.");
        const auto root = fs::canonical(session);
        result.json_path = root / "recording-summary.json"; result.text_path = root / "recording-summary.txt";
        check_owned_output(result.json_path, true); check_owned_output(result.text_path, false);
        data.incomplete_marker = exists_plain(root / "incomplete.marker");
        data.archive_pending_marker = exists_plain(root / "archive-pending.marker");
        std::string start_document;
        try {
            if (regular(root / "recording-start.json")) start_document = read_small(root / "recording-start.json");
            else warn(data, "recording-start.json이 없어 블랙박스 시작 기록을 사용합니다.");
        } catch (const std::exception& error) { warn(data, error.what()); }
        if (is_direct_h264_session(root)) {
            read_direct_summary(root, data, cancelled);
        } else {
        bool started = false, stopped = false, clean = false, valid = true, legacy_loss_seen = false, structured_loss_seen = false;
        std::int64_t last_event = 0, queue_losses = 0, last_elapsed = 0, line_number = 0;
        std::set<std::int64_t> active_events; std::map<std::string, size_t> indices;
        std::string requested_stop, latest_error, line;
        try {
            const auto path = inside(root, "blackbox.jsonl"); std::ifstream input(path, std::ios::binary);
            require(bool(input), "blackbox.jsonl이 없거나 읽을 수 없습니다.");
            for (;;) {
                ++line_number;
                if (!next_record(input, line)) break;
                check_cancel(cancelled);
                const JsonRecord row(line); const auto event = row.get("event");
                require(!event.empty(), "행의 event 종류가 없습니다.");
                require(!stopped, "종료 기록 뒤에 블랙박스 행이 있습니다.");
                if (event == "recording_start") {
                    require(!started && line_number == 1, "중복 또는 잘못된 위치의 시작 기록입니다.");
                    started = true; data.codec = row.get("codec"); data.start_unix_us = optional_integer(row, "start_unix_us");
                    data.target_bitrate_mbps = optional_integer(row, "target_bitrate_mbps");
                    if (!start_document.empty()) {
                        const JsonRecord original(start_document);
                        require(original.get("event") == "recording_start" && original.get("codec") == data.codec &&
                                optional_integer(original, "start_unix_us") == data.start_unix_us &&
                                optional_integer(original, "target_bitrate_mbps") == data.target_bitrate_mbps,
                                "시작 문서와 블랙박스가 다릅니다.");
                    }
                    continue;
                }
                require(started, "시작 기록 이전의 블랙박스 행입니다.");
                if (event == "frame") {
                    require(!stopped && row.integer("frame") == data.recorded_frames, "프레임 순서 또는 종료 뒤 프레임이 잘못되었습니다.");
                    const auto source = row.get("video_file"), archive = row.get("archive_file");
                    const auto elapsed = row.integer("elapsed_us"); require(elapsed >= last_elapsed, "단조 시계 경과시간이 역행했습니다.");
                    auto index = indices.find(source);
                    if (index == indices.end()) {
                        inside(root, source); if (!archive.empty()) inside(root, archive);
                        require(row.integer("file_frame") == 0, "새 파일의 첫 프레임 번호가 0이 아닙니다.");
                        const auto n = data.files.size(); indices.emplace(source, n); data.files.push_back({});
                        data.files.back().source_file = source; data.files.back().archive_file = archive; index = indices.find(source);
                    }
                    auto& file = data.files[index->second];
                    require(row.integer("file_frame") == file.recorded_frames && archive == file.archive_file, "파일 프레임 번호 또는 최종 경로가 바뀌었습니다.");
                    add(file.recorded_frames, 1); add(data.recorded_frames, 1); last_elapsed = elapsed;
                } else if (event == "event_registered") {
                    const auto id = row.integer("event_id"); require(id > last_event && active_events.size() < 128, "이벤트 등록 순서/활성 개수가 잘못되었습니다.");
                    last_event = id; active_events.insert(id); add(data.registered_events, 1);
                } else if (event == "event_completed") {
                    require(active_events.erase(row.integer("event_id")) == 1, "등록되지 않은 이벤트 완료입니다."); add(data.completed_events, 1);
                } else if (event == "recording_stop") {
                    require(!stopped, "중복 종료 기록입니다."); stopped = true; clean = row.get("clean") == "true";
                    data.declared_stop_frames = row.integer("frames"); data.end_unix_us = optional_integer(row, "unix_us");
                    data.elapsed_us = optional_integer(row, "elapsed_us"); data.stop_reason = row.get("reason");
                    require(data.declared_stop_frames == data.recorded_frames && (!data.elapsed_us || *data.elapsed_us >= last_elapsed),
                            "종료 프레임 수/경과시간이 기록된 프레임과 다릅니다.");
                } else if (event == "error") latest_error = row.get("message");
                else if (event == "diagnostic") {
                    const auto type = row.get("type"), message = row.get("message");
                    if (type == "stop_requested") requested_stop = message;
                    else if (type == "capture_gap") add(data.capture_gaps, 1);
                    else if (type == "capture_dropped" || type == "capture_dropped_v2") {
                        try {
                            if (type == "capture_dropped") { add(data.known_capture_dropped_frames, legacy_dropped(message)); legacy_loss_seen = true; }
                            else {
                                const JsonRecord losses(message);
                                const auto total = nonnegative(losses.get("dropped_frames_delta")), queue = nonnegative(losses.get("queue_overflows_delta"));
                                std::int64_t components = queue;
                                for (const auto* key : {"invalid_buffers_delta", "decode_failures_delta", "copy_failures_delta"}) add(components, nonnegative(losses.get(key)));
                                require(components == total, "구조화된 손실 합계/세부 합계가 다릅니다.");
                                add(data.known_capture_dropped_frames, total); add(queue_losses, queue); structured_loss_seen = true;
                            }
                        } catch (const std::exception& error) { data.known_capture_loss_count_complete = false; warn(data, "수집 손실 행 " + std::to_string(line_number) + ": " + error.what()); }
                    }
                }
            }
            require(started, "녹화 시작 기록이 없습니다.");
        } catch (const Cancelled&) { throw; }
        catch (const std::exception& error) { valid = false; warn(data, "블랙박스 행 " + std::to_string(line_number) + ": " + error.what()); }
        if (!stopped) warn(data, "정상 종료 기록이 없어 종료 시각/최종 수집 상태를 확정할 수 없습니다.");
        if (!active_events.empty()) warn(data, std::to_string(active_events.size()) + "개 이벤트에 완료 기록이 없습니다.");
        if (data.stop_reason.empty() || data.stop_reason == "user_or_application_stop")
            data.stop_reason = !latest_error.empty() ? latest_error : requested_stop.empty() ? data.stop_reason : requested_stop;
        if (!valid || !stopped) data.known_capture_loss_count_complete = false;
        if (structured_loss_seen && !legacy_loss_seen && data.known_capture_loss_count_complete) data.known_queue_overflow_frames = queue_losses;
        data.log_valid = valid; data.collection_complete = valid && stopped && clean && !data.incomplete_marker && active_events.empty();
        read_archives(root, data, cancelled);
        }
        check_cancel(cancelled);
        const auto now = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        const auto generation = std::to_string(now) + "-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetCurrentThreadId());
        result.text = render_text(data, generation); const auto json = render_json(data, generation);
        TemporaryOutput temporary_json, temporary_text;
        temporary_json.create(result.json_path, generation, json); temporary_text.create(result.text_path, generation, result.text);
        check_cancel(cancelled); check_owned_output(result.json_path, true); check_owned_output(result.text_path, false);
        // 각 파일은 원자적 교체이며 JSON을 마지막에 발행한다. 두 출력의 생성 ID로 같은 갱신인지 확인한다.
        temporary_text.publish(result.text_path); temporary_json.publish(result.json_path); result.success = true;
    } catch (const Cancelled& error) { result.cancelled = true; result.error = error.what(); }
    catch (const std::exception& error) { result.error = error.what(); }
    catch (...) { result.error = "알 수 없는 요약 생성 오류"; }
    return result;
}
