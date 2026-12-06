// 초보 사용자를 위한 촬영 옵션/상태 설명이다. 카메라 호출이나 설정 변경은 하지 않는다.
// 문자열은 UTF-8이며 UI가 필요한 인코딩으로 바꿔 표시한다. 장비별 현재 상태는 UI가 덧붙인다.
#pragma once
#include <string>

struct ControlHelp {
    std::string title;
    std::string body;
    bool known = false;
};

// key는 CameraControl.key 또는 UI 도움말 키이다. 알 수 없는 항목은 효과를 추측하지 않는다.
// driver_name은 미등록 옵션의 제목에만 사용하며 등록된 설명을 바꾸지 않는다.
ControlHelp control_help(const std::string& key, const std::string& driver_name = {});
