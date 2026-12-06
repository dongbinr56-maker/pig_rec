// 전원 API의 원시 값과 실행 상태 요청을 모두 주입한다. 실제 전원 설정/절전 상태를 바꾸지 않는다.
// 255 센티널, 조회 실패/복구, AC 전이, 저전력 히스테리시스와 스레드 결속을 독립적으로 검사한다.
#include "power_status.h"
#include "json_record.h"
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace pigrec_power;
namespace {
int checks = 0;
void need(bool ok, const char* message) {
    ++checks;
    if (!ok) throw std::runtime_error(message);
}
SYSTEM_POWER_STATUS raw(BYTE ac, BYTE flags, BYTE percent) {
    SYSTEM_POWER_STATUS result{};
    result.ACLineStatus = ac; result.BatteryFlag = flags; result.BatteryLifePercent = percent;
    result.BatteryLifeTime = 1200; result.BatteryFullLifeTime = 6000;
    return result;
}
Snapshot sample(BYTE ac, BYTE flags, BYTE percent) { return decode_status(true, raw(ac, flags, percent)); }
size_t events(const Update& update, const char* type) {
    size_t count = 0;
    for (const auto& item : update.events) if (item.type == type) ++count;
    return count;
}
const Event& event(const Update& update, const char* type) {
    for (const auto& item : update.events) if (item.type == type) return item;
    throw std::runtime_error("Expected event is missing");
}
void decoder_checks() {
    const auto online = sample(1, 8, 70);
    need(online.query_ok && online.ac == AcState::Online && online.battery_present == true && online.charging == true, "online charging state");
    need(online.battery_percent == 70u && !online.remaining_seconds && !online.full_life_seconds, "AC must not present remaining time as battery runtime");
    const auto unknown = sample(255, 255, 255);
    need(unknown.query_ok && unknown.ac == AcState::Unknown && !unknown.battery_present && !unknown.charging && !unknown.battery_percent, "255 must remain unknown, not absent or charging");
    const auto absent = sample(0, 128, 77);
    need(absent.battery_present == false && !absent.charging && !absent.battery_percent && !absent.remaining_seconds, "no-battery must suppress stale battery values");
    need(format_status_ko(absent).find("배터리 없음") != std::string::npos && format_status_ko(absent).find("77") == std::string::npos, "no-battery formatting");
    auto invalid = raw(9, 16, 101); invalid.SystemStatusFlag = 255;
    const auto malformed = decode_status(true, invalid);
    need(malformed.ac == AcState::Unknown && !malformed.battery_present && !malformed.battery_percent && !malformed.battery_saver, "reserved values must not become valid state");
    auto on_battery = raw(0, 0, 0); on_battery.SystemStatusFlag = 1;
    const auto empty = decode_status(true, on_battery);
    need(empty.battery_present == true && empty.charging == false && empty.battery_percent == 0u && empty.battery_saver == true, "zero percent is valid");
    need(empty.remaining_seconds == 1200u && empty.full_life_seconds == 6000u, "valid battery duration");
    on_battery.BatteryLifeTime = on_battery.BatteryFullLifeTime = MAXDWORD;
    need(!decode_status(true, on_battery).remaining_seconds, "unknown time sentinel");
    const auto failed = decode_status(false, raw(1, 8, 90), ERROR_ACCESS_DENIED);
    need(!failed.query_ok && failed.query_error == ERROR_ACCESS_DENIED && failed.ac == AcState::Unknown && !failed.battery_percent, "failed query cannot publish its output buffer");
    int calls = 0;
    const auto read = read_status([&](SYSTEM_POWER_STATUS& output, DWORD& error) { ++calls; output = raw(0, 0, 50); error = 99; return true; });
    need(calls == 1 && read.query_ok && read.query_error == 0 && read.battery_percent == 50u, "injected successful query");
    const auto exception = read_status([](SYSTEM_POWER_STATUS&, DWORD&) -> bool { throw std::runtime_error("mock exception"); });
    need(!exception.query_ok && exception.query_error == ERROR_UNHANDLED_EXCEPTION, "query boundary exception containment");
    const pigrec_json::JsonRecord json(status_json(unknown));
    need(json.get("ac") == "unknown" && json.raw("battery_percent") == "null" && json.raw("battery_present") == "null", "unknown JSON must use null");
}
void transition_checks() {
    int queries = 0;
    Monitor injected([&](SYSTEM_POWER_STATUS& output, DWORD&) { ++queries; output = raw(0, 0, 80); return true; });
    const auto initial = injected.poll();
    need(queries == 1 && initial.changed && events(initial, "power_ac_disconnected") == 0, "initial offline is not a disconnect");
    need(!injected.poll().changed, "stable snapshot must not log every poll");
    Monitor monitor;
    monitor.observe(sample(255, 255, 255));
    need(events(monitor.observe(sample(0, 0, 80)), "power_ac_disconnected") == 0, "unknown to first known offline is not a disconnect");
    const auto connected = monitor.observe(sample(1, 8, 80));
    need(events(connected, "power_ac_connected") == 1 && !event(connected, "power_ac_connected").alert, "known connection recovery");
    const auto failed = decode_status(false, {}, 5);
    need(event(monitor.observe(failed), "power_query_failed").alert, "first query failure must be visible");
    need(monitor.observe(failed).events.empty(), "same query failure must not repeat");
    need(!event(monitor.observe(decode_status(false, {}, 87)), "power_query_failed").alert, "changed failure detail is not another popup");
    const auto recovered = monitor.observe(sample(0, 0, 75));
    need(events(recovered, "power_query_recovered") == 1 && events(recovered, "power_ac_disconnected") == 1, "recovery must preserve last known online comparison");
    const auto& disconnected = event(recovered, "power_ac_disconnected");
    need(disconnected.alert && disconnected.previous_ac == AcState::Online && disconnected.observation_gap, "uncertain transition must carry its observation gap");
    need(monitor.observe(sample(0, 0, 75)).events.empty(), "stable offline must not repeat disconnect");
    auto duration_only = sample(0, 0, 75); duration_only.remaining_seconds = 1199u;
    const auto duration_update = monitor.observe(duration_only);
    need(!duration_update.changed && duration_update.events.empty() && duration_update.snapshot.remaining_seconds == 1199u, "duration countdown is current but not a per-second log event");
    const auto percent = monitor.observe(sample(0, 0, 74));
    need(percent.changed && events(percent, "power_status_changed") == 1 && !percent.events.front().alert, "percentage changes remain observable without popup");
    monitor.reset();
    need(events(monitor.observe(sample(0, 0, 80)), "power_ac_disconnected") == 0, "reset clears previous AC history");
    Event escaped = disconnected; escaped.message_ko = "한글 \"인용\"\n새 줄";
    const pigrec_json::JsonRecord json(event_json(escaped));
    need(json.get("message_ko") == escaped.message_ko && json.raw("observation_gap") == "true", "structured event JSON escaping");
}
void low_battery_checks() {
    Monitor monitor;
    monitor.observe(sample(1, 8, 20));
    const auto first = monitor.observe(sample(0, 0, 20));
    need(events(first, "power_ac_disconnected") == 1 && events(first, "power_battery_low") == 1, "disconnect and low battery are distinct observed events");
    need(event(first, "power_battery_low").previous_ac == AcState::Online, "same update events preserve previous AC");
    need(events(monitor.observe(sample(0, 0, 19)), "power_battery_low") == 0, "falling battery must not repeat low alert");
    monitor.observe(sample(0, 0, 21));
    need(events(monitor.observe(sample(0, 0, 20)), "power_battery_low") == 0, "threshold jitter must not repeat low alert");
    monitor.observe(decode_status(false, {}, 5));
    need(events(monitor.observe(sample(0, 0, 20)), "power_battery_low") == 0, "query outage must not rearm low alert");
    monitor.observe(sample(0, 0, 25));
    need(events(monitor.observe(sample(0, 0, 20)), "power_battery_low") == 1, "25-percent recovery must rearm");
    monitor.observe(sample(1, 8, 19));
    need(events(monitor.observe(sample(0, 0, 19)), "power_battery_low") == 1, "AC reconnection must rearm a new battery episode");
    Monitor unknown;
    need(events(unknown.observe(sample(0, 255, 10)), "power_battery_low") == 0, "unknown battery presence must not be inferred");
    need(events(unknown.observe(sample(255, 0, 10)), "power_battery_low") == 0, "unknown AC must not claim on-battery low state");
    need(events(unknown.observe(sample(0, 128, 0)), "power_battery_low") == 0, "no battery cannot trigger low alert");
    need(events(unknown.observe(sample(0, 0, 0)), "power_battery_low") == 1, "valid zero battery percent must alert");
}
void keep_awake_checks() {
    // 실행 상태 요청은 아래 모의 함수에만 전달한다. 실제 Windows 전원 요청 API는 호출하지 않는다.
    DWORD thread = 7;
    std::vector<EXECUTION_STATE> calls;
    bool reject = false;
    const auto request = [&](EXECUTION_STATE flags) { calls.push_back(flags); return reject ? EXECUTION_STATE{0} : EXECUTION_STATE{ES_CONTINUOUS}; };
    {
        KeepAwakeGuard guard(request, [&] { return thread; });
        need(guard.begin() && guard.status().active && guard.status().owner_thread_id == 7, "begin must bind to requesting worker");
        need(calls.size() == 1 && calls.back() == (ES_CONTINUOUS | ES_SYSTEM_REQUIRED), "default request must not change display/away mode");
        need(guard.begin() && calls.size() == 1, "repeated begin is idempotent");
        thread = 8;
        need(!guard.end() && !guard.begin() && guard.status().error == KeepAwakeError::WrongThread && calls.size() == 1, "wrong thread must not alter another thread request");
        thread = 7; reject = true;
        need(!guard.end() && guard.status().active && !guard.status().requested && !guard.status().last_operation_ok, "clear failure must not falsely report inactive");
        need(format_keep_awake_ko(guard.status()).find("해제 실패") != std::string::npos, "clear failure message");
        reject = false;
        need(guard.end() && !guard.status().active && guard.status().last_operation_ok, "clear retry recovery");
        const auto count = calls.size();
        need(guard.end() && calls.size() == count, "repeated end is idempotent");
        need(guard.begin(true) && guard.status().display_required && calls.back() == (ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED), "optional display request is explicit");
    }
    need(calls.back() == ES_CONTINUOUS, "same-thread destructor must clear owned request");
    calls.clear(); reject = true;
    {
        KeepAwakeGuard failed(request, [&] { return thread; });
        need(!failed.begin() && !failed.status().active && failed.status().requested && failed.status().error == KeepAwakeError::ApiFailure, "begin failure must remain visible and inactive");
        const pigrec_json::JsonRecord report(keep_awake_json(failed.status()));
        need(report.raw("active") == "false" && report.get("error") == "api_failure", "request result JSON");
    }
    need(calls.size() == 1, "failed activation does not release an unowned request");
    reject = false; calls.clear();
    {
        KeepAwakeGuard unknown(request, [] { return DWORD{0}; });
        need(!unknown.begin() && unknown.status().error == KeepAwakeError::ThreadUnavailable && calls.empty(), "unknown thread must not call request boundary");
    }
    {
        KeepAwakeGuard exception([](EXECUTION_STATE) -> EXECUTION_STATE { throw std::runtime_error("mock"); }, [&] { return thread; });
        need(!exception.begin() && exception.status().error == KeepAwakeError::CallbackFailure, "request exception containment");
    }
    {
        KeepAwakeGuard guard(request, [&] { return thread; });
        need(guard.begin(), "last destructor fixture activation");
        thread = 9;
    }
    need(calls.size() == 1, "wrong-thread destructor must not clear its own unrelated thread state");
    thread = 7;
}
}
int main() {
    try {
        decoder_checks(); transition_checks(); low_battery_checks(); keep_awake_checks();
        std::cout << "PASS: " << checks << " injected power checks; no system power requests executed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n'; return 1;
    }
}
