// Python이 만든 작은 로그 fixture를 요약한다. 영상 코덱/카메라/설치가 필요하지 않다.
#include "session_summary.h"
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <iostream>
#include <string>

int wmain(int argc, wchar_t** argv) {
    if (argc < 2 || argc > 3) return 2;
    unsigned cancel_after = 0, callbacks = 0;
    if (argc == 3) cancel_after = static_cast<unsigned>(std::wcstoul(argv[2], nullptr, 10));
    const auto result = write_session_summary(std::filesystem::path(argv[1]), [&] {
        ++callbacks; return cancel_after != 0 && callbacks >= cancel_after;
    });
    std::cout << "SUCCESS=" << result.success << " CANCELLED=" << result.cancelled
              << " FRAMES=" << result.data.recorded_frames << " CALLBACKS=" << callbacks << '\n';
    if (!result.error.empty()) std::cerr << result.error << '\n';
    return result.success ? 0 : result.cancelled ? 3 : 1;
}
