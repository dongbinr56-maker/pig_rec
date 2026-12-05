#include "app.h"
#include <filesystem>

AppConfig g_config{};
std::string g_ini_path{};
namespace fs = std::filesystem;

static fs::path ini_file(const std::string& path) {
    const auto file = fs::u8path(path);
    if (file.is_absolute()) return file;
    wchar_t exe[32768]{};
    const auto n = GetModuleFileNameW(nullptr, exe, 32768);
    return n && n < 32768 ? fs::path(exe).parent_path() / file : fs::absolute(file);
}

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
    auto getb = [&](const wchar_t* section, const wchar_t* key, bool def) { return geti(section, key, def) != 0; };
    g_config.camera_index   = geti(L"Camera", L"Index", 0);
    g_config.width          = geti(L"Camera", L"Width", 3840);
    g_config.height         = geti(L"Camera", L"Height", 2160);
    g_config.fps            = geti(L"Camera", L"Fps", 30);
    g_config.exposure       = geti(L"Camera", L"Exposure", -6);
    g_config.gain           = geti(L"Camera", L"Gain", 32);
    g_config.white_balance  = geti(L"Camera", L"WhiteBalance", 4600);
    g_config.auto_exposure  = getb(L"Camera", L"AutoExposure", false);
    g_config.auto_wb        = getb(L"Camera", L"AutoWb", false);
    g_config.auto_focus     = getb(L"Camera", L"AutoFocus", false);

    gets(L"Storage", L"SaveDir", L"", g_config.save_dir);
    g_config.segment_seconds     = geti(L"Storage", L"SegmentSeconds", 3600);
    gets(L"Storage", L"Codec", L"MJPG", g_config.codec);
    g_config.estimated_bitrate_mbps = geti(L"Storage", L"EstimatedBitrateMbps", 50);

    gets(L"Rosc", L"Time", L"", g_config.rosc_time);

    g_config.auto_stop_threshold_percent = geti(L"Storage", L"AutoStopThresholdPercent", 95);
    g_config.min_free_gb                 = geti(L"Storage", L"MinFreeGb", 50);

    gets(L"Ui", L"PreviewTitle", L"Camera Preview", g_config.preview_title);
    g_config.preview_max_fps = geti(L"Ui", L"PreviewMaxFps", 15);

    return true;
}

bool save_config(const std::string& path) {
    const auto ini = ini_file(path);
    g_ini_path = ini.u8string();
    // New profiles are UTF-16; WritePrivateProfileStringW otherwise saves via the ANSI code page.
    HANDLE file = CreateFileW(ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        const wchar_t bom = 0xfeff;
        DWORD n = 0;
        const bool written = WriteFile(file, &bom, sizeof(bom), &n, nullptr) && n == sizeof(bom);
        CloseHandle(file);
        if (!written) return false;
    }
    bool ok = true;
    auto seti = [&](const wchar_t* section, const wchar_t* key, int value) {
        if (!WritePrivateProfileStringW(section, key, std::to_wstring(value).c_str(), ini.c_str())) ok = false;
    };
    auto sets = [&](const wchar_t* section, const wchar_t* key, const std::string& value) {
        if (!WritePrivateProfileStringW(section, key, fs::u8path(value).c_str(), ini.c_str())) ok = false;
    };
    seti(L"Camera", L"Index", g_config.camera_index);
    seti(L"Camera", L"Width", g_config.width);
    seti(L"Camera", L"Height", g_config.height);
    seti(L"Camera", L"Fps", g_config.fps);
    seti(L"Camera", L"Exposure", g_config.exposure);
    seti(L"Camera", L"Gain", g_config.gain);
    seti(L"Camera", L"WhiteBalance", g_config.white_balance);
    seti(L"Camera", L"AutoExposure", g_config.auto_exposure);
    seti(L"Camera", L"AutoWb", g_config.auto_wb);
    seti(L"Camera", L"AutoFocus", g_config.auto_focus);

    sets(L"Storage", L"SaveDir", g_config.save_dir);
    seti(L"Storage", L"SegmentSeconds", g_config.segment_seconds);
    sets(L"Storage", L"Codec", g_config.codec);
    seti(L"Storage", L"EstimatedBitrateMbps", g_config.estimated_bitrate_mbps);

    sets(L"Rosc", L"Time", g_config.rosc_time);

    seti(L"Storage", L"AutoStopThresholdPercent", g_config.auto_stop_threshold_percent);
    seti(L"Storage", L"MinFreeGb", g_config.min_free_gb);

    sets(L"Ui", L"PreviewTitle", g_config.preview_title);
    seti(L"Ui", L"PreviewMaxFps", g_config.preview_max_fps);

    return ok;
}