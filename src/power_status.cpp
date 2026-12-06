#include "power_status.h"
#include "json_record.h"
#include <locale>
#include <sstream>
#include <utility>

namespace pigrec_power {
namespace {
template<class T> std::string optional_json(const std::optional<T>& value) {
    if (!value) return "null";
    std::ostringstream out; out.imbue(std::locale::classic()); out << std::boolalpha << *value;
    return out.str();
}
bool meaningful_change(const Snapshot& a, const Snapshot& b) {
    // 남은 시간의 추정치는 1초마다 움직일 수 있으므로 알림/로그 변경 판정에서 제외한다.
    return a.query_ok != b.query_ok || a.query_error != b.query_error || a.ac != b.ac ||
        a.battery_present != b.battery_present || a.charging != b.charging ||
        a.battery_percent != b.battery_percent || a.battery_saver != b.battery_saver ||
        a.raw_ac != b.raw_ac || a.raw_battery_flags != b.raw_battery_flags ||
        a.raw_battery_percent != b.raw_battery_percent;
}
}

Snapshot decode_status(bool succeeded, const SYSTEM_POWER_STATUS& raw, DWORD error) {
    Snapshot result;
    result.query_ok = succeeded;
    result.query_error = succeeded ? 0 : error;
    if (!succeeded) return result; // 실패한 출력 버퍼나 이전 성공 값을 최신 상태로 표시하지 않는다.
    result.raw_ac = raw.ACLineStatus;
    result.raw_battery_flags = raw.BatteryFlag;
    result.raw_battery_percent = raw.BatteryLifePercent;
    if (raw.ACLineStatus == 0) result.ac = AcState::Offline;
    else if (raw.ACLineStatus == 1) result.ac = AcState::Online;
    // 255는 비트 조합이 아니라 unknown 센티널이다. 먼저 검사해야 no-battery/charging 오인이 없다.
    if (raw.BatteryFlag != 255 && (raw.BatteryFlag & 0x70) == 0) {
        result.battery_present = (raw.BatteryFlag & 128) == 0;
        if (*result.battery_present) result.charging = (raw.BatteryFlag & 8) != 0;
    }
    if (result.battery_present != std::optional<bool>{false} && raw.BatteryLifePercent <= 100)
        result.battery_percent = raw.BatteryLifePercent;
    if (raw.SystemStatusFlag <= 1) result.battery_saver = raw.SystemStatusFlag == 1;
    if (result.battery_present == std::optional<bool>{true} && result.ac == AcState::Offline) {
        if (raw.BatteryLifeTime != MAXDWORD) result.remaining_seconds = raw.BatteryLifeTime;
        if (raw.BatteryFullLifeTime != MAXDWORD) result.full_life_seconds = raw.BatteryFullLifeTime;
    }
    return result;
}

Snapshot read_status(const Query& query) {
    SYSTEM_POWER_STATUS raw{};
    DWORD error = 0;
    bool succeeded = false;
    try {
        if (query) succeeded = query(raw, error);
        else {
            SetLastError(ERROR_SUCCESS);
            succeeded = GetSystemPowerStatus(&raw) != 0;
            if (!succeeded) error = GetLastError();
        }
    } catch (...) {
        // 기본 Windows 조회는 예외를 던지지 않는다. 주입된 경계의 예외도 작업 루프 밖으로 보내지 않는다.
        error = ERROR_UNHANDLED_EXCEPTION;
    }
    return decode_status(succeeded, raw, error);
}

const char* ac_name(AcState value) noexcept {
    switch (value) {
    case AcState::Online: return "online";
    case AcState::Offline: return "offline";
    default: return "unknown";
    }
}

std::string format_status_ko(const Snapshot& status) {
    if (!status.query_ok) return "전원 상태 조회 실패" + (status.query_error ? " (오류 " + std::to_string(status.query_error) + ")" : "");
    std::string text = status.ac == AcState::Online ? "AC 연결" : status.ac == AcState::Offline ? "AC 미연결" : "AC 상태 불명";
    if (status.battery_present == std::optional<bool>{false}) text += " · 배터리 없음";
    else {
        if (!status.battery_present) text += " · 배터리 상태 불명";
        if (status.battery_percent) text += " · 배터리 " + std::to_string(*status.battery_percent) + "%";
        else text += " · 잔량 불명";
        if (status.charging == std::optional<bool>{true}) text += " · 충전 중";
    }
    if (status.battery_saver == std::optional<bool>{true}) text += " · 배터리 절약 모드";
    return text;
}

std::string status_json(const Snapshot& status) {
    std::ostringstream out; out.imbue(std::locale::classic()); out << std::boolalpha;
    out << "{\"query_ok\":" << status.query_ok << ",\"query_error\":" << status.query_error
        << ",\"ac\":" << pigrec_json::quoted(ac_name(status.ac))
        << ",\"battery_present\":" << optional_json(status.battery_present)
        << ",\"charging\":" << optional_json(status.charging)
        << ",\"battery_percent\":" << optional_json(status.battery_percent)
        << ",\"battery_saver\":" << optional_json(status.battery_saver)
        << ",\"remaining_seconds\":" << optional_json(status.remaining_seconds)
        << ",\"full_life_seconds\":" << optional_json(status.full_life_seconds)
        << ",\"raw_ac\":" << static_cast<unsigned>(status.raw_ac)
        << ",\"raw_battery_flags\":" << static_cast<unsigned>(status.raw_battery_flags)
        << ",\"raw_battery_percent\":" << static_cast<unsigned>(status.raw_battery_percent) << '}';
    return out.str();
}

std::string event_json(const Event& event) {
    std::ostringstream out; out.imbue(std::locale::classic()); out << std::boolalpha;
    out << "{\"type\":" << pigrec_json::quoted(event.type) << ",\"message_ko\":" << pigrec_json::quoted(event.message_ko)
        << ",\"alert\":" << event.alert << ",\"previous_ac\":"
        << (event.previous_ac ? pigrec_json::quoted(ac_name(*event.previous_ac)) : "null")
        << ",\"observation_gap\":" << event.observation_gap << ",\"status\":" << status_json(event.snapshot) << '}';
    return out.str();
}

Monitor::Monitor(Query query) : query_(std::move(query)) {}
Update Monitor::poll() { return observe(read_status(query_)); }
void Monitor::reset() { previous_.reset(); last_known_ac_.reset(); observation_gap_ = low_latched_ = false; }

Update Monitor::observe(const Snapshot& status) {
    Update result; result.snapshot = status;
    result.changed = !previous_ || meaningful_change(*previous_, status);
    const auto previous_ac = last_known_ac_;
    bool event_gap = observation_gap_;
    const auto emit = [&](const char* type, std::string message, bool alert) {
        result.events.push_back({type, std::move(message), alert, status, previous_ac, event_gap});
    };
    if (!status.query_ok) {
        observation_gap_ = event_gap = true;
        if (!previous_ || previous_->query_ok) emit("power_query_failed", format_status_ko(status), true);
        else if (result.changed) emit("power_query_failed", format_status_ko(status), false);
        previous_ = status;
        return result;
    }
    if (previous_ && !previous_->query_ok) emit("power_query_recovered", "전원 상태 조회가 복구되었습니다.", false);
    if (status.ac == AcState::Unknown) observation_gap_ = event_gap = true;
    else {
        if (last_known_ac_ && *last_known_ac_ != status.ac) {
            if (status.ac == AcState::Offline) {
                std::string message = "AC 전원 분리가 감지되었습니다. 배터리 상태를 확인하세요.";
                if (observation_gap_) message += " 중간 조회 구간의 상태는 확인하지 못했습니다.";
                emit("power_ac_disconnected", std::move(message), true);
            } else emit("power_ac_connected", "AC 전원이 연결되었습니다.", false);
        }
        last_known_ac_ = status.ac;
        observation_gap_ = false;
    }
    // 조회 불명만으로 latch를 풀지 않는다. 20↔21% 흔들림이나 일시 조회 실패로 반복 경고하지 않는다.
    if (status.ac == AcState::Online || status.battery_present == std::optional<bool>{false} ||
        (status.battery_percent && *status.battery_percent >= rearm_percent)) low_latched_ = false;
    if (status.ac == AcState::Offline && status.battery_present == std::optional<bool>{true} &&
        status.battery_percent && *status.battery_percent <= low_percent && !low_latched_) {
        emit("power_battery_low", "배터리 잔량이 " + std::to_string(*status.battery_percent) + "%입니다. AC 전원을 연결하세요.", true);
        low_latched_ = true;
    }
    if (result.events.empty() && result.changed)
        emit(previous_ ? "power_status_changed" : "power_status", format_status_ko(status), false);
    previous_ = status;
    return result;
}

const char* keep_awake_error_name(KeepAwakeError value) noexcept {
    switch (value) {
    case KeepAwakeError::ApiFailure: return "api_failure";
    case KeepAwakeError::WrongThread: return "wrong_thread";
    case KeepAwakeError::ThreadUnavailable: return "thread_unavailable";
    case KeepAwakeError::CallbackFailure: return "callback_failure";
    default: return "none";
    }
}
std::string format_keep_awake_ko(const KeepAwakeStatus& status) {
    if (!status.last_operation_ok) {
        if (status.error == KeepAwakeError::WrongThread) return "절전 방지 오류 · 요청한 작업 스레드에서 해제해야 합니다";
        if (status.error == KeepAwakeError::ThreadUnavailable) return "절전 방지 오류 · 작업 스레드를 확인할 수 없습니다";
        if (status.active && !status.requested) return "절전 방지 해제 실패 · 이전 요청이 남아 있습니다";
        if (status.active) return "절전 방지 갱신 실패 · 이전 요청 유지";
        return "절전 방지 요청 실패";
    }
    if (status.active) return status.display_required ? "시스템·화면 유휴 절전 방지 요청 활성" : "시스템 유휴 절전 방지 요청 활성";
    return "절전 방지 요청 없음";
}
std::string keep_awake_json(const KeepAwakeStatus& status) {
    std::ostringstream out; out.imbue(std::locale::classic()); out << std::boolalpha;
    out << "{\"requested\":" << status.requested << ",\"active\":" << status.active
        << ",\"display_required\":" << status.display_required << ",\"last_operation_ok\":" << status.last_operation_ok
        << ",\"owner_thread_id\":" << status.owner_thread_id << ",\"error\":"
        << pigrec_json::quoted(keep_awake_error_name(status.error)) << '}';
    return out.str();
}

KeepAwakeGuard::KeepAwakeGuard(ExecutionRequest request, ThreadId thread_id)
    : request_(request ? std::move(request) : ExecutionRequest([](EXECUTION_STATE flags) { return SetThreadExecutionState(flags); })),
      thread_id_(thread_id ? std::move(thread_id) : ThreadId([] { return GetCurrentThreadId(); })) {}
KeepAwakeGuard::~KeepAwakeGuard() noexcept { if (status_.active) end(); }
bool KeepAwakeGuard::failed(KeepAwakeError error) noexcept {
    status_.last_operation_ok = false; status_.error = error; return false;
}
bool KeepAwakeGuard::on_owner_thread() noexcept {
    try {
        const auto thread = thread_id_();
        if (!thread) return failed(KeepAwakeError::ThreadUnavailable);
        if (!status_.owner_thread_id) status_.owner_thread_id = thread;
        if (status_.owner_thread_id != thread) return failed(KeepAwakeError::WrongThread);
        return true;
    } catch (...) { return failed(KeepAwakeError::CallbackFailure); }
}
bool KeepAwakeGuard::begin(bool keep_display) noexcept {
    if (!on_owner_thread()) return false;
    status_.requested = true;
    if (status_.active && status_.display_required == keep_display) {
        status_.last_operation_ok = true; status_.error = KeepAwakeError::None; return true;
    }
    try {
        const EXECUTION_STATE flags = ES_CONTINUOUS | ES_SYSTEM_REQUIRED | (keep_display ? ES_DISPLAY_REQUIRED : 0);
        if (!request_(flags)) return failed(KeepAwakeError::ApiFailure);
        status_.active = true; status_.display_required = keep_display;
        status_.last_operation_ok = true; status_.error = KeepAwakeError::None; return true;
    } catch (...) { return failed(KeepAwakeError::CallbackFailure); }
}
bool KeepAwakeGuard::end() noexcept {
    if (!status_.owner_thread_id && !status_.active) return true;
    if (!on_owner_thread()) return false;
    status_.requested = false;
    if (!status_.active) {
        status_.last_operation_ok = true; status_.error = KeepAwakeError::None; return true;
    }
    try {
        // 스레드 한정 요청만 지운다. 사용자 전원 계획/시간 제한/덮개 동작은 변경하지 않는다.
        if (!request_(ES_CONTINUOUS)) return failed(KeepAwakeError::ApiFailure);
        status_.active = false; status_.display_required = false;
        status_.last_operation_ok = true; status_.error = KeepAwakeError::None; return true;
    } catch (...) { return failed(KeepAwakeError::CallbackFailure); }
}
} // namespace pigrec_power
