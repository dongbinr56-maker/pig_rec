// 실행 앱/카메라/FFmpeg를 열지 않는다. 자기 임시 폴더의 텍스트만으로 진단 보관 계약을 검사한다.
#include "preflight_diagnostics.h"
#include "json_record.h"
#include <iostream>
#include <limits>
using namespace pigrec_preflight;
static void need(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
static std::string read(const fs::path& path) { std::ifstream in(path, std::ios::binary); return {std::istreambuf_iterator<char>(in), {}}; }
int wmain(int argc, wchar_t** argv) {
    try {
        need(argc == 2, "preflight_diagnostics EMPTY_DIRECTORY"); const fs::path root(argv[1]);
        need(fs::is_directory(root) && fs::is_empty(root), "A fresh empty owned test directory is required");
        const auto candidate_dir = root / L"후보 & 입력"; fs::create_directories(candidate_dir / L"hour-0001");
        const auto source_log = candidate_dir / L"hour-0001" / L"video-000001.encoder.log";
        std::string original(100000, 'A'); original += "\n\"quoted\" \\ slash\t"; original.push_back('\0'); original.push_back('\1'); original.push_back(static_cast<char>(0xff)); original += u8" 한국어 끝";
        { std::ofstream out(source_log, std::ios::binary); out.write(original.data(), static_cast<std::streamsize>(original.size())); }
        { std::ofstream(candidate_dir / L"video.mp4") << "private video marker"; std::ofstream(candidate_dir / L"blackbox.jsonl") << "private blackbox marker"; }
        const auto logs = collect_encoder_logs(candidate_dir);
        need(logs.size() == 1 && logs[0].bytes == original.size() && logs[0].tail.size() == 4096 && logs[0].truncated, "Encoder tail was not bounded correctly");
        need(logs[0].relative_path == "hour-0001/video-000001.encoder.log", "Log paths must be relative to candidate");
        Report report; report.width = 3840; report.height = 2160; report.required_fps = 30.00003; report.target_bitrate_mbps = 100;
        report.error = u8"사전 검사 실패\n\"원인\"\t";
        Candidate first; first.encoder = "h264_amf"; first.preset = "quality"; first.stage = "paced"; first.state = "failed"; first.error = "test\r\nerror";
        first.metrics = {{"capacity_fps", 30.827471}, {"queued_frames", 2}, {"unknown", std::numeric_limits<double>::quiet_NaN()}}; first.logs = logs;
        report.candidates.push_back(first);
        const auto directory = root / L"영속 보고서 & 폴더";
        const auto failed = save_report(report, directory); need(failed.success && fs::is_regular_file(failed.path), "Failure report did not persist");
        const auto failed_contents = read(failed.path); pigrec_json::JsonRecord parsed(failed_contents);
        need(parsed.get("success") == "false" && parsed.get("media_preserved") == "false", "Failure status/scope changed");
        report.success = true; report.error.clear(); report.candidates[0].state = "passed";
        const auto passed = save_report(report, directory); need(passed.success && passed.path != failed.path, "Repeated report overwrote earlier evidence");
        need(read(failed.path) == failed_contents && read(source_log) == original, "Saving diagnostics changed source/previous report");
        const auto blocked = root / L"not-a-directory"; { std::ofstream(blocked) << "preserve"; }
        const auto denied = save_report(report, blocked);
        need(!denied.success && denied.path.empty() && !denied.error.empty() && report.success, "Diagnostic failure must be returned without changing original verdict");
        need(read(blocked) == "preserve", "Diagnostic failure changed unrelated file");
        Report bounded = report; bounded.error.assign(100000, '\1'); bounded.candidates.resize(12, first);
        for (auto& candidate : bounded.candidates) {
            candidate.logs.resize(12, logs[0]); candidate.error.assign(100000, '\2');
            for (int n = 0; n < 70; ++n) candidate.metrics["metric_" + std::to_string(n)] = n + 0.5;
            for (auto& log : candidate.logs) { log.tail.assign(100000, '\3'); log.error.assign(100000, '\4'); }
        }
        const auto capped = save_report(bounded, directory); need(capped.success && fs::file_size(capped.path) <= 512 * 1024, "Worst-case control-character report exceeded bounds");
        const auto capped_contents = read(capped.path); pigrec_json::JsonRecord capped_json(capped_contents);
        need(capped_json.get("candidates_truncated") == "true", "Candidate truncation was not reported");
        // 모든 진단 결과는 JSON뿐이며 원본 영상/blackbox는 보존하지 않는다.
        for (const auto& entry : fs::directory_iterator(directory)) need(entry.path().extension() == L".json", "Temporary/media files leaked into diagnostic output");
        std::ofstream(root / L"results.json") << "{\"failure\":" << detail::quote(failed.path.u8string()) << ",\"success\":" << detail::quote(passed.path.u8string())
            << ",\"bounded\":" << detail::quote(capped.path.u8string()) << ",\"save_error\":" << detail::quote(denied.error) << "}";
        std::cout << "PASS\n"; return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
