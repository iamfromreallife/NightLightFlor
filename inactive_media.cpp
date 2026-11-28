#include "inactive_media.hpp"
#include "media_policy.hpp"
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <appmodel.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <propkey.h>
#include <propvarutil.h>
#include <algorithm>
#include <cwctype>
#include <cwchar>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <vector>
#include <chrono>
#include <array>
#include <set>
#include <dwmapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#if defined(_MSC_VER) && __has_include(<winrt/Windows.Media.Control.h>)
#define NIGHTLIGHT_MEDIA_WINRT 1
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Control.h>
#endif

namespace nightlight {
namespace {
template<class T> struct Com {
    T* p=nullptr;
    ~Com(){if(p)p->Release();}
    T** out(){return &p;}
    T* operator->() const{return p;}
};
std::wstring lower(std::wstring text) {
    std::transform(text.begin(),text.end(),text.begin(),[](wchar_t c){return std::towlower(c);});
    return text;
}
struct ProcessIdentity { std::wstring path,appId; };
ProcessIdentity identity(DWORD pid) {
    ProcessIdentity id;
    if(!pid) return id;
    const HANDLE process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
    if(!process) return id;
    // Most executable paths fit in this small buffer. Keep support for
    // long Win32 paths without allocating and clearing 64 KiB per process.
    wchar_t path[512];
    DWORD length=static_cast<DWORD>(sizeof(path)/sizeof(path[0]));
    if(QueryFullProcessImageNameW(process,0,path,&length)) {
        id.path=lower(std::wstring(path,length));
    } else if(GetLastError()==ERROR_INSUFFICIENT_BUFFER) {
        std::vector<wchar_t> longPath(32768);
        length=static_cast<DWORD>(longPath.size());
        if(QueryFullProcessImageNameW(process,0,longPath.data(),&length))
            id.path=lower(std::wstring(longPath.data(),length));
    }
    UINT32 count=0;
    if(GetApplicationUserModelId(process,&count,nullptr)==ERROR_INSUFFICIENT_BUFFER && count>0 && count<=32768) {
        std::vector<wchar_t> name(count);
        if(GetApplicationUserModelId(process,&count,name.data())==ERROR_SUCCESS) id.appId=lower(name.data());
    }
    CloseHandle(process);
    return id;
}
std::wstring windowAppId(HWND window) {
    Com<IPropertyStore> store;
    if(FAILED(SHGetPropertyStoreForWindow(window,IID_IPropertyStore,reinterpret_cast<void**>(store.out())))) return {};
    PROPVARIANT value{};
    std::wstring result;
    constexpr PROPERTYKEY appIdKey={{0x9f4c2855,0x9f79,0x4b39,{0xa8,0xd0,0xe1,0xd4,0x2d,0xe1,0xd5,0xf3}},5};
    if(SUCCEEDED(store->GetValue(appIdKey,&value)) && value.vt==VT_LPWSTR && value.pwszVal)
        result=lower(value.pwszVal);
    PropVariantClear(&value);
    return result;
}
struct AudioEvidence { std::set<DWORD> running,audible; };
AudioEvidence audioPlaying() {
    AudioEvidence result;
    Com<IMMDeviceEnumerator> devices;
    if(FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_INPROC_SERVER,
        __uuidof(IMMDeviceEnumerator),reinterpret_cast<void**>(devices.out())))) return result;
    Com<IMMDeviceCollection> collection;
    if(FAILED(devices->EnumAudioEndpoints(eRender,DEVICE_STATE_ACTIVE,collection.out()))) return result;
    UINT count=0;
    if(FAILED(collection->GetCount(&count))) return result;
    for(UINT i=0;i<count;++i) {
        Com<IMMDevice> device;
        Com<IAudioSessionManager2> manager;
        Com<IAudioSessionEnumerator> sessions;
        if(FAILED(collection->Item(i,device.out())) ||
           FAILED(device->Activate(__uuidof(IAudioSessionManager2),CLSCTX_INPROC_SERVER,nullptr,
                reinterpret_cast<void**>(manager.out()))) ||
           FAILED(manager->GetSessionEnumerator(sessions.out()))) continue;
        int n=0;
        if(FAILED(sessions->GetCount(&n))) continue;
        for(int j=0;j<n;++j) {
            Com<IAudioSessionControl> control;
            Com<IAudioSessionControl2> session;
            AudioSessionState state=AudioSessionStateInactive;
            if(FAILED(sessions->GetSession(j,control.out())) ||
               FAILED(control->GetState(&state)) || state!=AudioSessionStateActive ||
               FAILED(control->QueryInterface(__uuidof(IAudioSessionControl2),reinterpret_cast<void**>(session.out())))) continue;
            DWORD pid=0;
            if(FAILED(session->GetProcessId(&pid)) || !pid) continue;
            result.running.insert(pid);
            // A running audio stream is not proof of actual media playback:
            // browsers can leave a silent stream active indefinitely.
            Com<IAudioMeterInformation> meter;
            float peak=0.0f;
            if(SUCCEEDED(control->QueryInterface(__uuidof(IAudioMeterInformation),
                   reinterpret_cast<void**>(meter.out()))) &&
               SUCCEEDED(meter->GetPeakValue(&peak)) && peak>0.0001f) result.audible.insert(pid);
        }
    }
    return result;
}
// Visible windows are enumerated in Z order. An opaque window above a
// player can hide it; minimized, cloaked and off-screen windows never qualify.
struct MediaMonitor {std::wstring device; RECT rect{};};
struct VisibleWindow {HWND window=nullptr; DWORD pid=0; std::vector<std::wstring> displays;};
struct WindowScan {
    std::vector<MediaMonitor> monitors;
    std::vector<VisibleWindow> windows;
    std::vector<RECT> covered;
};
BOOL CALLBACK scanMonitor(HMONITOR monitor,HDC,LPRECT,LPARAM data) {
    auto& scan=*reinterpret_cast<WindowScan*>(data);
    MONITORINFOEXW info{}; info.cbSize=sizeof(info);
    if(GetMonitorInfoW(monitor,&info))scan.monitors.push_back({info.szDevice,info.rcMonitor});
    return TRUE;
}
BOOL CALLBACK scanWindow(HWND window,LPARAM data) {
    auto& scan=*reinterpret_cast<WindowScan*>(data);
    if(!IsWindowVisible(window) || IsIconic(window) || window==GetShellWindow())return TRUE;
    DWORD pid=0,cloaked=0;
    GetWindowThreadProcessId(window,&pid);
    if(!pid || pid==GetCurrentProcessId())return TRUE;
    if(SUCCEEDED(DwmGetWindowAttribute(window,DWMWA_CLOAKED,&cloaked,sizeof(cloaked))) && cloaked)return TRUE;
    RECT rect{};
    if(FAILED(DwmGetWindowAttribute(window,DWMWA_EXTENDED_FRAME_BOUNDS,&rect,sizeof(rect))) &&
       !GetWindowRect(window,&rect))return TRUE;
    if(rect.right<=rect.left || rect.bottom<=rect.top)return TRUE;
    wchar_t cls[128]{};
    GetClassNameW(window,cls,128);
    if(wcscmp(cls,L"Progman")==0 || wcscmp(cls,L"WorkerW")==0 ||
       wcscmp(cls,L"Shell_TrayWnd")==0 || wcscmp(cls,L"Shell_SecondaryTrayWnd")==0)return TRUE;
    VisibleWindow visible{window,pid,{}};
    for(const auto& mon:scan.monitors) {
        RECT overlap{};
        if(!IntersectRect(&overlap,&rect,&mon.rect))continue;
        HRGN region=CreateRectRgnIndirect(&overlap);
        if(!region)continue;
        for(const auto& above:scan.covered) {
            RECT shared{};
            if(!IntersectRect(&shared,&overlap,&above))continue;
            HRGN cut=CreateRectRgnIndirect(&shared);
            if(!cut)continue;
            const int type=CombineRgn(region,region,cut,RGN_DIFF);
            DeleteObject(cut);
            if(type==NULLREGION)break;
        }
        RECT bounds{};
        const int type=GetRgnBox(region,&bounds);
        DeleteObject(region);
        // Ignore tiny exposed borders but include small music player windows.
        if(type!=ERROR && type!=NULLREGION && bounds.right-bounds.left>=32 &&
           bounds.bottom-bounds.top>=32)visible.displays.push_back(mon.device);
    }
    if(!visible.displays.empty())scan.windows.push_back(std::move(visible));
    const auto ex=GetWindowLongPtrW(window,GWL_EXSTYLE);
    if(!(ex&(WS_EX_LAYERED|WS_EX_TRANSPARENT)))scan.covered.push_back(rect);
    return TRUE;
}
WindowScan visibleWindows() {
    WindowScan scan;
    EnumDisplayMonitors(nullptr,nullptr,scanMonitor,reinterpret_cast<LPARAM>(&scan));
    EnumWindows(scanWindow,reinterpret_cast<LPARAM>(&scan));
    return scan;
}
bool sameApp(const ProcessIdentity& a,const ProcessIdentity& b) {
    return (!a.path.empty() && a.path==b.path) || (!a.appId.empty() && a.appId==b.appId);
}
bool browserProcess(const ProcessIdentity& id) {
    if(id.path.empty())return false;
    const auto name=std::filesystem::path(id.path).filename().wstring();
    return name==L"chrome.exe" || name==L"msedge.exe" || name==L"brave.exe" ||
           name==L"firefox.exe" || name==L"opera.exe" || name==L"vivaldi.exe" ||
           name==L"chromium.exe" || name==L"waterfox.exe" || name==L"librewolf.exe" ||
           name==L"msedgewebview2.exe" || name==L"zen.exe";
}
using Identities=std::map<DWORD,ProcessIdentity>;
const ProcessIdentity& cachedIdentity(Identities& ids,DWORD pid) {
    auto entry=ids.try_emplace(pid);
    if(entry.second)entry.first->second=identity(pid);
    return entry.first->second;
}
void protect(std::set<std::wstring>& displays,const VisibleWindow& window) {
    displays.insert(window.displays.begin(),window.displays.end());
}
bool matchesPid(Identities& ids,DWORD window,DWORD stream) {
    return window==stream || sameApp(cachedIdentity(ids,window),cachedIdentity(ids,stream));
}
// Hardware decoding is an independent signal, including video without an
// audio track or a registered Windows media transport session.
class VideoDecoder {
    PDH_HQUERY query_=nullptr;
    PDH_HCOUNTER counter_=nullptr;
    ULONGLONG retry_=0;
public:
    ~VideoDecoder(){reset();}
    void reset(){if(query_)PdhCloseQuery(query_);query_=nullptr;counter_=nullptr;retry_=0;}
    bool addCounter() {
        PDH_HCOUNTER english=nullptr;
        if(PdhAddEnglishCounterW(query_,L"\\GPU Engine(*)\\Utilization Percentage",0,&english)!=ERROR_SUCCESS)
            return false;
        DWORD bytes=0;
        PdhGetCounterInfoW(english,FALSE,&bytes,nullptr);
        if(!bytes || bytes>1024*1024){PdhRemoveCounter(english);return false;}
        std::vector<std::uint64_t> buffer((bytes+sizeof(std::uint64_t)-1)/sizeof(std::uint64_t));
        auto* info=reinterpret_cast<PDH_COUNTER_INFO_W*>(buffer.data());
        if(PdhGetCounterInfoW(english,FALSE,&bytes,info)!=ERROR_SUCCESS || !info->szFullPath) {
            PdhRemoveCounter(english);return false;
        }
        // Keep the wildcard for dynamic GPU process instances; use the
        // localized path with PdhAddCounter for wildcard array collection.
        const std::wstring path(info->szFullPath);
        PdhRemoveCounter(english);
        return PdhAddCounterW(query_,path.c_str(),0,&counter_)==ERROR_SUCCESS;
    }
    std::set<DWORD> sample(ULONGLONG now) {
        std::set<DWORD> pids;
        if(!query_) {
            if(now<retry_)return pids;
            if(PdhOpenQueryW(nullptr,0,&query_)!=ERROR_SUCCESS ||
               !addCounter() ||
               PdhCollectQueryData(query_)!=ERROR_SUCCESS) {
                reset();retry_=now+30000;return pids;
            }
            return pids; // rate counters require two samples
        }
        if(PdhCollectQueryData(query_)!=ERROR_SUCCESS){reset();retry_=now+30000;return pids;}
        DWORD bytes=0,count=0;
        if(PdhGetFormattedCounterArrayW(counter_,PDH_FMT_DOUBLE,&bytes,&count,nullptr)!=PDH_MORE_DATA ||
           !bytes || bytes>16*1024*1024)return pids;
        // Allocate aligned storage for the variable-length PDH result.
        std::vector<std::uint64_t> storage((bytes+sizeof(std::uint64_t)-1)/sizeof(std::uint64_t));
        auto* items=reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(storage.data());
        if(PdhGetFormattedCounterArrayW(counter_,PDH_FMT_DOUBLE,&bytes,&count,items)!=ERROR_SUCCESS)return pids;
        for(DWORD i=0;i<count;++i) {
            const auto& item=items[i];
            if(!item.szName || (item.FmtValue.CStatus!=PDH_CSTATUS_VALID_DATA &&
               item.FmtValue.CStatus!=PDH_CSTATUS_NEW_DATA) || item.FmtValue.doubleValue<=0.01)continue;
            const auto name=lower(item.szName);
            if(name.rfind(L"pid_",0)!=0 || name.find(L"_engtype_videodecode")==std::wstring::npos)continue;
            wchar_t* end=nullptr;
            const unsigned long pid=wcstoul(name.c_str()+4,&end,10);
            if(pid && end && *end==L'_')pids.insert(static_cast<DWORD>(pid));
        }
        return pids;
    }
};
// Last-resort software/silent video detection: compare only small in-memory
// screen samples. No image is written, transmitted or logged. Skip shades
// and require repeated substantial changes to avoid one-off UI activity.
class ScreenMotion {
    static constexpr int width=64,height=36;
    using Pixels=std::array<std::uint32_t,width*height>;
    struct Sample {Pixels pixels{};ULONGLONG time=0;unsigned changes=0;};
    std::map<std::wstring,Sample> samples_;
    static bool read(const RECT& rect,Pixels& pixels) {
        HDC screen=GetDC(nullptr);
        if(!screen)return false;
        HDC memory=CreateCompatibleDC(screen);
        BITMAPINFO info{};
        info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth=width;info.bmiHeader.biHeight=-height;
        info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;
        info.bmiHeader.biCompression=BI_RGB;
        void* bits=nullptr;
        HBITMAP bitmap=memory?CreateDIBSection(memory,&info,DIB_RGB_COLORS,&bits,nullptr,0):nullptr;
        bool ok=false;
        if(bitmap && bits) {
            const auto old=SelectObject(memory,bitmap);
            if(old && old!=HGDI_ERROR) {
                SetStretchBltMode(memory,COLORONCOLOR);
                ok=StretchBlt(memory,0,0,width,height,screen,rect.left,rect.top,
                    rect.right-rect.left,rect.bottom-rect.top,SRCCOPY)!=FALSE;
                if(ok){GdiFlush();std::copy_n(static_cast<const std::uint32_t*>(bits),pixels.size(),pixels.begin());}
                SelectObject(memory,old);
            }
        }
        if(bitmap)DeleteObject(bitmap);
        if(memory)DeleteDC(memory);
        ReleaseDC(nullptr,screen);
        return ok;
    }
    static bool changed(const Pixels& before,const Pixels& after) {
        unsigned count=0;
        for(size_t i=0;i<before.size();++i) {
            unsigned distance=0;
            for(unsigned shift=0;shift<24;shift+=8) {
                const int a=static_cast<int>((before[i]>>shift)&255);
                const int b=static_cast<int>((after[i]>>shift)&255);
                distance+=static_cast<unsigned>(a>b?a-b:b-a);
            }
            if(distance>=36)++count;
        }
        return count>=before.size()*3/100;
    }
public:
    void clear(){samples_.clear();}
    void sample(const WindowScan& scan,const std::vector<std::wstring>& shaded,
                ULONGLONG now,std::set<std::wstring>& protectedDisplays) {
        std::set<std::wstring> live;
        for(const auto& mon:scan.monitors) {
            live.insert(mon.device);
            if(std::find(shaded.begin(),shaded.end(),mon.device)!=shaded.end() ||
               protectedDisplays.count(mon.device) ||
               std::none_of(scan.windows.begin(),scan.windows.end(),[&](const VisibleWindow& w){
                   return std::find(w.displays.begin(),w.displays.end(),mon.device)!=w.displays.end();
               })) {samples_.erase(mon.device);continue;}
            auto& prev=samples_[mon.device];
            if(prev.time && now-prev.time<1500) {
                if(prev.changes>=2)protectedDisplays.insert(mon.device);
                continue;
            }
            Pixels current{};
            if(!read(mon.rect,current)){samples_.erase(mon.device);continue;}
            prev.changes=prev.time && now-prev.time<=8000 && changed(prev.pixels,current)?
                (std::min)(prev.changes+1,3u):0;
            prev.pixels=current;prev.time=now;
            if(prev.changes>=2)protectedDisplays.insert(mon.device);
        }
        for(auto it=samples_.begin();it!=samples_.end();) {
            if(!live.count(it->first))it=samples_.erase(it);else ++it;
        }
    }
};
#ifdef NIGHTLIGHT_MEDIA_WINRT
using namespace winrt::Windows::Media::Control;
bool sourceMatches(std::wstring source,const ProcessIdentity& app,const std::wstring& windowId) {
    source=lower(std::move(source));
    if(source.empty()) return false;
    if(source==app.appId || source==windowId || source==app.path) return true;
    if(app.path.empty()) return false;
    const std::filesystem::path executable(app.path);
    const std::filesystem::path sourcePath(source);
    // Desktop media session IDs may be a path, executable name or AUMID.
    return source==executable.stem().wstring() ||
        source==executable.filename().wstring() ||
        (sourcePath.has_extension() && sourcePath.filename()==executable.filename());
}
struct SessionPlayback {bool foreground=false,video=false;};
SessionPlayback systemMediaPlaying(GlobalSystemMediaTransportControlsSessionManager& manager,
                        const ProcessIdentity& app,const std::wstring& windowId,const WindowScan& scan,
                        Identities& ids,std::set<std::wstring>& displays) {
    SessionPlayback result;
    try {
        if(!manager) {
            auto request=GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
            if(request.wait_for(std::chrono::milliseconds(750))!=winrt::Windows::Foundation::AsyncStatus::Completed) {
                request.Cancel(); return {};
            }
            manager=request.GetResults();
        }
        for(const auto& session:manager.GetSessions()) {
            // One disappearing session must not invalidate other sessions.
            try {
                const auto playback=session.GetPlaybackInfo();
                if(!playback || playback.PlaybackStatus()!=GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing)continue;
                auto kind=ReportedMediaKind::Unknown;
                const auto type=playback.PlaybackType();
                if(type) {
                    using winrt::Windows::Media::MediaPlaybackType;
                    switch(type.Value()) {
                    case MediaPlaybackType::Video:kind=ReportedMediaKind::Video;break;
                    case MediaPlaybackType::Music:kind=ReportedMediaKind::Music;break;
                    case MediaPlaybackType::Image:kind=ReportedMediaKind::Image;break;
                    default:break;
                    }
                }
                if(videoMayBePlaying(true,kind))result.video=true;
                if(result.video)break; // global exemption already covers every selected display
                const auto source=session.SourceAppUserModelId();
                const std::wstring sourceId(source.c_str());
                if(sourceMatches(sourceId,app,windowId))result.foreground=true;
                for(const auto& window:scan.windows)
                    if(sourceMatches(sourceId,cachedIdentity(ids,window.pid),windowAppId(window.window)))
                        protect(displays,window);
            } catch(...) {continue;}
        }
    } catch(...) { manager=nullptr; }
    return result;
}
#endif
}
ForegroundMedia::~ForegroundMedia() {
    {std::lock_guard<std::mutex> lock(mutex_); stopping_=true; pending_=false;}
    wake_.notify_one();
    if(worker_.joinable()) worker_.join();
}
void ForegroundMedia::request(HWND window,DWORD pid,std::vector<std::wstring> shaded) {
    // Global media sessions are meaningful even without a foreground window.
    std::lock_guard<std::mutex> lock(mutex_);
    if(stopping_) return;
    if(!worker_.joinable()) {
        try { worker_=std::thread(&ForegroundMedia::run,this); }
        catch(...) { return; }
    }
    wanted_=window; pid_=pid; shaded_=std::move(shaded); pending_=true;
    wake_.notify_one();
}
ForegroundMediaResult ForegroundMedia::result() {
    std::lock_guard<std::mutex> lock(mutex_); return result_;
}
void ForegroundMedia::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++generation_; pending_=false; wanted_=nullptr; pid_=0; shaded_.clear(); result_={};
    wake_.notify_one();
}
void ForegroundMedia::run() {
    // COM/media enumeration stays away from the UI and colour/DDC workers.
#ifdef NIGHTLIGHT_MEDIA_WINRT
    bool initialized=false;
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); initialized=true; }
    catch(...) {}
    GlobalSystemMediaTransportControlsSessionManager manager{nullptr};
