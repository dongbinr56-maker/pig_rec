// 이 호출이 만든 숨김 자식 프로세스만 소유하고 정리한다. 다른 FFmpeg 프로세스를 검색해 종료하지 않는다.
// CreateProcessW와 상속 핸들 허용 목록을 사용하며 셸을 거치지 않는다.
// 표준 출력은 제한된 크기의 조각으로 소비하고 표준 오류는 진단 파일로 남긴다.
// 취소와 예외 경로 모두 소유한 Job/프로세스를 끝내고 핸들을 닫는다.

#include "ffmpeg_process.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <fstream>
#include <stdexcept>

namespace {
// 성공/실패 경로를 공통으로 정리하는 이동 불가 핸들 소유자이다. 유효 핸들만 닫는다.
struct Handle {
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE h) : value(h) {}
    ~Handle() { if (value && value!=INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&)=delete;
    Handle& operator=(const Handle&)=delete;
    bool valid() const { return value && value!=INVALID_HANDLE_VALUE; }
};
// Windows CRT argv 규칙에 맞게 역슬래시와 따옴표를 인코딩한다. 셸용 이스케이프 함수가 아니다.
std::wstring quote(const std::wstring& value) {
    std::wstring out=L"\"";
    std::size_t slashes=0;
    for (wchar_t c:value) {
        if (c==L'\\') { ++slashes; continue; }
        out.append(c==L'"' ? slashes*2+1 : slashes,L'\\');
        out+=c; slashes=0;
    }
    out.append(slashes*2,L'\\'); out+=L'"'; return out;
}
void require(bool ok,const char* operation) {
    if (!ok) throw std::runtime_error(std::string(operation)+" (Windows error "+std::to_string(GetLastError())+")");
}
std::string diagnostic_tail(const std::filesystem::path& path) {
    std::ifstream file(path,std::ios::binary);
    if (!file) return {};
    file.seekg(0,std::ios::end); const auto size=file.tellg();
    if (size<=0) return {};
    const auto count=std::min<std::streamoff>(size,4096);
    file.seekg(-count,std::ios::end); std::string text(static_cast<std::size_t>(count),'\0');
    file.read(text.data(),count); text.resize(static_cast<std::size_t>(file.gcount())); return text;
}
}

