// 전원 정보와 상태 전이만 담당한다. 녹화 중지, 전원 계획 변경, UI 호출은 하지 않는다.
// Monitor와 KeepAwakeGuard는 한 작업 스레드에서 사용하며 UI에는 값 복사본을 전달한다.
#pragma once
#include <windows.h>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pigrec_power {
enum class AcState { Unknown, Offline, Online };

struct Snapshot {
    bool query_ok = false;
    DWORD query_error = 0;
    AcState ac = AcState::Unknown;
    // nullopt는 조회 불명이며 false(배터리 없음/충전 안 함)와 다르다.
    std::optional<bool> battery_present, charging, battery_saver;
    std::optional<unsigned> battery_percent;
    std::optional<std::uint32_t> remaining_seconds, full_life_seconds;
    BYTE raw_ac = 255, raw_battery_flags = 255, raw_battery_percent = 255;
};

// 테스트에서는 성공 여부/원시 값/오류를 주입한다. 기본 구현만 Windows 조회 API를 사용한다.
using Query = std::function<bool(SYSTEM_POWER_STATUS&, DWORD&)>;
Snapshot decode_status(bool succeeded, const SYSTEM_POWER_STATUS& raw, DWORD error = 0);
Snapshot read_status(const Query& query = {});
const char* ac_name(AcState value) noexcept;
std::string format_status_ko(const Snapshot& status);
std::string status_json(const Snapshot& status);

struct Event {
    std::string type, message_ko;
    bool alert = false;
    Snapshot snapshot;
    std::optional<AcState> previous_ac;
    // 알림 시각은 폴링 관측 시각이다. 중간 조회 실패/AC 불명 구간이 있으면 실제 분리 시각을 단정하지 않는다.
    bool observation_gap = false;
};
std::string event_json(const Event& event);

struct Update {
    Snapshot snapshot;
    bool changed = false;
    std::vector<Event> events;
};

class Monitor {
public:
    explicit Monitor(Query query = {});
    // 호출 간격은 소유 작업 스레드가 약 1초로 제한한다. 내부 타이머/백그라운드 작업은 없다.
    Update poll();
    // 순수 상태 전이 경계. 남은 초의 매초 감소만으로 블랙박스 이벤트를 만들지는 않는다.
    Update observe(const Snapshot& status);
    void reset();
    static constexpr unsigned low_percent = 20;
    static constexpr unsigned rearm_percent = 25;
private:
    Query query_;
    std::optional<Snapshot> previous_;
    std::optional<AcState> last_known_ac_;
    bool observation_gap_ = false, low_latched_ = false;
};

enum class KeepAwakeError { None, ApiFailure, WrongThread, ThreadUnavailable, CallbackFailure };
struct KeepAwakeStatus {
    // active는 Windows가 마지막으로 수락한 이 스레드의 요청이다. 수동 절전/덮개 닫기 방지를 보장하지 않는다.
    bool requested = false, active = false, display_required = false, last_operation_ok = true;
    DWORD owner_thread_id = 0;
    KeepAwakeError error = KeepAwakeError::None;
};
using ExecutionRequest = std::function<EXECUTION_STATE(EXECUTION_STATE)>;
using ThreadId = std::function<DWORD()>;
const char* keep_awake_error_name(KeepAwakeError value) noexcept;
std::string format_keep_awake_ko(const KeepAwakeStatus& status);
std::string keep_awake_json(const KeepAwakeStatus& status);

class KeepAwakeGuard {
public:
    explicit KeepAwakeGuard(ExecutionRequest request = {}, ThreadId thread_id = {});
    ~KeepAwakeGuard() noexcept;
    KeepAwakeGuard(const KeepAwakeGuard&) = delete;
    KeepAwakeGuard& operator=(const KeepAwakeGuard&) = delete;
    KeepAwakeGuard(KeepAwakeGuard&&) = delete;
    KeepAwakeGuard& operator=(KeepAwakeGuard&&) = delete;
    // 첫 begin 시점에 작업 스레드에 결속한다. 기본은 시스템 유휴 절전만 억제한다.
    // 같은 스레드의 다른 SetThreadExecutionState 소유자와 중첩하지 않는다.
    bool begin(bool keep_display = false) noexcept;
    // 반드시 같은 작업 스레드에서 명시적으로 해제하고 결과를 기록한다. 실패 시 active를 거짓으로 숨기지 않는다.
    bool end() noexcept;
    KeepAwakeStatus status() const noexcept { return status_; }
private:
    bool on_owner_thread() noexcept;
    bool failed(KeepAwakeError error) noexcept;
    ExecutionRequest request_;
    ThreadId thread_id_;
    KeepAwakeStatus status_;
};
} // namespace pigrec_power
