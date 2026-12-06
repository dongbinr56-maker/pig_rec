// 인수인계: 카메라 요청값·드라이버 관측값·수동 검증을 공유하는 자료형.
// 미지원/실패/미조회(nullopt)를 0 또는 false로 바꾸면 블랙박스가 사실과 달라진다.
// 이 파일의 정책은 시작 전 확인과 녹화 중 확인에 공통으로 사용한다.
#pragma once

#include <array>
#include <cstdint>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

// 구 설정 파일/호환 API의 기본 요청값이다. 이 값 자체는 드라이버가 제공한
// 범위나 실제 촬영 조건의 증거가 아니며 네이티브 요청은 별도 nullable 필드에 둔다.
struct CameraOptions {
    int exposure = -6, gain = 32, white_balance = 4600;
    bool auto_exposure = false, auto_wb = false, auto_focus = false;
};

// 숫자 0과 자동 상태 false도 유효한 관측값이다. 값의 존재 여부와 값을 분리한다.
struct DriverValues {
    std::optional<long> exposure, gain, white_balance, focus;
    std::optional<bool> auto_exposure, auto_wb, auto_focus;
};

// 마지막 설정 명령의 결과이며 조회값이 아니다. 미지원/미시도는 nullopt로 남긴다.
struct ApplyResult {
    std::optional<bool> exposure, gain, white_balance, focus;
};

// set_ok는 명령 성공 여부, observed는 조회 결과로 서로 대체할 수 없다.
// observed_auto의 nullopt는 플래그 미확인/충돌도 포함하며 수동 상태로 간주하지 않는다.
struct ControlObservation {
    std::string key, name;
    std::optional<long> requested, observed;
    std::optional<bool> set_ok;
    bool manual_supported = false;
    std::optional<bool> observed_auto;
};

// 한 번의 완료된 옵션 조회 묶음. 비동기 모드에서는 같은 묶음이 여러 영상
// 프레임에 재사용되므로 각 프레임의 센서 노출 당시 메타데이터로 해석하면 안 된다.
struct SettingsSnapshot {
    std::vector<ControlObservation> controls;
    CameraOptions requested;
    DriverValues observed;
    ApplyResult set_ok;
    std::string source;
    // 옵션 조회 시작/완료 UTC이며 영상 프레임의 노출 시각이 아니다.
    std::int64_t poll_begin_unix_us = 0, poll_end_unix_us = 0;
    // 네이티브 요청은 nullable이다. 미지원 속성에 요청값을 만들어 넣지 않는다.
    bool uses_native_controls = false;
    DriverValues requested_native;
    std::string observation_policy = "synchronous_driver_poll";
    // UTC 변경과 무관하게 관측 나이를 계산하는 단조 시계. epoch 값으로 직렬화하지 않는다.
    std::chrono::steady_clock::time_point poll_end_steady{};
    std::string observation_error;
};

// 시스템 UTC가 변경돼도 오래된 관측을 새 관측으로 오인하지 않도록 단조 시계만 사용한다.
// 이 함수는 나이를 계산할 뿐이다. 허용 시간과 중지 결정은 녹화 호출부가 담당한다.
inline std::optional<std::int64_t> settings_observation_age_us(const SettingsSnapshot& snapshot) {
    if (snapshot.poll_end_steady==std::chrono::steady_clock::time_point{}) return {};
    const auto age=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-snapshot.poll_end_steady).count();
    if (age<0) return {};
    return age;
}

// 준비 단계와 녹화 중 같은 수동 검증을 사용한다. 모드 미확인/충돌과 빈 옵션 목록도
// 검증 불가로 처리한다. 첫 실패 사유를 반환하며,
// 수동 미지원·쓰기 실패·조회 실패·값 변경 중 하나라도 있으면 녹화를 허용하지 않는다.
inline std::string manual_verification_error(const SettingsSnapshot& snapshot) {
    if (!snapshot.observation_error.empty()) return snapshot.observation_error;
    if (snapshot.controls.empty()) return "The driver exposed no verifiable camera controls";
    for (const auto& control : snapshot.controls) {
        const std::string prefix = control.key + ": ";
        if (!control.manual_supported) return prefix + "manual operation is not supported";
        if (!control.requested) return prefix + "no manual value was requested";
        if (control.set_ok != true) return prefix + "the manual write failed or is unknown";
        if (!control.observed) return prefix + "the driver value could not be read";
        if (!control.observed_auto.has_value()) return prefix + "the driver did not confirm a control mode";
        if (*control.observed_auto) return prefix + "automatic operation is active";
        if (*control.observed != *control.requested) return prefix + "the driver value differs from the requested value";
    }
    return {};
}
inline bool settings_manual_verified(const SettingsSnapshot& snapshot) {
    return manual_verification_error(snapshot).empty();
}

// 세 가지 구형 옵션 UI와의 호환 자료형. 새 동적 옵션에는 CameraControl을 사용한다.
struct ControlRange {
    int min, max, step;
    bool driver_reported;
};

using ControlRanges = std::array<ControlRange, 3>;
// 노출·게인·화이트밸런스의 과거 기본 범위다. 드라이버 범위 미확인 시 호환 정보일 뿐,
// 새 장비가 이 범위를 지원한다고 UI나 로그에서 단정해서는 안 된다.
inline constexpr ControlRanges profile_ranges{{{-11, -2, 1, false}, {0, 255, 1, false}, {2800, 6500, 1, false}}};
