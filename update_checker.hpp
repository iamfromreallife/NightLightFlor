#pragma once
#include "core.hpp"
#include "update_version.hpp"
#include <winhttp.h>
#include <atomic>
#include <memory>
#include <chrono>
#include <thread>
namespace nightlight {
struct ReleaseResult {
    bool ok=false;
    std::string tag,notes;
};
inline ReleaseResult fetchLatestRelease(std::atomic<bool>* cancelled=nullptr,
                                        std::atomic<HINTERNET>* activeSession=nullptr) {
    struct Http {
        HINTERNET value=nullptr;
        std::atomic<HINTERNET>* tracked=nullptr;
        ~Http(){
            if(tracked) {
                HINTERNET h=tracked->exchange(nullptr,std::memory_order_acq_rel);
                if(h) WinHttpCloseHandle(h);
            } else if(value) WinHttpCloseHandle(value);
        }
    };
    if(cancelled && cancelled->load(std::memory_order_acquire)) return {};
    const auto agent=std::wstring(L"NightLight/")+kAppVersionWide;
    HINTERNET rawSession=WinHttpOpen(agent.c_str(),WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0);
    if(!rawSession) return {};
    if(activeSession) activeSession->store(rawSession,std::memory_order_release);
    Http session{rawSession,activeSession};
    if(cancelled && cancelled->load(std::memory_order_acquire)) return {};
    WinHttpSetTimeouts(session.value,5000,5000,5000,5000);
    Http connection{WinHttpConnect(session.value,L"api.github.com",INTERNET_DEFAULT_HTTPS_PORT,0)};
    if(!connection.value) return {};
    Http request{WinHttpOpenRequest(connection.value,L"GET",
        L"/repos/iamfromreallife/NightLightFlor/releases/latest",nullptr,
        WINHTTP_NO_REFERER,WINHTTP_DEFAULT_ACCEPT_TYPES,WINHTTP_FLAG_SECURE)};
    if(!request.value) return {};
    DWORD redirects=WINHTTP_DISABLE_REDIRECTS;
    if(!WinHttpSetOption(request.value,WINHTTP_OPTION_DISABLE_FEATURE,&redirects,sizeof(redirects))) return {};
    constexpr wchar_t headers[]=L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    if(!WinHttpSendRequest(request.value,headers,static_cast<DWORD>(-1L),WINHTTP_NO_REQUEST_DATA,0,0,0) ||
       !WinHttpReceiveResponse(request.value,nullptr)) return {};
    DWORD status=0,size=sizeof(status);
    if(!WinHttpQueryHeaders(request.value,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX,&status,&size,WINHTTP_NO_HEADER_INDEX)) return {};
    if(status==404) return {true,{},{}};
    if(status!=200) return {};
    std::string body;
    char buffer[8192];
    const auto start=GetTickCount64();
    for(;;) {
        if(cancelled && cancelled->load(std::memory_order_acquire)) return {};
        DWORD read=0;
        if(GetTickCount64()-start>20000 || !WinHttpReadData(request.value,buffer,sizeof(buffer),&read)) return {};
        if(!read) break;
        if(body.size()+read>2*1024*1024) return {};
        body.append(buffer,read);
    }
    try {
        const auto json=portable::Json::parse(body);
        if(!json.isObject() || json.get("draft").boolean(true) || json.get("prerelease").boolean(true)) return {};
        auto tag=json.get("tag_name").str();
        if(!parseReleaseVersion(tag)) return {};
        auto notes=json.get("body").str();
        if(notes.size()>262144) {
            size_t limit=262144;
            while(limit>0 && (static_cast<unsigned char>(notes[limit])&0xc0)==0x80)--limit;
            notes.resize(limit);
        }
        return {true,std::move(tag),std::move(notes)};
    } catch(...) {return {};}
}
// The request owns its worker thread and cancels WinHTTP cleanly on teardown.
struct UpdateRequest {
    std::atomic<bool> done{false};
    std::atomic<bool> cancelled{false};
    std::atomic<HINTERNET> session{nullptr};
    ReleaseResult result;
    std::thread worker;
    ~UpdateRequest() {
        cancelled.store(true,std::memory_order_release);
        if(HINTERNET h=session.exchange(nullptr,std::memory_order_acq_rel))
            WinHttpCloseHandle(h);
        if(worker.joinable()) worker.join();
    }
};
inline std::shared_ptr<UpdateRequest> beginUpdateRequest() {
    try {
        auto request=std::make_shared<UpdateRequest>();
        request->worker=std::thread([raw=request.get()]{
            try {raw->result=fetchLatestRelease(&raw->cancelled,&raw->session);} catch(...) {}
            raw->done.store(true,std::memory_order_release);
        });
        return request;
    } catch(...) {return {};}
}
}
