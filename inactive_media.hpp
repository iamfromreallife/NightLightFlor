#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

namespace nightlight {
struct ForegroundMediaResult {
    HWND window=nullptr;
    DWORD pid=0;
    ULONGLONG sampled=0;
    bool playing=false;
    bool videoPlaying=false;
    std::vector<std::wstring> mediaDisplays;
};
class ForegroundMedia {
public:
    ~ForegroundMedia();
    void request(HWND window,DWORD pid,std::vector<std::wstring> shaded);
    ForegroundMediaResult result();
    void clear();
private:
    void run();
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread worker_;
    HWND wanted_=nullptr;
    DWORD pid_=0;
    std::vector<std::wstring> shaded_;
    bool pending_=false,stopping_=false;
    std::uint64_t generation_=0;
    ForegroundMediaResult result_;
};
}
