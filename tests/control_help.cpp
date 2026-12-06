// 실제 DirectShow 옵션 목록을 읽어 도움말 누락을 검사한다. 장비나 카메라 API는 호출하지 않는다.
// 내용 검사는 단위/방향을 만들어 내지 않는 안내와 초보자에게 중요한 기능 차이를 지키기 위한 것이다.
#include "control_help.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <set>
#include <stdexcept>

static void need(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
static bool has(const std::string& value, const char* term) { return value.find(term) != std::string::npos; }
int wmain(int argc, wchar_t** argv) {
    try {
        need(argc == 2, "control_help_test requires the camera.cpp source path");
        std::ifstream input(std::filesystem::path(argv[1]), std::ios::binary);
        need(bool(input), "Cannot read actual camera control specifications");
        const std::string source{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        const auto begin = source.find("const ControlSpec specs[]");
        const auto end = source.find("};", begin);
        need(begin != std::string::npos && end != std::string::npos, "Camera control specifications not found");
        const auto specifications = source.substr(begin, end - begin);
        const std::regex key_pattern("\\{\\s*\"([a-z0-9_]+)\"\\s*,");
        std::set<std::string> keys, bodies;
        for (std::sregex_iterator it(specifications.begin(), specifications.end(), key_pattern), last; it != last; ++it) {
            const auto key = (*it)[1].str();
            const auto help = control_help(key, u8"드라이버 표시 이름");
            need(keys.insert(key).second, "Actual camera contains duplicate option keys");
            need(help.known && !help.title.empty() && !help.body.empty(), "Advertised camera option lacks registered help");
            need(bodies.insert(help.body).second, "Distinct camera options share an uninformative generic description");
            need(help.body.size() < 1200, "Camera tooltip is too long to read comfortably");
            // 공통 슬라이더 방향이나 숫자 단위를 모든 장비에 고정하는 설명을 금지한다.
            for (const auto* assumption : {u8"값이 커질수록", u8"값을 올리면 항상", u8"밀리초 단위", u8"초 단위입니다", u8"음수이면 어두워"})
                need(!has(help.body, assumption), "Help assumes a universal driver direction or unit");
        }
        need(keys.size() >= 17, "Actual standard camera control coverage unexpectedly shrank");
        need(has(control_help("exposure").body, u8"움직임") && has(control_help("exposure").body, "FPS"),
             "Exposure help omits motion/FPS tradeoff");
        need(has(control_help("gain").body, u8"잡음"), "Gain help omits signal-noise tradeoff");
        need(has(control_help("brightness").body, u8"노출과는 다릅니다"), "Brightness is confused with exposure");
        need(has(control_help("sharpness").body, u8"렌즈의 초점"), "Sharpness is confused with optical focus");
        need(has(control_help("white_balance").body, u8"정확한 색 측정") && has(control_help("white_balance").body, u8"것은 아닙니다"),
             "White balance incorrectly promises color calibration");
        const auto peaking = control_help("focus_peaking");
        need(peaking.known && has(peaking.body, u8"보장하지") && has(peaking.body, u8"녹화를 시작하면") &&
             has(peaking.body, u8"저장 영상에 들어가지 않습니다"), "Peaking scope/storage contract is unclear");
        for (const auto* key : {"capture_mode", "input_fps", "preview_fps", "recording_fps", "power_state",
                               "summary", "manual_controls", "storage", "event", "h264_archive"}) {
            const auto help = control_help(key);
            need(help.known && !help.title.empty() && !help.body.empty(), "UI help topic is missing");
        }
        const auto fallback = control_help("vendor_magic_control", u8"제조사 추가 옵션");
        need(!fallback.known && fallback.title == u8"제조사 추가 옵션" && has(fallback.body, u8"제조사 설명") &&
             has(fallback.body, u8"단위는 장비 모델에 따라"), "Unknown option invents a device-specific effect");
        need(!control_help("").title.empty() && !control_help("").body.empty() && !control_help("").known,
             "Empty/unknown option lacks a safe fallback");
        std::cout << "PASS: " << keys.size() << " advertised camera controls, UI help, and honest fallback\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
