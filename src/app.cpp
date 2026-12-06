// 사용자별 INI 입출력. UTF-8 내부 문자열/UTF-16 경로, 소수 FPS와 장비별 프로필을 보존한다.
// 개인 설정은 기본적으로 LocalAppData에 두어 실행 작업 디렉터리나 배포본에 섞이지 않게 한다.
#include "app.h"
#include <filesystem>
#include <cmath>
#include <sstream>
#include <locale>
#include <algorithm>

AppConfig g_config{};
std::string g_ini_path{};
namespace fs = std::filesystem;

// 테스트는 절대 경로로 격리할 수 있다. LocalAppData가 없을 때만 현재 위치를 사용한다.
static fs::path ini_file(const std::string& path) {
    const auto file = fs::u8path(path);
    if (file.is_absolute()) return file;
    wchar_t local[32768]{};
    const auto n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
    if (!n || n >= 32768) return fs::absolute(file);
    const auto dir = fs::path(local) / L"PigRec";
    fs::create_directories(dir);
    return dir / file;
}

// 누락된 파일/키는 INI API의 기본값을 사용한다. true가 기존 파일의 존재를 뜻하지 않는다.
bool load_config(const std::string& path) {
    const auto ini = ini_file(path);
    g_ini_path = ini.u8string();
    auto geti = [&](const wchar_t* section, const wchar_t* key, int def) {
        return static_cast<int>(GetPrivateProfileIntW(section, key, def, ini.c_str()));
    };
    auto gets = [&](const wchar_t* section, const wchar_t* key, const wchar_t* def, std::string& out) {
        wchar_t buf[32768]{};
        GetPrivateProfileStringW(section, key, def, buf, 32768, ini.c_str());
        out = fs::path(buf).u8string();
    };
    g_config.camera_index   = geti(L"Camera", L"Index", 0);
    g_config.width          = geti(L"Camera", L"Width", 3840);
    g_config.height         = geti(L"Camera", L"Height", 2160);
    std::string fps_text;
    gets(L"Camera", L"Fps", L"30", fps_text);
    // Windows 지역 설정과 무관하게 소수점 표기를 일정하게 유지한다.
    std::istringstream fps_stream(fps_text);
    fps_stream.imbue(std::locale::classic());
    if (!(fps_stream >> g_config.fps) || !std::isfinite(g_config.fps) || g_config.fps <= 0 || g_config.fps > 1000)
        g_config.fps = 30.0;
    gets(L"Camera", L"DeviceId", L"", g_config.camera_id);
    gets(L"Camera", L"DeviceName", L"", g_config.camera_name);
    gets(L"Camera", L"InputFormat", L"", g_config.input_format);
    std::string interval_text;
    gets(L"Camera", L"FrameInterval", L"0", interval_text);
    try { g_config.frame_interval = std::stoll(interval_text); } catch (...) { g_config.frame_interval = 0; }
    g_config.manual_profiles.clear();
    // 수동 편집/손상된 개수 값으로 무제한 반복하지 않도록 상한을 둔다.
    const int profile_count = std::clamp(geti(L"Profiles", L"Count", 0), 0, 128);
    for (int i = 0; i < profile_count; ++i) {
        const auto section = L"Profile" + std::to_wstring(i);
        std::string id;
        gets(section.c_str(), L"DeviceId", L"", id);
        if (id.empty()) continue;
        const int count = std::clamp(geti(section.c_str(), L"Count", 0), 0, 128);
        for (int j = 0; j < count; ++j) {
            std::string key;
            gets(section.c_str(), (L"Key" + std::to_wstring(j)).c_str(), L"", key);
            if (!key.empty()) g_config.manual_profiles[id][key] = geti(section.c_str(), (L"Value" + std::to_wstring(j)).c_str(), 0);
        }
    }
    g_config.exposure       = geti(L"Camera", L"Exposure", -6);
    g_config.gain           = geti(L"Camera", L"Gain", 32);
    g_config.white_balance  = geti(L"Camera", L"WhiteBalance", 4600);
    // 이전 프로필의 자동 설정도 현재 수동 전용 정책으로 정규화한다.
    g_config.auto_exposure = g_config.auto_wb = g_config.auto_focus = false;

    gets(L"Storage", L"SaveDir", L"", g_config.save_dir);
    // 새 UI 녹화는 H.264 MKV 직접 저장/30분 분할을 사용한다.
    // 기존 세션의 보관/복원은 세션 메타데이터로 결정하며 이 사용자 설정 전환과 별개다.
    g_config.segment_seconds = 1800;
    g_config.codec = "H264";
    g_config.realtime_h264 = true;
    std::string target_text;
    const auto default_target = std::to_wstring(AppConfig::default_target_bitrate_mbps);
    gets(L"Storage", L"TargetBitrateMbps", default_target.c_str(), target_text);
    std::istringstream target_stream(target_text);
    target_stream.imbue(std::locale::classic());
    int target = AppConfig::default_target_bitrate_mbps;
    // 숫자 뒤의 임의 문자열/소수/오버플로를 허용하지 않는다. 손상값은 기본값으로 복구한다.
    if (!(target_stream >> target) || target < AppConfig::min_target_bitrate_mbps || target > AppConfig::max_target_bitrate_mbps ||
        !(target_stream >> std::ws).eof()) target = AppConfig::default_target_bitrate_mbps;
    g_config.target_bitrate_mbps = target;
    g_config.estimated_bitrate_mbps = geti(L"Storage", L"EstimatedBitrateMbps", 50);

    gets(L"Rosc", L"Time", L"", g_config.rosc_time);

    g_config.auto_stop_threshold_percent = geti(L"Storage", L"AutoStopThresholdPercent", 95);
    g_config.min_free_gb                 = geti(L"Storage", L"MinFreeGb", 50);

    gets(L"Ui", L"PreviewTitle", L"Camera Preview", g_config.preview_title);
    // 이전 INI의 30 FPS 값도 새 미리보기 상한 15 FPS에 맞춘다. 녹화 FPS는 바꾸지 않는다.
    g_config.preview_max_fps = std::clamp(geti(L"Ui", L"PreviewMaxFps", 15), 1, 15);

    return true;
}

