// 한글 경로·소수 FPS·모드·장비별 프로필 왕복, 읽기 전용 INI의 기존 값 보존을 검사한다.
// 구형 자동 촬영·코덱·분할 설정의 전환과 실제 비트레이트 기본값/범위/직렬화도 확인한다.
#include "app.h"
#include <filesystem>
#include <cstdio>
#include <cmath>

int main() {
    namespace fs = std::filesystem;
    const auto dir = fs::current_path() / (L"설정 시험-" + std::to_wstring(GetCurrentProcessId()));
    if (!fs::create_directory(dir)) return 2;
    const auto ini = dir / L"config.ini";
    const auto save = (dir / L"현미경 녹화").u8string();
    load_config(ini.u8string());
    const bool defaults_ok = g_config.codec == "H264" && g_config.segment_seconds == 1800
        && g_config.target_bitrate_mbps == AppConfig::default_target_bitrate_mbps;
    g_config.target_bitrate_mbps = 250;
    g_config.gain = 62; g_config.exposure = -9; g_config.auto_wb = true; g_config.save_dir = save;
    g_config.fps = 30000.0 / 1001.0;
    g_config.camera_id = "device:test-camera";
    g_config.camera_name = u8"현미경 카메라";
    g_config.input_format = "MJPG";
    g_config.frame_interval = 333667;
    g_config.manual_profiles["device:test-camera"] = {{"gain", 77}, {"exposure", -5}, {"focus", 45}};
    if (!save_config(g_ini_path)) return 3;
    SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_READONLY);
    g_config.gain = 99;
    const bool refused = !save_config(g_ini_path);
    SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_NORMAL);
    g_config = {};
    load_config(ini.u8string());
    bool ok = defaults_ok && g_config.codec == "H264" && g_config.segment_seconds == 1800
        && g_config.target_bitrate_mbps == 250 && fs::is_regular_file(ini) && g_config.gain == 62 && g_config.exposure == -9 && !g_config.auto_wb && g_config.save_dir == save
        && std::abs(g_config.fps - 30000.0 / 1001.0) < 1e-8 && g_config.camera_id == "device:test-camera"
        && g_config.camera_name == u8"현미경 카메라" && g_config.input_format == "MJPG" && refused
        && g_config.frame_interval == 333667 && g_config.manual_profiles["device:test-camera"]["gain"] == 77
        && g_config.manual_profiles["device:test-camera"]["exposure"] == -5;
    // 이전 코덱/1시간 분할 INI는 새 녹화 정책으로 읽되, 과거 세션 파일은 이 시험에서 접근하지 않는다.
    const wchar_t* legacy_codecs[] = {L"MJPG", L"H264_LOSSLESS"};
    for (const auto* legacy_codec : legacy_codecs) {
        const bool written = WritePrivateProfileStringW(L"Storage", L"Codec", legacy_codec, ini.c_str()) != 0
            && WritePrivateProfileStringW(L"Storage", L"SegmentSeconds", L"3600", ini.c_str()) != 0;
        load_config(ini.u8string());
        ok = written && g_config.codec == "H264" && g_config.segment_seconds == 1800
            && g_config.target_bitrate_mbps == 250 && ok;
    }
    const auto target_case = [&](const wchar_t* text, int expected) {
        if (!WritePrivateProfileStringW(L"Storage", L"TargetBitrateMbps", text, ini.c_str())) return false;
        load_config(ini.u8string());
        return g_config.target_bitrate_mbps == expected;
    };
    ok = target_case(L"1", AppConfig::min_target_bitrate_mbps) && ok;
    ok = target_case(L"1000", AppConfig::max_target_bitrate_mbps) && ok;
    // 구형 추정값이 남아 있어도 실제 인코더 목표값이 없으면 새 기본값을 사용한다.
    ok = target_case(nullptr, AppConfig::default_target_bitrate_mbps) && ok;
    const wchar_t* invalid_targets[] = {L"", L"0", L"-1", L"1001", L"100abc", L"100.5", L"999999999999999999999", L"abc"};
    for (const auto* text : invalid_targets)
        ok = target_case(text, AppConfig::default_target_bitrate_mbps) && ok;
    g_config.target_bitrate_mbps = 250;
    ok = save_config(g_ini_path) && ok;
    g_config = {};
    load_config(ini.u8string());
    ok = g_config.codec == "H264" && g_config.segment_seconds == 1800 && g_config.target_bitrate_mbps == 250 && ok;
    std::puts(ok ? "settings round-trip and H264 migration OK" : "FAIL: settings persistence, H264 migration, or target bitrate validation");
    fs::remove(ini); fs::remove(dir);
    return ok ? 0 : 1;
}
