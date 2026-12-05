#include "app.h"
#include <filesystem>
#include <cstdio>

int main() {
    namespace fs = std::filesystem;
    const auto dir = fs::current_path() / (L"설정 시험-" + std::to_wstring(GetCurrentProcessId()));
    if (!fs::create_directory(dir)) return 2;
    const auto ini = dir / L"config.ini";
    const auto save = (dir / L"현미경 녹화").u8string();
    load_config(ini.u8string());
    g_config.gain = 62; g_config.exposure = -9; g_config.auto_wb = true; g_config.save_dir = save;
    save_config(g_ini_path);
    g_config = {};
    load_config(ini.u8string());
    const bool ok = fs::is_regular_file(ini) && g_config.gain == 62 && g_config.exposure == -9 && g_config.auto_wb && g_config.save_dir == save;
    std::puts(ok ? "settings round-trip OK" : "FAIL: saved options/path did not round-trip through a Korean INI path");
    fs::remove(ini); fs::remove(dir);
    return ok ? 0 : 1;
}