#else
    const HRESULT com=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    const bool initialized=SUCCEEDED(com);
#endif
    VideoDecoder decoder;
    ScreenMotion motion;
    std::uint64_t lastGeneration=0;
    for(;;) {
        HWND window=nullptr; DWORD pid=0; std::uint64_t generation=0;
        std::vector<std::wstring> shaded;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if(!wake_.wait_for(lock,std::chrono::seconds(15),[&]{return stopping_ || pending_;})) {
#ifdef NIGHTLIGHT_MEDIA_WINRT
                manager=nullptr;
#endif
                decoder.reset();motion.clear();
                wake_.wait(lock,[&]{return stopping_ || pending_;});
            }
            if(stopping_) break;
            window=wanted_; pid=pid_; generation=generation_; shaded=shaded_; pending_=false;
        }
        if(generation!=lastGeneration){decoder.reset();motion.clear();lastGeneration=generation;}
        bool playing=false,videoPlaying=false;
        std::set<std::wstring> displays;
        try {
            const auto scan=visibleWindows();
            Identities ids;
            const auto& app=cachedIdentity(ids,pid);
#ifdef NIGHTLIGHT_MEDIA_WINRT
            if(initialized) {
                const auto sessions=systemMediaPlaying(manager,app,window?windowAppId(window):std::wstring{},scan,ids,displays);
                videoPlaying=sessions.video;playing=sessions.foreground;
            }
#endif
            const auto now=GetTickCount64();
            if(!videoPlaying) {
                const auto decoding=decoder.sample(now);
                const auto audio=initialized?audioPlaying():AudioEvidence{};
                for(const auto& visible:scan.windows) {
                    const auto matches=[&](DWORD stream){return matchesPid(ids,visible.pid,stream);};
                    const auto& id=cachedIdentity(ids,visible.pid);
                    if(std::any_of(decoding.begin(),decoding.end(),matches) ||
                       std::any_of(audio.audible.begin(),audio.audible.end(),matches) ||
                       (!browserProcess(id) && std::any_of(audio.running.begin(),audio.running.end(),matches)))
                        protect(displays,visible);
                }
                // Preserve the old foreground audible fallback (including apps
                // hosted by a different window process).
                if(pid && std::any_of(audio.audible.begin(),audio.audible.end(),
                    [&](DWORD stream){return matchesPid(ids,pid,stream);}))playing=true;
                motion.sample(scan,shaded,now,displays);
            } else motion.clear();
        } catch(...) { /* Preserve any positive evidence already collected. */ }
        const auto now=GetTickCount64();
        std::lock_guard<std::mutex> lock(mutex_);
        if(!stopping_ && generation==generation_)
            result_={window,pid,now,playing,videoPlaying,{displays.begin(),displays.end()}};
    }
#ifdef NIGHTLIGHT_MEDIA_WINRT
    manager=nullptr;
    if(initialized) winrt::uninit_apartment();
#else
    if(initialized) CoUninitialize();
#endif
}
}