// 검사하는 파일 생성·키 쓰기·교체 오류는 false로 전달한다. 마지막 INI 캐시 flush 반환값은 검사하지 않는다.
bool save_config(const std::string& path) {
    try {
    const auto ini = ini_file(path);
    g_ini_path = ini.u8string();
    const auto temporary = fs::path(ini.wstring() + L".tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    // UTF-16 임시 파일의 전체 기록이 성공한 뒤에만 기존 설정을 교체한다.
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    {
        const wchar_t bom = 0xfeff;
        DWORD n = 0;
        const bool written = WriteFile(file, &bom, sizeof(bom), &n, nullptr) && n == sizeof(bom);
        CloseHandle(file);
        if (!written) { DeleteFileW(temporary.c_str()); return false; }
    }
    bool ok = true;
    auto seti = [&](const wchar_t* section, const wchar_t* key, int value) {
        if (!WritePrivateProfileStringW(section, key, std::to_wstring(value).c_str(), temporary.c_str())) ok = false;
    };
    auto sets = [&](const wchar_t* section, const wchar_t* key, const std::string& value) {
        if (!WritePrivateProfileStringW(section, key, fs::u8path(value).c_str(), temporary.c_str())) ok = false;
    };
    seti(L"Camera", L"Index", g_config.camera_index);
    seti(L"Camera", L"Width", g_config.width);
    seti(L"Camera", L"Height", g_config.height);
    std::ostringstream fps_stream;
    fps_stream.imbue(std::locale::classic());
    fps_stream.precision(12);
    fps_stream << g_config.fps;
    sets(L"Camera", L"Fps", fps_stream.str());
    sets(L"Camera", L"DeviceId", g_config.camera_id);
    sets(L"Camera", L"DeviceName", g_config.camera_name);
    sets(L"Camera", L"InputFormat", g_config.input_format);
    sets(L"Camera", L"FrameInterval", std::to_string(g_config.frame_interval));
    int profile_index = 0;
    for (const auto& profile : g_config.manual_profiles) {
        const auto section = L"Profile" + std::to_wstring(profile_index++);
        sets(section.c_str(), L"DeviceId", profile.first);
        int control_index = 0;
        for (const auto& control : profile.second) {
            sets(section.c_str(), (L"Key" + std::to_wstring(control_index)).c_str(), control.first);
            seti(section.c_str(), (L"Value" + std::to_wstring(control_index++)).c_str(), control.second);
        }
        seti(section.c_str(), L"Count", control_index);
    }
    seti(L"Profiles", L"Count", profile_index);
    seti(L"Camera", L"Exposure", g_config.exposure);
    seti(L"Camera", L"Gain", g_config.gain);
    seti(L"Camera", L"WhiteBalance", g_config.white_balance);
    seti(L"Camera", L"AutoExposure", g_config.auto_exposure);
    seti(L"Camera", L"AutoWb", g_config.auto_wb);
    seti(L"Camera", L"AutoFocus", g_config.auto_focus);

    sets(L"Storage", L"SaveDir", g_config.save_dir);
    seti(L"Storage", L"SegmentSeconds", g_config.segment_seconds);
    sets(L"Storage", L"Codec", g_config.codec);
    seti(L"Storage", L"TargetBitrateMbps", g_config.target_bitrate_mbps);
    seti(L"Storage", L"EstimatedBitrateMbps", g_config.estimated_bitrate_mbps);

    sets(L"Rosc", L"Time", g_config.rosc_time);

    seti(L"Storage", L"AutoStopThresholdPercent", g_config.auto_stop_threshold_percent);
    seti(L"Storage", L"MinFreeGb", g_config.min_free_gb);

    sets(L"Ui", L"PreviewTitle", g_config.preview_title);
    seti(L"Ui", L"PreviewMaxFps", g_config.preview_max_fps);

    // INI 캐시 반영을 요청한 뒤 완성 파일로 교체한다. 녹화 데이터의 정전 영속성과는 별개다.
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, temporary.c_str());
    if (ok) ok = MoveFileExW(temporary.c_str(), ini.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok) DeleteFileW(temporary.c_str());
    return ok;
    } catch (...) { return false; }
}
