// 복원 API와 공통 FFmpeg 실행기의 결과를 종료 코드로 노출하는 시험 전용 어댑터이다.
// 저장 공간/취소를 주입하며 실제 카메라나 설치 환경을 변경하지 않는다.

#include "restore.h"
#include "ffmpeg_process.h"
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>

int wmain(int argc,wchar_t** argv){
    namespace fs=std::filesystem;
    // 표준 출력 조각과 진행 콜백이 동작하는지, 실행 중 취소가 소유 자식을 신속히 정리하는지 확인한다.
    if(argc>=2&&std::wstring(argv[1])==L"--process-tests"){
        if(argc!=4)return 2;const fs::path ffmpeg=argv[2],root=argv[3];fs::create_directories(root);
        std::string version;unsigned pulses=0;
        const auto probe=run_ffmpeg(ffmpeg,{L"-version"},root/L"version log.txt",{},[&](const unsigned char* bytes,std::size_t count){version.append(reinterpret_cast<const char*>(bytes),count);},[&]{++pulses;});
        if(probe.exit_code||!probe.error.empty()||version.find("ffmpeg version")==std::string::npos||!pulses)return 1;
        const auto begin=std::chrono::steady_clock::now();
        const auto cancelled=run_ffmpeg(ffmpeg,{L"-hide_banner",L"-v",L"error",L"-re",L"-f",L"lavfi",L"-i",L"testsrc=size=16x16:rate=1",L"-t",L"60",L"-f",L"null",L"-"},root/L"cancel log.txt",[&]{return std::chrono::steady_clock::now()-begin>std::chrono::milliseconds(150);});
        if(!cancelled.cancelled||std::chrono::steady_clock::now()-begin>std::chrono::seconds(5))return 1;
        std::cout<<"PROCESS_STDOUT_PULSE_CANCEL_OK\n";return 0;
    }
    if(argc<4||argc>5)return 2;
    RestoreOptions options;options.session=argv[1];options.output=argv[2];options.ffmpeg=argv[3];
    const std::wstring mode=argc==5?argv[4]:L"";
    options.verify_only=mode==L"--verify-only";
    // 실제 디스크를 채우지 않고 목적지 볼륨의 95% 초과를 재현한다.
    if(mode==L"--low-space")options.storage_query=[](const fs::path&,std::uint64_t& total,std::uint64_t& free,std::uint64_t& available){total=1000000000;free=available=40000000;return true;};
    // Python 검증기가 성공 0/취소 3/실패 1과 별도 JSON 보고서를 함께 확인한다.
    const auto report=restore_session(options,[&]{return mode==L"--cancel";});
    std::cout<<"VERIFIED="<<report.verified<<" CANCELLED="<<report.cancelled<<" FRAMES="<<report.frames<<"\n";
    if(!report.error.empty())std::cerr<<report.error<<'\n';
    return report.verified?0:report.cancelled?3:1;
}