// 자식을 일시 중지 상태로 생성해 소유 Job에 넣은 후 실행한다.
// 할당 실패나 콜백 예외가 발생해도 생성한 자식이 백그라운드에 남지 않도록 정리한다.
ProcessResult run_ffmpeg(const std::filesystem::path& executable,
    const std::vector<std::wstring>& args,const std::filesystem::path& diagnostic_log,
    const std::function<bool()>& cancel,
    const std::function<void(const unsigned char*,std::size_t)>& stdout_consumer,
    const std::function<void()>& pulse) {
    ProcessResult result;
    Handle process,thread,job,read,write,errors,input;
    bool launched=false,exited=false;
    try {
        if (cancel && cancel()) { result.cancelled=true; return result; }
        const auto exe=std::filesystem::absolute(executable);
        if (!std::filesystem::is_regular_file(exe)) throw std::runtime_error("FFmpeg executable is missing");
        if (!diagnostic_log.parent_path().empty()) std::filesystem::create_directories(diagnostic_log.parent_path());
        SECURITY_ATTRIBUTES security{sizeof(security),nullptr,TRUE};
        require(CreatePipe(&read.value,&write.value,&security,65536)!=FALSE,"Create FFmpeg output pipe");
        require(SetHandleInformation(read.value,HANDLE_FLAG_INHERIT,0)!=FALSE,"Protect pipe read handle");
        errors.value=CreateFileW(diagnostic_log.c_str(),GENERIC_WRITE,FILE_SHARE_READ,&security,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
        require(errors.valid(),"Open FFmpeg diagnostic log");
        input.value=CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&security,OPEN_EXISTING,0,nullptr);
        require(input.valid(),"Open FFmpeg null input");
        job.value=CreateJobObjectW(nullptr,nullptr); require(job.valid(),"Create FFmpeg job");
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};limit.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        require(SetInformationJobObject(job.value,JobObjectExtendedLimitInformation,&limit,sizeof(limit))!=FALSE,"Configure FFmpeg job");
        SIZE_T bytes=0;InitializeProcThreadAttributeList(nullptr,1,0,&bytes);
        std::vector<unsigned char> attribute_bytes(bytes);
        auto attributes=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_bytes.data());
        require(InitializeProcThreadAttributeList(attributes,1,0,&bytes)!=FALSE,"Create inherited handle list");
        struct Attributes { LPPROC_THREAD_ATTRIBUTE_LIST value; ~Attributes(){DeleteProcThreadAttributeList(value);} } cleanup{attributes};
        HANDLE inherited[]={write.value,errors.value,input.value};
        require(UpdateProcThreadAttribute(attributes,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,inherited,sizeof(inherited),nullptr,nullptr)!=FALSE,"Limit FFmpeg inherited handles");
        STARTUPINFOEXW start{};start.StartupInfo.cb=sizeof(start);start.StartupInfo.dwFlags=STARTF_USESTDHANDLES|STARTF_USESHOWWINDOW;
        start.StartupInfo.wShowWindow=SW_HIDE;start.StartupInfo.hStdInput=input.value;start.StartupInfo.hStdOutput=write.value;start.StartupInfo.hStdError=errors.value;start.lpAttributeList=attributes;
        std::wstring command=quote(exe.wstring());for(const auto& arg:args){command+=L' ';command+=quote(arg);}
        PROCESS_INFORMATION info{};
        require(CreateProcessW(exe.c_str(),command.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW|CREATE_SUSPENDED|EXTENDED_STARTUPINFO_PRESENT,
                               nullptr,exe.parent_path().c_str(),&start.StartupInfo,&info)!=FALSE,"Start FFmpeg");
        process.value=info.hProcess;thread.value=info.hThread;launched=true;
        require(AssignProcessToJobObject(job.value,process.value)!=FALSE,"Assign FFmpeg process ownership");
        require(ResumeThread(thread.value)!=static_cast<DWORD>(-1),"Resume FFmpeg");
        CloseHandle(write.value);write.value=nullptr;
        std::array<unsigned char,65536> buffer{};
        for (;;) {
            if (pulse) pulse();
            if (cancel && cancel()) { result.cancelled=true; break; }
            DWORD available=0;
            if (!PeekNamedPipe(read.value,nullptr,0,nullptr,&available,nullptr) && GetLastError()!=ERROR_BROKEN_PIPE)
                require(false,"Read FFmpeg output availability");
            if (available) {
                DWORD count=0;
                require(ReadFile(read.value,buffer.data(),std::min<DWORD>(available,static_cast<DWORD>(buffer.size())),&count,nullptr)!=FALSE,"Read FFmpeg output");
                if (count && stdout_consumer) stdout_consumer(buffer.data(),count);
                continue;
            }
            const auto wait=WaitForSingleObject(process.value,25);
            require(wait!=WAIT_FAILED,"Wait for FFmpeg");
            if (wait==WAIT_OBJECT_0) {
                // Drain bytes written immediately before process exit.
                DWORD final_bytes=0;PeekNamedPipe(read.value,nullptr,0,nullptr,&final_bytes,nullptr);
                if (final_bytes) continue;
                exited=true;DWORD code=0;require(GetExitCodeProcess(process.value,&code)!=FALSE,"Read FFmpeg exit status");
                result.exit_code=static_cast<int>(code);break;
            }
        }
    } catch (const std::exception& e) { result.error=e.what(); }
    catch (...) { result.error="Unexpected error while running FFmpeg"; }
    if (launched && !exited) {
        if (job.valid()) TerminateJobObject(job.value,ERROR_CANCELLED);
        // Also covers failure to assign the newly created suspended process to its job.
        if (process.valid()) { TerminateProcess(process.value,ERROR_CANCELLED);WaitForSingleObject(process.value,5000); }
    }
    if (errors.valid()) { CloseHandle(errors.value);errors.value=nullptr; }
    if (!result.cancelled && result.error.empty() && result.exit_code!=0)
        result.error="FFmpeg exited with code "+std::to_string(result.exit_code)+": "+diagnostic_tail(diagnostic_log);
    return result;
}
