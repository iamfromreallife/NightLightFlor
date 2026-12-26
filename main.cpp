#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <wtsapi32.h>
#include <dbt.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <commdlg.h>
#include <fstream>
#include <cstdio>
#include <iterator>
#include <richedit.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <functional>
#include <cwchar>
#include <cwctype>
#include <cstring>
#include <climits>
#include "localization.hpp"
#include "location_search_state.hpp"
#include "location_service.hpp"
#include <memory>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>
#include "core.hpp"
#include "display_identity.hpp"
#include "ddc.hpp"
#include "motion.hpp"
#include "menu_icons.hpp"
#include "paint_surface.hpp"
#include "startup_task.hpp"
#include "normal_window.hpp"
#include "display_controls.hpp"
#include "inactive_media.hpp"
#include "update_checker.hpp"
#include "release_markdown.hpp"

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using nightlight::Model;
using nightlight::Monitor;
using nightlight::Preferences;

namespace {
constexpr int ID_DDC_SLIDER_BASE = 5000, ID_DDC_MONITOR_BASE = 6000;
constexpr int ID_RENAME_EDIT = 1006;
constexpr int ID_GAMMA = 1010, ID_REFRESH = 1012, ID_SCREEN_OFF = 1013, ID_LINK_DISPLAYS=1014;
constexpr UINT TIMER_TRAY_WHEEL=28,TIMER_WHEEL_POPUP=29,TIMER_CAPTURE_LOG=30,TIMER_FAST_COLOR_REASSERT=31;
constexpr UINT WM_TRAY_WHEEL=WM_APP+46;
constexpr UINT TIMER_GAMMA = 11;
constexpr UINT TIMER_SAVE_DDC = 13;
constexpr UINT TIMER_ANIMATION = 16;
constexpr UINT TIMER_SAVE_WINDOW = 17;
constexpr UINT TIMER_VERIFY_COLOR = 14, TIMER_READ_DDC = 15;
// The interactive-session notification also covers display sleep without a
// topology change (WM_DISPLAYCHANGE alone does not).
constexpr GUID displayStateGuid{0x2b84c20e,0xad23,0x4ddf,{0x93,0xdb,0x05,0xff,0xbd,0x7e,0xfc,0xa5}};
constexpr GUID monitorInterfaceGuid{0xe6f07b5f,0xee97,0x4a90,{0xb0,0x76,0x33,0xf5,0x7b,0xf4,0xea,0xa7}};
constexpr GUID displayArrivalGuid{0x1ca05180,0xa699,0x450a,{0x9a,0x0c,0xde,0x4f,0xbe,0x3d,0xdd,0x89}};
constexpr int ID_MONITOR_BASE = 2000;
constexpr int ID_TRAY_DISABLE_BASE = 3000, ID_TRAY_EXIT = 3999;
constexpr int ID_UPDATE_MANUAL=12001;
constexpr UINT TIMER_UPDATE=25,TIMER_COLOR_SCHEDULE=26,TIMER_FOCUS_TO_TRAY=27;
constexpr int ID_SETTINGS=12004, HOTKEY_ID_BASE=0x5000;
constexpr UINT TIMER_INACTIVE_DIM=22, TIMER_DIM_FADE=23, TIMER_STARTUP_COLOR=24;
constexpr UINT WM_DIM_POINTER_ACTIVITY=WM_APP+45;
constexpr UINT WM_TRAY_ICON = WM_APP + 37;
constexpr UINT WM_GAMMA_COMPLETE = WM_APP + 41;
constexpr UINT WM_MINIMIZE_TO_TRAY = WM_APP + 43;
constexpr UINT TIMER_DISPLAYS = 10;
constexpr UINT TIMER_TRAY_RETRY = 21;
constexpr wchar_t CLASS_NAME[] = L"NightLight.Native.Win32";
constexpr wchar_t SERVICE_CLASS_NAME[] = L"NightLight.TrayService.Win32";
constexpr int ICON_RESOURCE = 101; // full-size Explorer and application icon
constexpr int ICON_RESOURCE_DARK_TASKBAR = 102; // white circle, black sun
constexpr int ICON_RESOURCE_LIGHT_TASKBAR = 103; // black circle, white sun
constexpr UINT TRAY_ID = 100;

// Standalone adaptation of the supplied Windhawk mod's input protection.
// There is NO BlockInput: physical low-level mouse/key-down events are
// intercepted for three seconds, while asynchronous display-state notices
// and intercepted input can trigger bounded, event-driven sleep corrections.
// Hardware/driver-level wakeups remain outside user-mode hook guarantees.
constexpr UINT WM_SCREEN_GUARD_CORRECTION=WM_APP+44;
constexpr UINT TIMER_SCREEN_OFF_ACTION=19;
constexpr GUID consoleDisplayStateGuid{
    0x6fe69556,0x704a,0x47a0,{0x8f,0x24,0xc2,0x8d,0x93,0x6f,0xda,0x47}};

class ScreenOffInputGuard {
public:
    ScreenOffInputGuard():stopEvent_(CreateEventW(nullptr,TRUE,FALSE,nullptr)) {}
    ~ScreenOffInputGuard() {
        stop();
        if (stopEvent_) CloseHandle(stopEvent_);
    }
    bool start() {
        if (!stopEvent_ || active_.load(std::memory_order_acquire)) return false;
        if (worker_.joinable()) worker_.join();
        ResetEvent(stopEvent_);
        offRequested_.store(false,std::memory_order_release);
        seenDisplayOff_.store(false,std::memory_order_release);
        correctionPending_.store(false,std::memory_order_release);
        lastCorrection_.store(0,std::memory_order_release);
        correctionCount_.store(0,std::memory_order_release);
        generation_.fetch_add(1);
        auto started=std::make_shared<std::promise<bool>>();
        auto ready=started->get_future();
        try {
            worker_=std::thread([this,started] {
                run(started);
            });
        } catch (...) { return false; }
        if (ready.wait_for(std::chrono::milliseconds(1500))!=
                std::future_status::ready) {
            stop();
            return false;
        }
        return ready.get();
    }
    void markOffRequested() {
        if (guarding()) offRequested_.store(true,std::memory_order_release);
    }
    bool guarding() const {
        const ULONGLONG deadline=deadline_.load(std::memory_order_acquire);
        return active_.load(std::memory_order_acquire) &&
            deadline!=0 && GetTickCount64()<deadline;
    }
    void stop() {
        if (stopEvent_) SetEvent(stopEvent_);
        deadline_.store(0,std::memory_order_release);
        if (worker_.joinable()) worker_.join();
        active_.store(false,std::memory_order_release);
    }
private:
    static std::atomic<ScreenOffInputGuard*> current_;
    static constexpr const wchar_t* kPowerClass=
        L"NightLight.ScreenOff.PowerNotifications";
    static LRESULT CALLBACK mouseHook(int code,WPARAM wp,LPARAM lp) {
        auto* self=current_.load(std::memory_order_acquire);
        if (self && code==HC_ACTION && lp && self->guarding()) {
            const auto* event=reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
            if (!(event->flags&LLMHF_INJECTED)) {
                self->queueCorrection(1);
                return 1; // physical input; injected events are untouched
            }
        }
        return CallNextHookEx(nullptr,code,wp,lp);
    }
    static LRESULT CALLBACK keyboardHook(int code,WPARAM wp,LPARAM lp) {
        auto* self=current_.load(std::memory_order_acquire);
        if (self && code==HC_ACTION && lp && self->guarding()) {
            const auto* event=reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
            if (!(event->flags&LLKHF_INJECTED) &&
                wp!=WM_KEYUP && wp!=WM_SYSKEYUP) {
                self->queueCorrection(1);
                return 1; // leave key-up alone to avoid stuck keys
            }
        }
        return CallNextHookEx(nullptr,code,wp,lp);
    }
    static LRESULT CALLBACK powerWindowProc(HWND hwnd,UINT msg,
                                            WPARAM wp,LPARAM lp) {
        if (msg==WM_NCCREATE) {
            const auto* created=reinterpret_cast<const CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd,GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(created->lpCreateParams));
            return TRUE;
        }
        auto* self=reinterpret_cast<ScreenOffInputGuard*>(
            GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        if (self && msg==WM_POWERBROADCAST &&
            wp==PBT_POWERSETTINGCHANGE && lp) {
            const auto* power=reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
            if (IsEqualGUID(power->PowerSetting,consoleDisplayStateGuid) &&
                power->DataLength>=sizeof(DWORD)) {
                DWORD state=0;
                CopyMemory(&state,power->Data,sizeof(state));
                if (self->guarding() &&
                    self->offRequested_.load(std::memory_order_acquire)) {
                    if (state==0) {
                        self->seenDisplayOff_.store(true,std::memory_order_release);
                    } else if (state==1 &&
                               self->seenDisplayOff_.load(std::memory_order_acquire)) {
                        self->queueCorrection(2);
                    }
                }
            }
            return TRUE;
        }
        return DefWindowProcW(hwnd,msg,wp,lp);
    }
    void queueCorrection(WPARAM reason) {
        if (!guarding() ||
            !offRequested_.load(std::memory_order_acquire) ||
            correctionPending_.exchange(true,std::memory_order_acq_rel)) return;
        const DWORD tid=threadId_.load(std::memory_order_acquire);
        if (!tid || !PostThreadMessageW(tid,WM_SCREEN_GUARD_CORRECTION,
                            reason,generation_.load(std::memory_order_acquire)))
            correctionPending_.store(false,std::memory_order_release);
    }
    void correctUnexpectedWake(DWORD generation) {
        correctionPending_.store(false,std::memory_order_release);
        if (generation!=generation_.load(std::memory_order_acquire) ||
            !guarding() || !offRequested_.load(std::memory_order_acquire)) return;
        const ULONGLONG now=GetTickCount64();
        const ULONGLONG previous=lastCorrection_.load(std::memory_order_acquire);
        const unsigned count=correctionCount_.load(std::memory_order_acquire);
        if (!nightlight::shouldCorrectScreenWake(now,previous,count)) return;
        lastCorrection_.store(now,std::memory_order_release);
        correctionCount_.store(count+1,std::memory_order_release);
        // Only a real physical event or a power-state transition schedules
        // this extra request. No polling, retry timer or synchronous broadcast.
        HWND target=powerWindow_.load(std::memory_order_acquire);
        PostMessageW(target?target:HWND_BROADCAST,WM_SYSCOMMAND,SC_MONITORPOWER,2);
    }
    void run(const std::shared_ptr<std::promise<bool>>& started) {
        MSG message{};
        PeekMessageW(&message,nullptr,WM_USER,WM_USER,PM_NOREMOVE);
        threadId_.store(GetCurrentThreadId(),std::memory_order_release);
        current_.store(this,std::memory_order_release);
        HINSTANCE instance=GetModuleHandleW(nullptr);
        HHOOK mouse=SetWindowsHookExW(WH_MOUSE_LL,mouseHook,instance,0);
        HHOOK keyboard=mouse?
            SetWindowsHookExW(WH_KEYBOARD_LL,keyboardHook,instance,0):nullptr;
        WNDCLASSW cls{};
        cls.hInstance=instance;
        cls.lpfnWndProc=powerWindowProc;
        cls.lpszClassName=kPowerClass;
        const bool registered=RegisterClassW(&cls)!=0;
        HWND powerWindow=registered?
            CreateWindowExW(0,kPowerClass,L"",0,0,0,0,0,
                            HWND_MESSAGE,nullptr,instance,this):nullptr;
        powerWindow_.store(powerWindow,std::memory_order_release);
        HPOWERNOTIFY powerNotify=powerWindow?
            RegisterPowerSettingNotification(powerWindow,&consoleDisplayStateGuid,
                                              DEVICE_NOTIFY_WINDOW_HANDLE):nullptr;
        const bool ready=mouse && keyboard &&
            WaitForSingleObject(stopEvent_,0)!=WAIT_OBJECT_0;
        if (ready) {
            deadline_.store(GetTickCount64()+nightlight::kScreenOffInputGuardMs,
                            std::memory_order_release);
            active_.store(true,std::memory_order_release);
        }
        started->set_value(ready);
        if (ready) {
            bool quit=false;
            while (WaitForSingleObject(stopEvent_,0)!=WAIT_OBJECT_0) {
                const ULONGLONG now=GetTickCount64();
                const ULONGLONG deadline=deadline_.load(std::memory_order_acquire);
                if (!deadline || now>=deadline) break;
                const DWORD remaining=static_cast<DWORD>(
                    std::min<ULONGLONG>(deadline-now,MAXDWORD));
                const DWORD wait=MsgWaitForMultipleObjectsEx(
                    1,&stopEvent_,remaining,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
                if (wait==WAIT_OBJECT_0) break;
                while (PeekMessageW(&message,nullptr,0,0,PM_REMOVE)) {
                    if (message.message==WM_QUIT) { quit=true; break; }
                    if (message.message==WM_SCREEN_GUARD_CORRECTION) {
                        correctUnexpectedWake(static_cast<DWORD>(message.lParam));
                        continue;
                    }
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
                if (quit) break;
            }
        }
        // Expiry is enforced by the worker even if UI message timers stall.
        deadline_.store(0,std::memory_order_release);
        active_.store(false,std::memory_order_release);
        offRequested_.store(false,std::memory_order_release);
        current_.store(nullptr,std::memory_order_release);
        powerWindow_.store(nullptr,std::memory_order_release);
        if (powerNotify) UnregisterPowerSettingNotification(powerNotify);
        if (powerWindow) DestroyWindow(powerWindow);
        if (registered) UnregisterClassW(kPowerClass,instance);
        if (keyboard) UnhookWindowsHookEx(keyboard);
        if (mouse) UnhookWindowsHookEx(mouse);
        threadId_.store(0,std::memory_order_release);
        correctionPending_.store(false,std::memory_order_release);
    }
    HANDLE stopEvent_=nullptr;
    std::thread worker_;
    std::atomic<bool> active_{false};
    std::atomic<bool> offRequested_{false};
    std::atomic<bool> seenDisplayOff_{false};
    std::atomic<bool> correctionPending_{false};
    std::atomic<unsigned> correctionCount_{0};
    std::atomic<ULONGLONG> lastCorrection_{0};
    std::atomic<ULONGLONG> deadline_{0};
    std::atomic<DWORD> threadId_{0};
    std::atomic<DWORD> generation_{0};
    std::atomic<HWND> powerWindow_{nullptr};
};
std::atomic<ScreenOffInputGuard*> ScreenOffInputGuard::current_{nullptr};

struct Palette {
    COLORREF page, header, card, border, text, subtle, muted;
    COLORREF chip, selected, selectedText, accent, button, outline;
};
COLORREF mix(COLORREF a, COLORREF b, double f);
Palette colors(bool dark) {
    Palette p=dark ? Palette{
        RGB(32,32,32),RGB(32,32,32),RGB(43,43,43),RGB(59,59,59),
        RGB(245,245,245),RGB(208,208,208),RGB(172,172,172),
        RGB(51,51,51),0,0,0,0,0} : Palette{
        RGB(243,243,243),RGB(243,243,243),RGB(255,255,255),RGB(227,227,227),
        RGB(32,32,32),RGB(88,88,88),RGB(104,104,104),
        RGB(250,250,250),0,0,0,0,0};
    p.accent=RGB(238,75,35); // #EE4B23
    p.selected=mix(p.card,p.accent,dark?0.18:0.09);
    p.selectedText=p.text;
    p.button=p.chip;
    p.outline=p.border;
    return p;
}
COLORREF mix(COLORREF a, COLORREF b, double f) {
    const auto c = [f](int x, int y) { return static_cast<int>(std::round(x + (y - x) * f)); };
    return RGB(c(GetRValue(a), GetRValue(b)), c(GetGValue(a), GetGValue(b)),
               c(GetBValue(a), GetBValue(b)));
}
void fill(HDC dc, RECT rect, COLORREF color) {
    // A stock brush is owned by GDI; avoid allocating a new brush for
    // every parent/child background on every animation frame.
    const auto brush=static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    const auto old=SelectObject(dc,brush);
    const COLORREF previous=SetDCBrushColor(dc,color);
    if(old && old!=HGDI_ERROR && previous!=CLR_INVALID) {
        FillRect(dc,&rect,brush);
    } else {
        // Preserve the original rendering path if the device context
        // does not support a DC brush.
        HBRUSH fallback=CreateSolidBrush(color);
        if(fallback) { FillRect(dc,&rect,fallback); DeleteObject(fallback); }
    }
    if(previous!=CLR_INVALID) SetDCBrushColor(dc,previous);
    if(old && old!=HGDI_ERROR) SelectObject(dc,old);
}
Gdiplus::Color drawingColor(COLORREF c) {
    return Gdiplus::Color(255,GetRValue(c),GetGValue(c),GetBValue(c));
}
void rounded(HDC dc, RECT rect, int diameter, COLORREF background, COLORREF stroke) {
    Gdiplus::Graphics graphics(dc);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    const float x=static_cast<float>(rect.left)+0.5f, y=static_cast<float>(rect.top)+0.5f;
    const float w=static_cast<float>(rect.right-rect.left)-1, h=static_cast<float>(rect.bottom-rect.top)-1;
    if (w<=0 || h<=0) return;
    const float d=std::min(static_cast<float>(diameter),std::min(w,h));
    Gdiplus::GraphicsPath path;
    path.AddArc(x,y,d,d,180,90); path.AddArc(x+w-d,y,d,d,270,90);
    path.AddArc(x+w-d,y+h-d,d,d,0,90); path.AddArc(x,y+h-d,d,d,90,90);
    path.CloseFigure();
    Gdiplus::SolidBrush brush(drawingColor(background));
    Gdiplus::Pen pen(drawingColor(stroke),1.0f);
    graphics.FillPath(&brush,&path); graphics.DrawPath(&pen,&path);
}
void smoothCircle(HDC dc, float x, float y, float radius, COLORREF color) {
    Gdiplus::Graphics graphics(dc);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    Gdiplus::SolidBrush brush(drawingColor(color));
    graphics.FillEllipse(&brush,x-radius,y-radius,radius*2,radius*2);
}
ULONGLONG uiTime() {
    static const LONGLONG frequency=[] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER counter{}; QueryPerformanceCounter(&counter);
    return static_cast<ULONGLONG>((counter.QuadPart/frequency)*1000+(counter.QuadPart%frequency)*1000/frequency);
}
std::wstring formatNumber(int number) {
    wchar_t str[32]{};
    swprintf_s(str, L"%d", number);
    return str;
}
bool isEnterOrSpace(WPARAM key) { return key == VK_RETURN || key == VK_SPACE; }

// One static, non-interactive layered window per currently dimmed monitor.
// No full-screen buffer in our process, animation timer, or per-frame paint.
class InactiveOverlays {
    struct Entry {
        HWND window=nullptr;
        RECT bounds{};
        BYTE alpha=0,from=0,target=0;
        ULONGLONG started=0;
        bool animating=false;
    };
    HINSTANCE instance_=nullptr;
    HWND host_=nullptr,foreground_=nullptr,masked_=nullptr;
    std::map<std::wstring,Entry> windows_;
    bool registered_=false,fadeTimer_=false,cursorWanted_=false;
    static constexpr wchar_t className_[]=L"NightLight.InactiveBlackOverlay";
    static LRESULT CALLBACK proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp) {
        switch(msg) {
        case WM_NCCREATE: {
            const auto* create=reinterpret_cast<const CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(create->lpCreateParams));
            break;
        }
        case WM_NCHITTEST:
            // Normally click-through. Only the screen-local cursor mask
            // owns mouse hit-testing while the pointer is resting on it.
            return (GetWindowLongPtrW(hwnd,GWL_EXSTYLE)&WS_EX_TRANSPARENT)?HTTRANSPARENT:HTCLIENT;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_SETCURSOR:
            if(!(GetWindowLongPtrW(hwnd,GWL_EXSTYLE)&WS_EX_TRANSPARENT)) {
                SetCursor(nullptr);return TRUE;
            }
            break;
        case WM_MOUSEMOVE:case WM_LBUTTONDOWN:case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:case WM_XBUTTONDOWN:case WM_MOUSEWHEEL:case WM_MOUSEHWHEEL:
            // A screen-saver-style first input can wake the shade. The
            // normal idle clock also detects input over other processes.
            if(HWND host=reinterpret_cast<HWND>(GetWindowLongPtrW(hwnd,GWLP_USERDATA)))
                PostMessageW(host,WM_DIM_POINTER_ACTIVITY,0,0);
            return 0;
        case WM_ERASEBKGND: {
            RECT rect{}; GetClientRect(hwnd,&rect);
            FillRect(reinterpret_cast<HDC>(wp),&rect,static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc=BeginPaint(hwnd,&ps);
            if(dc) FillRect(dc,&ps.rcPaint,static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            EndPaint(hwnd,&ps);
            return 0;
        }
        }
        return DefWindowProcW(hwnd,msg,wp,lp);
    }
    bool registerClass() {
        if(registered_) return true;
        WNDCLASSEXW wc{};
        wc.cbSize=sizeof(wc); wc.hInstance=instance_;
        wc.lpfnWndProc=proc; wc.lpszClassName=className_;
        wc.hbrBackground=static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        registered_=RegisterClassExW(&wc)!=0;
        return registered_;
    }
    struct Find { const std::wstring& device; RECT rect{}; bool found=false; };
    static BOOL CALLBACK findMonitor(HMONITOR monitor,HDC,LPRECT,LPARAM param) {
        auto& f=*reinterpret_cast<Find*>(param);
        MONITORINFOEXW info{}; info.cbSize=sizeof(info);
        if(GetMonitorInfoW(monitor,&info) && f.device==info.szDevice) {
            f.rect=info.rcMonitor; f.found=true; return FALSE;
        }
        return TRUE;
    }
    static bool transparent(HWND hwnd,bool enable) {
        const auto old=GetWindowLongPtrW(hwnd,GWL_EXSTYLE);
        const auto wanted=enable?(old|WS_EX_TRANSPARENT):(old&~static_cast<LONG_PTR>(WS_EX_TRANSPARENT));
        if(wanted==old) return true;
        SetLastError(ERROR_SUCCESS);
        if(!SetWindowLongPtrW(hwnd,GWL_EXSTYLE,wanted) && GetLastError()!=ERROR_SUCCESS) return false;
        return SetWindowPos(hwnd,nullptr,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|
            SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED)!=FALSE;
    }
    void releaseCursor() {
        if(!masked_) return;
        const HWND old=masked_;masked_=nullptr;
        if(IsWindow(old)) {
            RECT rect{};POINT point{};
            const bool inside=GetWindowRect(old,&rect) && GetCursorPos(&point) && PtInRect(&rect,point);
            transparent(old,true);
            // Do not change global cursor visibility counters or the user's
            // cursor scheme. The underlying application owns the next
            // cursor update. An arrow restores visibility in the meantime.
            if(inside) SetCursor(LoadCursorW(nullptr,IDC_ARROW));
        }
    }
    void updateCursor() {
        HWND desired=nullptr;
        POINT point{};
        if(cursorWanted_ && GetCursorPos(&point)) {
            for(const auto& item:windows_) {
                const auto& entry=item.second;
                if(entry.target && entry.alpha && PtInRect(&entry.bounds,point)) {
                    desired=entry.window;break;
                }
            }
        }
        if(desired==masked_) return;
        releaseCursor();
        if(desired) {
            if(transparent(desired,false)) {
                masked_=desired;
                SetCursor(nullptr);
            } else transparent(desired,true);
        }
    }
    bool apply(Entry& entry,BYTE alpha) {
        if(entry.alpha==alpha) return true;
        if(!SetLayeredWindowAttributes(entry.window,0,alpha,LWA_ALPHA)) return false;
        entry.alpha=alpha;return true;
    }
    bool advance(Entry& entry,ULONGLONG now) {
        if(!entry.animating) return true;
        const auto elapsed=now>=entry.started?now-entry.started:0;
        if(!apply(entry,nightlight::dimFadeAlpha(entry.from,entry.target,elapsed))) return false;
        if(elapsed>=nightlight::dimFadeDuration(entry.from,entry.target)) entry.animating=false;
        return true;
    }
    bool transition(Entry& entry,BYTE target,ULONGLONG now) {
        if(entry.target==target) return true; // never restart a running fade
        if(!advance(entry,now)) return false;
        entry.from=entry.alpha;entry.target=target;entry.started=now;
        entry.animating=entry.alpha!=target;
        if(!target && masked_==entry.window) releaseCursor();
        return true;
    }
    auto destroy(std::map<std::wstring,Entry>::iterator it) {
        if(masked_==it->second.window) releaseCursor();
        DestroyWindow(it->second.window);
        return windows_.erase(it);
    }
    void syncFadeTimer() {
        const bool active=std::any_of(windows_.begin(),windows_.end(),
            [](const auto& pair){return pair.second.animating;});
        if(active && !fadeTimer_) {
            fadeTimer_=host_ && SetTimer(host_,TIMER_DIM_FADE,16,nullptr)!=0;
            if(!fadeTimer_) {
                // Allocation/timer failure must not leave a half-faded
                // or stuck overlay. Complete the intended state once.
                for(auto it=windows_.begin();it!=windows_.end();) {
                    auto& entry=it->second;
                    if(!entry.target || !apply(entry,entry.target)) it=destroy(it);
                    else {entry.animating=false;++it;}
                }
            }
        } else if(!active && fadeTimer_) {
            KillTimer(host_,TIMER_DIM_FADE);fadeTimer_=false;
        }
    }
public:
    explicit InactiveOverlays(HINSTANCE instance):instance_(instance){}
    ~InactiveOverlays(){clear(); if(registered_) UnregisterClassW(className_,instance_);}
    InactiveOverlays(const InactiveOverlays&)=delete;
    InactiveOverlays& operator=(const InactiveOverlays&)=delete;
    void setHost(HWND host) {host_=host;}
    void clear() {
        cursorWanted_=false;releaseCursor();
        if(fadeTimer_) {KillTimer(host_,TIMER_DIM_FADE);fadeTimer_=false;}
        for(auto& item:windows_) DestroyWindow(item.second.window);
        windows_.clear(); foreground_=nullptr;
    }
    bool empty() const { return windows_.empty(); }
    std::vector<std::wstring> shadedDisplays() const {
        std::vector<std::wstring> result;
        for(const auto& entry:windows_)result.push_back(entry.first);
        return result;
    }
    void cursorMask(bool wanted) {cursorWanted_=wanted;updateCursor();}
    void fadeOutAll() {
        cursorMask(false);
        const auto now=GetTickCount64();
        for(auto it=windows_.begin();it!=windows_.end();) {
            if(!transition(it->second,0,now) || !it->second.animating) it=destroy(it);
            else ++it;
        }
        syncFadeTimer();
    }
    void remove(const std::wstring& device) {
        const auto it=windows_.find(device);
        if(it==windows_.end()) return;
        if(!transition(it->second,0,GetTickCount64()) || !it->second.animating) destroy(it);
        syncFadeTimer();
    }
    bool set(const std::wstring& device,int amount) {
        if(amount<=0) {remove(device);return true;}
        const BYTE alpha=nightlight::dimOverlayAlpha(amount);
        if(auto it=windows_.find(device);it!=windows_.end()) {
            if(!transition(it->second,alpha,GetTickCount64())) {
                destroy(it);syncFadeTimer();return false;
            }
            syncFadeTimer();return windows_.count(device)!=0;
        }
        Find f{device};
        EnumDisplayMonitors(nullptr,nullptr,findMonitor,reinterpret_cast<LPARAM>(&f));
        if(!f.found || !registerClass()) return false;
        const HWND hwnd=CreateWindowExW(WS_EX_LAYERED|WS_EX_TRANSPARENT|
            WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW|WS_EX_TOPMOST,
            className_,L"",WS_POPUP,f.rect.left,f.rect.top,
            f.rect.right-f.rect.left,f.rect.bottom-f.rect.top,
            nullptr,nullptr,instance_,host_);
        if(!hwnd) return false;
        const BOOL disableTransitions=TRUE;
        DwmSetWindowAttribute(hwnd,DWMWA_TRANSITIONS_FORCEDISABLED,
            &disableTransitions,sizeof(disableTransitions));
        if(!SetLayeredWindowAttributes(hwnd,0,0,LWA_ALPHA) ||
            !SetWindowPos(hwnd,HWND_TOPMOST,0,0,0,0,
                SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW)) {
            DestroyWindow(hwnd);return false;
        }
        auto it=windows_.emplace(device,Entry{hwnd,f.rect,0,0,alpha,GetTickCount64(),true}).first;
        RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_ERASE|RDW_UPDATENOW);
        syncFadeTimer();
        return windows_.count(device)!=0 && IsWindowVisible(hwnd)!=FALSE;
    }
    void tickFade() {
        const auto now=GetTickCount64();
        for(auto it=windows_.begin();it!=windows_.end();) {
            auto& entry=it->second;
            if(!advance(entry,now) || (!entry.animating && !entry.target)) it=destroy(it);
            else ++it;
        }
        updateCursor();
        syncFadeTimer();
    }
    void foregroundChanged(HWND foreground) {
        if(foreground==foreground_) return;
        foreground_=foreground;
        for(const auto& item:windows_)
            SetWindowPos(item.second.window,HWND_TOPMOST,0,0,0,0,
                SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
    }
};

void paintNightLightThumb(HDC dc,float cx,float cy,double hover,double pressed,bool enabled,
    const Palette& p,UINT dpi,bool dark,bool highContrast) {
    const auto px=[dpi](int dip){return MulDiv(dip,static_cast<int>(dpi),96);};
        const float radius=static_cast<float>(px(10));
        Gdiplus::Graphics g(dc); g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        if (!highContrast) {
            Gdiplus::SolidBrush shadow(Gdiplus::Color(30,0,0,0));
            g.FillEllipse(&shadow,cx-radius,cy-radius+px(1),radius*2,radius*2);
        }
        const auto shell=highContrast?p.card:(dark?RGB(69,69,69):RGB(255,255,255));
        const auto edge=highContrast?p.text:(dark?RGB(92,92,92):RGB(214,214,214));
        Gdiplus::SolidBrush body(drawingColor(shell));
        Gdiplus::Pen border(drawingColor(edge),static_cast<float>(dpi)/96);
        g.FillEllipse(&body,cx-radius,cy-radius,radius*2,radius*2);
        g.DrawEllipse(&border,cx-radius,cy-radius,radius*2,radius*2);
        const float dot=static_cast<float>(px(5)+px(1)*hover-px(1)*pressed);
        Gdiplus::SolidBrush accent(drawingColor(enabled?p.accent:p.muted));
        g.FillEllipse(&accent,cx-dot,cy-dot,dot*2,dot*2);
}
void applyNightLightFrame(HWND window,const Palette& p,bool dark,bool highContrast) {
    const BOOL immersive=dark?TRUE:FALSE;
    DwmSetWindowAttribute(window,20,&immersive,sizeof(immersive));
    const COLORREF caption=p.header,captionText=p.text;
    DwmSetWindowAttribute(window,35,&caption,sizeof(caption));
    DwmSetWindowAttribute(window,36,&captionText,sizeof(captionText));
    const DWORD corners=2;
    DwmSetWindowAttribute(window,33,&corners,sizeof(corners));
    const COLORREF frameBorder=highContrast?p.text:(dark?RGB(112,112,112):RGB(160,160,160));
    DwmSetWindowAttribute(window,34,&frameBorder,sizeof(frameBorder));
}

// Shared ink-centred glyph construction and refresh rendering. Both panels
// use exactly the same glyph, mirroring, DPI scale and rotation curve.
std::unique_ptr<Gdiplus::GraphicsPath> makeCenteredIconPath(wchar_t glyph,int emPixels) {
        Gdiplus::FontFamily fluent(L"Segoe Fluent Icons");
        Gdiplus::FontFamily fallback(L"Segoe MDL2 Assets");
        const auto* family=fluent.IsAvailable()?&fluent:&fallback;
        auto path=std::make_unique<Gdiplus::GraphicsPath>();
        if(path->AddString(&glyph,1,family,Gdiplus::FontStyleRegular,
            static_cast<Gdiplus::REAL>(emPixels),Gdiplus::PointF(0,0),
            Gdiplus::StringFormat::GenericTypographic())!=Gdiplus::Ok) return nullptr;
        Gdiplus::RectF ink{};
        if(path->GetBounds(&ink)!=Gdiplus::Ok || ink.Width<=0 || ink.Height<=0) return nullptr;
        Gdiplus::Matrix centerInk;
        centerInk.Translate(-ink.X-ink.Width/2.0f,-ink.Y-ink.Height/2.0f);
        if(path->Transform(&centerInk)!=Gdiplus::Ok) return nullptr;
    return path;
}
void paintRefreshGlyph(HDC dc,const RECT& rc,const Gdiplus::GraphicsPath* path,UINT dpi,double angle,COLORREF color) {
    if(!path)return;
    Gdiplus::Graphics g(dc);nightlight::configureIconGraphics(g);
    g.TranslateTransform(static_cast<float>(rc.left+rc.right)/2.0f,static_cast<float>(rc.top+rc.bottom)/2.0f);
    g.RotateTransform(static_cast<float>(std::fmod(angle,360.0)));
    const float scale=static_cast<float>(dpi)/96.0f;
    g.ScaleTransform(-scale,scale);
    Gdiplus::SolidBrush brush(drawingColor(color));g.FillPath(&brush,path);
}

// Raise only the explicitly requested normal window, never its hidden tray
// owner or other NightLight frames. This does not pin it above other apps.
void raiseNormalAppWindow(HWND window) {
    nightlight::activateNormalFrame(window);
}

// The settings frame uses the same palette and primitive painters as the main UI.
#include "inactive_dialog.hpp"
#include "update_dialog.hpp"
#include "location_dialog.hpp"
#include "settings_dialog.hpp"

// A native HMENU always paints its own submenu indicator after WM_DRAWITEM.
// A buffered popup pair owns the entire row, including the chevron, instead.
// Keep HMENU as an accessibility/failure fallback, not as a second painter.
class TrayPopup {
public:
    struct Row {
        std::wstring label;
        nightlight::MenuIcon icon;
        UINT command=0;
        bool enabled=true,checked=false;
    };
    TrayPopup(HINSTANCE instance,HWND owner,HFONT font,UINT dpi,Palette palette,bool dark,
              std::vector<Row> root,std::vector<Row> displays)
        :instance_(instance),owner_(owner),font_(font),dpi_(dpi?dpi:96),p_(palette),dark_(dark),
         rootRows_(std::move(root)),displayRows_(std::move(displays)) {}
    ~TrayPopup(){cleanup();for(const auto& item:icons_)if(item.second)DeleteObject(item.second);}
    std::optional<UINT> track(POINT anchor){
        constexpr wchar_t name[]=L"NightLight.Tray.Popup";
        WNDCLASSEXW wc{};wc.cbSize=sizeof(wc);wc.hInstance=instance_;wc.lpfnWndProc=proc;
        wc.lpszClassName=name;wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);wc.style=CS_DROPSHADOW;
        if(!RegisterClassExW(&wc)&&GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)return std::nullopt;
        MONITORINFO mi{sizeof(mi)};
        if(!GetMonitorInfoW(MonitorFromPoint(anchor,MONITOR_DEFAULTTONEAREST),&mi))return std::nullopt;
        work_=mi.rcWork;row_=px(28);gap_=px(9);border_=std::max(1,px(1));
        const int areaWidth=static_cast<int>(work_.right-work_.left),areaHeight=static_cast<int>(work_.bottom-work_.top);
        rootWidth_=std::min(areaWidth,measure(rootRows_,true));
        subWidth_=std::min(areaWidth,measure(displayRows_,false)+px(12));
        const int height=border_*2+3*row_+gap_;
        subRows_=std::min(static_cast<int>(displayRows_.size()),std::max(1,(areaHeight-2*border_)/row_));
        if(rootWidth_<=0||height>areaHeight||subRows_<=0)return std::nullopt;
        int x=std::clamp(static_cast<int>(anchor.x),static_cast<int>(work_.left),static_cast<int>(work_.right)-rootWidth_);
        int y=static_cast<int>(anchor.y);
        if(y+height>work_.bottom)y-=height;
        y=std::clamp(y,static_cast<int>(work_.top),static_cast<int>(work_.bottom)-height);
        root_=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_TOPMOST,name,L"NightLight",WS_POPUP,x,y,rootWidth_,height,owner_,nullptr,instance_,this);
        if(!root_)return std::nullopt;
        ShowWindow(root_,SW_SHOW);SetForegroundWindow(root_);SetFocus(root_);
        if(GetForegroundWindow()!=root_){cleanup();return std::nullopt;}
        SetCapture(root_);
        if(GetCapture()!=root_){cleanup();return std::nullopt;}
        MSG msg{};int status=1;
        while(!finished_ && IsWindow(owner_) && (status=GetMessageW(&msg,nullptr,0,0))>0){
            // Keyboard messages normally target the activated root popup.
            // The submenu never activates or takes capture from its parent.
            if(finished_)break;
            if(msg.hwnd==root_&&(msg.message==WM_KEYDOWN||msg.message==WM_SYSKEYDOWN)){
                if(key(msg.wParam))continue;
            }
            TranslateMessage(&msg);DispatchMessageW(&msg);
        }
        if(status==0)PostQuitMessage(static_cast<int>(msg.wParam));
        cleanup();return result_;
    }
private:
    HINSTANCE instance_;HWND owner_,root_=nullptr,sub_=nullptr;HFONT font_;
    UINT dpi_;Palette p_;bool dark_;
    std::vector<Row> rootRows_,displayRows_;
    std::map<std::pair<nightlight::MenuIcon,bool>,HBITMAP> icons_;
    nightlight::PaintSurface rootSurface_,subSurface_;
    RECT work_{};int row_=28,gap_=9,border_=1,rootWidth_=0,subWidth_=0,subRows_=0,first_=0;
    int rootHot_=-1,subHot_=-1,wheel_=0;
    bool subKeyboard_=false,finished_=false,pressed_=false;
    UINT result_=0;
    int px(int n)const{return std::max(1,MulDiv(n,dpi_,96));}
    HFONT font()const{return font_?font_:static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));}
    int measure(const std::vector<Row>& rows,bool root){
        int width=px(160);HDC dc=GetDC(nullptr);if(!dc)return width;
        const auto old=SelectObject(dc,font());
        for(const auto& item:rows){SIZE size{};GetTextExtentPoint32W(dc,item.label.c_str(),static_cast<int>(item.label.size()),&size);
            width=std::max(width,static_cast<int>(size.cx)+px(root?70:55));}
        if(old&&old!=HGDI_ERROR)SelectObject(dc,old);ReleaseDC(nullptr,dc);return width;
    }
    void finish(UINT command=0){
        if(finished_)return;
        result_=command;finished_=true;
        // Sent cancellation messages can arrive while GetMessage is blocked.
        // A queued wake-up ensures the menu exits without waiting for input.
        if(root_)PostMessageW(root_,WM_NULL,0,0);
        else PostThreadMessageW(GetCurrentThreadId(),WM_NULL,0,0);
    }
    void cleanup(){
        finished_=true;const HWND root=root_,sub=sub_;root_=sub_=nullptr;
        if(root&&GetCapture()==root)ReleaseCapture();
        if(sub&&IsWindow(sub))DestroyWindow(sub);
        if(root&&IsWindow(root))DestroyWindow(root);
    }
    void closeSub(){
        const HWND sub=sub_;sub_=nullptr;subHot_=-1;subKeyboard_=false;first_=0;
        if(sub&&IsWindow(sub))DestroyWindow(sub);
        subSurface_.reset();
    }
    bool openSub(){
        if(sub_)return true;
        if(!root_||finished_)return false;
        RECT r{};GetWindowRect(root_,&r);const int height=border_*2+subRows_*row_;
        int x=static_cast<int>(r.right)-border_;
        if(x+subWidth_>work_.right && r.left-subWidth_+border_>=work_.left)x=static_cast<int>(r.left)-subWidth_+border_;
        x=std::clamp(x,static_cast<int>(work_.left),static_cast<int>(work_.right)-subWidth_);
        const int y=std::clamp(static_cast<int>(r.top),static_cast<int>(work_.top),static_cast<int>(work_.bottom)-height);
        sub_=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_TOPMOST|WS_EX_NOACTIVATE,L"NightLight.Tray.Popup",L"NightLight displays",WS_POPUP,x,y,subWidth_,height,root_,nullptr,instance_,this);
        if(!sub_)return false;
        SetWindowPos(sub_,HWND_TOPMOST,x,y,subWidth_,height,SWP_NOACTIVATE|SWP_SHOWWINDOW);
        return true;
    }
    RECT rootRect(int index,int width)const{
        const int top=border_+index*row_+(index==2?gap_:0);
        return RECT{border_,top,width-border_,top+row_};
    }
    void paintRow(HDC dc,RECT r,const Row& item,bool highlighted,bool chevron){
        if(highlighted){RECT h=r;InflateRect(&h,-px(3),-1);const auto bg=mix(p_.page,p_.text,.07);rounded(dc,h,px(7),bg,bg);}
        const auto foreground=item.enabled?p_.text:p_.muted;
        const auto k=std::make_pair(item.icon,item.checked);
        auto it=icons_.find(k);
        if(it==icons_.end())it=icons_.emplace(k,nightlight::menuIconBitmap(item.icon,dpi_,foreground,item.checked)).first;
        if(item.enabled&&it->second){BITMAP bm{};if(GetObjectW(it->second,sizeof(bm),&bm)){
            HDC source=CreateCompatibleDC(dc);if(source){auto old=SelectObject(source,it->second);
                if(old&&old!=HGDI_ERROR){const BLENDFUNCTION blend{AC_SRC_OVER,0,255,AC_SRC_ALPHA};
                    AlphaBlend(dc,r.left+px(1),(r.top+r.bottom-bm.bmHeight)/2,bm.bmWidth,bm.bmHeight,source,0,0,bm.bmWidth,bm.bmHeight,blend);SelectObject(source,old);}DeleteDC(source);}}}
        RECT text=r;text.left+=px(43);text.right-=px(chevron?23:10);
        const auto old=SelectObject(dc,font());SetBkMode(dc,TRANSPARENT);SetTextColor(dc,foreground);
        DrawTextW(dc,item.label.c_str(),-1,&text,DT_LEFT|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX|DT_END_ELLIPSIS);
        if(old&&old!=HGDI_ERROR)SelectObject(dc,old);
        if(chevron){
            // One open, antialiased chevron; there is no native arrow gutter.
            Gdiplus::Graphics g(dc);nightlight::configureIconGraphics(g);
            const float s=static_cast<float>(dpi_)/96.0f;
            const float x=static_cast<float>(r.right)-13*s,y=static_cast<float>(r.top+r.bottom)*.5f;
            Gdiplus::Pen pen(drawingColor(dark_?p_.text:RGB(0,0,0)),1.25f*s);
            pen.SetStartCap(Gdiplus::LineCapRound);pen.SetEndCap(Gdiplus::LineCapRound);pen.SetLineJoin(Gdiplus::LineJoinRound);
            const Gdiplus::PointF points[]={{x-2*s,y-4*s},{x+2*s,y},{x-2*s,y+4*s}};
            g.DrawLines(&pen,points,3);
        }
    }
    void paint(HWND h,HDC output){
        RECT r{};GetClientRect(h,&r);if(r.right<=0||r.bottom<=0)return;
        const bool child=h==sub_;auto& surface=child?subSurface_:rootSurface_;
        HDC dc=surface.ensure(output,r.right,r.bottom);if(!dc)dc=output;
        fill(dc,r,p_.page);
        if(child){
            const bool scrolling=subRows_<static_cast<int>(displayRows_.size());
            for(int i=0;i<subRows_;++i){const int index=first_+i;
                if(index>=static_cast<int>(displayRows_.size()))break;
                RECT line{border_,border_+i*row_,r.right-border_-(scrolling?px(12):0),border_+(i+1)*row_};
                paintRow(dc,line,displayRows_[index],index==subHot_,false);}
            if(scrolling){const int track=std::max(1,static_cast<int>(r.bottom)-px(6));
                const int count=static_cast<int>(displayRows_.size());const int thumb=std::min(track,std::max(px(12),MulDiv(track,subRows_,count)));
                const int y=px(3)+MulDiv(track-thumb,first_,count-subRows_);
                rounded(dc,RECT{r.right-px(7),y,r.right-px(3),y+thumb},px(4),p_.muted,p_.muted);}
        }else{
            for(int i=0;i<3;++i)paintRow(dc,rootRect(i,r.right),rootRows_[i],i==rootHot_,i==0);
            const int y=border_+2*row_+gap_/2;
            fill(dc,RECT{px(5),y,r.right-px(5),y+border_},dark_?RGB(60,60,60):RGB(211,211,211));
        }
        const auto edge=dark_?p_.border:RGB(185,185,185);
        fill(dc,RECT{0,0,r.right,border_},edge);fill(dc,RECT{0,r.bottom-border_,r.right,r.bottom},edge);
        fill(dc,RECT{0,0,border_,r.bottom},edge);fill(dc,RECT{r.right-border_,0,r.right,r.bottom},edge);
        if(dc!=output)BitBlt(output,0,0,r.right,r.bottom,dc,0,0,SRCCOPY);
    }
    int hitRoot(POINT screen)const{
        if(!root_)return -1;RECT r{};GetClientRect(root_,&r);ScreenToClient(root_,&screen);
        for(int i=0;i<3;++i){const auto line=rootRect(i,r.right);if(PtInRect(&line,screen))return i;}return -1;
    }
    int hitSub(POINT screen)const{
        if(!sub_)return -1;RECT r{};GetClientRect(sub_,&r);ScreenToClient(sub_,&screen);
        if(!PtInRect(&r,screen)||screen.y<border_||screen.y>=r.bottom-border_||screen.x<border_)return -1;
        if(subRows_<static_cast<int>(displayRows_.size())&&screen.x>=r.right-px(12))return -1;
        const int index=first_+(screen.y-border_)/row_;
        return index>=0&&index<static_cast<int>(displayRows_.size())?index:-1;
    }
    bool inside(HWND window,POINT point)const{RECT r{};return window&&GetWindowRect(window,&r)&&PtInRect(&r,point);}
    void setRoot(int index,bool open){
        const int old=rootHot_;rootHot_=index;
        if(index==0&&open)openSub();else if(index>0)closeSub();
        if(old!=rootHot_&&root_)InvalidateRect(root_,nullptr,FALSE);
    }
    void setSub(int index,bool reveal){
        const int old=subHot_,oldFirst=first_;subHot_=index;
        if(reveal&&index>=0){if(index<first_)first_=index;else if(index>=first_+subRows_)first_=index-subRows_+1;}
        if(sub_&&(old!=subHot_||oldFirst!=first_))InvalidateRect(sub_,nullptr,FALSE);
    }
    void move(POINT point){
        if(inside(sub_,point)){subKeyboard_=true;setSub(hitSub(point),false);return;}
        const int index=hitRoot(point);
        if(index>=0){subKeyboard_=false;setRoot(index,true);if(index==0)setSub(-1,false);}
        else if(!sub_){setRoot(-1,false);}
        // Keep the submenu open while crossing the small gap to it.
    }
    void click(POINT point,bool down){
        if(down){pressed_=true;if(!inside(root_,point)&&!inside(sub_,point))finish();return;}
        if(!pressed_)return;pressed_=false;
        const int subIndex=hitSub(point);
        if(subIndex>=0){const auto& item=displayRows_[subIndex];if(item.enabled)finish(item.command);return;}
        const int index=hitRoot(point);
        if(index==0){setRoot(0,true);return;}
        if(index>0){finish(rootRows_[index].command);return;}
        if(!inside(root_,point)&&!inside(sub_,point))finish();
    }
    bool key(WPARAM value){
        if(value==VK_ESCAPE){if(sub_){closeSub();setRoot(0,false);}else finish();return true;}
        if(value==VK_MENU||value==VK_F10||value==VK_TAB){finish();return true;}
        if(value==VK_LEFT){if(sub_){closeSub();setRoot(0,false);}return true;}
        if(value==VK_RIGHT){if(rootHot_<0)setRoot(0,false);if(rootHot_==0&&openSub()){subKeyboard_=true;setSub(0,true);}return true;}
        if(value==VK_UP||value==VK_DOWN||value==VK_HOME||value==VK_END){
            const int delta=value==VK_UP?-1:1;
            if(sub_&&subKeyboard_){const int n=static_cast<int>(displayRows_.size());
                const int next=value==VK_HOME?0:value==VK_END?n-1:subHot_<0?(delta>0?0:n-1):(subHot_+delta+n)%n;setSub(next,true);
            }else{const int next=value==VK_HOME?0:value==VK_END?2:rootHot_<0?(delta>0?0:2):(rootHot_+delta+3)%3;
                if(next!=0)closeSub();setRoot(next,false);}
            return true;
        }
        if(value==VK_RETURN||value==VK_SPACE){
            if(sub_&&subKeyboard_&&subHot_>=0){const auto& item=displayRows_[subHot_];if(item.enabled)finish(item.command);}
            else if(rootHot_==0&&openSub()){subKeyboard_=true;setSub(0,true);}
            else if(rootHot_>0)finish(rootRows_[rootHot_].command);
            return true;
        }
        return false;
    }
    static LRESULT CALLBACK proc(HWND h,UINT m,WPARAM w,LPARAM l){
        auto* self=reinterpret_cast<TrayPopup*>(GetWindowLongPtrW(h,GWLP_USERDATA));
        if(m==WM_NCCREATE){self=static_cast<TrayPopup*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
        if(!self)return DefWindowProcW(h,m,w,l);
        switch(m){
        case WM_ERASEBKGND:return 1;
        case WM_PAINT:{PAINTSTRUCT ps{};HDC dc=BeginPaint(h,&ps);self->paint(h,dc);EndPaint(h,&ps);return 0;}
        case WM_MOUSEACTIVATE:if(h==self->sub_)return MA_NOACTIVATE;break;
        case WM_MOUSEMOVE:{POINT pt{GET_X_LPARAM(l),GET_Y_LPARAM(l)};ClientToScreen(h,&pt);self->move(pt);return 0;}
        case WM_LBUTTONDOWN:case WM_RBUTTONDOWN:case WM_LBUTTONUP:case WM_RBUTTONUP:{POINT pt{GET_X_LPARAM(l),GET_Y_LPARAM(l)};ClientToScreen(h,&pt);self->click(pt,m==WM_LBUTTONDOWN||m==WM_RBUTTONDOWN);return 0;}
        case WM_MBUTTONDOWN:case WM_XBUTTONDOWN:self->finish();return 0;
        case WM_MOUSEWHEEL:{POINT pt{GET_X_LPARAM(l),GET_Y_LPARAM(l)};if(self->inside(self->sub_,pt)){
            self->wheel_+=GET_WHEEL_DELTA_WPARAM(w);const int steps=self->wheel_/WHEEL_DELTA;self->wheel_%=WHEEL_DELTA;
            const int next=std::clamp(self->first_-steps*3,0,std::max(0,static_cast<int>(self->displayRows_.size())-self->subRows_));
            if(next!=self->first_){self->first_=next;self->subHot_=-1;InvalidateRect(self->sub_,nullptr,FALSE);}}return 0;}
        case WM_CAPTURECHANGED:if(h==self->root_&&reinterpret_cast<HWND>(l)!=h)self->finish();return 0;
        case WM_ACTIVATE:if(h==self->root_&&LOWORD(w)==WA_INACTIVE)self->finish();break;
        case WM_CANCELMODE:case WM_CLOSE:case WM_DISPLAYCHANGE:self->finish();return 0;
        case WM_DPICHANGED:if(h==self->root_||h==self->sub_)self->finish();return 0;
        case WM_ACTIVATEAPP:if(h==self->root_&&!w)self->finish();break;
        case WM_NCDESTROY:
            if(h==self->root_){self->root_=nullptr;self->finish();}
            if(h==self->sub_)self->sub_=nullptr;
            SetWindowLongPtrW(h,GWLP_USERDATA,0);break;
        }
        return DefWindowProcW(h,m,w,l);
    }
};

class NativeApp {
public:
    NativeApp(HINSTANCE instance)
        : instance_(instance), model_(), dimOverlays_(instance) {
        Gdiplus::GdiplusStartupInput input;
        Gdiplus::GdiplusStartup(&drawingToken_,&input,nullptr);
        BufferedPaintInit();
    }
    ~NativeApp() {
        shuttingDown_=true;
        stopTrayWheel();
        if(dimSettings_) dimSettings_->close();
        dimSettings_.reset();
        settingsWindow_.reset();
        clearGlobalHotkeys();
        updateWindow_.reset();
        updateRequest_.reset();
        removeTray();
        // Destroy any surviving frames while their UI resources and tray
        // host are still valid (normally the main frame has already closed).
        mainFrameOwner_.reset();settingsFrameOwner_.reset();
        updateFrameOwner_.reset();dimFrameOwner_.reset();
        if (taskbarOwner_) DestroyWindow(taskbarOwner_);
        for (HFONT font : fonts_) if (font) DeleteObject(font);
        // Cached native paths must die before the GDI+ runtime.
        glyphPaths_.clear();
        if (drawingToken_) Gdiplus::GdiplusShutdown(drawingToken_);
        BufferedPaintUnInit();
    }

    int run(int show) {
        gammaUnlocked_ = nightlight::gammaRangeUnlocked();
        // Do not write to the first, potentially incomplete boot topology.
        // The normal recovery timer will enumerate twice before restoring.
        model_.load();
        if (!model_.isReady()) {
            MessageBoxW(nullptr, nightlight::translate(language(),model_.lastError().c_str()), L"NightLight",
                        MB_ICONERROR | MB_OK);
            return 2;
        }
        ddcVisible_=model_.preferences().ddcControls;
        hardwareReveal_.snap(ddcVisible_?1:0);
        model_.armStartupColorTransition();
        // Previous NightLight cursor-test scripts set MouseTrails=-1,
        // deliberately forcing software pointer composition. Undo ONLY that
        // particular workaround; regular pointer preferences remain intact.
        // The Windows compositor/GPU ultimately chooses hardware vs software.
        nightlight::clearLegacySoftwareCursorOverride();
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        INITCOMMONCONTROLSEX common{sizeof(common), ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&common);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = instance_;
        wc.lpfnWndProc = NativeApp::staticWindowProc;
        wc.lpszClassName = CLASS_NAME;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(ICON_RESOURCE));
        wc.hIconSm = static_cast<HICON>(
            LoadImageW(instance_, MAKEINTRESOURCEW(ICON_RESOURCE),
                       IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR|LR_SHARED));
        wc.hbrBackground = nullptr;
        wc.style = CS_HREDRAW | CS_VREDRAW;
        if (!RegisterClassExW(&wc)) return 3;
        WNDCLASSEXW serviceClass{};
        serviceClass.cbSize=sizeof(serviceClass);
        serviceClass.hInstance=instance_;
        serviceClass.lpfnWndProc=NativeApp::serviceWindowProc;
        serviceClass.lpszClassName=SERVICE_CLASS_NAME;
        if(!RegisterClassExW(&serviceClass)) return 3;

        int windowWidth=560;
        // Fixed first-run height. The user controls the window size from then on,
        // and scrollbars handle content that exceeds the available space.
        int windowHeight=620;
        if (const auto savedSize=model_.windowSize()) {
            windowWidth=static_cast<int>(savedSize->cx);
            windowHeight=static_cast<int>(savedSize->cy);
        }
        const auto savedPosition=model_.windowPosition();
        int x=savedPosition?static_cast<int>(savedPosition->x):
            (GetSystemMetrics(SM_CXSCREEN)-windowWidth)/2;
        int y=savedPosition?static_cast<int>(savedPosition->y):
            (GetSystemMetrics(SM_CYSCREEN)-windowHeight)/2;
        // Keep both saved dimensions and saved coordinates inside a current
        // monitor's work area; left-hand monitors may use negative coordinates.
        RECT proposed{x,y,x+windowWidth,y+windowHeight};
        MONITORINFO screen{sizeof(screen)};
        HMONITOR targetMonitor=MonitorFromRect(&proposed,MONITOR_DEFAULTTONEAREST);
        UINT monDpiX=0,monDpiY=0;
        if (targetMonitor && SUCCEEDED(GetDpiForMonitor(targetMonitor,MDT_EFFECTIVE_DPI,&monDpiX,&monDpiY)) && monDpiX)
            dpi_=monDpiX;
        else if (const UINT sysDpi=GetDpiForSystem())
            dpi_=sysDpi;
        if (GetMonitorInfoW(targetMonitor,&screen)) {
            const RECT area=screen.rcWork;
            windowWidth=std::clamp(windowWidth,px(200),
                std::max(px(200),static_cast<int>(area.right-area.left)));
            windowHeight=std::clamp(windowHeight,px(260),
                std::max(px(260),static_cast<int>(area.bottom-area.top)));
            x=std::clamp(x,static_cast<int>(area.left),
                std::max(static_cast<int>(area.left),static_cast<int>(area.right)-windowWidth));
            y=std::clamp(y,static_cast<int>(area.top),
                std::max(static_cast<int>(area.top),static_cast<int>(area.bottom)-windowHeight));
        }
        // The stable tray host keeps tray and transient overlay windows separate
        // from the regular modeless frames. Private hidden owners retain the
        // native title bars and taskbar suppression without coupling Z-order.
        taskbarOwner_ = CreateWindowExW(WS_EX_TOOLWINDOW, SERVICE_CLASS_NAME, L"NightLight Service",
            WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance_, this);
        if (!taskbarOwner_) return 4;
        dimOverlays_.setHost(taskbarOwner_);
        const HWND mainOwner=mainFrameOwner_.ensure(instance_);
        if(!mainOwner)return 4;
        window_ = CreateWindowExW(0, CLASS_NAME, L"NightLight",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            x, y, windowWidth, windowHeight,
            mainOwner, nullptr, instance_, this);
        if (!window_) return 4;

        // Enforce the fully expanded contents before any visible paint.
        // Otherwise a restored narrow window briefly flashes scrollable.
        initializingWindow_=false;
        ensureWindowFitsContents();
        // Never show the main window during startup. When a Scheduled Task
        // runs early at sign-in, Explorer's notification area may not yet be
        // available and the initial NIM_ADD can fail. Retrying tray registration
        // asynchronously (below) is safer than briefly showing the window.
        SetWindowPos(window_,nullptr,0,0,0,0,nightlight::kHideToTrayFlags);
        ::UpdateWindow(window_);
        noteWindowPosition();
        registerGlobalHotkeys(model_.preferences().hotkeys,false);
        syncColorSchedule();
        MSG msg{};
        BOOL messageResult=0;
        while ((messageResult=GetMessageW(&msg, nullptr, 0, 0)) > 0) {
            if(dimSettings_ && dimSettings_->pretranslate(msg)) continue;
            if(updateWindow_ && updateWindow_->pretranslate(msg)) continue;
            if(settingsWindow_ && settingsWindow_->pretranslate(msg)) continue;
            const bool inlineKey=msg.hwnd==editName_ && msg.message==WM_KEYDOWN &&
                (msg.wParam==VK_RETURN || msg.wParam==VK_ESCAPE);
            if (inlineKey || !nightlight::frameReceivesMessage(window_,msg.hwnd) ||
                !IsDialogMessageW(window_, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        return messageResult<0?1:static_cast<int>(msg.wParam);
    }

private:
    ULONG_PTR drawingToken_=0;
    HINSTANCE instance_;
    Model model_;
    nightlight::DdcController ddc_;
    nightlight::ForegroundMedia foregroundMedia_;
    InactiveOverlays dimOverlays_;
    std::map<std::wstring,ULONGLONG> lastDisplayActivity_;
    struct DimDisplay { Monitor monitor; RECT bounds{}; std::wstring profileKey; };
    std::vector<DimDisplay> dimDisplays_;
    ULONGLONG lastDimTopology_=0;
    bool dimTopologyDirty_=true,dimDialogOpen_=false;
    std::unique_ptr<InactiveSettingsWindow> dimSettings_;
    std::unique_ptr<ReleaseUpdateDialog> updateWindow_;
    std::unique_ptr<NightLightSettingsDialog> settingsWindow_;
    ULONGLONG outsideSince_=0;
    std::map<int,std::pair<std::wstring,int>> registeredHotkeys_;
    std::map<std::wstring,int> lastScheduledTargets_;
    bool hotkeysSuspended_=false,scheduleDirty_=false,schedulePreviewActive_=false;
    nightlight::ColorSchedule effectiveSolarSchedule_;
    int solarDate_=0,solarBias_=INT_MAX,solarClockMinute_=-1;
    int lastSchedulePreviewKelvin_=0;
    ULONGLONG lastSchedulePreviewTick_=0;
    ULONGLONG lastScheduleSave_=0;
    std::shared_ptr<nightlight::UpdateRequest> updateRequest_;
    std::string latestReleaseTag_;
    DWORD lastDimInput_=0,lastDimKeyboardInput_=0;
    POINT lastDimCursor_{};
    ULONGLONG dimResetAt_=0;
    bool haveDimInput_=false,dimTestActive_=false;
    UINT dimTimerInterval_=0;
    HWND lastMediaWindow_=nullptr;
    DWORD lastMediaPid_=0;
    ULONGLONG lastMediaRequest_=0;
    bool dimTimerRunning_=false,keyboardActivityRegistered_=false;
    HWND window_ = nullptr;
    HWND hardwareDrag_=nullptr;
    int hardwareDragLeft_=0,hardwareDragRight_=1;
    bool animationTimerRunning_=false;
    bool colorWatchdogRunning_=false,hardwarePollRunning_=false,hardwareDiscovered_=false;
    nightlight::PaintSurface pageSurface_;
    HWND taskbarOwner_ = nullptr;
    nightlight::NormalFrameOwner mainFrameOwner_,settingsFrameOwner_,updateFrameOwner_,dimFrameOwner_;
    struct HardwareRow {
        std::wstring device;
        std::wstring physicalKey;
        HWND nameButton = nullptr, brightness = nullptr, contrast = nullptr;
        int top = 0;
        nightlight::Motion topMotion;
    };
    std::vector<HardwareRow> hardwareRows_;
    bool ddcVisible_ = true;
    struct ReorderPosition { nightlight::Motion x,y; };
    std::map<HWND,ReorderPosition> reorderPositions_;
    // Successful region assignments only. USER owns actual HRGNs after
    // SetWindowRgn; the cache holds geometry, never GDI handles.
    std::map<HWND,std::optional<RECT>> controlRegions_;
    bool reorderInProgress_=false,screenDragArmed_=false,screenDragActive_=false;
    std::wstring screenDragDevice_;
    POINT screenDragStart_{};
    size_t screenDragSlot_=0;
    std::vector<RECT> screenDragSlots_;
    HPOWERNOTIFY displayPowerNotification_=nullptr;
    HDEVNOTIFY monitorNotify_=nullptr, displayArrivalNotify_=nullptr;
    bool sessionNotifyRegistered_=false;
    bool displayAwake_=true;
    bool displayRecoveryActive_=false;
    bool restoreDdcAfterWake_=false;
    unsigned recoveryPass_=0;
    bool recoveryHardwareStable_=false;
    unsigned recoveryPendingWaits_=0;
    unsigned recoverySettleChecks_=0;
    bool recoveryVerificationIssued_=false;
    unsigned fastColorReassertPass_=0;
    bool startupColorTimer_=false;
    int hardwareTop_ = 0;
    int hardwareHeight_ = 186;
    HWND btnRefresh_=nullptr, btnScreenOff_=nullptr, btnLink_=nullptr, editName_=nullptr;
    HHOOK trayWheelHook_=nullptr;
    inline static NativeApp* wheelOwner_=nullptr;
    RECT wheelIconBounds_{}; DWORD wheelShellPid_=0;
    HWND wheelPopup_=nullptr;
    HFONT wheelPopupFont_=nullptr; UINT wheelPopupDpi_=96; int wheelPopupLanguage_=-1;
    std::wstring wheelPopupText_;
    int wheelRemainder_=0;
    bool captureActive_=false;
    std::string captureLog_;
    bool captureTruncated_=false;
    std::map<std::pair<std::wstring,bool>,int> pendingGroupHardware_;
    std::set<std::pair<std::wstring,bool>> manualRecoveryHardware_;
    ScreenOffInputGuard screenOffGuard_;
    HWND armedTabSwitch_=nullptr;
    bool editingName_=false;
    std::wstring editingDevice_;
    std::map<std::wstring,int> tabDesiredWidths_;
    std::vector<HWND> tabs_;
    HWND btnGamma_ = nullptr,btnSettings_=nullptr;
    bool gammaUnlocked_ = false;
    bool trayMenuOpen_=false;
    int temperatureHeight_ = 180;
    HWND gammaTooltip_ = nullptr;
    std::wstring gammaHelp_, screenOffHelp_;
    HANDLE gammaHelper_ = nullptr;

    HFONT font_ = nullptr, boldFont_ = nullptr, headlineFont_ = nullptr, smallFont_ = nullptr;
    // All three section headings share exactly the same HFONT handle.
    HFONT sectionTitleFont_ = nullptr;
    std::vector<HFONT> fonts_;
    // Bounded per-font measurements; invalidate before deleting/reusing
    // HFONTs. Unlike HWND caches these survive a native frame replacement.
    mutable std::map<HFONT,std::map<std::wstring,int>> textWidths_;
    std::map<std::pair<wchar_t,int>,std::unique_ptr<Gdiplus::GraphicsPath>> glyphPaths_;
    size_t selected_ = 0;
    UINT dpi_ = 96;
    int width_ = 870, height_ = 440;
    RECT slider_ = {};
    int contentHeight_=0;
    bool layingOut_=false;
    bool initializingWindow_=true;
    unsigned layoutDepth_=0;
    ULONGLONG layoutTime_=0;
    int panelTop_ = 84, panelHeight_ = 142, secondPanelTop_ = 238;
    bool dragging_ = false;
    bool trayReady_ = false, shuttingDown_ = false;
    bool trayVersion4_ = false;
    nightlight::TrayClickFilter trayClickFilter_;
    UINT taskbarCreated_ = 0;
    NOTIFYICONDATAW notify_ = {};
    bool trayTooltipApplied_=false;
    bool trayTooltipSuppressed_=false;
    std::wstring appliedTrayTooltip_;
    HICON trayIcon_=nullptr;
    int trayIconResource_=0, trayIconWidth_=0, trayIconHeight_=0;

    struct Interaction {
        nightlight::Motion hover{0},press{0},position;
        bool repainting=false,trackingMouseLeave=false;
        int wheelRemainder=0;
        std::unique_ptr<nightlight::PaintSurface> surface;
    };
    std::map<HWND,Interaction> interactions_;
    nightlight::Motion temperaturePosition_,temperatureEngagement_{0};
    nightlight::Motion hardwareReveal_{1},refreshTurn_{0};
    int hardwareVisibleHeight_=0;
    bool animations_=true,highContrast_=false,systemDark_=false,systemTrayDark_=false,
        temperatureHover_=false;
    bool parentAnimating_=false,reflowAnimating_=false,composedTransition_=false;
    bool visibilityChanging_=false;
    bool replacingFrame_=false;
    bool frameHasOpened_=false;
    std::uintptr_t visibilityGeneration_=0;

    int language() const { return nightlight::languageIndex(model_.preferences().locale); }
    std::wstring tr(const wchar_t* english, const wchar_t* portuguese) const {
        return nightlight::translate(language(),english,portuguese);
    }
    Palette palette() const {
        auto p=colors(nightlight::effectiveDarkTheme(
            model_.preferences().theme,systemDark_));
        if (highContrast_) {
            p.page=p.header=p.card=GetSysColor(COLOR_WINDOW);
            p.text=p.subtle=p.muted=p.selectedText=GetSysColor(COLOR_WINDOWTEXT);
            p.border=p.outline=GetSysColor(COLOR_WINDOWTEXT);
            p.accent=GetSysColor(COLOR_HIGHLIGHT);
            p.chip=p.button=p.selected=p.card;
        }
        return p;
    }
    Palette trayPalette() const { return colors(systemTrayDark_); }
    void updateMotionPreference() {
        BOOL enabled=TRUE;
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION,0,&enabled,0);
        HIGHCONTRASTW contrast{sizeof(contrast)};
        SystemParametersInfoW(SPI_GETHIGHCONTRAST,sizeof(contrast),&contrast,0);
        highContrast_=(contrast.dwFlags&HCF_HIGHCONTRASTON)!=0;
        animations_=enabled && !highContrast_ && !GetSystemMetrics(SM_REMOTESESSION);
        if (!animations_) {
            refreshTurn_.finish();
            finishReordering();
            temperaturePosition_.finish(); temperatureEngagement_.finish();
            hardwareReveal_.finish();
            for (auto& item:interactions_) {
                item.second.hover.finish(); item.second.press.finish(); item.second.position.finish();
                InvalidateRect(item.first,nullptr,FALSE);
            }
            stopAnimationTimer();
            if (window_) layout();
        }
    }
    bool windowPresented() const {
        return window_ && nightlight::trayWindowPresented(
            IsWindowVisible(window_)!=FALSE,IsIconic(window_)!=FALSE);
    }
    void startAnimationTimer() {
        if (!animationTimerRunning_ && windowPresented())
            animationTimerRunning_=SetTimer(taskbarOwner_,TIMER_ANIMATION,10,nullptr)!=0;
    }
    void stopAnimationTimer() { KillTimer(taskbarOwner_,TIMER_ANIMATION); animationTimerRunning_=false; }
    void finishReordering() {
        reorderInProgress_=false;
        for(auto& item:reorderPositions_){item.second.x.finish();item.second.y.finish();}
        for(auto& row:hardwareRows_)row.topMotion.finish();
    }
    bool reorderMotionActive(ULONGLONG now) const {
        for(const auto& item:reorderPositions_)if(item.second.x.active(now)||item.second.y.active(now))return true;
        for(const auto& row:hardwareRows_)if(row.topMotion.active(now))return true;
        return false;
    }
    RECT screenTabSwitchRect(HWND tab) const {
        RECT bounds{}; GetClientRect(tab,&bounds);
        // A generous 48px click target includes the visible 32px toggle.
        return RECT{bounds.right-px(48),bounds.top,bounds.right,bounds.bottom};
    }
    void toggleMonitor(size_t index) {
        captureSnapshot("Display enable toggle requested");
        if (index>=model_.monitors().size()) return;
        model_.updateEnabled(index,!model_.monitors()[index].enabled);
        updateTrayTooltip();
        if (index<tabs_.size()) InvalidateRect(tabs_[index],nullptr,FALSE);
        repaint(); // Kelvin display/disabled slider may have changed.
        if(settingsWindow_)settingsWindow_->repaintDisplays();
    }
    void beginScreenDrag(size_t index,POINT point) {
        if(index>=tabs_.size())return;
        commitDrag();endHardwareDrag();
        screenDragArmed_=true;screenDragActive_=false;
        screenDragDevice_=model_.monitors()[index].device;screenDragStart_=point;screenDragSlot_=index;
        screenDragSlots_.clear();
        for(size_t i=0;i<tabs_.size();++i) {
            RECT slot{};
            GetWindowRect(tabs_[i],&slot);MapWindowPoints(nullptr,window_,reinterpret_cast<POINT*>(&slot),2);
            screenDragSlots_.push_back(slot);
        }
        SetCapture(window_);SetCursor(LoadCursorW(nullptr,IDC_HAND));
    }
    void moveScreenDrag(POINT point) {
        if(!screenDragArmed_)return;
        if(!screenDragActive_) {
            if(std::abs(point.x-screenDragStart_.x)<GetSystemMetrics(SM_CXDRAG) && std::abs(point.y-screenDragStart_.y)<GetSystemMetrics(SM_CYDRAG))return;
            screenDragActive_=true;
        }
        size_t target=screenDragSlot_;
        for(size_t i=0;i<screenDragSlots_.size();++i)if(PtInRect(&screenDragSlots_[i],point)){target=i;break;}
        if(target==screenDragSlot_)return;
        auto& monitors=model_.monitors();
        const auto current=std::find_if(monitors.begin(),monitors.end(),[&](const Monitor& m){return m.device==screenDragDevice_;});
        if(current==monitors.end())return;
        const size_t from=static_cast<size_t>(current-monitors.begin());
        const std::wstring selected=hasMonitor()?selectedMonitor()->device:L"";
        if(!model_.moveMonitor(from,target))return;
        auto move=[&](auto& values) {auto value=std::move(values[from]);values.erase(values.begin()+from);values.insert(values.begin()+target,std::move(value));};
        move(tabs_);move(hardwareRows_);
        for(size_t i=0;i<tabs_.size();++i) {
            SetWindowLongPtrW(tabs_[i],GWLP_ID,ID_MONITOR_BASE+i);
            SetWindowLongPtrW(hardwareRows_[i].nameButton,GWLP_ID,ID_DDC_MONITOR_BASE+i);
            SetWindowLongPtrW(hardwareRows_[i].brightness,GWLP_ID,ID_DDC_SLIDER_BASE+i*2);
            SetWindowLongPtrW(hardwareRows_[i].contrast,GWLP_ID,ID_DDC_SLIDER_BASE+i*2+1);
            if(monitors[i].device==selected)selected_=i;
        }
        screenDragSlot_=target;reorderInProgress_=true;layout();startAnimationTimer();
    }
    void finishScreenDrag(bool activate=false) {
        if(!screenDragArmed_)return;
        const bool moved=screenDragActive_;const auto device=screenDragDevice_;
        screenDragArmed_=screenDragActive_=false;screenDragSlots_.clear();
        if(GetCapture()==window_)ReleaseCapture();
        if(moved) {model_.save();updateTrayTooltip();notifySettingsDisplays();}
        else if(activate) {
            const auto& monitors=model_.monitors();
            for(size_t i=0;i<monitors.size();++i)if(monitors[i].device==device){select(i);break;}
        }
    }
    void measureHardwareDrag(HWND control) {
        RECT client{};GetClientRect(control,&client);
        // Never mutate the trackbar just to measure its endpoints. Native
        // thumb rectangles can be stale when the default WM_PAINT is bypassed.
        const auto bounds=nightlight::ddcTrackBounds(static_cast<int>(client.right),px(10));
        hardwareDragLeft_=bounds.left;hardwareDragRight_=bounds.right;
    }
    void moveHardwareDrag(HWND control,int x,bool force=false) {
        const int position=nightlight::sliderPositionFromX(x,hardwareDragLeft_,hardwareDragRight_,0,10000);
        if (!force && SendMessageW(control,TBM_GETPOS,0,0)==position) return;
        SendMessageW(control,TBM_SETPOS,FALSE,position);
        // WM_HSCROLL invalidates the entire custom slider once.
        SendMessageW(window_,WM_HSCROLL,TB_THUMBTRACK,reinterpret_cast<LPARAM>(control));
    }
    void endHardwareDrag(bool notify=true) {
        HWND control=hardwareDrag_; hardwareDrag_=nullptr;
        if (!control) return;
        if (GetCapture()==control) ReleaseCapture();
        const auto found=interactions_.find(control);
        if (found!=interactions_.end()) animate(found->second.press,0,160);
        if (notify && !shuttingDown_) SendMessageW(window_,WM_HSCROLL,TB_ENDTRACK,reinterpret_cast<LPARAM>(control));
    }
    void animate(nightlight::Motion& motion,double target,unsigned duration=140) {
        const auto now=uiTime();
        if (!animations_ || !windowPresented()) motion.snap(target);
        else motion.to(target,now,duration,true);
        if (motion.active(now)) startAnimationTimer();
    }
    static LRESULT CALLBACK interactionProc(HWND control,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR data) {
        auto* app=reinterpret_cast<NativeApp*>(data);
        auto& state=app->interactions_[control];
        const auto tab=std::find(app->tabs_.begin(),app->tabs_.end(),control);
        if(tab!=app->tabs_.end()) {
            const size_t index=static_cast<size_t>(tab-app->tabs_.begin());
            if(msg==WM_SETCURSOR){SetCursor(LoadCursorW(nullptr,IDC_HAND));return TRUE;}
            if ((msg==WM_CAPTURECHANGED || msg==WM_CANCELMODE ||
                 msg==WM_NCDESTROY) && app->armedTabSwitch_==control)
                app->armedTabSwitch_=nullptr;
            const RECT switchArea=app->screenTabSwitchRect(control);
            const POINT cursor{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
            if ((msg==WM_LBUTTONDOWN || msg==WM_LBUTTONDBLCLK) &&
                PtInRect(&switchArea,cursor)) {
                // The switch is interactive without selecting or dragging
                // its monitor and without triggering double-click rename.
                app->finishScreenDrag();
                app->armedTabSwitch_=control;
                SetFocus(control);
                SetCapture(control);
                app->animate(state.press,1,90);
                return 0;
            }
            if (msg==WM_LBUTTONUP && app->armedTabSwitch_==control) {
                const POINT cursor{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
                RECT target=app->screenTabSwitchRect(control);
                const bool inside=PtInRect(&target,cursor)!=FALSE;
                app->armedTabSwitch_=nullptr;
                if (GetCapture()==control) ReleaseCapture();
                app->animate(state.press,0,160);
                if (inside) app->toggleMonitor(index);
                return 0;
            }
            if (msg==WM_LBUTTONDBLCLK) {
                app->finishScreenDrag();
                app->startInlineRename(index);return 0;
            }
            if(msg==WM_LBUTTONDOWN) {
                POINT point{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
                MapWindowPoints(control,app->window_,&point,1);
                app->beginScreenDrag(index,point);return 0;
            }
        }
        if (app->hardwareRow(control)) {
            // Native trackbars draw the thumb directly on wheel input, outside
            // our buffered WM_PAINT. Own the input as well as the painting.
            if(msg==WM_MOUSEWHEEL) {
                if(IsWindowEnabled(control)) {
                    const int steps=nightlight::accumulateTrayWheel(state.wheelRemainder,GET_WHEEL_DELTA_WPARAM(wp));
                    const int old=static_cast<int>(SendMessageW(control,TBM_GETPOS,0,0));
                    const int next=nightlight::hardwareWheelPosition(old,steps);
                    if(next!=old) {
                        SendMessageW(control,TBM_SETPOS,FALSE,next);
                        SendMessageW(app->window_,WM_HSCROLL,TB_THUMBPOSITION,reinterpret_cast<LPARAM>(control));
                    }
                }
                return 0;
            }
            if ((msg==WM_LBUTTONDOWN || msg==WM_LBUTTONDBLCLK) && IsWindowEnabled(control)) {
                app->commitDrag(); app->hardwareDrag_=control;
                SetFocus(control); SetCapture(control); app->measureHardwareDrag(control);
                app->animate(state.press,1,90); app->moveHardwareDrag(control,GET_X_LPARAM(lp),true);
                return 0;
            }
            if (msg==WM_MOUSEMOVE && app->hardwareDrag_==control && GetCapture()==control) {
                app->moveHardwareDrag(control,GET_X_LPARAM(lp)); return 0;
            }
            if (msg==WM_LBUTTONUP && app->hardwareDrag_==control) {
                app->moveHardwareDrag(control,GET_X_LPARAM(lp)); app->endHardwareDrag(); return 0;
            }
            if ((msg==WM_CAPTURECHANGED || msg==WM_CANCELMODE || msg==WM_NCDESTROY || (msg==WM_ENABLE && !wp)) && app->hardwareDrag_==control)
                app->endHardwareDrag(msg!=WM_NCDESTROY);
            if (msg==WM_SIZE && app->hardwareDrag_==control) {
                const auto result=DefSubclassProc(control,msg,wp,lp); app->measureHardwareDrag(control); return result;
            }
        }
        // Owner-drawn buttons and trackbars paint their entire background in
        // one buffered pass. Native background erasure would expose a blank
        // frame before WM_DRAWITEM / NM_CUSTOMDRAW supplies the content.
        if (msg==WM_ERASEBKGND) return 1;
        if (msg==WM_PAINT && app->composedTransition_) {
            PAINTSTRUCT paint{}; BeginPaint(control,&paint); EndPaint(control,&paint); return 0;
        }
        if (msg==WM_PAINT && app->hardwareRow(control)) {
            // Always paint the entire slider ourselves. DefSubclassProc
            // allows the native TRACKBAR_CLASS to draw its own intermediate
            // thumb/rail during startup and EnableWindow transitions,
            // producing single-frame flashes in either Windows theme.
            PAINTSTRUCT paint{};
            HDC dc=BeginPaint(control,&paint);
            if (dc) {
                NMCUSTOMDRAW draw{};
                draw.hdr.hwndFrom=control;
                draw.dwDrawStage=CDDS_PREPAINT;
                draw.hdc=dc;
                app->drawHardwareSlider(draw);
            }
            EndPaint(control,&paint);
            return 0;
        }
        if (msg==WM_PRINTCLIENT && app->hardwareRow(control)) {
            NMCUSTOMDRAW draw{};
            draw.hdr.hwndFrom=control;
            draw.dwDrawStage=CDDS_PREPAINT;
            draw.hdc=reinterpret_cast<HDC>(wp);
            if (draw.hdc) app->drawHardwareSlider(draw);
            return 0;
        }
        if (msg==WM_MOUSEMOVE) {
            if(!state.trackingMouseLeave) {
                TRACKMOUSEEVENT tracking{sizeof(tracking),TME_LEAVE,control,0};
                state.trackingMouseLeave=TrackMouseEvent(&tracking)!=FALSE;
            }
            app->animate(state.hover,1);
        } else if (msg==WM_MOUSELEAVE) {state.trackingMouseLeave=false;app->animate(state.hover,0);}
        else if (msg==WM_LBUTTONDOWN || (msg==WM_KEYDOWN && isEnterOrSpace(wp))) app->animate(state.press,1,90);
        else if (msg==WM_LBUTTONUP || msg==WM_CAPTURECHANGED || msg==WM_KILLFOCUS ||
            (msg==WM_KEYUP && isEnterOrSpace(wp))) app->animate(state.press,0,160);
        if (msg==WM_NCDESTROY) {
            app->reorderPositions_.erase(control);
            app->controlRegions_.erase(control);
            app->interactions_.erase(control); RemoveWindowSubclass(control,interactionProc,id);
        }
        return DefSubclassProc(control,msg,wp,lp);
    }
    static LRESULT CALLBACK editFieldProc(HWND control,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR data) {
        auto* app=reinterpret_cast<NativeApp*>(data);
        if(msg==WM_KEYDOWN && (wp==VK_RETURN || wp==VK_ESCAPE)) {
            app->finishInlineRename(wp==VK_RETURN);return 0;
        }
        if(msg==WM_CHAR && (wp==L'\r' || wp==L'\n'))return 0;
        if(msg==WM_PASTE && OpenClipboard(control)) {
            HANDLE contents=GetClipboardData(CF_UNICODETEXT);
            if(contents) {
                const wchar_t* pasted=static_cast<const wchar_t*>(GlobalLock(contents));
                if(pasted) {
                    // Single-line paste behaviour despite ES_MULTILINE.
                    std::wstring line=pasted;
                    const auto end=line.find_first_of(L"\r\n");
                    if(end!=std::wstring::npos)line.resize(end);
                    GlobalUnlock(contents);
                    CloseClipboard();
                    SendMessageW(control,EM_REPLACESEL,TRUE,
                        reinterpret_cast<LPARAM>(line.c_str()));
                    return 0;
                }
            }
            CloseClipboard();
        }
        if(msg==WM_NCDESTROY) {
            app->controlRegions_.erase(control);
            RemoveWindowSubclass(control,editFieldProc,id);
        }
        return DefSubclassProc(control,msg,wp,lp);
    }
    void watchInteraction(HWND control) {
        if (control) { interactions_.try_emplace(control); SetWindowSubclass(control,interactionProc,1,reinterpret_cast<DWORD_PTR>(this)); }
    }
    void tickAnimations() {
        // Only internal control motions are timer-driven; DWM handles the
        // main window transitions without an application animation timer.
        if (windowPresented() && animations_) DwmFlush();
        const auto now=uiTime();
        bool active=false;
        const bool reflow=hardwareReveal_.active(now) || reorderInProgress_;
        if (reflow || reflowAnimating_) layout();
        reflowAnimating_=reflow;
        if(reorderInProgress_ && !reorderMotionActive(now))reorderInProgress_=false;
        const bool parentMoving=temperaturePosition_.active(now) || temperatureEngagement_.active(now) || refreshTurn_.active(now) || reflow;
        if (parentMoving || parentAnimating_) repaint();
        parentAnimating_=parentMoving;
        if(refreshTurn_.active(now) && btnRefresh_)InvalidateRect(btnRefresh_,nullptr,FALSE);
        active=active || parentMoving;
        for (auto& item:interactions_) {
            auto& state=item.second;
            const bool moving=state.hover.active(now) || state.press.active(now) || state.position.active(now);
            if (moving || state.repainting) InvalidateRect(item.first,nullptr,FALSE);
            state.repainting=moving;
            active=active || moving;
        }
        if (windowPresented()) {
            // Present child controls and the resized frame together. Letting
            // WM_PAINT wait until after a resize exposes the previous content
            // bitmap at the new frame size for one compositor frame.
            RedrawWindow(window_,nullptr,nullptr,RDW_UPDATENOW|RDW_ALLCHILDREN|RDW_NOERASE);
            GdiFlush();
        }
        if (!active || !windowPresented()) stopAnimationTimer();
    }
    int px(int value) const { return MulDiv(value, dpi_, 96); }
    bool hasMonitor() const { return selected_ < model_.monitors().size(); }
    const Monitor* selectedMonitor() const {
        return hasMonitor() ? &model_.monitors()[selected_] : nullptr;
    }
    void repaint() {
        if (window_ && windowPresented()) InvalidateRect(window_, nullptr, FALSE);
    }
    void updateFonts() {
        controlRegions_.clear();
        textWidths_.clear();
        glyphPaths_.clear();
        for (HFONT font : fonts_) if (font) DeleteObject(font);
        fonts_.clear();
        auto create = [&](int size, int weight) {
            HFONT hfont = CreateFontW(-px(size), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, nightlight::uiFontFace(language(),weight>=FW_SEMIBOLD));
            fonts_.push_back(hfont);
            return hfont;
        };
        font_ = create(14, FW_NORMAL);
        smallFont_ = create(12, FW_NORMAL);
        boldFont_ = create(14, FW_SEMIBOLD);
        // Segoe UI Semibold, 14pt-equivalent logical size, same DPI and weight
        // across Screens, Color temperature and DDC/CI Controls.
        sectionTitleFont_ = boldFont_;
        headlineFont_ = create(20, FW_NORMAL);
        tabDesiredWidths_.clear();
        const HWND controls[] = {btnRefresh_,btnScreenOff_,btnGamma_,btnSettings_,btnLink_,editName_};
        for (HWND control : controls) {
            if (control) SendMessageW(control, WM_SETFONT,
                reinterpret_cast<WPARAM>(font_), TRUE);
        }
        for (auto& row:hardwareRows_) {
            SendMessageW(row.nameButton,WM_SETFONT,reinterpret_cast<WPARAM>(font_),TRUE);
            for (HWND slider:{row.brightness,row.contrast})
                SendMessageW(slider,WM_SETFONT,reinterpret_cast<WPARAM>(font_),TRUE);
        }
        for (HWND tab : tabs_) SendMessageW(tab, WM_SETFONT,
            reinterpret_cast<WPARAM>(font_), TRUE);
    }
    HWND createButton(int id, const wchar_t* text) {
        HWND control=CreateWindowExW(0,L"BUTTON",text,
            WS_CHILD|WS_VISIBLE|WS_TABSTOP|WS_CLIPSIBLINGS|BS_OWNERDRAW,0,0,1,1,window_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),instance_,nullptr);
        watchInteraction(control);
        return control;
    }
    void createTooltips() {
        if(gammaTooltip_ && IsWindow(gammaTooltip_)) DestroyWindow(gammaTooltip_);
        gammaTooltip_=nullptr;
        gammaTooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
            WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
            CW_USEDEFAULT, CW_USEDEFAULT, window_, nullptr, instance_, nullptr);
        TOOLINFOW gammaTool{sizeof(gammaTool)};
        gammaTool.uFlags=TTF_IDISHWND | TTF_SUBCLASS;
        gammaTool.hwnd=window_; gammaTool.uId=reinterpret_cast<UINT_PTR>(btnGamma_);
        gammaTool.lpszText=const_cast<wchar_t*>(nightlight::translate(language(),L"Extended gamma range"));
        SendMessageW(gammaTooltip_,TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&gammaTool));
        TOOLINFOW screenTool{sizeof(screenTool)};
        screenTool.uFlags=TTF_IDISHWND|TTF_SUBCLASS;
        screenTool.hwnd=window_;
        screenTool.uId=reinterpret_cast<UINT_PTR>(btnScreenOff_);
        screenTool.lpszText=const_cast<wchar_t*>(nightlight::translate(language(),L"Turn off screens"));
        SendMessageW(gammaTooltip_,TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&screenTool));
        TOOLINFOW refreshTool{sizeof(refreshTool)};
        refreshTool.uFlags=TTF_IDISHWND|TTF_SUBCLASS;
        refreshTool.hwnd=window_;refreshTool.uId=reinterpret_cast<UINT_PTR>(btnRefresh_);
        refreshTool.lpszText=const_cast<wchar_t*>(nightlight::translate(language(),L"Detect currently attached displays"));
        SendMessageW(gammaTooltip_,TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&refreshTool));
        SendMessageW(gammaTooltip_,TTM_SETMAXTIPWIDTH,0,px(430));
    }
    void initControls() {
        dpi_ = GetDpiForWindow(window_);
        updateMotionPreference();
        ddc_.setWindow(taskbarOwner_);
        btnRefresh_=createButton(ID_REFRESH,L"");
        btnLink_=createButton(ID_LINK_DISPLAYS,L"");
        btnScreenOff_=createButton(ID_SCREEN_OFF,L"");
        btnGamma_ = createButton(ID_GAMMA, L"");
        btnSettings_=createButton(ID_SETTINGS,L"");
        ShowWindow(btnGamma_, gammaUnlocked_ ? SW_HIDE : SW_SHOW);
        createTooltips();
        editName_ = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_TABSTOP | WS_CLIPSIBLINGS | ES_LEFT | ES_MULTILINE | ES_AUTOHSCROLL,
            0,0,1,1, window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_RENAME_EDIT)),
            instance_, nullptr);
        SendMessageW(editName_, EM_LIMITTEXT, 64, 0);
        SendMessageW(editName_,EM_SETMARGINS,EC_LEFTMARGIN|EC_RIGHTMARGIN,MAKELPARAM(0,0));
        SetWindowSubclass(editName_,editFieldProc,1,reinterpret_cast<DWORD_PTR>(this));
        refreshTabs();
        updateFonts();
        updateLanguage();
        updateTheme();
        layout();
        // Saved per-monitor targets are authoritative at launch. Hardware
        // discovery and writes will run after stable physical enumeration.
        ensureHardwareRows();
        displayPowerNotification_=RegisterPowerSettingNotification(taskbarOwner_,&displayStateGuid,DEVICE_NOTIFY_WINDOW_HANDLE);
        sessionNotifyRegistered_=WTSRegisterSessionNotification(taskbarOwner_,NOTIFY_FOR_THIS_SESSION)!=FALSE;
        auto registerDisplayInterface=[this](const GUID& guid) {
            DEV_BROADCAST_DEVICEINTERFACE_W filter{};
            filter.dbcc_size=sizeof(filter);
            filter.dbcc_devicetype=DBT_DEVTYP_DEVICEINTERFACE;
            filter.dbcc_classguid=guid;
            return RegisterDeviceNotificationW(taskbarOwner_,&filter,DEVICE_NOTIFY_WINDOW_HANDLE);
        };
        monitorNotify_=registerDisplayInterface(monitorInterfaceGuid);
        displayArrivalNotify_=registerDisplayInterface(displayArrivalGuid);
        taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
        trayReady_ = addTray();
        syncTrayWheel();
        // Explorer can still be starting when a logon task launches this app.
        // TaskbarCreated is not sufficient if NIM_ADD failed the first time.
        if (!trayReady_) SetTimer(taskbarOwner_,TIMER_TRAY_RETRY,1000,nullptr);
        model_.setStatusWindow(taskbarOwner_);
        model_.collectGammaResults();
        // Permit native DWM transitions while respecting OS animation settings.
        const BOOL forceDisableTransitions=FALSE;
        DwmSetWindowAttribute(window_,DWMWA_TRANSITIONS_FORCEDISABLED,
            &forceDisableTransitions,sizeof(forceDisableTransitions));
        // Run on every launch, not just after a Windows power notification.
        // This is essential when the logon task starts before DDC/CI is ready.
        restoreDdcAfterWake_=true;
        scheduleDisplayRecovery();
        syncInactiveDimming();
        updateTrayTooltip();
        // Native window controls render immediately; no WebView runtime.
    }
    void updateTheme() {
        // Refresh only on startup, explicit menu changes or Windows theme
        // notifications, not on each slider/painting frame.
        systemDark_=nightlight::systemAppsUseDarkTheme();
        systemTrayDark_=nightlight::systemTaskbarUsesDarkTheme();
        refreshTrayIcon();
        updateTrayTooltip();
        const bool dark=nightlight::effectiveDarkTheme(model_.preferences().theme,systemDark_);
        applyNightLightFrame(window_,palette(),dark,highContrast_);
        if(dimSettings_ && dimSettings_->hwnd()) dimSettings_->refreshTheme();
        if(updateWindow_ && updateWindow_->hwnd())updateWindow_->refreshTheme();
        if(settingsWindow_ && settingsWindow_->hwnd())settingsWindow_->refreshTheme();
        // Repaint the native non-client caption as well as app contents;
        // the standard title bar must retain the matching text colour.
        RedrawWindow(window_,nullptr,nullptr,RDW_INVALIDATE|RDW_FRAME);
        repaint();
        for (HWND h : tabs_) InvalidateRect(h, nullptr,FALSE);
        const HWND buttons[] = {btnRefresh_,btnScreenOff_,btnGamma_,btnSettings_,btnLink_};
        for (HWND b : buttons) if (b) InvalidateRect(b, nullptr,FALSE);
        for (const auto& row:hardwareRows_) { InvalidateRect(row.nameButton,nullptr,FALSE); InvalidateRect(row.brightness,nullptr,FALSE); InvalidateRect(row.contrast,nullptr,FALSE); }
    }
    void updateLanguage() {
        for (size_t i=0;i<hardwareRows_.size();++i) {
            const auto& row=hardwareRows_[i];
            const auto suffix=L" · "+model_.monitors()[i].displayName();
            SetWindowTextW(row.brightness,(tr(L"Brightness",L"Brilho")+suffix).c_str());
            SetWindowTextW(row.contrast,(tr(L"Contrast",L"Contraste")+suffix).c_str());
        }
        const auto refreshText=nightlight::translate(language(),L"Detect currently attached displays");
        SetWindowTextW(btnRefresh_,refreshText);
        SetWindowTextW(btnLink_,tr(L"Link displays",L"Associar ecrãs").c_str());
        TOOLINFOW refreshTool{sizeof(refreshTool)};
        refreshTool.uFlags=TTF_IDISHWND|TTF_SUBCLASS;
        refreshTool.hwnd=window_;refreshTool.uId=reinterpret_cast<UINT_PTR>(btnRefresh_);
        refreshTool.lpszText=const_cast<wchar_t*>(refreshText);
        if(gammaTooltip_)SendMessageW(gammaTooltip_,TTM_UPDATETIPTEXTW,0,reinterpret_cast<LPARAM>(&refreshTool));
        SetWindowTextW(btnSettings_,tr(L"Settings...",L"Definições...").c_str());
        screenOffHelp_=tr(
            L"Turn off screens (mouse and keyboard ignored for 3 seconds)",
            L"Desligar ecrãs (rato e teclado ignorados durante 3 segundos)");
        SetWindowTextW(btnScreenOff_,screenOffHelp_.c_str());
        TOOLINFOW screenTool{sizeof(screenTool)};
        screenTool.hwnd=window_;
        screenTool.uId=reinterpret_cast<UINT_PTR>(btnScreenOff_);
        screenTool.lpszText=screenOffHelp_.data();
        SendMessageW(gammaTooltip_,TTM_UPDATETIPTEXTW,0,
            reinterpret_cast<LPARAM>(&screenTool));
        gammaHelp_ = tr(
            L"Requests administrator permission to set HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ICM: GdiICMGammaRange = 256. Applies system-wide; restart Windows afterwards. Enables stronger independent monitor warmth without overlays.",
            L"Pede autorização de administrador para definir HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ICM: GdiICMGammaRange = 256. Aplica-se ao sistema; reinicie o Windows. Permite cores mais quentes por ecrã sem sobreposições.");
        TOOLINFOW gammaTool{sizeof(gammaTool)};
        gammaTool.hwnd=window_; gammaTool.uId=reinterpret_cast<UINT_PTR>(btnGamma_);
        gammaTool.lpszText=gammaHelp_.data();
        SendMessageW(gammaTooltip_,TTM_UPDATETIPTEXTW,0,reinterpret_cast<LPARAM>(&gammaTool));
        SetWindowTextW(btnGamma_, tr(L"Unlock warmer colors…", L"Desbloquear cores quentes…").c_str());
        updateTrayTooltip();
        // Localized labels can need more room, especially the Portuguese tray mode.
        layout();
        repaint();
    }
    void refreshTabs() {
        finishInlineRename(true);finishScreenDrag();
        for (HWND tab : tabs_) DestroyWindow(tab);
        tabs_.clear();
        armedTabSwitch_=nullptr;
        tabDesiredWidths_.clear(); // Refresh measured text if Windows renames a display.
        if (selected_ >= model_.monitors().size()) selected_ = 0;
        for (size_t index = 0; index < model_.monitors().size(); ++index) {
            HWND tab = createButton(ID_MONITOR_BASE + static_cast<int>(index), L"");
            tabs_.push_back(tab);
            if (font_) SendMessageW(tab, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
        }
        ensureHardwareRows();
        layout();notifySettingsDisplays();
    }
    void startInlineRename(size_t index) {
        if(index>=model_.monitors().size())return;
        finishInlineRename(true);
        finishReordering();
        selected_=index;editingDevice_=model_.monitors()[index].device;editingName_=true;
        SetWindowTextW(editName_,model_.monitors()[index].displayName().c_str());
        layout();
        SetWindowPos(editName_,HWND_TOP,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
        RedrawWindow(editName_,nullptr,nullptr,RDW_INVALIDATE|RDW_UPDATENOW|RDW_NOERASE);
        SetFocus(editName_);
        SendMessageW(editName_,EM_SETSEL,0,-1);
        InvalidateRect(tabs_[index],nullptr,FALSE);
    }
    void finishInlineRename(bool save) {
        if(!editingName_)return;
        const auto device=editingDevice_;editingName_=false;editingDevice_.clear();
        wchar_t value[70]{};GetWindowTextW(editName_,value,70);
        ShowWindow(editName_,SW_HIDE);
        if(save)for(size_t i=0;i<model_.monitors().size();++i)if(model_.monitors()[i].device==device) {
            const std::wstring alias=value==model_.monitors()[i].windowsName?L"":value;
            model_.renameMonitor(i,alias);
            tabDesiredWidths_.erase(device); // Re-measure the label after editing.
            if(i<hardwareRows_.size()) {
                const auto suffix=L" · "+model_.monitors()[i].displayName();
                SetWindowTextW(hardwareRows_[i].brightness,(tr(L"Brightness",L"Brilho")+suffix).c_str());
                SetWindowTextW(hardwareRows_[i].contrast,(tr(L"Contrast",L"Contraste")+suffix).c_str());
            }
            break;
        }
        layout();repaint();
        for(HWND tab:tabs_)InvalidateRect(tab,nullptr,FALSE);
        if(save)notifySettingsDisplays();
    }
    void select(size_t index) {
        if (index >= model_.monitors().size()) return;
        commitDrag();
        selected_ = index;
        if(linked())syncHardware();
        finishInlineRename(true);
        repaint();
        for (HWND tab : tabs_) InvalidateRect(tab, nullptr,FALSE);
        for (const auto& row:hardwareRows_) InvalidateRect(row.nameButton,nullptr,FALSE);
        if(settingsWindow_)settingsWindow_->repaintDisplays();
    }
    void syncGammaButton() {
        const bool unlocked = nightlight::gammaRangeUnlocked();
        if (unlocked == gammaUnlocked_) return;
        gammaUnlocked_ = unlocked;
        ShowWindow(btnGamma_, unlocked ? SW_HIDE : SW_SHOW);
        layout();
    }
    int textWidth(const std::wstring& text, HFONT font=nullptr) const {
        const HFONT effective=font?font:(font_?font_:static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT)));
        auto& cache=textWidths_[effective];
        if(const auto found=cache.find(text);found!=cache.end()) return found->second;
        HDC dc=GetDC(window_);
        if(!dc) return 0;
        HGDIOBJ old=SelectObject(dc,effective);
        SIZE size{};
        const BOOL ok=GetTextExtentPoint32W(dc,text.c_str(),static_cast<int>(text.size()),&size);
        SelectObject(dc,old); ReleaseDC(window_,dc);
        // Keep the cache small even when a slider produces thousands of
        // different numeric labels or a user repeatedly renames monitors.
        if(ok && old && old!=HGDI_ERROR) {
            if(cache.size()>=128) cache.clear();
            cache.emplace(text,static_cast<int>(size.cx));
        }
        return size.cx;
    }
    int selectorWidth(HWND control) const {
        wchar_t label[256]{}; GetWindowTextW(control,label,256);
        return textWidth(label)+px(46);
    }
    nightlight::WindowContentMinimum minimumContentForWidth(int clientWidth) const {
        std::vector<int> tabWidths;
        tabWidths.reserve(model_.monitors().size());
        for (const auto& monitor:model_.monitors())
            tabWidths.push_back(std::max(px(108),
                textWidth(monitor.displayName(),boldFont_)+px(88)));
        // The exit animation still draws hardware while it is collapsing.
        if(model_.monitors().size()>1){tabWidths.push_back(linkWidth());nightlight::fitLinkedDisplayChips(tabWidths,std::max(1,clientWidth-2*(px(nightlight::kCardOuterMarginDip)+px(nightlight::kCardInnerInsetDip))),px(108),px(6));}
        const auto now=uiTime();
        const bool hardwareShown=ddcVisible_ ||
            (hardwareReveal_.active(now) && hardwareReveal_.value(now)>0);
        return nightlight::calculateWindowContentMinimum(
            static_cast<int>(dpi_),clientWidth,tabWidths,
            visibleHardwareRows(),gammaUnlocked_,hardwareShown);
    }
    SIZE frameThickness() const {
        RECT frame{};
        const DWORD style=window_?static_cast<DWORD>(GetWindowLongPtrW(window_,GWL_STYLE)):
            (WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN);
        const DWORD exstyle=window_?static_cast<DWORD>(GetWindowLongPtrW(window_,GWL_EXSTYLE)):0;
        AdjustWindowRectExForDpi(&frame,style,FALSE,exstyle,dpi_);
        return SIZE{frame.right-frame.left,frame.bottom-frame.top};
    }
    SIZE requiredWindowSizeForWidth(int outerWidth) const {
        const SIZE frame=frameThickness();
        const auto needed=minimumContentForWidth(std::max(1,outerWidth-static_cast<int>(frame.cx)));
        return SIZE{needed.clientWidth+frame.cx,needed.clientHeight+frame.cy+px(66)};
    }
    bool ensureWindowFitsContents() {
        if (!window_ || IsIconic(window_) || IsZoomed(window_)) return false;
        RECT rect{};
        if (!GetWindowRect(window_,&rect)) return false;
        const int originalWidth=rect.right-rect.left;
        const int originalHeight=rect.bottom-rect.top;
        const SIZE needed=requiredWindowSizeForWidth(originalWidth);
        const int newWidth=std::max(originalWidth,static_cast<int>(needed.cx));
        // The minimum height depends on the eventual width because screen
        // tabs can wrap to additional rows.
        const SIZE finalNeeded=requiredWindowSizeForWidth(newWidth);
        const int newHeight=std::max(originalHeight,static_cast<int>(finalNeeded.cy));
        if (newWidth==originalWidth && newHeight==originalHeight) return false;
        int x=rect.left,y=rect.top;
        MONITORINFO screen{sizeof(screen)};
        if (GetMonitorInfoW(MonitorFromRect(&rect,MONITOR_DEFAULTTONEAREST),&screen)) {
            const RECT& work=screen.rcWork;
            x=std::clamp(x,static_cast<int>(work.left),
                std::max(static_cast<int>(work.left),static_cast<int>(work.right)-newWidth));
            y=std::clamp(y,static_cast<int>(work.top),
                std::max(static_cast<int>(work.top),static_cast<int>(work.bottom)-newHeight));
        }
        SetWindowPos(window_,nullptr,x,y,newWidth,newHeight,
            SWP_NOZORDER|SWP_NOACTIVATE|SWP_NOCOPYBITS);
        return true;
    }
    void setControlRegion(HWND control,const std::optional<RECT>& desired) {
        const auto found=controlRegions_.find(control);
        if(found!=controlRegions_.end()) {
            const auto& previous=found->second;
            if(previous.has_value()==desired.has_value() &&
               (!desired || EqualRect(&*previous,&*desired))) return;
        }
        HRGN region=desired?CreateRectRgn(desired->left,desired->top,desired->right,desired->bottom):nullptr;
        if(desired && !region) return;
        if(SetWindowRgn(control,region,FALSE)) controlRegions_[control]=desired;
        else if(region) DeleteObject(region);
    }
    void layout() {
        if (!window_ || layingOut_ || IsIconic(window_)) return;
        if (!layoutDepth_) layoutTime_=uiTime();
        struct LayoutScope { unsigned& depth; ~LayoutScope() { --depth; } } scope{layoutDepth_};
        ++layoutDepth_;
        layingOut_=true;
        RECT client{}; GetClientRect(window_,&client);
        width_=std::max(1L,client.right); height_=std::max(1L,client.bottom);
        struct Placement { HWND control; int x,y,w,h; };
        std::vector<Placement> placements;
        placements.reserve(tabs_.size()+hardwareRows_.size()*3+4);
        auto place=[&](HWND control,int x,int y,int w,int h,BOOL) {
            if(!control)return;
            if(!hardwareRow(control) && !hardwareNameButton(control)) {
                auto& motion=reorderPositions_[control];
                motion.x.to(x,layoutTime_,nightlight::kDisplayReorderMs,reorderInProgress_ && animations_ && windowPresented());
                motion.y.to(y,layoutTime_,nightlight::kDisplayReorderMs,reorderInProgress_ && animations_ && windowPresented());
                x=static_cast<int>(std::round(motion.x.value(layoutTime_)));
                y=static_cast<int>(std::round(motion.y.value(layoutTime_)));
            }
            placements.push_back({control,x,y,std::max(1,w),std::max(1,h)});
        };
        const double hardwareProgress=hardwareReveal_.value(layoutTime_);
        composedTransition_=windowPresented() && (hardwareReveal_.active(layoutTime_) || reorderInProgress_);
        const int margin=px(nightlight::kCardOuterMarginDip);
        const int inset=px(nightlight::kCardInnerInsetDip);
        panelTop_=px(nightlight::kCardsTopMarginDip);
        const int innerLeft=margin+inset,innerRight=width_-margin-inset;
        const int tabH=px(32),tabGap=px(6);
        const int tabsRight=innerRight;
        const int settingsWidth=std::min(px(118),std::max(px(1),width_-2*margin));
        place(btnSettings_,width_-margin-settingsWidth,height_-px(66),settingsWidth,px(28),TRUE);
        // Both glyph-only actions share the card header and its baseline.
        const int refreshX=width_-margin-px(4)-px(32);
        place(btnRefresh_,refreshX,panelTop_+px(4),px(32),tabH,TRUE);
        place(btnScreenOff_,refreshX-px(nightlight::kScreenOffButtonSizeDip),
            panelTop_+px(4),px(nightlight::kScreenOffButtonSizeDip),tabH,TRUE);
        const int tabStart=innerLeft;
        int tabX=tabStart,tabY=panelTop_+px(40),rows=1;
        std::vector<int> chipWidths;chipWidths.reserve(tabs_.size()+1);
        for(const auto& m:model_.monitors()){
            auto stored=tabDesiredWidths_.find(m.device);
            if(stored==tabDesiredWidths_.end())stored=tabDesiredWidths_.emplace(
                m.device,std::max(px(108),textWidth(m.displayName(),boldFont_)+px(88))).first;
            chipWidths.push_back(stored->second);
        }
        if(tabs_.size()>1){chipWidths.push_back(linkWidth());nightlight::fitLinkedDisplayChips(chipWidths,std::max(1,tabsRight-tabStart),px(108),tabGap);}
        for (size_t i=0;i<tabs_.size();++i) {
            const auto& m=model_.monitors()[i];
            // On very narrow windows, ellipsize the name rather than
            // enlarging the entire window beyond the user's chosen width.
            const int tabW=std::min(chipWidths[i],std::max(px(1),tabsRight-tabStart));
            if (tabX>tabStart && tabX+tabW>tabsRight) { tabX=tabStart; tabY+=px(38); ++rows; }
            place(tabs_[i],tabX,tabY,tabW,tabH,TRUE);
            if(editingName_ && m.device==editingDevice_) {
                // Rename occupies only the text zone: monitor icon and
                // individual toggle stay visible and usable.
                place(editName_,tabX+px(32),tabY+px(3),
                    std::max(px(24),tabW-px(86)),tabH-px(6),TRUE);
            }
            tabX+=tabW+tabGap;
        }
        if(tabs_.size()>1){
            const int w=std::min(chipWidths.back(),std::max(px(1),tabsRight-tabStart));
            if(tabX>tabStart && tabX+w>tabsRight){tabX=tabStart;tabY+=px(38);++rows;}
            place(btnLink_,tabX,tabY,w,tabH,TRUE);
            if(!(GetWindowLongPtrW(btnLink_,GWL_STYLE)&WS_VISIBLE))ShowWindow(btnLink_,SW_SHOWNA);
        }else if(GetWindowLongPtrW(btnLink_,GWL_STYLE)&WS_VISIBLE)ShowWindow(btnLink_,SW_HIDE);
        const bool screenOffEnabled=!tabs_.empty();
        if((IsWindowEnabled(btnScreenOff_)!=FALSE)!=screenOffEnabled)
            EnableWindow(btnScreenOff_,screenOffEnabled);
        panelHeight_=px(46+rows*38);
        secondPanelTop_=panelTop_+panelHeight_+px(nightlight::kCardsGapDip);
        const bool narrowTemperature=width_<px(350);
        const int temperatureShift=narrowTemperature?
            px(nightlight::kTemperatureNarrowExtraDip):0;
        temperatureHeight_=px(gammaUnlocked_?
            nightlight::kTemperatureUnlockedHeightDip:
            nightlight::kTemperatureLockedHeightDip)+temperatureShift;
        const int gammaWidth=std::min(px(220),std::max(px(1),innerRight-innerLeft));
        place(btnGamma_,innerRight-gammaWidth,
            secondPanelTop_+px(nightlight::kTemperatureGammaTopDip)+temperatureShift,
            gammaWidth,px(29),TRUE);
        // No fixed maximum: the temperature gradient extends or contracts
        // with the window, keeping the same 40-DIP side inset.
        const int sliderW=nightlight::temperatureSliderWidth(static_cast<int>(dpi_),width_);
        const int sliderLeft=(width_-sliderW)/2;
        slider_={sliderLeft,
            secondPanelTop_+px(nightlight::kTemperatureSliderTopDip)+temperatureShift,
            sliderLeft+sliderW,
            secondPanelTop_+px(nightlight::kTemperatureSliderTopDip+4)+temperatureShift};
        hardwareTop_=secondPanelTop_+temperatureHeight_+px(nightlight::kCardsGapDip);
        hardwareHeight_=px(hardwareRows_.empty()?72:
            nightlight::kDdcSectionBaseDip+
                nightlight::kDdcRowStepDip*static_cast<int>(visibleHardwareRows()));
        const int percentTextWidth=std::max(px(1),textWidth(L"100 %",smallFont_));
        const int hardwareSliderWidth=nightlight::ddcSliderWidth(
            static_cast<int>(dpi_),width_,percentTextWidth);
        for (size_t i=0;i<hardwareRows_.size();++i) {
            auto& row=hardwareRows_[i];
            if(i>=visibleHardwareRows()){for(HWND h:{row.nameButton,row.brightness,row.contrast})if(GetWindowLongPtrW(h,GWL_STYLE)&WS_VISIBLE)ShowWindow(h,SW_HIDE);continue;}
            row.topMotion.to(hardwareTop_+px(nightlight::kDdcFirstRowTopDip+
                nightlight::kDdcRowStepDip*static_cast<int>(i)),
                layoutTime_,180,
                reorderInProgress_ && animations_ && windowPresented());
            row.top=static_cast<int>(std::round(row.topMotion.value(layoutTime_)));
            const auto name=linked()?tr(L"All monitors",L"Todos os ecrãs"):model_.monitors()[i].displayName();
            const int nameWidth=std::max(px(44),std::min({
                // Icon begins 10px from the left; leave the same 10px
                // after the measured name on the right (32px icon/text
                // offset + 10px trailing margin = 42px total).
                textWidth(name,boldFont_)+px(42),px(279),innerRight-innerLeft}));
            place(row.nameButton,innerLeft,row.top,nameWidth,tabH,TRUE);
            // One full-width pair of sliders per monitor, beneath its name.
            const int sliderLeft=innerLeft+px(nightlight::kDdcSliderLeftInsetDip);
            // The native trackbar reserves its own thumb inset. Extend the
            // HWND close enough to the percentage to remove the large gap,
            // while leaving room for a full 100 % reading.
            place(row.brightness,sliderLeft,row.top+px(36),hardwareSliderWidth,px(28),TRUE);
            place(row.contrast,sliderLeft,row.top+px(66),hardwareSliderWidth,px(28),TRUE);
        }
        hardwareVisibleHeight_=static_cast<int>(std::round(hardwareHeight_*hardwareProgress));
        contentHeight_=secondPanelTop_+temperatureHeight_+margin+
            static_cast<int>(std::round(
                (hardwareHeight_+px(nightlight::kCardsGapDip))*hardwareProgress));
        // Never scroll the window: grow only when a content change increases
        // its required minimum size. Do not automatically shrink it again.
        if (!initializingWindow_ && ensureWindowFitsContents()) {
            layingOut_=false; layout(); return;
        }
        // Do not let MoveWindow copy old pixels while its siblings still occupy
        // their previous coordinates. All children move before any can repaint.
        const UINT flags=SWP_NOZORDER|SWP_NOACTIVATE|SWP_NOCOPYBITS|SWP_NOREDRAW;
        auto visibility=[&](HWND control) -> UINT {
            if (control==btnGamma_) return gammaUnlocked_?SWP_HIDEWINDOW:SWP_SHOWWINDOW;
            if(control==editName_)return editingName_?SWP_SHOWWINDOW:SWP_HIDEWINDOW;
            if (hardwareRow(control) || hardwareNameButton(control)) return hardwareProgress>0?SWP_SHOWWINDOW:SWP_HIDEWINDOW;
            return 0;
        };
        HDWP batch=BeginDeferWindowPos(static_cast<int>(placements.size()));
        for (const auto& placement:placements) {
            if (!batch) break;
            batch=DeferWindowPos(batch,placement.control,nullptr,placement.x,placement.y,placement.w,placement.h,flags|visibility(placement.control));
        }
        const bool placed=batch && EndDeferWindowPos(batch);
        if (!placed) for (const auto& placement:placements)
            SetWindowPos(placement.control,nullptr,placement.x,placement.y,placement.w,placement.h,flags|visibility(placement.control));
        if (editingName_) {
            // EM_SETRECT works on multiline EDIT controls; constrain ours to
            // a single left-aligned line at the font's vertical centre.
            RECT bounds{}; GetClientRect(editName_,&bounds);
            TEXTMETRICW metrics{};
            if (HDC dc=GetDC(editName_)) {
                HGDIOBJ old=SelectObject(dc,font_);
                GetTextMetricsW(dc,&metrics);
                SelectObject(dc,old);
                ReleaseDC(editName_,dc);
            }
            const int lineH=metrics.tmHeight>0?metrics.tmHeight:px(17);
            const int lineTop=std::max(0,(static_cast<int>(bounds.bottom)-lineH)/2);
            const RECT textRect{0,lineTop,
                std::max(px(1),static_cast<int>(bounds.right)),
                std::min(static_cast<int>(bounds.bottom),lineTop+lineH)};
            SendMessageW(editName_,EM_SETRECT,0,reinterpret_cast<LPARAM>(&textRect));
        }
        // Clip native child controls to the sliding panel. No control can draw
        // into a neighboring card while its section is still being revealed.
        for (const auto& placement:placements) {
            RECT clip{}; bool clipped=false;
            if (hardwareRow(placement.control) || hardwareNameButton(placement.control)) {
                clip={0,hardwareTop_,width_,hardwareTop_+hardwareVisibleHeight_}; clipped=hardwareProgress<1;
            }
            if (placement.control==editName_ && editingName_) {
                setControlRegion(placement.control,std::nullopt);
            } else if (composedTransition_ && placement.control!=editName_) {
                setControlRegion(placement.control,RECT{0,0,0,0});
            } else if (clipped) {
                RECT local{std::clamp(static_cast<int>(clip.left)-placement.x,0,placement.w),std::clamp(static_cast<int>(clip.top)-placement.y,0,placement.h),
                    std::clamp(static_cast<int>(clip.right)-placement.x,0,placement.w),std::clamp(static_cast<int>(clip.bottom)-placement.y,0,placement.h)};
                local.right=std::max(local.left,local.right);
                local.bottom=std::max(local.top,local.bottom);
                setControlRegion(placement.control,local);
            } else setControlRegion(placement.control,std::nullopt);
        }
        layingOut_=false;
        RedrawWindow(window_,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN|RDW_FRAME|RDW_NOERASE);
    }
    void drawTextAt(HDC dc, const std::wstring& value, RECT rect,
                    HFONT font, COLORREF foreground, UINT format = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
        const auto old = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, foreground);
        DrawTextW(dc, value.c_str(), -1, &rect, format | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, old);
    }
    void drawSectionIcon(HDC dc,int kind,int x,int y,COLORREF color) {
        Gdiplus::Graphics g(dc); nightlight::configureIconGraphics(g);
        g.TranslateTransform(static_cast<float>(x),static_cast<float>(y));
        const float scale=static_cast<float>(dpi_)/96; g.ScaleTransform(scale,scale);
        Gdiplus::Pen pen(drawingColor(color),1.3f);
        pen.SetStartCap(Gdiplus::LineCapRound); pen.SetEndCap(Gdiplus::LineCapRound);
        if (kind==0) {
            g.DrawRectangle(&pen,1.0f,2.0f,14.0f,10.0f);
            g.DrawLine(&pen,8.0f,12.0f,8.0f,15.0f); g.DrawLine(&pen,5.0f,15.0f,11.0f,15.0f);
        } else if (kind==1) {
            g.DrawEllipse(&pen,5.0f,5.0f,6.0f,6.0f);
            for (int i=0;i<8;++i) {
                const double angle=i*3.141592653589793/4;
                g.DrawLine(&pen,static_cast<float>(8+6*std::cos(angle)),static_cast<float>(8+6*std::sin(angle)),
                    static_cast<float>(8+8*std::cos(angle)),static_cast<float>(8+8*std::sin(angle)));
            }
        } else {
            g.DrawLine(&pen,1.0f,5.0f,15.0f,5.0f); g.DrawLine(&pen,1.0f,12.0f,15.0f,12.0f);
            Gdiplus::SolidBrush brush(drawingColor(palette().card));
            g.FillEllipse(&brush,4.0f,2.5f,5.0f,5.0f); g.DrawEllipse(&pen,4.0f,2.5f,5.0f,5.0f);
            g.FillEllipse(&brush,9.0f,9.5f,5.0f,5.0f); g.DrawEllipse(&pen,9.0f,9.5f,5.0f,5.0f);
        }
    }
    void drawSliderThumb(HDC dc,float cx,float cy,double hover,double pressed,bool enabled) {
        paintNightLightThumb(dc,cx,cy,hover,pressed,enabled,palette(),dpi_,
            nightlight::effectiveDarkTheme(model_.preferences().theme,systemDark_),highContrast_);
    }
    void drawSlider(HDC dc) {
        const bool enabled = temperatureEnabled();
        const Palette p=palette();
        const COLORREF stops[] = {
            RGB(237,103,76), RGB(248,167,99), RGB(255,224,161),
            RGB(220,235,245), RGB(239,243,246)
        };
        const int span=std::max(1,static_cast<int>(slider_.right-slider_.left));
        Gdiplus::Graphics graphics(dc);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        const float x=static_cast<float>(slider_.left),y=static_cast<float>(slider_.top);
        const float w=static_cast<float>(span),h=static_cast<float>(slider_.bottom-slider_.top);
        Gdiplus::GraphicsPath path;
        path.AddArc(x,y,h,h,180,90); path.AddArc(x+w-h,y,h,h,270,90);
        path.AddArc(x+w-h,y,h,h,0,90); path.AddArc(x,y,h,h,90,90); path.CloseFigure();
        if (highContrast_) {
            Gdiplus::SolidBrush brush(drawingColor(p.accent)); graphics.FillPath(&brush,&path);
        } else {
            Gdiplus::Color gradient[5]; const float positions[]{0,0.25f,0.5f,0.75f,1};
            for (int i=0;i<5;++i) gradient[i]=drawingColor(enabled?stops[i]:mix(stops[i],p.card,0.55));
            Gdiplus::LinearGradientBrush brush(Gdiplus::PointF(x,y),Gdiplus::PointF(x+w,y),gradient[0],gradient[4]);
            brush.SetInterpolationColors(gradient,positions,5); graphics.FillPath(&brush,&path);
        }
        const int current=temperatureValue();
        if (dragging_) temperaturePosition_.snap(current);
        else animate(temperaturePosition_,current,160);
        animate(temperatureEngagement_,dragging_?1.0:(temperatureHover_?0.35:0.0),120);
        const auto now=uiTime();
        const int cx=nightlight::temperatureSliderXFromKelvin(
            static_cast<int>(std::lround(temperaturePosition_.value(now))),
            slider_.left,slider_.right);
        const int cy=(slider_.top+slider_.bottom)/2;
        const double engagement=temperatureEngagement_.value(now);
        drawSliderThumb(dc,static_cast<float>(cx),static_cast<float>(cy),temperatureHover_?engagement:0,
            dragging_?engagement:0,enabled);
    }
    void drawTransitionControls(HDC dc) {
        // Native HWND regions are temporarily empty, preserving focus/state
        // while every visual is painted into the same parent frame bitmap.
        for (HWND child=GetWindow(window_,GW_CHILD);child;child=GetWindow(child,GW_HWNDNEXT)) {
            if (!(GetWindowLongPtrW(child,GWL_STYLE)&WS_VISIBLE)) continue;
            RECT rect{}; GetWindowRect(child,&rect);
            MapWindowPoints(nullptr,window_,reinterpret_cast<POINT*>(&rect),2);
            const int saved=SaveDC(dc);
            SetViewportOrgEx(dc,rect.left,rect.top,nullptr);
            IntersectClipRect(dc,0,0,rect.right-rect.left,rect.bottom-rect.top);
            if (hardwareRow(child)) {
                IntersectClipRect(dc,0,hardwareTop_-rect.top,rect.right-rect.left,
                    hardwareTop_+hardwareVisibleHeight_-rect.top);
                NMCUSTOMDRAW draw{}; draw.hdr.hwndFrom=child; draw.dwDrawStage=CDDS_PREPAINT; draw.hdc=dc;
                drawHardwareSlider(draw);
            } else if (child==editName_) {
                SendMessageW(child,WM_PRINTCLIENT,reinterpret_cast<WPARAM>(dc),PRF_CLIENT);
            } else {
                DRAWITEMSTRUCT draw{}; draw.CtlType=ODT_BUTTON;draw.CtlID=GetDlgCtrlID(child);draw.hwndItem=child;draw.hDC=dc;
                GetClientRect(child,&draw.rcItem);
                const LRESULT state=SendMessageW(child,BM_GETSTATE,0,0);
                if (state&BST_PUSHED) draw.itemState|=ODS_SELECTED;
                if (GetFocus()==child) draw.itemState|=ODS_FOCUS;
                if (!IsWindowEnabled(child)) draw.itemState|=ODS_DISABLED;
                if (SendMessageW(child,WM_QUERYUISTATE,0,0)&UISF_HIDEFOCUS) draw.itemState|=ODS_NOFOCUSRECT;
                drawButton(draw);
            }
            RestoreDC(dc,saved);
        }
    }
    void paintClient(HDC hdc,RECT client) {
        if (client.right<=0 || client.bottom<=0) return;
        HDC mem=pageSurface_.ensure(hdc,client.right,client.bottom);
        if (!mem) return;
        const Palette p=palette();
        fill(mem,client,p.page);
        SetViewportOrgEx(mem,0,0,nullptr);
        const int cardMargin=px(nightlight::kCardOuterMarginDip);
        const RECT card1{cardMargin,panelTop_,client.right-cardMargin,panelTop_+panelHeight_};
        rounded(mem,card1,px(2*nightlight::kCardCornerRadiusDip),p.card,p.border);
        const RECT card2{cardMargin,secondPanelTop_,client.right-cardMargin,secondPanelTop_+temperatureHeight_};
        rounded(mem,card2,px(2*nightlight::kCardCornerRadiusDip),p.card,p.border);
        const int innerLeft=cardMargin+px(nightlight::kCardInnerInsetDip);
        const int innerRight=client.right-innerLeft;
        drawSectionIcon(mem,0,innerLeft,panelTop_+px(11),p.subtle);
        RECT screensTitle{innerLeft+px(24),panelTop_+px(8),
            std::max(innerLeft+px(24),static_cast<int>(client.right)-cardMargin-
                px(8+32+nightlight::kScreenOffButtonSizeDip)),panelTop_+px(30)};
        drawTextAt(mem,tr(L"Displays",L"Ecrãs"),screensTitle,sectionTitleFont_,p.text);
        drawSectionIcon(mem,1,innerLeft,secondPanelTop_+px(11),p.subtle);
        const bool narrowTemperature=width_<px(350);
        const int temperatureShift=narrowTemperature?
            px(nightlight::kTemperatureNarrowExtraDip):0;
        const int current=temperatureValue();
        const std::wstring temperatureText=formatNumber(current)+L" K";
        // Both headings occupy the same 24-DIP baseline on normal widths.
        // On narrow windows the Kelvin value uses the next line to avoid
        // colliding with the section title.
        const int valueReserve=std::max(px(88),textWidth(temperatureText,headlineFont_)+px(8));
        RECT label{innerLeft+px(24),secondPanelTop_+px(8),
            narrowTemperature?innerRight:innerRight-valueReserve,
            secondPanelTop_+px(32)};
        drawTextAt(mem,tr(L"Color temperature",L"Temperatura de cor"),
            label,sectionTitleFont_,p.text);
        // Use exactly the same right edge as the temperature slider:
        // the final K stays vertically aligned with the 6500 K endpoint.
        const int valueTop=secondPanelTop_+
            (narrowTemperature?px(32):px(8));
        RECT valueRect=nightlight::temperatureValueRect(slider_,
            valueReserve,valueTop,px(24));
        drawTextAt(mem,temperatureText,valueRect,headlineFont_,p.accent,
            DT_RIGHT|DT_VCENTER|DT_SINGLELINE);
        drawSlider(mem);
        const int footerY=secondPanelTop_+
            px(nightlight::kTemperatureScaleTopDip)+temperatureShift;
        // Use the slider's actual horizontal endpoints instead of card
        // padding, so the first and last scale labels stay precisely aligned
        // as the user changes the window width.
        const auto scaleLabels=nightlight::temperatureScaleLabelRects(
            slider_,footerY,px(18));
        drawTextAt(mem,L"1000 K",scaleLabels.low,smallFont_,p.muted,
            DT_LEFT|DT_VCENTER|DT_SINGLELINE);
        drawTextAt(mem,L"6500 K",scaleLabels.high,smallFont_,p.muted,
            DT_RIGHT|DT_VCENTER|DT_SINGLELINE);

        if (hardwareVisibleHeight_>0) {
            const int saved=SaveDC(mem);
            IntersectClipRect(mem,0,hardwareTop_,width_,hardwareTop_+hardwareVisibleHeight_);
            drawHardware(mem); RestoreDC(mem,saved);
        }
        if (composedTransition_) drawTransitionControls(mem);
        // Borderless footer painted on the page background: no divider.
        // The minimum window height reserves a 30-DIP strip for this label.
        RECT statusRect{px(12),std::max(0L,client.bottom-px(30)),
            std::max(static_cast<LONG>(px(12)),client.right-px(12)),client.bottom};
        const std::wstring version=std::wstring(L"v")+nightlight::kAppVersionWide;
        const int versionWidth=textWidth(version,smallFont_)+px(4);
        RECT backendRect=statusRect;
        backendRect.right=std::max(backendRect.left,statusRect.right-versionWidth-px(10));
        if (const auto* mon=selectedMonitor()) {
            const auto engine=mon->nvidiaTargetColor?nightlight::translate(language(),L"NV target"):mon->hardwareColor?L"DDC/CI":nightlight::translate(language(),L"GDI gamma");
            std::wstring state=engine;
            COLORREF indicator=p.muted;
            const bool dark=nightlight::effectiveDarkTheme(model_.preferences().theme,systemDark_);
            if (mon->gammaStatus<0) {
                state+=tr(L" · Checking",L" · A verificar");
            } else if (mon->gammaStatus==0) {
                state+=tr(L" · Failed",L" · Falhou");
                indicator=dark?RGB(255,142,142):RGB(160,35,35);
            } else if (!mon->enabled || (mon->nvidiaTargetColor && mon->kelvin>=6500)) {
                state+=tr(L" · Inactive",L" · Inativo");
            } else if (mon->nvidiaTargetColor) {
                state+=tr(L" · Accepted",L" · Aceite");
            } else {
                state+=tr(L" · Applied",L" · Aplicado");
            }
            if(highContrast_) indicator=p.text;
            if(backendRect.right>backendRect.left)
                drawTextAt(mem,state,backendRect,smallFont_,indicator,
                    DT_LEFT|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX);
        }
        statusRect.left=std::max(statusRect.left,statusRect.right-versionWidth);
        drawTextAt(mem,version,statusRect,smallFont_,p.muted,
            DT_RIGHT|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX);
        SetViewportOrgEx(mem,0,0,nullptr);
        BitBlt(hdc,0,0,client.right,client.bottom,mem,0,0,SRCCOPY);
    }
    void paint() {
        PAINTSTRUCT ps{};
        HDC dc=BeginPaint(window_,&ps);
        if(!IsIconic(window_)) {
            RECT client{}; GetClientRect(window_,&client);
            paintClient(dc,client);
        }
        EndPaint(window_,&ps);
    }
    bool hardwareNameButton(HWND control) const {
        for (const auto& row:hardwareRows_) if (row.nameButton==control) return true;
        return false;
    }
    HardwareRow* hardwareRow(HWND slider) {
        for (auto& row:hardwareRows_) if (row.brightness==slider || row.contrast==slider) return &row;
        return nullptr;
    }
    void ensureHardwareRows() {
        const auto& monitors=model_.monitors();
        bool same=hardwareRows_.size()==monitors.size();
        for (size_t i=0;same && i<monitors.size();++i)
            same=hardwareRows_[i].device==monitors[i].device &&
                hardwareRows_[i].physicalKey==nightlight::monitorProfileKey(monitors[i]);
        if (same) return;
        for (auto& row:hardwareRows_) { DestroyWindow(row.nameButton); DestroyWindow(row.brightness); DestroyWindow(row.contrast); }
        hardwareRows_.clear();
        for (size_t i=0;i<monitors.size();++i) {
            HardwareRow row;
            row.device=monitors[i].device;
            row.physicalKey=nightlight::monitorProfileKey(monitors[i]);
            row.nameButton=createButton(ID_DDC_MONITOR_BASE+static_cast<int>(i),L"");
            if (font_) SendMessageW(row.nameButton,WM_SETFONT,reinterpret_cast<WPARAM>(font_),TRUE);
            auto create=[&](int offset,const std::wstring& name) {
                HWND slider=CreateWindowExW(0,TRACKBAR_CLASSW,name.c_str(),WS_CHILD|WS_TABSTOP|TBS_HORZ|TBS_NOTICKS,
                    0,0,1,1,window_,reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_DDC_SLIDER_BASE+i*2+offset)),instance_,nullptr);
                // Fine pointer positions keep the thumb moving at pixel precision;
                // monitor commands are still rounded to integer percentages.
                SendMessageW(slider,TBM_SETRANGE,TRUE,MAKELPARAM(0,10000));
                SendMessageW(slider,TBM_SETLINESIZE,0,100);
                SendMessageW(slider,TBM_SETPAGESIZE,0,1000);
                SendMessageW(slider,TBM_SETPOS,FALSE,model_.hardwarePercent(row.device,offset==1)*100);
                SendMessageW(slider,WM_SETFONT,reinterpret_cast<WPARAM>(font_),TRUE);
                // A custom WM_PAINT subclass replaces the native themed
                // trackbar paint entirely; its input/range logic remains.
                watchInteraction(slider); EnableWindow(slider,FALSE);
                return slider;
            };
            row.brightness=create(0,tr(L"Brightness",L"Brilho")+L" · "+monitors[i].displayName());
            row.contrast=create(1,tr(L"Contrast",L"Contraste")+L" · "+monitors[i].displayName());
            ddc_.seed(row.device,model_.hardwarePercent(row.device,false),model_.hardwarePercent(row.device,true),
                model_.hasHardwarePercent(row.device,false),model_.hasHardwarePercent(row.device,true));
            hardwareRows_.push_back(row);
        }
    }
    void refreshHardware() {
        if(!displayAwake_ || (displayRecoveryActive_ && recoveryPass_==0)) return;
        hardwareDiscovered_=true;
        ensureHardwareRows();
        for (const auto& row:hardwareRows_) ddc_.refresh(row.device);
        syncHardware();
    }
    void syncStartupColorTimer() {
        const bool needed=model_.startupColorActive();
        if(needed && !startupColorTimer_) {
            startupColorTimer_=SetTimer(taskbarOwner_,TIMER_STARTUP_COLOR,100,nullptr)!=0;
            if(!startupColorTimer_) model_.advanceStartupColorTransition(true);
        } else if(!needed && startupColorTimer_) {
            KillTimer(taskbarOwner_,TIMER_STARTUP_COLOR);startupColorTimer_=false;
        }
    }
    void syncColorWatchdog() {
        const bool needed=displayAwake_ && !displayRecoveryActive_ && model_.needsColorWatchdog();
        if(needed==colorWatchdogRunning_) return;
        if(needed) colorWatchdogRunning_=SetTimer(taskbarOwner_,TIMER_VERIFY_COLOR,3000,nullptr)!=0;
        else { KillTimer(taskbarOwner_,TIMER_VERIFY_COLOR); colorWatchdogRunning_=false; }
    }
    void syncHardwarePoll() {
        const bool needed=ddcVisible_ && displayAwake_ && !displayRecoveryActive_ &&
            windowPresented() && !IsIconic(window_);
        if(needed==hardwarePollRunning_) return;
        if(needed) hardwarePollRunning_=SetTimer(taskbarOwner_,TIMER_READ_DDC,nightlight::kDdcReadbackIntervalMs,nullptr)!=0;
        else { KillTimer(taskbarOwner_,TIMER_READ_DDC); hardwarePollRunning_=false; }
    }
    void pollHardware() {
        // Real DDC/CI and WMI readings, not saved profile values, set the
        // displayed brightness/contrast. Keep all slow monitor I/O off the
        // UI thread, and do not query sleeping or hidden displays.
        if (!ddcVisible_ || !displayAwake_ || displayRecoveryActive_ ||
            screenOffGuard_.guarding() ||
            !windowPresented() || IsIconic(window_)) return;
        const HWND captured=GetCapture();
        for (const auto& row:hardwareRows_) {
            if (captured==row.brightness || captured==row.contrast) continue;
            ddc_.poll(row.device);
        }
    }
    static std::wstring displayDevice(HMONITOR monitor) {
        MONITORINFOEXW info{};
        info.cbSize=sizeof(info);
        return monitor && GetMonitorInfoW(monitor,&info)?std::wstring(info.szDevice):L"";
    }
    static BOOL CALLBACK collectDimDisplay(HMONITOR handle,HDC,LPRECT,LPARAM data) {
        auto& displays=*reinterpret_cast<std::vector<DimDisplay>*>(data);
        MONITORINFOEXW info{}; info.cbSize=sizeof(info);
        if(GetMonitorInfoW(handle,&info)) {
            DimDisplay entry;
            entry.monitor.device=info.szDevice;
            entry.monitor.windowsName=info.szDevice;
            entry.monitor.primary=(info.dwFlags&MONITORINFOF_PRIMARY)!=0;
            entry.bounds=info.rcMonitor;
            displays.push_back(std::move(entry));
        }
        return TRUE;
    }
    void refreshDimDisplays(bool force=false) {
        const auto now=GetTickCount64();
        if(!force && !dimTopologyDirty_ && lastDimTopology_ && now-lastDimTopology_<5000) return;
        lastDimTopology_=now;
        std::vector<DimDisplay> live;live.reserve(dimDisplays_.size());
        if(!EnumDisplayMonitors(nullptr,nullptr,collectDimDisplay,reinterpret_cast<LPARAM>(&live))) return;
        std::sort(live.begin(),live.end(),[](const DimDisplay& a,const DimDisplay& b){
            return a.monitor.device<b.monitor.device;
        });
        bool geometryChanged=live.size()!=dimDisplays_.size();
        if(!geometryChanged) for(size_t i=0;i<live.size();++i)
            if(live[i].monitor.device!=dimDisplays_[i].monitor.device ||
               !EqualRect(&live[i].bounds,&dimDisplays_[i].bounds)) {geometryChanged=true;break;}
        if(force || dimTopologyDirty_ || geometryChanged) {
            const auto physical=nightlight::queryPhysicalDisplayTargets();
            for(auto& entry:live) {
                auto& mon=entry.monitor;
                const auto found=physical.bySource.find(nightlight::normalizedDisplayId(mon.device));
                if(found!=physical.bySource.end() && found->second.size()==1) {
                    mon.physicalId=found->second.front().physicalId;
                    if(!found->second.front().friendlyName.empty())
                        mon.windowsName=found->second.front().friendlyName;
                }
                // During a temporary incomplete CCD snapshot, keep the
                // previous known identity only if the geometry is unchanged.
                if(mon.physicalId.empty() && !geometryChanged && !physical.complete) {
                    const auto previous=std::find_if(dimDisplays_.begin(),dimDisplays_.end(),
                        [&](const DimDisplay& old){return old.monitor.device==mon.device;});
                    if(previous!=dimDisplays_.end()) {
                        mon.physicalId=previous->monitor.physicalId;
                        mon.windowsName=previous->monitor.windowsName;
                    }
                }
            }
            dimTopologyDirty_=false;
        } else {
            for(size_t i=0;i<live.size();++i) live[i].monitor=dimDisplays_[i].monitor;
        }
        bool identityChanged=geometryChanged;
        for(auto& entry:live) {
            auto& mon=entry.monitor;
            const auto old=std::find_if(model_.monitors().begin(),model_.monitors().end(),
                [&](const Monitor& other){return nightlight::samePhysicalMonitor(other,mon);});
            if(old!=model_.monitors().end()) mon.alias=old->alias;
            entry.profileKey=nightlight::monitorProfileKey(mon);
        }
        if(!identityChanged) for(size_t i=0;i<live.size();++i)
            if(live[i].profileKey!=dimDisplays_[i].profileKey) {
                identityChanged=true;break;
            }
        if(identityChanged) {
            dimOverlays_.clear();
            lastDisplayActivity_.clear();
            dimResetAt_=now;
            haveDimInput_=false;
        }
        dimDisplays_=std::move(live);
    }
    void resetDimActivity(bool fade=false) {
        if(fade) dimOverlays_.fadeOutAll(); else dimOverlays_.clear();
        lastDisplayActivity_.clear();
        dimResetAt_=GetTickCount64();
        haveDimInput_=false;
        if(lastMediaRequest_) foregroundMedia_.clear();
        lastMediaWindow_=nullptr;lastMediaPid_=0;lastMediaRequest_=0;
    }
    void setKeyboardActivity(bool enable) {
        if(enable==keyboardActivityRegistered_) return;
        // Only activity notifications: no key payload is read or logged.
        RAWINPUTDEVICE device{0x01,0x06,static_cast<DWORD>(enable?RIDEV_INPUTSINK:RIDEV_REMOVE),
            enable?taskbarOwner_:nullptr};
        if(RegisterRawInputDevices(&device,1,sizeof(device))) keyboardActivityRegistered_=enable;
    }
    void syncInactiveDimming() {
        const auto& pref=model_.preferences();
        const bool selected=pref.dimInactive && (pref.dimAll || !pref.dimDisplays.empty());
        const bool needed=displayAwake_ && (selected || dimTestActive_);
        if(!selected && !dimTestActive_ && !dimOverlays_.empty()) dimOverlays_.fadeOutAll();
        setKeyboardActivity(needed && selected && !dimTestActive_);
        // The slow idle timer is independent of the short compositor fade
        // timer. Faster checks only while a shade actually exists.
        const UINT interval=dimOverlays_.empty()?250:50;
        if(needed && (!dimTimerRunning_ || dimTimerInterval_!=interval)) {
            if(SetTimer(taskbarOwner_,TIMER_INACTIVE_DIM,interval,nullptr)) {
                dimTimerRunning_=true;dimTimerInterval_=interval;
            }
        } else if(!needed && dimTimerRunning_) {
            KillTimer(taskbarOwner_,TIMER_INACTIVE_DIM);dimTimerRunning_=false;dimTimerInterval_=0;
        }
        if(!needed && lastMediaRequest_) {
            foregroundMedia_.clear();lastMediaWindow_=nullptr;lastMediaPid_=0;lastMediaRequest_=0;
        }
    }
    static bool dimsEntry(const Preferences& pref,const DimDisplay& entry) {
        // Profile keys are immutable between topology refreshes. Avoid
        // normalizing/allocating the same device path every 50/250 ms.
        return !entry.monitor.device.empty() && (pref.dimAll || pref.dimDisplays.count(entry.profileKey)!=0);
    }
    void noteDimActivity(const std::wstring& device,ULONGLONG at) {
        if(device.empty()) return;
        for(const auto& entry:dimDisplays_) {
            const auto& mon=entry.monitor;
            if(mon.device==device && dimsEntry(model_.preferences(),entry)) {
                auto& last=lastDisplayActivity_[entry.profileKey];
                last=std::max(last,at);
                dimOverlays_.remove(mon.device);
                return;
            }
        }
    }
    void keyboardDisplayActivity() {
        if(!model_.preferences().dimInactive || !displayAwake_ || dimTestActive_) return;
        LASTINPUTINFO input{sizeof(input)};
        if(GetLastInputInfo(&input)) lastDimKeyboardInput_=input.dwTime;
        HWND foreground=GetForegroundWindow();
        const auto device=displayDevice(foreground?MonitorFromWindow(foreground,MONITOR_DEFAULTTONULL):nullptr);
        noteDimActivity(device,GetTickCount64());
        dimOverlays_.cursorMask(false);
        syncInactiveDimming();
    }
    void tickInactiveDimming() {
        const auto& pref=model_.preferences();
        if(!displayAwake_ || screenOffGuard_.guarding()) {
            if(!lastDisplayActivity_.empty() || lastMediaRequest_ || !dimOverlays_.empty()) resetDimActivity();
            return;
        }
        const auto now=GetTickCount64();
        LASTINPUTINFO input{sizeof(input)};
        const bool inputKnown=GetLastInputInfo(&input)!=FALSE;
        const auto age=inputKnown?nightlight::sessionInputAge(GetTickCount(),input.dwTime):0;
        const ULONGLONG inputAt=now>=age?now-age:0;
        if(dimTestActive_) {
            // The test intentionally ignores activity for its three-second
            // duration, but a moving pointer remains visible and usable.
            dimOverlays_.cursorMask(inputKnown && age>=250);
            syncInactiveDimming();
            return;
        }
        if(!pref.dimInactive || (!pref.dimAll && pref.dimDisplays.empty())) {
            dimOverlays_.fadeOutAll();syncInactiveDimming();return;
        }
        refreshDimDisplays();
        POINT cursor{};
        if(!GetCursorPos(&cursor)) {resetDimActivity();return;}
        const auto hoverDevice=displayDevice(MonitorFromPoint(cursor,MONITOR_DEFAULTTONULL));
        HWND foreground=GetForegroundWindow();
        const auto foregroundDevice=displayDevice(foreground?
            MonitorFromWindow(foreground,MONITOR_DEFAULTTONULL):nullptr);
        // GetLastInputInfo is the documented session idle clock. Unlike
        // cursor presence it advances only when Windows receives input.
        // Attribute movement to both ends of a monitor crossing; keyboard
        // notifications are attributed to the foreground monitor. A
        // stationary click/scroll or unavailable raw input has a fallback.
        if(haveDimInput_) {
            const bool moved=cursor.x!=lastDimCursor_.x || cursor.y!=lastDimCursor_.y;
            const bool freshInput=inputKnown && input.dwTime!=lastDimInput_;
            if(moved) {
                noteDimActivity(hoverDevice,now);
                const auto previousDevice=displayDevice(MonitorFromPoint(lastDimCursor_,MONITOR_DEFAULTTONULL));
                if(previousDevice!=hoverDevice) noteDimActivity(previousDevice,now);
            } else if(freshInput) {
                const bool keyboard=keyboardActivityRegistered_ && input.dwTime==lastDimKeyboardInput_;
                if(!keyboard) {
                    noteDimActivity(hoverDevice,inputAt);
                    if(!keyboardActivityRegistered_) noteDimActivity(foregroundDevice,inputAt);
                }
            }
        }
        if(inputKnown) lastDimInput_=input.dwTime;
        lastDimCursor_=cursor;haveDimInput_=true;

        // A video can play on another display or behind the focused window.
        // Only poll media/PDH/screen-motion when at least one eligible display
        // is already shaded or within 10 seconds of dimming, avoiding DWM/GPU
        // overhead and micro-stutters during active use or gaming.
        const auto initial=std::max(dimResetAt_,inputKnown?inputAt:now);
        const ULONGLONG dimThresholdMs=static_cast<ULONGLONG>(nightlight::normalizeDimSeconds(pref.dimSeconds))*1000;
        const ULONGLONG precheckLeadMs=10000;
        bool needMediaCheck=!dimOverlays_.empty();
        if(!needMediaCheck) {
            for(const auto& entry:dimDisplays_) {
                if(!dimsEntry(pref,entry)) continue;
                const auto it=lastDisplayActivity_.find(entry.profileKey);
                const ULONGLONG lastAct=it!=lastDisplayActivity_.end()?it->second:initial;
                const ULONGLONG idleMs=now>=lastAct?now-lastAct:0;
                if(idleMs+precheckLeadMs>=dimThresholdMs) { needMediaCheck=true; break; }
            }
        }
        DWORD foregroundPid=0;
        if(foreground)GetWindowThreadProcessId(foreground,&foregroundPid);
        if(needMediaCheck) {
            if(!lastMediaRequest_ || lastMediaWindow_!=foreground || lastMediaPid_!=foregroundPid ||
                now-lastMediaRequest_>=2000) {
                foregroundMedia_.request(foreground,foregroundPid,dimOverlays_.shadedDisplays());
                lastMediaWindow_=foreground;lastMediaPid_=foregroundPid;lastMediaRequest_=now;
            }
        } else if(lastMediaRequest_) {
            foregroundMedia_.clear();
            lastMediaWindow_=nullptr;lastMediaPid_=0;lastMediaRequest_=0;
        }
        const auto media=needMediaCheck?foregroundMedia_.result():nightlight::ForegroundMediaResult{};
        const bool globalVideo=needMediaCheck && nightlight::confirmedForegroundMedia(media.videoPlaying,media.sampled,now);
        const bool foregroundPlaying=needMediaCheck && media.window==foreground && media.pid==foregroundPid &&
            nightlight::confirmedForegroundMedia(media.playing,media.sampled,now);
        const bool mediaFresh=needMediaCheck && nightlight::confirmedForegroundMedia(true,media.sampled,now);
        for(const auto& entry:dimDisplays_) {
            const auto& mon=entry.monitor;
            if(!dimsEntry(pref,entry)) {dimOverlays_.remove(mon.device);continue;}
            auto it=lastDisplayActivity_.try_emplace(entry.profileKey,initial).first;
            // IMPORTANT: a parked cursor is not activity. Actual session
            // input, attributed above, is the only input that renews this
            // clock. Keep existing global video behavior; native playback and
            // visible music also protect the display independently of focus.
            const bool visibleMedia=mediaFresh &&
                std::find(media.mediaDisplays.begin(),media.mediaDisplays.end(),mon.device)!=media.mediaDisplays.end();
            const bool playing=nightlight::mediaExemptsDisplay(globalVideo,foregroundPlaying,
                mon.device==foregroundDevice,visibleMedia);
            if(playing) it->second=now;
            if(playing || !nightlight::displayIdleLongEnough(now,it->second,pref.dimSeconds))
                dimOverlays_.remove(mon.device);
            else dimOverlays_.set(mon.device,pref.dimAmount);
        }
        dimOverlays_.foregroundChanged(foreground);
        // Hide only the cursor over a shaded output. Never change the
        // user's desktop cursor scheme or global ShowCursor counter.
        dimOverlays_.cursorMask(!inputKnown || age>=250);
        syncInactiveDimming();
    }
    void clearGlobalHotkeys() {
        if(taskbarOwner_)for(const auto& item:registeredHotkeys_)UnregisterHotKey(taskbarOwner_,item.first);
        registeredHotkeys_.clear();
    }
    static UINT hotkeyModifiers(int binding) {
        const int flags=(binding>>8)&255;
        return MOD_NOREPEAT|((flags&HOTKEYF_SHIFT)?MOD_SHIFT:0)|
            ((flags&HOTKEYF_CONTROL)?MOD_CONTROL:0)|((flags&HOTKEYF_ALT)?MOD_ALT:0);
    }
    bool registerGlobalHotkeys(const nightlight::HotkeyBindings& groups,bool strict) {
        clearGlobalHotkeys();
        if(!taskbarOwner_ || shuttingDown_)return false;
        int id=HOTKEY_ID_BASE;bool success=true;
        for(const auto& group:groups)for(int action=0;action<4;++action){
            const int binding=group.second[action];if(!binding)continue;
            if(id>=0xbfff || !nightlight::validHotkey(binding) ||
                !RegisterHotKey(taskbarOwner_,id,hotkeyModifiers(binding),static_cast<UINT>(binding&255))){
                success=false;
                if(strict){clearGlobalHotkeys();return false;}
                continue;
            }
            registeredHotkeys_[id++]={group.first,action};
        }
        return success;
    }
    void suspendGlobalHotkeys(bool suspended) {
        if(hotkeysSuspended_==suspended || shuttingDown_)return;
        hotkeysSuspended_=suspended;
        if(suspended)clearGlobalHotkeys();
        else registerGlobalHotkeys(model_.preferences().hotkeys,false);
    }
    bool applyGlobalHotkeys(const std::wstring& key,const std::array<int,4>& bindings,const std::array<int,4>& steps) {
        auto pref=model_.preferences();
        auto next=pref.hotkeys;
        for(int i=0;i<4;++i)if(!nightlight::validHotkeyStep(i,steps[i]))return false;
        if(pref.hotkeySteps.size()>=256 && !pref.hotkeySteps.count(key))return false;
        if(std::any_of(bindings.begin(),bindings.end(),[](int v){return v!=0;}))next[key]=bindings;
        else next.erase(key);
        if(next.size()>256)return false;
        std::set<std::pair<UINT,int>> used;
        for(const auto& group:next)for(const int binding:group.second)if(binding &&
            (!nightlight::validHotkey(binding) || !used.emplace(hotkeyModifiers(binding),binding&255).second))return false;
        if(!registerGlobalHotkeys(next,true)){
            registerGlobalHotkeys(pref.hotkeys,false);
            if(hotkeysSuspended_)clearGlobalHotkeys();
            return false;
        }
        pref.hotkeys=std::move(next);pref.hotkeySteps[key]=steps;model_.updatePreferences(pref);
        if(hotkeysSuspended_)clearGlobalHotkeys();
        return true;
    }
    void runGlobalHotkey(int id,LPARAM message) {
        if(shuttingDown_ || hotkeysSuspended_ || schedulePreviewActive_ || !hardwareInputReady())return;
        const auto it=registeredHotkeys_.find(id);if(it==registeredHotkeys_.end())return;
        const auto& key=it->second.first;const int action=it->second.second;
        const auto& groups=model_.preferences().hotkeys;
        const auto group=groups.find(key);if(group==groups.end())return;
        const int binding=group->second[action];
        const int step=nightlight::hotkeyStepsFor(model_.preferences().hotkeySteps,key)[action];
        // Ignore stale WM_HOTKEY messages queued before a settings change.
        if(HIWORD(message)!=(binding&255) || (LOWORD(message)&(MOD_ALT|MOD_CONTROL|MOD_SHIFT|MOD_WIN))!=(hotkeyModifiers(binding)&~MOD_NOREPEAT))return;
        if(linked()){
            if(action<2){if(auto current=sharedHardwareValue(false))applyHardwareAll(false,std::clamp(*current+(action==0?step:-step),0,100));else refreshHardware();syncHardware();}
            else if(temperatureEnabled()){applyTemperature(std::clamp(temperatureValue()+(action==2?step:-step),1000,6500),true,true);syncColorWatchdog();}
            repaint();return;
        }
        bool changed=false,brightnessChanged=false;
        for(size_t i=0;i<model_.monitors().size();++i){
            const auto& mon=model_.monitors()[i];
            if(!key.empty() && nightlight::monitorProfileKey(mon)!=key)continue;
            if(action<2){
                const auto state=ddc_.state(mon.device);
                if(state.loading)continue;
                if(!state.brightness.supported || !state.brightness.hasValue){ddc_.refresh(mon.device);continue;}
                const int next=std::clamp(state.brightness.percent+(action==0?step:-step),0,100);
                if(next!=state.brightness.percent && ddc_.set(mon.device,nightlight::DdcFeature::Brightness,next)){
                    model_.rememberHardwarePercent(mon.device,false,next);brightnessChanged=true;
                }
            }else if(mon.enabled){
                const int next=std::clamp(mon.kelvin+(action==2?step:-step),1000,6500);
                if(next!=mon.kelvin && model_.previewKelvin(i,next))changed=true;
            }
        }
        if(changed || brightnessChanged){
            // Batch settings writes for all displays; repeated presses coalesce.
            SetTimer(taskbarOwner_,TIMER_SAVE_DDC,400,nullptr);
            syncColorWatchdog();if(brightnessChanged)syncHardware();updateTrayTooltip();repaint();
        }
    }
    void previewScheduledTemperature(std::optional<int> kelvin) {
        if(!kelvin){
            if(!schedulePreviewActive_)return;
            schedulePreviewActive_=false;
            if(!shuttingDown_ && displayAwake_ && !displayRecoveryActive_){
                model_.applyAll(nightlight::GammaRefresh::Normal);
                if(model_.preferences().colorSchedule.enabled)tickColorSchedule();
                syncColorWatchdog();
            }
            return;
        }
        if(shuttingDown_ || !displayAwake_ || displayRecoveryActive_ || model_.startupColorActive() || screenOffGuard_.guarding())return;
        const auto now=GetTickCount64();
        if(schedulePreviewActive_ && (*kelvin==lastSchedulePreviewKelvin_ || now-lastSchedulePreviewTick_<100))return;
        schedulePreviewActive_=true;lastSchedulePreviewKelvin_=*kelvin;lastSchedulePreviewTick_=now;
        model_.previewScheduleColor(*kelvin);
    }
    void syncColorSchedule() {
        KillTimer(taskbarOwner_,TIMER_COLOR_SCHEDULE);
        lastScheduledTargets_.clear();lastScheduleSave_=0;solarDate_=0;solarClockMinute_=-1;
        if(model_.preferences().colorSchedule.enabled && !shuttingDown_)tickColorSchedule();
        else if(scheduleDirty_){model_.save();scheduleDirty_=false;}
    }
    void tickColorSchedule() {
        if(shuttingDown_ || !model_.preferences().colorSchedule.enabled){
            KillTimer(taskbarOwner_,TIMER_COLOR_SCHEDULE);return;
        }
        if(schedulePreviewActive_ || !hardwareInputReady() || model_.startupColorActive()){
            SetTimer(taskbarOwner_,TIMER_COLOR_SCHEDULE,1000,nullptr);return;
        }
        SYSTEMTIME local{};GetLocalTime(&local);
        const auto& schedule=model_.preferences().colorSchedule;
        const int date=local.wYear*10000+local.wMonth*100+local.wDay;
        if(!schedule.locationName.empty()){
            const int minute=local.wHour*60+local.wMinute;
            if(solarDate_!=date||solarClockMinute_!=minute){
                TIME_ZONE_INFORMATION tz{};const DWORD state=GetTimeZoneInformation(&tz);
                const int bias=tz.Bias+(state==TIME_ZONE_ID_DAYLIGHT?tz.DaylightBias:state==TIME_ZONE_ID_STANDARD?tz.StandardBias:0);
                if(solarDate_!=date||solarBias_!=bias){effectiveSolarSchedule_=schedule;nightlight::refreshSolarPoints(effectiveSolarSchedule_);solarDate_=date;solarBias_=bias;lastScheduledTargets_.clear();}
                solarClockMinute_=minute;
            }
        }
        const auto& activeSchedule=schedule.locationName.empty()?schedule:effectiveSolarSchedule_;
        const auto desired=nightlight::scheduledColor(activeSchedule,local.wHour*3600+local.wMinute*60+local.wSecond);
        bool changed=false;
        for(size_t i=0;i<model_.monitors().size();++i){
            const auto& mon=model_.monitors()[i];const auto key=nightlight::monitorProfileKey(mon);
            if(!mon.enabled){lastScheduledTargets_.erase(key);continue;}
            if(dragging_ && (linked() || i==selected_))continue;
            const auto previous=lastScheduledTargets_.find(key);
            // Do not fight manual adjustment during a stable schedule phase.
            if(previous!=lastScheduledTargets_.end() && previous->second==desired.kelvin)continue;
            lastScheduledTargets_[key]=desired.kelvin;
            if(mon.kelvin!=desired.kelvin && model_.previewKelvin(i,desired.kelvin))changed=true;
        }
        const auto now=GetTickCount64();
        scheduleDirty_=scheduleDirty_||changed;
        if(scheduleDirty_ && (!desired.transitioning || !lastScheduleSave_ || now-lastScheduleSave_>=60000)){
            if(model_.save()){scheduleDirty_=false;lastScheduleSave_=now;}
        }
        if(changed){syncColorWatchdog();updateTrayTooltip();repaint();}
        // No timer at all when disabled. During stable periods wake only at
        // the next local-clock minute (or the next phase boundary).
        const UINT interval=desired.transitioning?1000:static_cast<UINT>(std::max(1,60-static_cast<int>(local.wSecond))*1000);
        SetTimer(taskbarOwner_,TIMER_COLOR_SCHEDULE,interval,nullptr);
    }
    void notifySettingsDisplays() {
        if(settingsWindow_)settingsWindow_->displaysChanged();
    }
    bool settingsDisplayAction(int action,const std::wstring& key,const std::wstring& value) {
        if(shuttingDown_)return false;
        if(action==3){refreshConnectedDisplays();return true;}
        if(action==4){turnOffScreens();return true;}
        const auto findIndex=[&](const std::wstring& k){
            const auto& ms=model_.monitors();
            const auto it=std::find_if(ms.begin(),ms.end(),[&](const Monitor& m){return nightlight::monitorProfileKey(m)==k;});
            return static_cast<size_t>(it-ms.begin());
        };
        const size_t index=findIndex(key);
        if(index>=model_.monitors().size())return false;
        if(action==0){select(index);return true;}
        if(action==1){toggleMonitor(index);return true;}
        if(action==2){
            const size_t to=findIndex(value);
            if(to>=model_.monitors().size() || index==to)return false;
            const auto selected=hasMonitor()?nightlight::monitorProfileKey(*selectedMonitor()):L"";
            finishInlineRename(true);commitDrag();endHardwareDrag();finishScreenDrag();finishReordering();
            if(!model_.moveMonitor(index,to))return false;
            selected_=findIndex(selected);if(!hasMonitor())selected_=0;
            refreshTabs();model_.save();updateTrayTooltip();repaint();return true;
        }
        if(action==5){
            const auto alias=value==model_.monitors()[index].windowsName?L"":value;
            if(!model_.renameMonitor(index,alias))return false;
            tabDesiredWidths_.clear();updateLanguage();updateTrayTooltip();notifySettingsDisplays();return true;
        }
        return false;
    }
    void normalizeRegularFrames() {
        nightlight::normalizeFrameZOrder(window_);
        if(settingsWindow_)nightlight::normalizeFrameZOrder(settingsWindow_->hwnd());
        if(updateWindow_)nightlight::normalizeFrameZOrder(updateWindow_->hwnd());
        if(dimSettings_)nightlight::normalizeFrameZOrder(dimSettings_->hwnd());
    }
    void openSettings() {
        normalizeRegularFrames();
        if(settingsWindow_ && settingsWindow_->hwnd()){settingsWindow_->activate();syncFocusToTray();return;}
        settingsWindow_.reset();
        const HWND owner=settingsFrameOwner_.ensure(instance_);
        if(!owner)return;
        settingsWindow_=std::make_unique<NightLightSettingsDialog>(instance_,owner,
            [this]() -> const Preferences& {return model_.preferences();},
            [this]() -> const std::vector<Monitor>& {return model_.monitors();},
            [this](int kind,int value)->bool {
                if(kind==26){startUpdate();return true;}
                if(kind==27){if(value!=-1)toggleCapture();return captureActive_;}
                if(kind==28 || kind==29){auto p=model_.preferences();if(kind==28)p.trayWheelEnabled=value!=0;else p.trayWheelMode=std::clamp(value,0,2);model_.updatePreferences(p);wheelRemainder_=0;hideWheelPopup();syncTrayWheel();if(model_.preferences().trayWheelEnabled && model_.preferences().trayWheelMode!=0 && !hardwareDiscovered_)refreshHardware();if(kind==28 && value && !model_.preferences().trayWheelEnabled)MessageBoxW(settingsWindow_->hwnd(),tr(L"Could not enable tray mousewheel control.",L"Não foi possível ativar o controlo pela roda do rato.").c_str(),L"NightLight",MB_OK|MB_ICONWARNING);return kind==29 || !value || model_.preferences().trayWheelEnabled;}
                if(kind==25){suspendGlobalHotkeys(value!=0);return true;}
                if(kind==20){populateLanguage(value);return true;}
                if(kind==21){setTheme(value==1?L"light":value==2?L"dark":L"system");return true;}
                if(kind==22){auto p=model_.preferences();p.closeByClickingOutside=value!=0;model_.updatePreferences(p);syncFocusToTray();return true;}
                if(kind==23){
                    const HRESULT result=nightlight::setStartupTask(value!=0);
                    if(FAILED(result)){
                        MessageBoxW(settingsWindow_->hwnd(),tr(L"Could not change Windows startup.",L"Não foi possível alterar o arranque com o Windows.").c_str(),L"NightLight",MB_OK|MB_ICONWARNING);
                        return false;
                    }return true;
                }
                if(kind==24){if(ddcVisible_!=(value!=0))toggleHardware();return true;}
                return false;
            },
            [this](const std::wstring& key,int backend){
                for(size_t i=0;i<model_.monitors().size();++i)if(nightlight::monitorProfileKey(model_.monitors()[i])==key)
                    return setMonitorBackend(i,backend==1?nightlight::ColorBackend::MonitorHardware:
                        backend==2?nightlight::ColorBackend::NvidiaTargetGamma:nightlight::ColorBackend::GpuGamma);
                return false;
            },
            [this](const std::wstring& key,const std::array<int,4>& values,const std::array<int,4>& steps){return applyGlobalHotkeys(key,values,steps);},
            [this](nightlight::ColorSchedule schedule)->bool {
                if(!model_.updateColorSchedule(std::move(schedule)))return false;
                // Cancel the real timer immediately, even when a preview
                // is active. Clear the preview using the new enabled state.
                if(!model_.preferences().colorSchedule.enabled)
                    previewScheduledTemperature(std::nullopt);
                syncColorSchedule();
                return true;
            },
            [this](std::optional<int> kelvin){previewScheduledTemperature(kelvin);},
            [this]{openInactiveSettings();},
            []{bool enabled=false;return SUCCEEDED(nightlight::queryStartupTask(enabled)) && enabled;},
            [this]{return language();},[this]{return palette();},
            [this]{return nightlight::effectiveDarkTheme(model_.preferences().theme,systemDark_);},
            [this]{return highContrast_;},
            [this](int action,const std::wstring& key,const std::wstring& value){return settingsDisplayAction(action,key,value);},
            [this]{return hasMonitor()?nightlight::monitorProfileKey(*selectedMonitor()):std::wstring{};},
            [this]{return animations_;},model_.settingsWindowPosition(),
            [this](POINT p){if(model_.rememberSettingsWindowPosition(p.x,p.y))model_.save();});
        if(!settingsWindow_->open())settingsWindow_.reset();
        syncFocusToTray();
    }
    bool setMonitorBackend(size_t index,nightlight::ColorBackend backend) {
        if(index>=model_.monitors().size())return false;
        const auto monitorKey=nightlight::monitorProfileKey(model_.monitors()[index]);
        bool proceed=true;
        const bool hardware=backend==nightlight::ColorBackend::MonitorHardware;
        const bool target=backend==nightlight::ColorBackend::NvidiaTargetGamma;
        const HWND parent=settingsWindow_ && settingsWindow_->hwnd()?settingsWindow_->hwnd():window_;
                if(hardware && !model_.monitors()[index].hardwareColor)
                    proceed=MessageBoxW(parent,tr(
                        L"Use monitor RGB gain controls instead of GPU gamma? Requires DDC/CI and a compatible monitor. White cursor and all screen pixels will be warmed. Original gains are backed up beside NightLight.exe. Kelvin values are approximate.",
                        L"Usar os ganhos RGB do ecrã em vez da gama da GPU? Requer DDC/CI e um ecrã compatível. O cursor branco e todos os píxeis ficam mais quentes. Os ganhos originais são guardados junto ao NightLight.exe. Os valores Kelvin são aproximados.").c_str(),
                        L"NightLight",MB_YESNO|MB_ICONINFORMATION|MB_DEFBUTTON2)==IDYES;
                if(target && !model_.monitors()[index].nvidiaTargetColor)
                    proceed=MessageBoxW(parent,tr(
                        L"Experimental NVIDIA target gamma: reset NVIDIA Control Panel desktop colour settings to defaults BEFORE using this mode. Requires SDR with Advanced Color disabled. The API cannot read back the original target LUT; NightLight restores a neutral LUT, not your custom NVIDIA calibration. No browser or MPO settings are changed. Continue?",
                        L"Gama alvo NVIDIA experimental: restaure as predefinições de cor do ambiente de trabalho no Painel de Controlo NVIDIA ANTES de usar este modo. Requer SDR sem cor avançada. A API não permite ler a LUT original; o NightLight restaura uma LUT neutra, não a calibração personalizada. O navegador e o MPO não são alterados. Continuar?").c_str(),
                        L"NightLight",MB_YESNO|MB_ICONWARNING|MB_DEFBUTTON2)==IDYES;
        if(!proceed)return false;
        // A modal confirmation can pump display-change messages. Resolve
        // the physical monitor again before applying the choice.
        for(size_t i=0;i<model_.monitors().size();++i)if(nightlight::monitorProfileKey(model_.monitors()[i])==monitorKey){
            model_.updateColorBackend(i,backend);syncColorWatchdog();updateTrayTooltip();repaint();return true;
        }
        return false;
    }
    void openInactiveSettings() {
        normalizeRegularFrames();
        if(dimSettings_ && dimSettings_->hwnd()) {
            dimSettings_->activate();
            return;
        }
        // Every opening creates a fresh, normal HWND so DWM can perform the
        // same first-show transition that the main window uses.
        dimSettings_.reset();
        const HWND owner=dimFrameOwner_.ensure(instance_);
        if(!owner)return;
        dimDialogOpen_=true;
        // Saved settings remain active while this window is open. Only
        // the explicit preview temporarily owns the dimming overlays.
        resetDimActivity(true);
        syncInactiveDimming();
        refreshDimDisplays(true);
        std::vector<Monitor> choices;
        for(const auto& entry:dimDisplays_) choices.push_back(entry.monitor);
        const auto test=[this](const Preferences* preview) {
            if(!preview || !displayAwake_ || shuttingDown_) {
                dimTestActive_=false;
                resetDimActivity(true);
                if(!shuttingDown_) syncInactiveDimming();
                return false;
            }
            dimTestActive_=true;
            dimOverlays_.fadeOutAll();
            refreshDimDisplays(true);
            bool shown=false;
            for(const auto& entry:dimDisplays_) if(preview->dims(entry.monitor))
                shown=dimOverlays_.set(entry.monitor.device,preview->dimAmount) || shown;
            if(!shown) dimTestActive_=false;
            syncInactiveDimming();
            return shown;
        };
        const auto closed=[this](const std::optional<Preferences>& updated) {
            dimTestActive_=false;
            dimDialogOpen_=false;
            if(shuttingDown_) return;
            if(updated) {
                // Other tray settings remain available while this regular
                // window is open. Do not overwrite those unrelated changes.
                auto merged=model_.preferences();
                merged.dimInactive=updated->dimInactive;
                merged.dimAmount=updated->dimAmount;
                merged.dimSeconds=updated->dimSeconds;
                merged.dimAll=updated->dimAll;
                merged.dimDisplays=updated->dimDisplays;
                model_.updatePreferences(merged);
            }
            resetDimActivity(true);
            syncInactiveDimming();
            tickInactiveDimming();
        };
        dimSettings_=std::make_unique<InactiveSettingsWindow>(instance_,owner,
            model_.preferences(),std::move(choices),language(),test,closed,
            model_.inactiveWindowGeometry(),
            [this](const RECT& r){if(model_.rememberInactiveWindowGeometry(r)) model_.save();},
            [this]{return palette();},
            [this]{return nightlight::effectiveDarkTheme(model_.preferences().theme,systemDark_);},
            [this]{return highContrast_;});
        if(!dimSettings_->open()) {
            dimSettings_.reset();
            dimDialogOpen_=false;
            syncInactiveDimming();
        }
    }
    void triggerFastColorReassert() {
        if (!displayAwake_ || displayRecoveryActive_ || shuttingDown_) return;
        fastColorReassertPass_=0;
        model_.reassertWakeColors();
        syncColorWatchdog();
        SetTimer(taskbarOwner_,TIMER_FAST_COLOR_REASSERT,500,nullptr);
    }
    void scheduleDisplayRecovery(bool resetProgress=true) {
        schedulePreviewActive_=false;
        KillTimer(taskbarOwner_,TIMER_FAST_COLOR_REASSERT);
        fastColorReassertPass_=0;
        if (!displayRecoveryActive_) {
            manualRecoveryHardware_.clear();
            recoveryPass_=0;
            recoveryPendingWaits_=0;
            recoverySettleChecks_=0;
            recoveryVerificationIssued_=false;
            // Commit any active rename/drag while the old device mapping is
            // still intact. Otherwise an in-flight rename could be saved to
            // the wrong physical panel after Windows swaps DISPLAYx numbers.
            finishInlineRename(true);
            commitDrag();
            endHardwareDrag();
            finishScreenDrag();
            // A DISPLAYx identifier may now address another physical panel.
            // Discard any in-flight DDC observations before re-detection.
            ddc_.invalidateTopology();
            model_.beginDisplayRecovery();
        } else if (resetProgress) {
            // A second resolution/topology change during an active recovery
            // must restart the restore passes instead of skipping them.
            recoveryPass_=0;
            recoveryPendingWaits_=0;
            recoverySettleChecks_=0;
            recoveryVerificationIssued_=false;
            model_.resetWakeStability();
        }
        displayRecoveryActive_=true;
        recoveryHardwareStable_=false;
        syncHardware();
        syncColorWatchdog(); syncHardwarePoll();
        if (displayAwake_) SetTimer(taskbarOwner_,TIMER_DISPLAYS,750,nullptr);
    }
    bool hardwareInputReady() const {
        return nightlight::hardwareInputReady(displayAwake_,displayRecoveryActive_,recoveryHardwareStable_?recoveryPass_:0,screenOffGuard_.guarding());
    }
    bool setHardwareManual(const Monitor& mon,bool contrast,int percent) {
        if(!hardwareInputReady())return false;
        if(!ddc_.set(mon.device,contrast?nightlight::DdcFeature::Contrast:nightlight::DdcFeature::Brightness,percent,displayRecoveryActive_?mon.physicalId:L""))return false;
        if(displayRecoveryActive_)manualRecoveryHardware_.emplace(nightlight::monitorProfileKey(mon),contrast);
        if(model_.rememberHardwarePercent(mon.device,contrast,percent))SetTimer(taskbarOwner_,TIMER_SAVE_DDC,400,nullptr);
        return true;
    }
    void syncHardware() {
        flushPendingGroupHardware();
        HWND capture=GetCapture();
        for (auto& row:hardwareRows_) {
            const auto state=ddc_.state(row.device);
            auto sync=[&](HWND slider,bool contrast,const nightlight::DdcValue& value) {
                const bool representative=linked() && &row==&hardwareRows_.front();
                const auto shared=representative?sharedHardwareValue(contrast):std::optional<int>{};
                const bool enabled=ddcVisible_ && hardwareInputReady() && (representative?shared.has_value():value.supported);
                const int shown=shared.value_or(value.hasValue?value.percent:model_.hardwarePercent(row.device,contrast));
                bool visualChange=(IsWindowEnabled(slider)!=FALSE)!=enabled;
                if(visualChange) {EnableWindow(slider,enabled);capture=GetCapture();}
                const bool captured=capture==slider;
                if (!captured) {
                    const int current=static_cast<int>(SendMessageW(slider,TBM_GETPOS,0,0));
                    if ((current+50)/100!=shown) {
                        SendMessageW(slider,TBM_SETPOS,FALSE,shown*100);
                        visualChange=true;
                    }
                }
                // A display wake may temporarily report default/other-screen
                // DDC values. Do not overwrite the saved last good targets.
                if (displayAwake_ && !displayRecoveryActive_ && value.managed && !captured &&
                    model_.rememberHardwarePercent(row.device,contrast,value.percent))
                    SetTimer(taskbarOwner_,TIMER_SAVE_DDC,400,nullptr);
                if(visualChange)InvalidateRect(slider,nullptr,FALSE);
            };
            sync(row.brightness,false,state.brightness); sync(row.contrast,true,state.contrast);
        }
        updateTrayTooltip();
    }
    void toggleHardware() {
        ddcVisible_=!ddcVisible_;
        auto prefs=model_.preferences();prefs.ddcControls=ddcVisible_;model_.updatePreferences(prefs);
        animate(hardwareReveal_,ddcVisible_?1:0,240);
        if (ddcVisible_ && windowPresented()) refreshHardware();
        else { hardwareDiscovered_=false; syncHardware(); }
        syncHardwarePoll();
        layout();
        repaint();
    }
    const Gdiplus::GraphicsPath* centeredGlyph(wchar_t glyph,int emPixels) {
        const auto key=std::make_pair(glyph,emPixels);
        if(const auto it=glyphPaths_.find(key);it!=glyphPaths_.end()) return it->second.get();
        auto path=makeCenteredIconPath(glyph,emPixels);
        if(!path)return nullptr;
        // Only four glyphs are currently used; bound future additions too.
        if(glyphPaths_.size()>=16) glyphPaths_.clear();
        return glyphPaths_.emplace(key,std::move(path)).first->second.get();
    }
    void drawCenteredDdcGlyph(HDC dc,const wchar_t* glyph,POINT center,
        int sizeDip,COLORREF foreground) {
        const auto* path=centeredGlyph(*glyph,px(sizeDip));
        if(!path) return;
        Gdiplus::Graphics g(dc);
        nightlight::configureIconGraphics(g);
        g.TranslateTransform(static_cast<Gdiplus::REAL>(center.x),
            static_cast<Gdiplus::REAL>(center.y));
        Gdiplus::SolidBrush brush(drawingColor(foreground));
        g.FillPath(&brush,path);
    }
    void drawHardware(HDC dc) {
        const Palette p=palette();
        const int cardMargin=px(nightlight::kCardOuterMarginDip);
        RECT card{cardMargin,hardwareTop_,width_-cardMargin,hardwareTop_+hardwareHeight_};
        rounded(dc,card,px(2*nightlight::kCardCornerRadiusDip),p.card,p.border);
        const int left=cardMargin+px(nightlight::kCardInnerInsetDip);
        const int right=width_-left;
        drawSectionIcon(dc,2,left,hardwareTop_+px(13),p.subtle);
        RECT heading{left+px(24),hardwareTop_+px(10),right,hardwareTop_+px(32)};
        drawTextAt(dc,tr(L"DDC/CI Controls",L"Controlos DDC/CI"),heading,sectionTitleFont_,p.text);
        if (hardwareRows_.empty()) {
            RECT empty{left,hardwareTop_+px(40),right,hardwareTop_+px(62)};
            drawTextAt(dc,tr(L"No connected displays",L"Nenhum ecrã ligado"),empty,font_,p.muted);
        }
        const int percentTextWidth=std::max(px(1),textWidth(L"100 %",smallFont_));
        for (size_t i=0;i<visibleHardwareRows();++i) {
            const auto& row=hardwareRows_[i];
            const auto state=ddc_.state(row.device);
            // Centre the actual visible Fluent glyph with the middle of
            // each 28-DIP slider, and the percentage in that same row.
            // Contrast intentionally remains smaller (15 vs. 18 DIP).
            auto drawChannel=[&](HWND slider,int y,bool contrast) {
                const POINT iconCenter=nightlight::ddcSliderIconCenter(
                    left+px(16),y,px(28));
                drawCenteredDdcGlyph(dc,contrast?L"\uE7A1":L"\uE706",
                    iconCenter,contrast?15:18,p.subtle);
                // Match the exact right edge of the temperature gradient
                // and its 6500 K label, even with odd window widths.
                const RECT number=nightlight::ddcPercentageRect(
                    static_cast<int>(dpi_),width_,percentTextWidth,y,px(28));
                // Text and painted thumb share the exact same trackbar value.
                const int percent=(static_cast<int>(SendMessageW(slider,TBM_GETPOS,0,0))+50)/100;
                drawTextAt(dc,formatNumber(percent)+L" %",number,
                    smallFont_,p.subtle,DT_RIGHT|DT_VCENTER|DT_SINGLELINE);
            };
            drawChannel(row.brightness,row.top+px(36),false);
            drawChannel(row.contrast,row.top+px(66),true);
            std::wstring message;
            bool failed=state.brightness.failed || state.contrast.failed;
            if(linked())for(const auto& m:model_.monitors()){const auto current=ddc_.state(m.device);failed=failed || current.brightness.failed || current.contrast.failed;}
            if (failed)
                message=tr(L"The monitor did not accept the adjustment. Try again.",
                    L"O monitor não aceitou o ajuste. Tente novamente.");
            // Report DDC errors alongside the monitor name rather than
            // reserving a permanently empty footer below the sliders.
            if (!message.empty()) {
                const int nameWidth=std::max(px(44),std::min({
                    textWidth(linked()?tr(L"All monitors",L"Todos os ecrãs"):model_.monitors()[i].displayName(),boldFont_)+px(42),
                    px(279),right-left}));
                const int statusLeft=std::min(right-px(1),left+nameWidth+px(6));
                RECT status{statusLeft,row.top,right-px(4),row.top+px(32)};
                drawTextAt(dc,message,status,smallFont_,p.muted,
                    DT_RIGHT|DT_VCENTER|DT_SINGLELINE);
            }
            // Monitor name buttons distinguish rows without separator lines.
        }
    }
    LRESULT drawHardwareSlider(NMCUSTOMDRAW& draw) {
        if (draw.dwDrawStage!=CDDS_PREPAINT) return CDRF_DODEFAULT;
        const Palette p=palette(); HWND slider=draw.hdr.hwndFrom;
        RECT client{}; GetClientRect(slider,&client);
        if (client.right<=0 || client.bottom<=0) return CDRF_SKIPDEFAULT;
        auto& interaction=interactions_[slider];
        if (!interaction.surface) interaction.surface=std::make_unique<nightlight::PaintSurface>();
        HDC buffer=interaction.surface->ensure(draw.hdc,client.right,client.bottom);
        if (!buffer) {
            // Even an allocation failure must not fall back to the native
            // themed slider, which would flash a mismatched background.
            fill(draw.hdc,client,p.card);
            return CDRF_SKIPDEFAULT;
        }
        fill(buffer,client,p.card);
        const bool enabled=IsWindowEnabled(slider)!=FALSE;
        const COLORREF accent=enabled?p.accent:mix(p.accent,p.card,0.35);
        const auto now=uiTime();
        const auto bounds=nightlight::ddcTrackBounds(static_cast<int>(client.right),px(10));
        const int position=static_cast<int>(SendMessageW(slider,TBM_GETPOS,0,0));
        const int cx=nightlight::sliderXFromPosition(position,bounds.left,bounds.right,0,10000);
        // Position must always match the numerical value, even after release,
        // resize, keyboard input, or a hardware readback. Only hover/press
        // appearance is animated; no independent thumb-position animation.
        interaction.position.snap(cx);
        const int cy=client.bottom/2;
        RECT track{bounds.left,cy-px(2),bounds.right,cy+px(2)};
        rounded(buffer,track,px(4),p.border,p.border);
        RECT active=track; active.right=cx;
        if (active.right>active.left) rounded(buffer,active,px(4),accent,accent);
        drawSliderThumb(buffer,static_cast<float>(cx),static_cast<float>(cy),interaction.hover.value(now),interaction.press.value(now),enabled);
        BitBlt(draw.hdc,0,0,client.right,client.bottom,buffer,0,0,SRCCOPY);
        return CDRF_SKIPDEFAULT;
    }
    void drawButton(const DRAWITEMSTRUCT& item) {
        RECT rc=item.rcItem;
        HDC dc=nullptr;
        HPAINTBUFFER paint=BeginBufferedPaint(item.hDC,&rc,BPBF_TOPDOWNDIB,nullptr,&dc);
        if (!paint) dc=item.hDC;
        const int savedDC=SaveDC(dc);
        const Palette p=palette();
        const bool pressed=(item.itemState&ODS_SELECTED)!=0;
        bool active=false;
        COLORREF background=p.chip,foreground=p.text,border=p.border;
        int id=static_cast<int>(item.CtlID);
        fill(dc,rc,id==ID_SETTINGS?p.page:p.card);
        std::wstring label;
        const bool screenButton=id>=ID_MONITOR_BASE &&
            id<ID_MONITOR_BASE+static_cast<int>(model_.monitors().size());
        const bool ddcButton=id>=ID_DDC_MONITOR_BASE &&
            id<ID_DDC_MONITOR_BASE+static_cast<int>(model_.monitors().size());
        const bool monitorButton=screenButton || ddcButton;
        if (monitorButton) {
            const size_t index=static_cast<size_t>(screenButton?id-ID_MONITOR_BASE:id-ID_DDC_MONITOR_BASE);
            const auto& mon=model_.monitors()[index];
            active=index==selected_;
            label=screenButton && editingName_ && mon.device==editingDevice_?L"":mon.displayName();
            if(ddcButton && linked())label=tr(L"All monitors",L"Todos os ecrãs");
            if (active) {
                // Give the selected monitor the same darker background in
                // both Screens and DDC/CI, without affecting unselected chips.
                // Preserve the system palette in Windows high-contrast mode.
                background=!highContrast_
                    ? mix(p.selected,RGB(0,0,0),0.07) : p.selected;
                foreground=p.selectedText;
                border=p.border;
            }
        } else {
            wchar_t buf[256]{};
            GetWindowTextW(item.hwndItem,buf,256);
            label=buf;
            if (id==ID_GAMMA) {
                background=p.button; border=p.outline;
                foreground=p.selectedText;
            }
        }
        const bool headerAction=id==ID_REFRESH || id==ID_SCREEN_OFF;
        if(headerAction){label.clear();background=p.card;border=p.card;foreground=p.accent;}
        auto& interaction=interactions_[item.hwndItem];
        const auto now=uiTime();
        const double hover=interaction.hover.value(now);
        const double push=std::max(interaction.press.value(now),pressed?1.0:0.0);
        background=mix(background,p.text,hover*0.035+push*0.055);
        if (!(item.itemState&ODS_DISABLED) && (item.itemState&ODS_FOCUS) && !(item.itemState&ODS_NOFOCUSRECT))
            border=mix(p.border,p.accent,0.55);
        if (item.itemState&ODS_DISABLED) foreground=p.muted;
        RECT text=rc;
        const int inset=static_cast<int>(std::round(px(1)*push));
        RECT surface=rc; InflateRect(&surface,-inset,-inset);
        // Both header actions are glyph-only, without a colored surface.
        if (!headerAction) rounded(dc,surface,px(8),background,border);
        if(id==ID_REFRESH) {
            // Convert the Fluent E777 glyph to a fixed ink-centred vector
            // path, instead of rotating a layout rectangle. Font bearings
            // are removed once before rotation, so the icon cannot orbit
            // off-centre or jump as the angle changes.
            paintRefreshGlyph(dc,rc,centeredGlyph(L'\uE777',19),dpi_,refreshTurn_.value(now),foreground);
        }
        if (id==ID_SCREEN_OFF) {
            // U+E7E8 is Segoe Fluent's PowerButton glyph, centred by actual
            // ink bounds (the same technique as DDC brightness icons).
            const POINT center{(rc.left+rc.right)/2,(rc.top+rc.bottom)/2};
            drawCenteredDdcGlyph(dc,L"\uE7E8",center,19,foreground);
        }
        if (monitorButton) {
            drawSectionIcon(dc,0,rc.left+px(10),(rc.top+rc.bottom-px(16))/2,foreground);
            text.left+=px(32);
            text.right-=screenButton?px(52):px(8);
        }
        if(id==ID_LINK_DISPLAYS){
            text.right-=px(42);
            const bool on=linked();const int cy=(rc.top+rc.bottom)/2;
            RECT r{rc.right-px(38),cy-px(9),rc.right-px(6),cy+px(9)};
            rounded(dc,r,px(18),on?p.accent:p.card,on?p.accent:p.muted);
            smoothCircle(dc,static_cast<float>(r.left+px(on?23:9)),static_cast<float>(cy),static_cast<float>(px(6)),on?RGB(255,255,255):p.subtle);
        }
        if (screenButton) {
            // One independent animated switch lives inside every monitor tab.
            const auto& monitor=model_.monitors()[static_cast<size_t>(id-ID_MONITOR_BASE)];
            animate(interaction.position,monitor.enabled?1:0,170);
            const double progress=interaction.position.value(now);
            const int switchW=px(32),switchH=px(18);
            const int switchLeft=rc.right-px(44);
            RECT r{switchLeft,(rc.top+rc.bottom-switchH)/2,
                switchLeft+switchW,(rc.top+rc.bottom+switchH)/2};
            const COLORREF track=mix(mix(p.card,p.accent,progress),p.text,hover*0.025+push*0.025);
            const COLORREF switchBorder=mix(p.muted,p.accent,progress);
            rounded(dc,r,px(18),track,switchBorder);
            const float dotX=static_cast<float>(r.left+px(9)+px(14)*progress);
            const float centerY=static_cast<float>((r.top+r.bottom)/2);
            smoothCircle(dc,dotX,centerY,static_cast<float>(px(6)),
                mix(p.subtle,RGB(255,255,255),progress));
        }
        drawTextAt(dc,label,text,monitorButton?boldFont_:font_,foreground,
            (monitorButton ? DT_LEFT : DT_CENTER)|DT_VCENTER|DT_SINGLELINE);
        RestoreDC(dc,savedDC);
        if (paint) EndBufferedPaint(paint,TRUE);
    }
    std::wstring trayTooltipText() {
        std::vector<nightlight::TrayDisplayValues> values;
        for(const auto& m:model_.monitors()) {
            const auto state=ddc_.state(m.device);
            auto hardware=[](const nightlight::DdcValue& v)->std::optional<int>{
                if(v.supported && v.hasValue)return v.percent;return std::nullopt;
            };
            values.push_back({m.displayName(),{m.enabled?std::optional<int>(m.kelvin):std::nullopt,hardware(state.brightness),hardware(state.contrast)}});
        }
        return nightlight::displayTrayTooltip(values,{tr(L"Color temperature",L"Temperatura de cor"),tr(L"Brightness",L"Brilho"),tr(L"Contrast",L"Contraste")});
    }
    // Blank the text as well as removing NIF_SHOWTIP: some Windows 11
    // Explorer builds display the legacy text even without NIF_SHOWTIP.
    UINT trayTooltipFlags() const {
        return NIF_TIP | (trayTooltipSuppressed_?0u:NIF_SHOWTIP);
    }
    std::wstring effectiveTrayTooltipText() {
        return trayTooltipSuppressed_?std::wstring{}:trayTooltipText();
    }
    void setTrayTooltipSuppressed(bool suppressed) {
        if(trayTooltipSuppressed_==suppressed)return;
        trayTooltipSuppressed_=suppressed;
        trayTooltipApplied_=false;
        updateTrayTooltip();
    }
    void updateTrayTooltip() {
        if(!trayReady_)return;
        const auto text=effectiveTrayTooltipText();
        if(trayTooltipApplied_ && text==appliedTrayTooltip_)return;
        NOTIFYICONDATAW tip{};
        tip.cbSize=sizeof(tip);tip.hWnd=taskbarOwner_;tip.uID=TRAY_ID;
        tip.uFlags=trayTooltipFlags();
        wcscpy_s(tip.szTip,text.c_str());
        trayTooltipApplied_=Shell_NotifyIconW(NIM_MODIFY,&tip)!=FALSE;
        if(trayTooltipApplied_)appliedTrayTooltip_=text;
    }
    void refreshConnectedDisplays() {
        captureSnapshot("Refresh displays requested");
        if(displayRecoveryActive_ || !displayAwake_) { scheduleDisplayRecovery(); return; }
        finishInlineRename(true);commitDrag();endHardwareDrag();
        const std::wstring selectedDevice=hasMonitor()?
            nightlight::monitorProfileKey(*selectedMonitor()):L"";
        std::map<std::wstring,std::wstring> previousDevices;
        for(const auto& mon:model_.monitors())previousDevices.emplace(mon.device,nightlight::monitorProfileKey(mon));
        const bool changed=model_.refreshMonitors();
        if(changed) {
            std::map<std::wstring,std::wstring> currentDevices;
            for(const auto& mon:model_.monitors())currentDevices.emplace(mon.device,nightlight::monitorProfileKey(mon));
            // A manual refresh must not retain old DDC state for a reassigned DISPLAYx.
            if(previousDevices!=currentDevices){
                ddc_.invalidateTopology();
                for(const auto& mon:model_.monitors())ddc_.seed(mon.device,
                    model_.hardwarePercent(mon.device,false),model_.hardwarePercent(mon.device,true),
                    model_.hasHardwarePercent(mon.device,false),model_.hasHardwarePercent(mon.device,true));
            }
            // Keep selection tied to the physical display if discovery reorders tabs.
            const auto& monitors=model_.monitors();
            const auto previous=std::find_if(monitors.begin(),monitors.end(),
                [&](const Monitor& monitor) {
                    return nightlight::monitorProfileKey(monitor)==selectedDevice;
                });
            selected_=previous!=monitors.end()?static_cast<size_t>(previous-monitors.begin()):0;
            finishInlineRename(true);
        }
        if(!changed) model_.applyAll(nightlight::GammaRefresh::Restore);
        refreshTabs();refreshHardware();
        syncColorWatchdog();
        updateTrayTooltip();
    }
    void unlockGamma() {
        if (gammaHelper_) return;
        if (nightlight::gammaRangeUnlocked()) {
            syncGammaButton();
            MessageBoxW(window_, tr(L"Extended gamma range is already enabled. Restart Windows if you enabled it during this session.",
                L"O intervalo gama alargado já está ativo. Reinicie o Windows se o ativou nesta sessão.").c_str(), L"NightLight", MB_OK | MB_ICONINFORMATION);
            return;
        }
        wchar_t current[32768]{}; GetModuleFileNameW(nullptr, current, 32768);
        SHELLEXECUTEINFOW info{sizeof(info)};
        info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        info.hwnd = window_; info.lpVerb = L"runas"; info.lpFile = current;
        info.lpParameters = L"--unlock-gamma"; info.nShow = SW_HIDE;
        if (!ShellExecuteExW(&info)) {
            if (GetLastError() != ERROR_CANCELLED)
                MessageBoxW(window_, tr(L"Could not start the administrator helper.", L"Não foi possível iniciar o auxiliar de administrador.").c_str(), L"NightLight", MB_OK | MB_ICONERROR);
            return;
        }
        gammaHelper_ = info.hProcess;
        EnableWindow(btnGamma_, FALSE);
        SetTimer(taskbarOwner_, TIMER_GAMMA, 250, nullptr);
    }

    bool linked() const {return model_.preferences().linkDisplays && model_.monitors().size()>1;}
    size_t visibleHardwareRows() const {return linked()?std::min<size_t>(1,hardwareRows_.size()):hardwareRows_.size();}
    int linkWidth() const {return std::max(px(125),textWidth(tr(L"Link displays",L"Associar ecrãs"),font_)+px(54));}
    bool temperatureEnabled() const {
        if(!hasMonitor())return false;
        if(!linked())return selectedMonitor()->enabled;
        return std::any_of(model_.monitors().begin(),model_.monitors().end(),[](const Monitor& m){return m.enabled;});
    }
    int temperatureValue() const {
        if(!hasMonitor())return 5000;
        if(linked() && !selectedMonitor()->enabled)for(const auto& m:model_.monitors())if(m.enabled)return m.kelvin;
        return selectedMonitor()->kelvin;
    }
    void applyTemperature(int value,bool save,bool all) {
        if(all){for(size_t i=0;i<model_.monitors().size();++i)model_.previewKelvin(i,value);if(save)model_.save();}
        else if(hasMonitor()){if(save)model_.updateKelvin(selected_,value);else model_.previewKelvin(selected_,value);}
        updateTrayTooltip();
        captureSnapshot("Temperature adjustment");
    }
    std::optional<int> sharedHardwareValue(bool contrast) {
        auto valueFor=[&](const Monitor& m)->std::optional<int>{const auto state=ddc_.state(m.device);const auto& v=contrast?state.contrast:state.brightness;if(v.supported && v.hasValue)return v.percent;return std::nullopt;};
        if(hasMonitor())if(auto value=valueFor(*selectedMonitor()))return value;
        for(const auto& m:model_.monitors())if(auto value=valueFor(m))return value;
        return std::nullopt;
    }
    void flushPendingGroupHardware(){
        if(!hardwareInputReady() || pendingGroupHardware_.empty())return;
        bool changed=false;
        for(auto it=pendingGroupHardware_.begin();it!=pendingGroupHardware_.end();){
            const auto mon=std::find_if(model_.monitors().begin(),model_.monitors().end(),[&](const Monitor& m){return nightlight::monitorProfileKey(m)==it->first.first;});
            if(mon==model_.monitors().end()){it=pendingGroupHardware_.erase(it);continue;}
            const auto state=ddc_.state(mon->device);if(state.loading && !(it->first.second?state.contrast:state.brightness).supported){++it;continue;}
            if(setHardwareManual(*mon,it->first.second,it->second))changed=true;
            it=pendingGroupHardware_.erase(it);
        }
        if(changed)SetTimer(taskbarOwner_,TIMER_SAVE_DDC,400,nullptr);
    }
    bool applyHardwareAll(bool contrast,int percent) {
        if(!hardwareInputReady())return false;
        bool applied=false;
        for(const auto& m:model_.monitors()) {
            const auto key=std::make_pair(nightlight::monitorProfileKey(m),contrast);
            const auto state=ddc_.state(m.device);
            if(state.loading && !(contrast?state.contrast:state.brightness).supported){pendingGroupHardware_[key]=percent;continue;}
            pendingGroupHardware_.erase(key);
            if(setHardwareManual(m,contrast,percent))applied=true;
        }
        if(applied){SetTimer(taskbarOwner_,TIMER_SAVE_DDC,400,nullptr);captureSnapshot(contrast?"Contrast adjustment":"Brightness adjustment");}
        return applied;
    }
    void toggleLink() {
        if(model_.monitors().size()<2)return;
        commitDrag();endHardwareDrag();
        RECT frame{};const bool canResize=window_ && !IsIconic(window_) && !IsZoomed(window_) && GetWindowRect(window_,&frame);
        const int oldMinimum=canResize?requiredWindowSizeForWidth(frame.right-frame.left).cy:0;
        const int kelvin=selectedMonitor()->kelvin;
        auto pref=model_.preferences();pref.linkDisplays=!pref.linkDisplays;model_.updatePreferences(pref);
        if(!pref.linkDisplays)pendingGroupHardware_.clear();
        if(linked()){
            applyTemperature(kelvin,true,true);
            for(bool contrast:{false,true})if(auto value=sharedHardwareValue(contrast))applyHardwareAll(contrast,*value);
        }
        syncHardware();
        if(canResize){
            const int newMinimum=requiredWindowSizeForWidth(frame.right-frame.left).cy;
            const int oldHeight=frame.bottom-frame.top;
            const int newHeight=nightlight::linkedWindowHeight(oldHeight,oldMinimum,newMinimum);
            if(newHeight!=oldHeight){
                int y=nightlight::bottomAnchoredWindowTop(frame.bottom,newHeight);
                MONITORINFO screen{sizeof(screen)};
                if(GetMonitorInfoW(MonitorFromRect(&frame,MONITOR_DEFAULTTONEAREST),&screen))
                    y=nightlight::bottomAnchoredWindowTop(frame.bottom,newHeight,screen.rcWork.top,screen.rcWork.bottom);
                SetWindowPos(window_,nullptr,frame.left,y,frame.right-frame.left,newHeight,
                    SWP_NOZORDER|SWP_NOACTIVATE|SWP_NOOWNERZORDER|SWP_NOCOPYBITS);
            }
        }
        layout();repaint();captureSnapshot("Link displays changed");
    }
    void captureSnapshot(const char* event) {
        if(!captureActive_)return;
        constexpr size_t limit=2*1024*1024;
        if(captureTruncated_)return;
        SYSTEMTIME t{};GetLocalTime(&t);char stamp[64]{};
        std::snprintf(stamp,sizeof(stamp),"%04u-%02u-%02u %02u:%02u:%02u.%03u",unsigned(t.wYear),unsigned(t.wMonth),unsigned(t.wDay),unsigned(t.wHour),unsigned(t.wMinute),unsigned(t.wSecond),unsigned(t.wMilliseconds));
        auto b=[](bool v){return v?"1":"0";};
        std::string line=std::string(stamp)+" "+event+" awake="+b(displayAwake_)+" recovery="+b(displayRecoveryActive_)+" linked="+b(linked())+" tray="+b(trayReady_)+" gammaUnlocked="+b(gammaUnlocked_)+" schedule="+b(model_.preferences().colorSchedule.enabled)+" dim="+b(model_.preferences().dimInactive)+" dim_overlay="+b(!dimOverlays_.empty())+" dpi="+std::to_string(dpi_)+"\r\n";
        for(const auto& m:model_.monitors()){
            const auto state=ddc_.state(m.device);
            line+="  "+nightlight::toUtf8(m.device)+" enabled="+b(m.enabled)+" K="+std::to_string(m.kelvin)+" identity_hash="+std::to_string(std::hash<std::wstring>{}(nightlight::monitorProfileKey(m)))+" gamma="+std::to_string(m.gammaStatus)+" backend="+(m.hardwareColor?"hardware":m.nvidiaTargetColor?"nvidia":"gpu")+" loading="+b(state.loading);
            for(const auto* v:{&state.brightness,&state.contrast})line+=std::string(v==&state.brightness?" brightness=":" contrast=")+std::to_string(v->percent)+" supported="+b(v->supported)+" value="+b(v->hasValue)+" pending="+b(v->pending)+" failed="+b(v->failed)+" backend="+std::to_string(static_cast<int>(v->backend));
            line+="\r\n";
        }
        if(captureLog_.size()+line.size()<=limit)captureLog_+=line;else {captureLog_+="[Capture size limit reached]\r\n";captureTruncated_=true;}
    }
    void toggleCapture() {
        if(!captureActive_){captureLog_="NightLight diagnostic capture 2.0\r\nNo keystrokes, location data or user file contents recorded.\r\n";captureActive_=true;captureTruncated_=false;captureSnapshot("Capture started");SetTimer(taskbarOwner_,TIMER_CAPTURE_LOG,2000,nullptr);return;}
        wchar_t path[32768]=L"NightLight-capture.txt";
        OPENFILENAMEW dialog{};dialog.lStructSize=sizeof(dialog);dialog.hwndOwner=settingsWindow_?settingsWindow_->hwnd():window_;
        dialog.lpstrFilter=L"Text files (*.txt)\0*.txt\0All files (*.*)\0*.*\0\0";dialog.lpstrFile=path;dialog.nMaxFile=static_cast<DWORD>(std::size(path));dialog.lpstrDefExt=L"txt";dialog.Flags=OFN_OVERWRITEPROMPT|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST;
        if(!GetSaveFileNameW(&dialog))return;
        captureSnapshot("Capture stopped");
        std::ofstream out(std::filesystem::path(path),std::ios::binary|std::ios::trunc);out.write(captureLog_.data(),static_cast<std::streamsize>(captureLog_.size()));out.close();
        if(!out){MessageBoxW(dialog.hwndOwner,tr(L"Could not save capture log.",L"Não foi possível guardar o registo.").c_str(),L"NightLight",MB_OK|MB_ICONERROR);return;}
        captureActive_=false;KillTimer(taskbarOwner_,TIMER_CAPTURE_LOG);std::string{}.swap(captureLog_);
    }
    void refreshWheelBounds() {
        wheelIconBounds_={};wheelShellPid_=0;
        if(!trayReady_)return;
        NOTIFYICONIDENTIFIER icon{};icon.cbSize=sizeof(icon);icon.hWnd=taskbarOwner_;icon.uID=TRAY_ID;
        if(FAILED(Shell_NotifyIconGetRect(&icon,&wheelIconBounds_)))wheelIconBounds_={};
        if(HWND bar=FindWindowW(L"Shell_TrayWnd",nullptr))GetWindowThreadProcessId(bar,&wheelShellPid_);
    }
    static LRESULT CALLBACK trayWheelProc(int code,WPARAM wp,LPARAM lp) {
        auto* self=wheelOwner_;
        if(code==HC_ACTION && wp==WM_MOUSEWHEEL && self && !self->shuttingDown_ && !self->trayMenuOpen_ && self->wheelShellPid_){
            const auto& input=*reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
            DWORD pid=0;GetWindowThreadProcessId(WindowFromPoint(input.pt),&pid);
            if(pid==self->wheelShellPid_)PostMessageW(self->taskbarOwner_,WM_TRAY_WHEEL,static_cast<WPARAM>(static_cast<INT_PTR>(static_cast<short>(HIWORD(input.mouseData)))),MAKELPARAM(input.pt.x,input.pt.y));
        }
        return CallNextHookEx(nullptr,code,wp,lp);
    }
    void hideWheelPopup(){
        KillTimer(taskbarOwner_,TIMER_WHEEL_POPUP);
        if(wheelPopup_)ShowWindow(wheelPopup_,SW_HIDE);
        setTrayTooltipSuppressed(false);
    }
    void stopTrayWheel(){if(trayWheelHook_){UnhookWindowsHookEx(trayWheelHook_);trayWheelHook_=nullptr;}if(wheelOwner_==this)wheelOwner_=nullptr;KillTimer(taskbarOwner_,TIMER_TRAY_WHEEL);hideWheelPopup();if(wheelPopup_){DestroyWindow(wheelPopup_);wheelPopup_=nullptr;}if(wheelPopupFont_){DeleteObject(wheelPopupFont_);wheelPopupFont_=nullptr;}wheelPopupLanguage_=-1;wheelRemainder_=0;}
    void syncTrayWheel(){
        if(!model_.preferences().trayWheelEnabled){stopTrayWheel();return;}
        if(trayWheelHook_)return;
        wheelOwner_=this;trayWheelHook_=SetWindowsHookExW(WH_MOUSE_LL,trayWheelProc,instance_,0);
        if(!trayWheelHook_){wheelOwner_=nullptr;auto p=model_.preferences();p.trayWheelEnabled=false;model_.updatePreferences(p);return;}
        refreshWheelBounds();
    }
    static LRESULT CALLBACK wheelPopupProc(HWND h,UINT m,WPARAM w,LPARAM l){
        auto* self=reinterpret_cast<NativeApp*>(GetWindowLongPtrW(h,GWLP_USERDATA));
        if(m==WM_NCCREATE){self=static_cast<NativeApp*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
        if(m==WM_NCHITTEST)return HTTRANSPARENT;
        if(m==WM_MOUSEACTIVATE)return MA_NOACTIVATE;
        if(m==WM_ERASEBKGND)return 1;
        if(m==WM_PAINT && self){PAINTSTRUCT ps{};HDC dc=BeginPaint(h,&ps);RECT r{};GetClientRect(h,&r);const auto p=self->trayPalette();const auto scale=[self](int v){return MulDiv(v,self->wheelPopupDpi_,96);};fill(dc,r,p.page);rounded(dc,r,scale(10),p.card,p.border);InflateRect(&r,-scale(10),-scale(4));self->drawTextAt(dc,self->wheelPopupText_,r,self->wheelPopupFont_?self->wheelPopupFont_:self->boldFont_,p.text,DT_CENTER|DT_VCENTER|DT_SINGLELINE);EndPaint(h,&ps);return 0;}
        return DefWindowProcW(h,m,w,l);
    }
    void showWheelPopup(const std::wstring& label) {
        refreshWheelBounds();if(IsRectEmpty(&wheelIconBounds_)){hideWheelPopup();return;}
        if(!wheelPopup_){WNDCLASSW wc{};wc.hInstance=instance_;wc.lpfnWndProc=wheelPopupProc;wc.lpszClassName=L"NightLight.Tray.Wheel";RegisterClassW(&wc);wheelPopup_=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST|WS_EX_TRANSPARENT,wc.lpszClassName,L"",WS_POPUP,0,0,1,1,taskbarOwner_,nullptr,instance_,this);}
        if(!wheelPopup_){hideWheelPopup();return;}
        setTrayTooltipSuppressed(true);
        wheelPopupText_=label;
        const POINT iconCenter{(wheelIconBounds_.left+wheelIconBounds_.right)/2,(wheelIconBounds_.top+wheelIconBounds_.bottom)/2};
        HWND shell=WindowFromPoint(iconCenter);UINT targetDpi=shell?GetDpiForWindow(shell):dpi_;if(!targetDpi)targetDpi=96;
        if(!wheelPopupFont_ || wheelPopupDpi_!=targetDpi || wheelPopupLanguage_!=language()){
            if(wheelPopupFont_)DeleteObject(wheelPopupFont_);wheelPopupFont_=nullptr;
            LOGFONTW lf{};if(boldFont_ && GetObjectW(boldFont_,sizeof(lf),&lf)){lf.lfHeight=MulDiv(lf.lfHeight,targetDpi,dpi_?dpi_:96);lf.lfWidth=MulDiv(lf.lfWidth,targetDpi,dpi_?dpi_:96);wheelPopupFont_=CreateFontIndirectW(&lf);}
            wheelPopupDpi_=targetDpi;wheelPopupLanguage_=language();
        }
        const auto scale=[targetDpi](int v){return MulDiv(v,targetDpi,96);};
        SIZE measured{};if(HDC dc=GetDC(wheelPopup_)){auto old=SelectObject(dc,wheelPopupFont_?wheelPopupFont_:boldFont_);GetTextExtentPoint32W(dc,label.c_str(),static_cast<int>(label.size()),&measured);if(old && old!=HGDI_ERROR)SelectObject(dc,old);ReleaseDC(wheelPopup_,dc);}
        const int w=std::max(scale(160),static_cast<int>(measured.cx)+scale(30)),h=scale(40);
        MONITORINFO mi{sizeof(mi)};GetMonitorInfoW(MonitorFromRect(&wheelIconBounds_,MONITOR_DEFAULTTONEAREST),&mi);
        int x=(wheelIconBounds_.left+wheelIconBounds_.right-w)/2,y=wheelIconBounds_.top-h-scale(6);
        x=std::clamp(x,static_cast<int>(mi.rcMonitor.left),std::max(static_cast<int>(mi.rcMonitor.left),static_cast<int>(mi.rcMonitor.right)-w));
        if(y<mi.rcMonitor.top)y=wheelIconBounds_.bottom+scale(6);
        if(!SetWindowPos(wheelPopup_,HWND_TOPMOST,x,y,w,h,SWP_NOACTIVATE|SWP_SHOWWINDOW)){
            hideWheelPopup();return;
        }
        InvalidateRect(wheelPopup_,nullptr,FALSE);
        if(!SetTimer(taskbarOwner_,TIMER_WHEEL_POPUP,1300,nullptr))hideWheelPopup();
    }
    void adjustTrayWheel(int delta) {
        if(!model_.preferences().trayWheelEnabled || !hardwareInputReady() || schedulePreviewActive_ || !hasMonitor())return;
        const int steps=nightlight::accumulateTrayWheel(wheelRemainder_,delta);if(!steps)return;
        setTrayTooltipSuppressed(true);
        const int mode=model_.preferences().trayWheelMode;
        const auto increments=nightlight::hotkeyStepsFor(model_.preferences().hotkeySteps,L"");
        if(mode==0){if(!std::any_of(model_.monitors().begin(),model_.monitors().end(),[](const Monitor& m){return m.enabled;})){showWheelPopup(tr(L"Color temperature",L"Temperatura de cor")+L": "+tr(L"Not available",L"Indisponível"));return;}const int base=selectedMonitor()->enabled?selectedMonitor()->kelvin:std::find_if(model_.monitors().begin(),model_.monitors().end(),[](const Monitor& m){return m.enabled;})->kelvin;const int value=nightlight::steppedDisplayValue(base,steps,increments[2],increments[3],1000,6500);applyTemperature(value,false,true);SetTimer(taskbarOwner_,TIMER_SAVE_DDC,400,nullptr);syncColorWatchdog();showWheelPopup(tr(L"Color temperature",L"Temperatura de cor")+L": "+std::to_wstring(value)+L" K");}
        else {const bool contrast=mode==2;const auto label=contrast?tr(L"Contrast",L"Contraste"):tr(L"Brightness",L"Brilho");auto base=sharedHardwareValue(contrast);if(!base){refreshHardware();showWheelPopup(label+L": "+tr(L"Not available",L"Indisponível"));return;}const int value=nightlight::steppedDisplayValue(*base,steps,increments[0],increments[1],0,100);if(applyHardwareAll(contrast,value))showWheelPopup(label+L": "+std::to_wstring(value)+L" %");else showWheelPopup(label+L": "+tr(L"Not available",L"Indisponível"));syncHardware();}
        repaint();
    }
    void setKelvinFromX(int x, bool save) {
        if (!temperatureEnabled()) return;
        const int k=nightlight::kelvinFromTemperatureSliderX(
            x,slider_.left,slider_.right);
        if(k==temperatureValue() && !save)return;
        applyTemperature(k,save,linked());
        // The Kelvin number updates immediately. The graphics
        // driver's gamma call is coalesced on Model's background worker.
        updateTrayTooltip();
        repaint();
    }
    void commitDrag() {
        if (!dragging_) return;
        dragging_=false;
        if (GetCapture()==window_) ReleaseCapture();
        if (hasMonitor()) applyTemperature(temperatureValue(),true,linked());
        repaint();
    }
    void populateLanguage(int idx) {
        Preferences pref=model_.preferences();
        pref.locale=nightlight::languageAt(idx).code;
        model_.updatePreferences(pref);
        updateFonts();
        updateLanguage();
        updateTheme();
    }
    void setTheme(const std::wstring& mode) {
        Preferences pref=model_.preferences();
        pref.theme=mode;
        model_.updatePreferences(pref);
        updateTheme();
    }
    void noteWindowPosition(bool flush=false) {
        // Persist normal geometry only; DWM does not change this rectangle.
        if (model_.isReady() && window_ && windowPresented() &&
            !IsIconic(window_) && !IsZoomed(window_)) {
            RECT current{};
            if (GetWindowRect(window_,&current)) {
                const bool moved=model_.rememberWindowPosition(current.left,current.top);
                const bool sized=model_.rememberWindowSize(
                    current.right-current.left,current.bottom-current.top);
                if (moved || sized)
                    SetTimer(taskbarOwner_,TIMER_SAVE_WINDOW,600,nullptr);
            }
        }
        if (flush) {
            KillTimer(taskbarOwner_,TIMER_SAVE_WINDOW);
            model_.save();
        }
    }
    void turnOffScreens() {
        // Give the click's mouse-up 250ms to finish, like the Windhawk mod.
        // Repeated clicks reset only the initial one-shot delay.
        if (screenOffGuard_.guarding()) return;
        if (gammaTooltip_) SendMessageW(gammaTooltip_,TTM_POP,0,0);
        KillTimer(taskbarOwner_,TIMER_SCREEN_OFF_ACTION);
        if (!SetTimer(taskbarOwner_,TIMER_SCREEN_OFF_ACTION,
                      nightlight::kScreenOffActionDelayMs,nullptr)) {
            dispatchScreenOff();
        }
    }
    void dispatchScreenOff() {
        // No DDC/CI power-off or sleep/suspend: only ask Windows to turn
        // the displays off while normal apps and audio keep running.
        if (screenOffGuard_.guarding()) return;
        if (!screenOffGuard_.start()) {
            MessageBoxW(window_,tr(
                L"Could not install the three-second mouse and keyboard protection. Screens were not turned off.",
                L"Não foi possível ativar a proteção do rato e teclado durante três segundos. Os ecrãs não foram desligados.").c_str(),
                L"NightLight",MB_OK|MB_ICONWARNING);
            return;
        }
        // Exactly one asynchronous display-off request per button press.
        // Subsequent requests occur only on physical input or a real wake,
        // at most 8 and no more often than every 450ms during protection.
        if (PostMessageW(taskbarOwner_?taskbarOwner_:window_,WM_SYSCOMMAND,
                         SC_MONITORPOWER,2)) {
            screenOffGuard_.markOffRequested();
        } else {
            screenOffGuard_.stop();
            MessageBoxW(window_,tr(
                L"Windows did not accept the screen-off request.",
                L"O Windows não aceitou o pedido para desligar os ecrãs.").c_str(),
                L"NightLight",MB_OK|MB_ICONWARNING);
        }
    }
    void suspendWindowRendering() {
        // Iconified windows still have WS_VISIBLE. Stop their UI work exactly
        // as for a hidden window, without discarding the monitor controller.
        finishReordering(); hardwareReveal_.finish();
        endHardwareDrag(); finishScreenDrag();
        temperatureHover_=false; temperatureEngagement_.snap(0);
        temperaturePosition_.finish(); refreshTurn_.finish();
        for(auto& item:interactions_) {
            item.second.hover.snap(0); item.second.press.snap(0);
            item.second.position.finish(); item.second.surface.reset();
        }
        if(dragging_) commitDrag();
        stopAnimationTimer();
        pageSurface_.reset();
        KillTimer(taskbarOwner_,TIMER_READ_DDC); hardwarePollRunning_=false;
    }
    bool replaceHiddenFrame() {
        // Recreate only the native top-level HWND, not the application,
        // monitor model, tray registration, worker threads or child controls.
        // On this Windows build a newly shown frame gets the stock DWM
        // entrance effect while reused show/restore windows do not.
        const HWND old=window_;
        if(!old || windowPresented() || replacingFrame_) return false;
        RECT rect{};
        if(!GetWindowRect(old,&rect)) return false;
        if(IsIconic(old) || IsZoomed(old)) {
            const auto savedPosition=model_.windowPosition();
            const auto savedSize=model_.windowSize();
            if(savedPosition && savedSize) {
                rect={savedPosition->x,savedPosition->y,
                    savedPosition->x+savedSize->cx,savedPosition->y+savedSize->cy};
            } else {
                WINDOWPLACEMENT placement{sizeof(placement)};
                if(!GetWindowPlacement(old,&placement)) return false;
                rect=placement.rcNormalPosition;
                MONITORINFO mi{sizeof(mi)};
                if(GetMonitorInfoW(MonitorFromWindow(old,MONITOR_DEFAULTTONEAREST),&mi))
                    OffsetRect(&rect,mi.rcWork.left-mi.rcMonitor.left,
                        mi.rcWork.top-mi.rcMonitor.top);
            }
        }
        // The private owner survives the frame recreation. Never join
        // the tray menu's owner group or another regular frame's group.
        const HWND owner=mainFrameOwner_.ensure(instance_);
        if(!owner)return false;
        replacingFrame_=true;
        HWND fresh=CreateWindowExW(0,CLASS_NAME,L"NightLight",
            WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN,
            rect.left,rect.top,std::max(1L,rect.right-rect.left),
            std::max(1L,rect.bottom-rect.top),owner,nullptr,instance_,this);
        if(!fresh) { replacingFrame_=false; return false; }
        std::vector<HWND> children;
        for(HWND child=GetWindow(old,GW_CHILD);child;child=GetWindow(child,GW_HWNDNEXT))
            children.push_back(child);
        std::vector<HWND> moved;
        for(HWND child:children) {
            SetParent(child,fresh);
            if(GetParent(child)!=fresh) {
                // Leave the existing hidden frame usable if reparenting fails.
                for(HWND done:moved) SetParent(done,old);
                DestroyWindow(fresh);
                replacingFrame_=false;
                return false;
            }
            moved.push_back(child);
        }
        // Preserve the actual control HWNDs, their subclass data, sliders,
        // tabs, and interaction maps. Re-register only frame-owned tooltips.
        if(gammaTooltip_) { DestroyWindow(gammaTooltip_); gammaTooltip_=nullptr; }
        window_=fresh;
        controlRegions_.clear(); // child regions remain valid; reassert once
        DestroyWindow(old); // staticWindowProc ignores retiring frames
        replacingFrame_=false;
        const UINT newDpi=GetDpiForWindow(window_);
        if(newDpi && newDpi!=dpi_) { dpi_=newDpi; updateFonts(); }
        createTooltips();
        updateLanguage();
        updateTheme();
        const BOOL forceDisableTransitions=FALSE;
        DwmSetWindowAttribute(window_,DWMWA_TRANSITIONS_FORCEDISABLED,
            &forceDisableTransitions,sizeof(forceDisableTransitions));
        layout();
        return true;
    }
    bool settingsPresented() const {
        const HWND h=settingsWindow_?settingsWindow_->hwnd():nullptr;
        return h && IsWindowVisible(h) && !IsIconic(h);
    }
    void syncFocusToTray() {
        outsideSince_=0;
        KillTimer(taskbarOwner_,TIMER_FOCUS_TO_TRAY);
        if(!shuttingDown_ && model_.preferences().closeByClickingOutside && windowPresented())
            SetTimer(taskbarOwner_,TIMER_FOCUS_TO_TRAY,120,nullptr);
    }
    void tickFocusToTray() {
        if(shuttingDown_ || !model_.preferences().closeByClickingOutside || !windowPresented()){
            KillTimer(taskbarOwner_,TIMER_FOCUS_TO_TRAY);outsideSince_=0;return;
        }
        if(!trayReady_ || trayMenuOpen_ || visibilityChanging_){outsideSince_=0;return;}
        HWND foreground=GetForegroundWindow();DWORD pid=0;
        if(foreground)GetWindowThreadProcessId(foreground,&pid);
        if(!foreground || pid==GetCurrentProcessId()){outsideSince_=0;return;}
        // Foreground may pass to Explorer before its tray notification arrives.
        // Give that click priority, but never let a stationary cursor suppress
        // Alt+Tab or a genuine outside focus change indefinitely.
        const auto now=GetTickCount64();
        if(!outsideSince_)outsideSince_=now;
        if(cursorIsOverTrayIcon() && (now-outsideSince_<350 || (GetAsyncKeyState(VK_LBUTTON)&0x8000) || (GetAsyncKeyState(VK_RBUTTON)&0x8000)))return;
        hideWindowToTray(false);
    }
    void openWindow() {
        if(windowPresented()) { raiseNormalAppWindow(window_);syncFocusToTray(); return; }
        ++visibilityGeneration_;
        visibilityChanging_=true;
        const bool maximize=IsZoomed(window_)!=FALSE;
        // First opening already has a fresh frame; all later openings get
        // the same first-show path. Do not wait for a DWM completion event.
        const bool replaced=frameHasOpened_ && replaceHiddenFrame();
        const int showMode=maximize?SW_SHOWMAXIMIZED:
            (IsIconic(window_)?SW_RESTORE:SW_SHOW);
        ShowWindow(window_,showMode);
        if(!windowPresented()) ShowWindow(window_,showMode);
        if(windowPresented()) {
            frameHasOpened_=true;
            raiseNormalAppWindow(window_);
            repaint();
            if(ddcVisible_ && displayAwake_ && !displayRecoveryActive_) {
                if(!hardwareDiscovered_) refreshHardware();
                else pollHardware();
            }
        } else if(replaced) {
            // The new frame remains valid and can be opened on the next click.
            frameHasOpened_=false;
        }
        visibilityChanging_=false;
        syncHardwarePoll();syncFocusToTray();
    }
    void hideWindowToTray(bool hideSettings=true) {
        if(!trayReady_ || shuttingDown_ || (!windowPresented() && !(hideSettings && settingsPresented()))) return;
        ++visibilityGeneration_;
        visibilityChanging_=true;
        if(gammaTooltip_) SendMessageW(gammaTooltip_,TTM_POP,0,0);
        finishInlineRename(true);
        noteWindowPosition();
        // Automatic focus-loss dismissal affects only the main window.
        if(settingsWindow_ && hideSettings)settingsWindow_->hideToTray();
        // Native hide, not iconification; no taskbar or desktop icon.
        ShowWindow(window_,SW_HIDE);
        if(IsWindowVisible(window_))
            SetWindowPos(window_,nullptr,0,0,0,0,nightlight::kHideToTrayFlags);
        visibilityChanging_=false;
        syncHardwarePoll();syncFocusToTray();
    }
    bool cursorIsOverTrayIcon() const {
        // During a tray click Explorer can take foreground activation BEFORE
        // Windows delivers WM_TRAY_ICON. Do not treat this as an outside click.
        // Use the Shell's actual icon rectangle, including overflow placement
        // and non-primary monitors, rather than approximating the taskbar.
        if (!trayReady_ || !window_) return false;
        NOTIFYICONIDENTIFIER icon{};
        icon.cbSize=sizeof(icon);
        icon.hWnd=taskbarOwner_;
        icon.uID=TRAY_ID;
        RECT bounds{};
        if (FAILED(Shell_NotifyIconGetRect(&icon,&bounds))) return false;
        POINT cursor{};
        return GetCursorPos(&cursor) && PtInRect(&bounds,cursor)!=FALSE;
    }
    void toggleTrayWindow() {
        // Visibility changes immediately; the next opening gets a new
        // compositor frame without any animation-completion gate.
        if (windowPresented() || settingsPresented()) {
            hideWindowToTray();
        } else {
            openWindow();
        }
    }
    void handleTrayActivation() {
        // Each real click toggles immediately. Event-mode filtering below
        // prevents duplicate legacy/v4 notifications, with no time throttle.
        toggleTrayWindow();
    }
    // Tray artwork follows Windows shell mode, not the app appearance.
    // High contrast retains its system accessibility contrast override.
    int trayIconResource() const {
        HIGHCONTRASTW hc{sizeof(hc)};
        if (SystemParametersInfoW(SPI_GETHIGHCONTRAST,sizeof(hc),&hc,0) &&
            (hc.dwFlags&HCF_HIGHCONTRASTON)) {
            const COLORREF bg=GetSysColor(COLOR_WINDOW);
            const int luminance=299*GetRValue(bg)+587*GetGValue(bg)+114*GetBValue(bg);
            return luminance<128000?ICON_RESOURCE_DARK_TASKBAR:ICON_RESOURCE_LIGHT_TASKBAR;
        }
        return systemTrayDark_?ICON_RESOURCE_DARK_TASKBAR:ICON_RESOURCE_LIGHT_TASKBAR;
    }
    void startUpdate() {
        if(shuttingDown_)return;
        normalizeRegularFrames();
        if(updateWindow_ && updateWindow_->hwnd()) {updateWindow_->activate();return;}
        updateWindow_.reset();latestReleaseTag_.clear();
        const HWND owner=updateFrameOwner_.ensure(instance_);
        if(!owner)return;
        updateWindow_=std::make_unique<ReleaseUpdateDialog>(instance_,owner,language(),L"",L"",
            [this]{return palette();},
            [this]{return nightlight::effectiveDarkTheme(model_.preferences().theme,systemDark_);},
            [this]{return highContrast_;},
            [this](int action){
                if(action==2){requestLatestRelease();}
                else if(action==3 && !latestReleaseTag_.empty()){
                    const auto url=std::wstring(L"https://github.com/iamfromreallife/NightLightFlor/releases/tag/")+nightlight::fromUtf8(latestReleaseTag_);
                    if(reinterpret_cast<INT_PTR>(ShellExecuteW(taskbarOwner_,L"open",url.c_str(),nullptr,nullptr,SW_SHOWNORMAL))<=32)
                        MessageBoxW(taskbarOwner_,tr(L"Could not open the release page.",L"Não foi possível abrir a página da versão.").c_str(),L"NightLight",MB_OK|MB_ICONWARNING);
                }
            });
        if(!updateWindow_->open()){updateWindow_.reset();return;}
        requestLatestRelease();
    }
    void requestLatestRelease(){
        if(shuttingDown_ || !updateWindow_ || !updateWindow_->hwnd())return;
        latestReleaseTag_.clear();updateWindow_->setChecking();
        // Reopening while a request is still in flight reuses that request.
        if(!updateRequest_)updateRequest_=nightlight::beginUpdateRequest();
        if(!updateRequest_){updateWindow_->setResult({});return;}
        SetTimer(taskbarOwner_,TIMER_UPDATE,150,nullptr);
    }
    void tickUpdate(){
        if(!updateRequest_){KillTimer(taskbarOwner_,TIMER_UPDATE);return;}
        if(!updateRequest_->done.load(std::memory_order_acquire))return;
        auto result=std::move(updateRequest_->result);updateRequest_.reset();KillTimer(taskbarOwner_,TIMER_UPDATE);
        if(updateWindow_ && updateWindow_->hwnd()){
            latestReleaseTag_=result.ok?result.tag:std::string{};
            updateWindow_->setResult(result);
        }
    }
    void refreshTrayIcon(bool preparingAdd=false) {
        if(!trayReady_ && !preparingAdd) return;
        const int resource=trayIconResource();
        const HWND taskbar=FindWindowW(L"Shell_TrayWnd",nullptr);
        UINT dpi=taskbar?GetDpiForWindow(taskbar):GetDpiForSystem();
        if(!dpi) dpi=96;
        const int w=GetSystemMetricsForDpi(SM_CXSMICON,dpi);
        const int h=GetSystemMetricsForDpi(SM_CYSMICON,dpi);
        if(trayIcon_ && resource==trayIconResource_ &&
            w==trayIconWidth_ && h==trayIconHeight_) return;
        HICON next=static_cast<HICON>(LoadImageW(instance_,MAKEINTRESOURCEW(resource),
            IMAGE_ICON,w,h,LR_DEFAULTCOLOR));
        if(!next) return;
        if(trayReady_ && !preparingAdd) {
            NOTIFYICONDATAW update{};
            update.cbSize=sizeof(update);
            update.hWnd=taskbarOwner_; update.uID=TRAY_ID;
            // Icon/theme refreshes must not re-enable the native tooltip
            // while our wheel feedback is visible.
            update.uFlags=NIF_ICON|trayTooltipFlags(); update.hIcon=next;
            const auto text=effectiveTrayTooltipText();
            wcscpy_s(update.szTip,text.c_str());
            if(!Shell_NotifyIconW(NIM_MODIFY,&update)) { DestroyIcon(next);trayTooltipApplied_=false;updateTrayTooltip();return; }
            trayTooltipApplied_=true;appliedTrayTooltip_=text;
            notify_.hIcon=next;
        }
        if(trayIcon_) DestroyIcon(trayIcon_);
        trayIcon_=next; trayIconResource_=resource;
        trayIconWidth_=w; trayIconHeight_=h;
    }
    bool addTray() {
        trayTooltipApplied_=false;
        ZeroMemory(&notify_,sizeof(notify_));
        notify_.cbSize=sizeof(notify_);
        notify_.hWnd=taskbarOwner_;
        notify_.uID=TRAY_ID;
        notify_.uFlags=NIF_MESSAGE|NIF_ICON|trayTooltipFlags();
        notify_.uCallbackMessage=WM_TRAY_ICON;
        refreshTrayIcon(true);
        notify_.hIcon=trayIcon_?trayIcon_:LoadIconW(instance_,MAKEINTRESOURCEW(ICON_RESOURCE));
        wcscpy_s(notify_.szTip,effectiveTrayTooltipText().c_str());
        if (!Shell_NotifyIconW(NIM_ADD,&notify_)) return false;
        notify_.uVersion=NOTIFYICON_VERSION_4;
        // Version 4 changes the callback wParam/lParam layout; mouse-down
        // remains the fastest reliable activation on either Shell version.
        trayVersion4_=Shell_NotifyIconW(NIM_SETVERSION,&notify_)!=FALSE;
        trayClickFilter_={};
        trayReady_=true;
        // Reassert after NIM_SETVERSION, including after an Explorer restart.
        updateTrayTooltip();
        return true;
    }
    void removeTray() {
        if (trayReady_) Shell_NotifyIconW(NIM_DELETE,&notify_);
        trayReady_=false; trayVersion4_=false;trayTooltipApplied_=false;
        if(trayIcon_) { DestroyIcon(trayIcon_); trayIcon_=nullptr; }
        notify_.hIcon=nullptr;
        trayIconResource_=trayIconWidth_=trayIconHeight_=0;
    }
    struct TrayMenuEntry {
        std::wstring label;
        HBITMAP icon=nullptr;
        HFONT font=nullptr;
        UINT dpi=96;
        bool separator=false;
    };
    bool measureTrayItem(MEASUREITEMSTRUCT& item) {
        if(!trayMenuOpen_ || item.CtlType!=ODT_MENU || !item.itemData)return false;
        const auto& entry=*reinterpret_cast<const TrayMenuEntry*>(item.itemData);
        if(entry.separator){item.itemWidth=0;item.itemHeight=static_cast<UINT>(std::max(1,MulDiv(9,entry.dpi,96)));return true;}
        HDC dc=GetDC(nullptr);SIZE size{};
        if(dc){const auto previous=SelectObject(dc,entry.font?entry.font:GetStockObject(DEFAULT_GUI_FONT));
            GetTextExtentPoint32W(dc,entry.label.c_str(),static_cast<int>(entry.label.size()),&size);
            if(previous && previous!=HGDI_ERROR)SelectObject(dc,previous);ReleaseDC(nullptr,dc);}
        item.itemWidth=static_cast<UINT>(std::max(MulDiv(160,entry.dpi,96),static_cast<int>(size.cx)+MulDiv(66,entry.dpi,96)));
        item.itemHeight=static_cast<UINT>(MulDiv(28,entry.dpi,96));return true;
    }
    bool drawTrayItem(const DRAWITEMSTRUCT& item) {
        if(!trayMenuOpen_ || item.CtlType!=ODT_MENU || !item.itemData)return false;
        const auto& entry=*reinterpret_cast<const TrayMenuEntry*>(item.itemData);
        const auto p=trayPalette();const auto scale=[&](int dip){return MulDiv(dip,entry.dpi,96);};
        RECT r=item.rcItem;HDC dc=nullptr;
        auto buffer=BeginBufferedPaint(item.hDC,&r,BPBF_COMPATIBLEBITMAP,nullptr,&dc);
        if(!buffer)dc=item.hDC;
        const int saved=SaveDC(dc);
        fill(dc,r,p.page);
        if(entry.separator){
            const int y=(r.top+r.bottom)/2;
            fill(dc,RECT{r.left+scale(4),y,r.right-scale(4),y+std::max(1,scale(1))},systemTrayDark_?RGB(60,60,60):RGB(211,211,211));
            RestoreDC(dc,saved);if(buffer)EndBufferedPaint(buffer,TRUE);return true;
        }
        if(item.itemState&ODS_SELECTED){RECT h=r;InflateRect(&h,-scale(3),-1);
            const auto background=mix(p.page,p.text,0.07);rounded(dc,h,scale(7),background,background);}
        if(entry.icon){BITMAP bm{};if(GetObjectW(entry.icon,sizeof(bm),&bm)){
            HDC source=CreateCompatibleDC(dc);if(source){auto old=SelectObject(source,entry.icon);
                if(old && old!=HGDI_ERROR){const BLENDFUNCTION blend{AC_SRC_OVER,0,255,AC_SRC_ALPHA};
                    AlphaBlend(dc,r.left+scale(1),(r.top+r.bottom-bm.bmHeight)/2,bm.bmWidth,bm.bmHeight,source,0,0,bm.bmWidth,bm.bmHeight,blend);
                    SelectObject(source,old);}DeleteDC(source);}}}
        RECT text=r;text.left+=scale(43);text.right-=scale(20);
        drawTextAt(dc,entry.label,text,entry.font?entry.font:font_,(item.itemState&(ODS_DISABLED|ODS_GRAYED))?p.muted:p.text);
        RestoreDC(dc,saved);if(buffer)EndBufferedPaint(buffer,TRUE);return true;
    }
    HMENU buildTrayMenu(std::vector<HBITMAP>& icons,std::vector<std::unique_ptr<TrayMenuEntry>>& entries,
                        HBRUSH background,HFONT menuFont,UINT menuDpi,
                        const std::vector<Monitor>& displaySnapshot) {
        const bool themed=background!=nullptr;
        auto createMenu=[&] {
            HMENU result=CreatePopupMenu();
            MENUINFO settings{sizeof(settings)};settings.fMask=MIM_STYLE;
            settings.dwStyle=themed?MNS_NOCHECK:0;
            if(themed){settings.fMask|=MIM_BACKGROUND;settings.hbrBack=background;}
            SetMenuInfo(result,&settings);return result;
        };
        HMENU menu=createMenu();
        std::map<std::tuple<nightlight::MenuIcon,COLORREF,bool>,HBITMAP> rendered;
        auto append=[&](HMENU target,UINT flags,UINT_PTR command,const wchar_t* text,nightlight::MenuIcon icon,
                        bool nativeText=false) {
            const auto p=trayPalette();
            const auto color=themed?(flags&MF_GRAYED?p.muted:p.text):GetSysColor(flags&MF_GRAYED?COLOR_GRAYTEXT:COLOR_MENUTEXT);
            const bool checked=(flags&MF_CHECKED)!=0;
            const auto key=std::make_tuple(icon,color,checked);
            auto it=rendered.find(key);
            if(it==rendered.end()) {
                const HBITMAP bitmap=nightlight::menuIconBitmap(icon,menuDpi,color,checked);
                it=rendered.emplace(key,bitmap).first;
                if(bitmap)icons.push_back(bitmap);
            }
            // Register a real string item (including its ID/submenu) first.
            // Convert its presentation separately so a failure in owner-draw
            // setup cannot silently discard the display or its caption.
            if(!AppendMenuW(target,flags,command,text))return false;
            const UINT pos=static_cast<UINT>(GetMenuItemCount(target)-1);
            if(themed && !nativeText){
                auto entry=std::make_unique<TrayMenuEntry>();entry->label=text;entry->icon=it->second;
                entry->font=menuFont;entry->dpi=menuDpi;
                MENUITEMINFOW item{sizeof(item)};item.fMask=MIIM_FTYPE|MIIM_DATA;
                item.fType=MFT_OWNERDRAW;item.dwItemData=reinterpret_cast<ULONG_PTR>(entry.get());
                if(SetMenuItemInfoW(target,pos,TRUE,&item)){
                    entries.push_back(std::move(entry));return true;
                }
            }
            if(it->second){MENUITEMINFOW item{sizeof(item)};item.fMask=MIIM_BITMAP;item.hbmpItem=it->second;
                SetMenuItemInfoW(target,pos,TRUE,&item);}
            return true;
        };
        HMENU monitors=createMenu();
        // Native string rows give the light-theme submenu reliable Win32
        // measurement, keyboard navigation and visible names without an
        // owner-draw callback. Dark rows retain the custom palette.
        const bool nativeMonitorText=!systemTrayDark_ || !themed;
        if(monitors){
            for(size_t i=0;i<displaySnapshot.size() && i<static_cast<size_t>(ID_TRAY_EXIT-ID_TRAY_DISABLE_BASE);++i){
                const auto& mon=displaySnapshot[i];
                const std::wstring name=mon.displayName();
                const UINT flags=MF_STRING|(!mon.enabled?MF_CHECKED:0);
                const UINT id=ID_TRAY_DISABLE_BASE+static_cast<UINT>(i);
                if(!append(monitors,flags,id,name.c_str(),nightlight::MenuIcon::Monitor,nativeMonitorText))
                    AppendMenuW(monitors,flags,id,name.c_str());
            }
            if(GetMenuItemCount(monitors)==0)
                AppendMenuW(monitors,MF_STRING|MF_GRAYED,0,tr(L"No connected displays",L"Nenhum ecrã ligado").c_str());
            if(!append(menu,MF_POPUP,reinterpret_cast<UINT_PTR>(monitors),
                    tr(L"Disable for",L"Desativar para").c_str(),nightlight::MenuIcon::Disable)){
                if(!AppendMenuW(menu,MF_POPUP,reinterpret_cast<UINT_PTR>(monitors),tr(L"Disable for",L"Desativar para").c_str()))
                    DestroyMenu(monitors);
            }
        }
        append(menu,MF_STRING,ID_UPDATE_MANUAL,tr(L"Check for updates",L"Procurar atualizações").c_str(),nightlight::MenuIcon::Start);
        if(themed){
            // A native MFT_SEPARATOR ignores our dark menu palette. Paint a
            // noninteractive owner-drawn row instead, with a subdued rule.
            auto entry=std::make_unique<TrayMenuEntry>();entry->separator=true;entry->dpi=menuDpi;
            MENUITEMINFOW item{sizeof(item)};item.fMask=MIIM_FTYPE|MIIM_STATE|MIIM_ID|MIIM_DATA;
            item.fType=MFT_OWNERDRAW;item.fState=MFS_DISABLED|MFS_GRAYED;item.wID=0;
            item.dwItemData=reinterpret_cast<ULONG_PTR>(entry.get());
            if(InsertMenuItemW(menu,GetMenuItemCount(menu),TRUE,&item))entries.push_back(std::move(entry));
            else AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
        }else AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
        append(menu,MF_STRING,ID_TRAY_EXIT,tr(L"Exit",L"Sair").c_str(),nightlight::MenuIcon::Exit);
        return menu;
    }
    void popupTray() {
        if(trayMenuOpen_)return;
        hideWheelPopup();
        // Capture the same physical display identities as the main UI. The
        // menu loop can process topology changes, so resolve by key on click.
        const auto displaySnapshot=model_.monitors();
        std::vector<HBITMAP> icons;
        std::vector<std::unique_ptr<TrayMenuEntry>> entries;
        // Refresh shell appearance here as well in case Explorer changed
        // while the application frame was hidden.
        systemTrayDark_=nightlight::systemTaskbarUsesDarkTheme();refreshTrayIcon();
        const auto p=trayPalette();const HWND tray=FindWindowW(L"Shell_TrayWnd",nullptr);
        UINT menuDpi=tray?GetDpiForWindow(tray):GetDpiForSystem();if(!menuDpi)menuDpi=96;
        NONCLIENTMETRICSW metrics{sizeof(metrics)};
        HFONT menuFont=nullptr;
        if(SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS,sizeof(metrics),&metrics,0,menuDpi))menuFont=CreateFontIndirectW(&metrics.lfMenuFont);
        trayMenuOpen_=true;
        POINT point{};GetCursorPos(&point);SetForegroundWindow(taskbarOwner_);
        std::optional<UINT> picked;
        BOOL screenReader=FALSE;SystemParametersInfoW(SPI_GETSCREENREADER,0,&screenReader,0);
        if(!highContrast_&&!screenReader){
            std::vector<TrayPopup::Row> root{
                {tr(L"Disable for",L"Desativar para"),nightlight::MenuIcon::Disable,0},
                {tr(L"Check for updates",L"Procurar atualizações"),nightlight::MenuIcon::Start,ID_UPDATE_MANUAL},
                {tr(L"Exit",L"Sair"),nightlight::MenuIcon::Exit,ID_TRAY_EXIT}};
            std::vector<TrayPopup::Row> displays;
            for(size_t i=0;i<displaySnapshot.size()&&i<static_cast<size_t>(ID_TRAY_EXIT-ID_TRAY_DISABLE_BASE);++i){
                const auto& mon=displaySnapshot[i];
                displays.push_back({mon.displayName(),nightlight::MenuIcon::Monitor,ID_TRAY_DISABLE_BASE+static_cast<UINT>(i),true,!mon.enabled});
            }
            if(displays.empty())displays.push_back({tr(L"No connected displays",L"Nenhum ecrã ligado"),nightlight::MenuIcon::Monitor,0,false,false});
            TrayPopup popup(instance_,taskbarOwner_,menuFont,menuDpi,p,systemTrayDark_,std::move(root),std::move(displays));
            picked=popup.track(point);
        }
        // Native accessibility fallback uses only Windows' arrow, never a
        // second owner-drawn chevron. Preserve the same command snapshot.
        if(!picked && IsWindow(taskbarOwner_)&&!shuttingDown_){
            HBRUSH background=(highContrast_||screenReader)?nullptr:CreateSolidBrush(p.page);
            HMENU menu=buildTrayMenu(icons,entries,background,menuFont,menuDpi,displaySnapshot);
            SetForegroundWindow(taskbarOwner_);
            picked=menu?TrackPopupMenu(menu,TPM_RETURNCMD|TPM_RIGHTBUTTON,point.x,point.y,0,taskbarOwner_,nullptr):0;
            if(menu)DestroyMenu(menu);
            if(background)DeleteObject(background);
        }
        trayMenuOpen_=false;
        for(HBITMAP bitmap:icons)DeleteObject(bitmap);
        if(menuFont)DeleteObject(menuFont);
        if(shuttingDown_||!IsWindow(taskbarOwner_))return;
        const UINT cmd=picked.value_or(0);
        PostMessageW(taskbarOwner_,WM_NULL,0,0);
        if (cmd==ID_TRAY_EXIT) {
            if(captureActive_){toggleCapture();if(captureActive_)return;}
            shuttingDown_=true;
            DestroyWindow(window_);
        } else if(cmd==ID_UPDATE_MANUAL) {
            startUpdate();
        } else if (cmd>=ID_TRAY_DISABLE_BASE && cmd<ID_TRAY_EXIT &&
                   cmd<ID_TRAY_DISABLE_BASE+displaySnapshot.size()) {
            const auto key=nightlight::monitorProfileKey(displaySnapshot[cmd-ID_TRAY_DISABLE_BASE]);
            const auto& live=model_.monitors();
            const auto found=std::find_if(live.begin(),live.end(),[&](const Monitor& m){
                return nightlight::monitorProfileKey(m)==key;
            });
            if(found!=live.end())toggleMonitor(static_cast<size_t>(found-live.begin()));
        }
    }
    void handleCommand(int id,int code) {
        if (code==BN_CLICKED) {
            if (id==ID_REFRESH) { nightlight::startRefreshSpin(refreshTurn_,uiTime(),animations_ && windowPresented()); if(animations_)startAnimationTimer(); refreshConnectedDisplays(); }
            else if (id==ID_SCREEN_OFF) turnOffScreens();
            else if(id==ID_LINK_DISPLAYS)toggleLink();
            else if (id==ID_GAMMA) unlockGamma();
            else if(id==ID_SETTINGS)openSettings();
            else if (id>=ID_MONITOR_BASE &&
                     id<ID_MONITOR_BASE+static_cast<int>(tabs_.size())) {
                select(static_cast<size_t>(id-ID_MONITOR_BASE));
            } else if (id>=ID_DDC_MONITOR_BASE &&
                       id<ID_DDC_MONITOR_BASE+static_cast<int>(hardwareRows_.size())) {
                if(!linked())select(static_cast<size_t>(id-ID_DDC_MONITOR_BASE));
            }
        }
    }
    LRESULT dispatch(HWND hwnd,UINT msg,WPARAM wParam,LPARAM lParam) {
        if (taskbarCreated_ && msg==taskbarCreated_) {
            trayReady_=false;
            if (addTray()) {
                KillTimer(taskbarOwner_,TIMER_TRAY_RETRY);
                if (trayWheelHook_) refreshWheelBounds();
            } else SetTimer(taskbarOwner_,TIMER_TRAY_RETRY,1000,nullptr);
            return 0;
        }
        switch (msg) {
        case WM_CREATE:
            initControls(); return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xFFF0)==SC_MINIMIZE && trayReady_ && !shuttingDown_ &&
                !visibilityChanging_) {
                // Defer until the system command returns. Closing to tray
                // hides the frame rather than exposing an iconic window.
                PostMessageW(hwnd,WM_MINIMIZE_TO_TRAY,TRUE,static_cast<LPARAM>(visibilityGeneration_));
                return 0;
            }
            break;
        case WM_SIZE:
            if (wParam==SIZE_MINIMIZED) {
                suspendWindowRendering();
                // Win+M and external minimize can bypass our tray path.
                if (trayReady_ && !shuttingDown_ && !visibilityChanging_)
                    PostMessageW(hwnd,WM_MINIMIZE_TO_TRAY,FALSE,static_cast<LPARAM>(visibilityGeneration_));
            } else {
                layout();
            }
            return 0;
        case WM_MINIMIZE_TO_TRAY:
            if (trayReady_ && !shuttingDown_ &&
                static_cast<std::uintptr_t>(lParam)==visibilityGeneration_) {
                if(wParam!=FALSE && windowPresented()) hideWindowToTray();
                else if(IsIconic(hwnd)) {
                    // An external minimize must not leave a desktop icon.
                    visibilityChanging_=true;
                    SetWindowPos(hwnd,nullptr,0,0,0,0,nightlight::kHideToTrayFlags);
                    visibilityChanging_=false;
                }
            }
            return 0;
        case WM_ACTIVATE:
            // Dismiss a lingering topmost tooltip and correct an inherited
            // pin, without raising the main panel when focus moves away.
            if(LOWORD(wParam)==WA_INACTIVE && gammaTooltip_)SendMessageW(gammaTooltip_,TTM_POP,0,0);
            if(LOWORD(wParam)!=WA_INACTIVE)nightlight::normalizeFrameZOrder(hwnd);
            [[fallthrough]];
        case WM_ACTIVATEAPP:
            // Evaluate the final foreground HWND on the stable owner timer.
            if(!visibilityChanging_)syncFocusToTray();
            break;
        case WM_CLOSE:
            if (trayReady_ && !shuttingDown_) hideWindowToTray();
            else { noteWindowPosition(true); DestroyWindow(hwnd); }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* sizes=reinterpret_cast<MINMAXINFO*>(lParam);
            RECT current{}; GetWindowRect(hwnd,&current);
            const SIZE minimum=requiredWindowSizeForWidth(
                std::max(px(200),static_cast<int>(current.right-current.left)));
            // Honor an actual 200-DIP outer frame width. The content may
            // truncate labels, but slider tracks continue to respond.
            sizes->ptMinTrackSize.x=px(200);
            sizes->ptMinTrackSize.y=std::max(static_cast<LONG>(minimum.cy),sizes->ptMinTrackSize.y);
            return 0;
        }
        case WM_SIZING: {
            // When a side border is dragged, narrower width may wrap tabs and
            // require a taller window. Clamp the actual drag rectangle.
            auto* proposed=reinterpret_cast<RECT*>(lParam);
            if (!proposed) return TRUE;
            const int minWidth=px(200);
            if (proposed->right-proposed->left<minWidth) {
                if (wParam==WMSZ_LEFT || wParam==WMSZ_TOPLEFT || wParam==WMSZ_BOTTOMLEFT)
                    proposed->left=proposed->right-minWidth;
                else proposed->right=proposed->left+minWidth;
            }
            const SIZE finalMinimum=requiredWindowSizeForWidth(
                proposed->right-proposed->left);
            if (proposed->bottom-proposed->top<finalMinimum.cy) {
                if (wParam==WMSZ_TOP || wParam==WMSZ_TOPLEFT || wParam==WMSZ_TOPRIGHT)
                    proposed->top=proposed->bottom-finalMinimum.cy;
                else proposed->bottom=proposed->top+finalMinimum.cy;
            }
            return TRUE;
        }
        case WM_DPICHANGED: {
                dpi_=HIWORD(wParam);
            const RECT* suggested=reinterpret_cast<const RECT*>(lParam);
            // The minimized rectangle is not the normal restore geometry.
            if(!IsIconic(hwnd))
                SetWindowPos(hwnd,nullptr,suggested->left,suggested->top,
                    suggested->right-suggested->left,suggested->bottom-suggested->top,
                    SWP_NOZORDER|SWP_NOACTIVATE);
            updateFonts(); layout(); refreshTrayIcon();
            if (trayWheelHook_) refreshWheelBounds();
            return 0;
        }
        case WM_FONTCHANGE:
            textWidths_.clear();
            glyphPaths_.clear();
            tabDesiredWidths_.clear();
            layout(); repaint(); return 0;
        case WM_TIMECHANGE:
            if(model_.preferences().colorSchedule.enabled){solarDate_=0;solarClockMinute_=-1;tickColorSchedule();}
            return 0;
        case WM_DWMCOLORIZATIONCOLORCHANGED:
        case WM_THEMECHANGED:
        case WM_SETTINGCHANGE:
            updateMotionPreference(); updateTheme(); syncGammaButton();
            if (trayWheelHook_) refreshWheelBounds();
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paint(); return 0;
        case WM_PRINTCLIENT: {
            RECT client{}; GetClientRect(hwnd,&client);
            paintClient(reinterpret_cast<HDC>(wParam),client); return 0;
        }
        case WM_ENTERSIZEMOVE:
            finishReordering(); hardwareReveal_.finish();
            layout(); return 0;
        case WM_EXITSIZEMOVE:
            noteWindowPosition(true);
            return 0;
        case WM_WINDOWPOSCHANGED: {
            const auto* position=reinterpret_cast<const WINDOWPOS*>(lParam);
            if (position && (!(position->flags & SWP_NOMOVE) ||
                             !(position->flags & SWP_NOSIZE)))
                noteWindowPosition();
            // Default processing must still generate WM_MOVE and WM_SIZE.
            break;
        }
        case WM_SHOWWINDOW:
            if(!wParam) suspendWindowRendering();
            break;
        case WM_DRAWITEM: {
            const auto* item=reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (item && item->CtlType==ODT_BUTTON) {
                drawButton(*item); return TRUE;
            }
            break;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORBTN: {
            HDC dc=reinterpret_cast<HDC>(wParam);
            const Palette p=palette();
            const COLORREF background=(reinterpret_cast<HWND>(lParam)==editName_ && editingName_)?p.selected:p.card;
            SetTextColor(dc,p.text);
            SetBkColor(dc,background);
            // Reuse static DC_BRUSH, avoiding an extra GDI allocation on every message.
            SetDCBrushColor(dc,background);
            return reinterpret_cast<INT_PTR>(GetStockObject(DC_BRUSH));
        }
        case WM_COMMAND:
            handleCommand(LOWORD(wParam),HIWORD(wParam)); return 0;
        case WM_TRAY_ICON: {
            // For NOTIFYICON_VERSION_4, LOWORD(lParam) is the message and
            // HIWORD(lParam) is our icon ID; legacy Shells use wParam as ID.
            if (trayVersion4_) {
                if (HIWORD(lParam)!=TRAY_ID) return 0;
            } else if (static_cast<UINT>(wParam)!=TRAY_ID) return 0;
            const UINT event=trayVersion4_?LOWORD(lParam):
                static_cast<UINT>(lParam);
            if(event==NIN_POPUPOPEN) {
                if(trayTooltipSuppressed_)return 0;
                updateTrayTooltip();
                if(hardwareInputReady() && !displayRecoveryActive_)for(const auto& row:hardwareRows_)ddc_.poll(row.device);
                return 0;
            }
            if (event==WM_CONTEXTMENU || event==WM_RBUTTONUP) {
                popupTray();
                return 0;
            }
            // Handle the second click in a quick pair: Windows replaces
            // WM_LBUTTONDOWN with WM_LBUTTONDBLCLK on that physical press.
            // A following mouse-up/NIN_SELECT must not toggle twice.
            bool toggle=false;
            const auto messageTime=static_cast<unsigned long>(GetMessageTime());
            switch (event) {
            case WM_LBUTTONDOWN:
                toggle=trayClickFilter_.shouldToggle(
                    nightlight::TrayClickEvent::MouseDown,messageTime);
                break;
            case WM_LBUTTONDBLCLK:
                toggle=trayClickFilter_.shouldToggle(
                    nightlight::TrayClickEvent::MouseDoubleClick,messageTime);
                break;
            case WM_LBUTTONUP:
                toggle=trayClickFilter_.shouldToggle(
                    nightlight::TrayClickEvent::MouseUp,messageTime);
                break;
            case NIN_SELECT:
                toggle=trayClickFilter_.shouldToggle(
                    nightlight::TrayClickEvent::Select,messageTime);
                break;
            case NIN_KEYSELECT:
                toggle=trayClickFilter_.shouldToggle(
                    nightlight::TrayClickEvent::KeySelect,messageTime);
                break;
            }
            if (toggle) handleTrayActivation();
            return 0;
        }
        case WM_TRAY_WHEEL: {refreshWheelBounds();const POINT at{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};if(PtInRect(&wheelIconBounds_,at))adjustTrayWheel(static_cast<int>(static_cast<INT_PTR>(wParam)));return 0;}
        case nightlight::WM_DDC_COMPLETE:
            captureSnapshot("DDC result");syncHardware(); repaint(); return 0;
        case WM_HSCROLL: {
            HWND slider=reinterpret_cast<HWND>(lParam);
            if (auto* row=hardwareRow(slider)) {
                const bool contrast=slider==row->contrast;
                const int percent=(static_cast<int>(SendMessageW(slider,TBM_GETPOS,0,0))+50)/100;
                if(linked() && hardwareInputReady() && ddcVisible_) {applyHardwareAll(contrast,percent);syncHardware();}
                else if (hardwareInputReady() && ddcVisible_) {
                    const auto mon=std::find_if(model_.monitors().begin(),model_.monitors().end(),[&](const Monitor& m){return m.device==row->device && nightlight::monitorProfileKey(m)==row->physicalKey;});
                    if(mon!=model_.monitors().end() && setHardwareManual(*mon,contrast,percent))pendingGroupHardware_.erase({row->physicalKey,contrast});
                }
                updateTrayTooltip();
                // Repaint the whole channel once; native partial thumb redraws
                // otherwise leave stale pieces of the custom filled track.
                InvalidateRect(slider,nullptr,FALSE);
                repaint(); return 0;
            }
            break;
        }
        case WM_NOTIFY:
            if(!lParam)return 0;
            if (reinterpret_cast<NMHDR*>(lParam)->code==NM_CUSTOMDRAW && hardwareRow(reinterpret_cast<NMHDR*>(lParam)->hwndFrom))
                return drawHardwareSlider(*reinterpret_cast<NMCUSTOMDRAW*>(lParam));
            break;
        case WM_GAMMA_COMPLETE:
            if (model_.collectGammaResults()) { updateTrayTooltip(); repaint(); }
            captureSnapshot("Gamma result");syncColorWatchdog();
            return 0;
        case WM_SETCURSOR: {
            POINT point{};GetCursorPos(&point);ScreenToClient(hwnd,&point);
            if(LOWORD(lParam)==HTCLIENT && screenDragArmed_) {SetCursor(LoadCursorW(nullptr,IDC_HAND));return TRUE;}
            break;
        }
        case WM_LBUTTONDOWN: {
            const POINT p{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};
            // Use a 72-pixel-high pointer target at 100% scaling, even
            // though the visible gradient track is only 12 pixels high.
            // Slight extra horizontal padding makes the endpoints reachable.
            RECT touch=nightlight::sliderHitRect(slider_,px(12),px(30));

            if (PtInRect(&touch,p) && temperatureEnabled()) {
                dragging_=true;
                SetCapture(hwnd);
                SetFocus(hwnd);
                setKelvinFromX(p.x,false);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if(screenDragArmed_){moveScreenDrag({GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)});return 0;}
            TRACKMOUSEEVENT tracking{sizeof(tracking),TME_LEAVE,hwnd,0}; TrackMouseEvent(&tracking);
            RECT target=nightlight::sliderHitRect(slider_,px(12),px(18));

            POINT cursor{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};
            const bool hover=PtInRect(&target,cursor)!=FALSE;
            if (hover!=temperatureHover_) { temperatureHover_=hover; repaint(); }
            if (hover) SetCursor(LoadCursorW(nullptr,IDC_HAND));
            if (dragging_) setKelvinFromX(GET_X_LPARAM(lParam),false);
            return 0;
        }
        case WM_MOUSELEAVE: temperatureHover_=false; repaint(); return 0;
        case WM_LBUTTONUP:
            if(screenDragArmed_){moveScreenDrag({GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)});finishScreenDrag(true);return 0;}
            if (dragging_) {
                setKelvinFromX(GET_X_LPARAM(lParam),false);
                commitDrag();
            }
            return 0;
        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
            finishScreenDrag();
            if (dragging_) commitDrag();
            return 0;
        case WM_KEYDOWN:
            if(screenDragArmed_ && wParam==VK_ESCAPE){finishScreenDrag();return 0;}
            if (temperatureEnabled()) {
                int value=temperatureValue();
                if (wParam==VK_LEFT || wParam==VK_DOWN) value-=10;
                else if (wParam==VK_RIGHT || wParam==VK_UP) value+=10;
                else if (wParam==VK_PRIOR) value+=100;
                else if (wParam==VK_NEXT) value-=100;
                else if (wParam==VK_HOME) value=1000;
                else if (wParam==VK_END) value=6500;
                else break;
                applyTemperature(value,true,linked());
                updateTrayTooltip();
                repaint(); return 0;
            }
            break;
        case WM_WTSSESSION_CHANGE:
            if (wParam==WTS_SESSION_UNLOCK || wParam==WTS_CONSOLE_CONNECT || wParam==WTS_REMOTE_CONNECT) {
                captureSnapshot("Session unlock/connect");
                dimTopologyDirty_=true;
                if (displayAwake_) {
                    if (displayRecoveryActive_) scheduleDisplayRecovery(true);
                    else triggerFastColorReassert();
                }
            }
            return 0;
        case WM_DISPLAYCHANGE: {
            captureSnapshot("Display mode/topology notification");
            dimTopologyDirty_=true;
            // Remove any old-coordinate overlay before the next tick.
            if(dimSettings_) dimSettings_->cancelTest();
            dimOverlays_.clear();
            pageSurface_.reset();
            for (auto& item:interactions_) item.second.surface.reset();
            if (trayWheelHook_) refreshWheelBounds();
            // Fast path for in-place resolution/refresh-rate changes where the
            // physical monitor topology did not change: reassert colour immediately
            // without wiping DDC cache, pausing colour writes, or reverting OSD edits.
            if (!displayRecoveryActive_ && displayAwake_ && model_.topologyMatchesCurrent()) {
                triggerFastColorReassert();
                if (ddcVisible_ && windowPresented()) pollHardware();
                return 0;
            }
            // Topology changed or display is waking: run full recovery.
            restoreDdcAfterWake_=true;
            scheduleDisplayRecovery(true);
            return 0;
        }
        case WM_DEVICECHANGE: {
            // Ignore non-display USB/audio/Bluetooth device events.
            if ((wParam!=DBT_DEVICEARRIVAL && wParam!=DBT_DEVICEREMOVECOMPLETE) || !lParam)
                return TRUE;
            const auto* header=reinterpret_cast<const DEV_BROADCAST_HDR*>(lParam);
            if (header->dbch_devicetype!=DBT_DEVTYP_DEVICEINTERFACE)
                return TRUE;
            const auto* iface=reinterpret_cast<const DEV_BROADCAST_DEVICEINTERFACE_W*>(lParam);
            if (!IsEqualGUID(iface->dbcc_classguid,monitorInterfaceGuid) &&
                !IsEqualGUID(iface->dbcc_classguid,displayArrivalGuid))
                return TRUE;
            captureSnapshot("Monitor interface arrival/removal");
            dimTopologyDirty_=true;
            restoreDdcAfterWake_=true;
            scheduleDisplayRecovery(true);
            return TRUE;
        }
        case WM_POWERBROADCAST:
            captureSnapshot("Power broadcast");
            if (wParam==PBT_POWERSETTINGCHANGE && lParam) {
                const auto* setting=reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
                if (IsEqualGUID(setting->PowerSetting,displayStateGuid) && setting->DataLength==sizeof(DWORD)) {
                    DWORD state=0; CopyMemory(&state,setting->Data,sizeof(state));
                    const bool wasAwake=displayAwake_;
                    displayAwake_=state!=0;
                    if (!displayAwake_) {
                        if(dimSettings_) dimSettings_->cancelTest();
                        resetDimActivity();
                        if (wasAwake) {
                            // Preserve the in-memory/saved last applied levels,
                            // and discard I/O to the now sleeping screens.
                            ddc_.invalidateTopology();
                            model_.beginDisplayRecovery();
                            restoreDdcAfterWake_=true;
                        }
                        KillTimer(taskbarOwner_,TIMER_DISPLAYS);
                        KillTimer(taskbarOwner_,TIMER_FAST_COLOR_REASSERT);
                        displayRecoveryActive_=false;
                        recoveryHardwareStable_=false;
                        syncHardware();
                        syncColorWatchdog(); syncHardwarePoll(); syncInactiveDimming();
                    } else {
                        if(!wasAwake) {restoreDdcAfterWake_=true;dimTopologyDirty_=true;}
                        scheduleDisplayRecovery(true);
                        syncInactiveDimming();
                        // The screen-off input guard may still be preventing
                        // an accidental immediate wake. Defer recovery.
                        if (screenOffGuard_.guarding())
                            SetTimer(taskbarOwner_,TIMER_DISPLAYS,3500,nullptr);
                    }
                }
            } else if (wParam==PBT_APMRESUMESUSPEND) {
                displayAwake_=true;
                dimTopologyDirty_=true;
                restoreDdcAfterWake_=true;
                scheduleDisplayRecovery(true);
                syncInactiveDimming();
            } else if (wParam==PBT_APMRESUMEAUTOMATIC) {
                // Background maintenance wake may leave displays off; only start
                // recovery immediately if displays are already reported awake.
                dimTopologyDirty_=true;
                restoreDdcAfterWake_=true;
                if (displayAwake_) {
                    scheduleDisplayRecovery(true);
                    syncInactiveDimming();
                }
            } else if (wParam==PBT_APMSUSPEND) {
                if(dimSettings_) dimSettings_->cancelTest();
                resetDimActivity();
                displayAwake_=false;
                restoreDdcAfterWake_=true;
                displayRecoveryActive_=false;
                ddc_.invalidateTopology();
                model_.beginDisplayRecovery();
                KillTimer(taskbarOwner_,TIMER_DISPLAYS);
                KillTimer(taskbarOwner_,TIMER_FAST_COLOR_REASSERT);
                recoveryHardwareStable_=false;
                syncHardware();
                syncColorWatchdog(); syncHardwarePoll(); syncInactiveDimming();
            }
            return TRUE;
        case WM_HOTKEY:
            runGlobalHotkey(static_cast<int>(wParam),lParam);return 0;
        case WM_TIMER:
            if(wParam==TIMER_TRAY_WHEEL){KillTimer(taskbarOwner_,TIMER_TRAY_WHEEL);return 0;}
            if(wParam==TIMER_FAST_COLOR_REASSERT) {
                KillTimer(taskbarOwner_,TIMER_FAST_COLOR_REASSERT);
                if (!displayAwake_ || displayRecoveryActive_ || shuttingDown_) return 0;
                constexpr UINT followups[]{1500,4000};
                if (!dragging_ && !schedulePreviewActive_) {
                    model_.reassertWakeColors();
                    syncColorWatchdog();
                }
                if (fastColorReassertPass_<std::size(followups))
                    SetTimer(taskbarOwner_,TIMER_FAST_COLOR_REASSERT,followups[fastColorReassertPass_++],nullptr);
                return 0;
            }
            if(wParam==TIMER_WHEEL_POPUP){hideWheelPopup();return 0;}
            if(wParam==TIMER_CAPTURE_LOG){captureSnapshot("Periodic state");return 0;}
            if(wParam==TIMER_FOCUS_TO_TRAY){tickFocusToTray();return 0;}
            if(wParam==TIMER_COLOR_SCHEDULE){tickColorSchedule();return 0;}
            if(wParam==TIMER_UPDATE){tickUpdate();return 0;}
            if(wParam==TIMER_INACTIVE_DIM) { if(dimTimerRunning_) tickInactiveDimming(); return 0; }
            if(wParam==TIMER_DIM_FADE) {dimOverlays_.tickFade();syncInactiveDimming();return 0;}
            if(wParam==TIMER_STARTUP_COLOR) {
                model_.advanceStartupColorTransition();
                syncStartupColorTimer();
                return 0;
            }
            if (wParam==TIMER_TRAY_RETRY) {
                if (trayReady_ || addTray()) KillTimer(taskbarOwner_,TIMER_TRAY_RETRY);
                return 0;
            }
            if (wParam==TIMER_SCREEN_OFF_ACTION) {
                KillTimer(taskbarOwner_,TIMER_SCREEN_OFF_ACTION);
                dispatchScreenOff();
                return 0;
            }
            if (wParam==TIMER_ANIMATION) { if (animationTimerRunning_) tickAnimations(); return 0; }
            if (wParam==TIMER_VERIFY_COLOR) {
                if (displayAwake_ && !displayRecoveryActive_ && !dragging_ && !schedulePreviewActive_)
                    model_.applyAll(nightlight::GammaRefresh::Verify);
                syncColorWatchdog();
                return 0;
            }
            if (wParam==TIMER_READ_DDC) {
                pollHardware();
                return 0;
            }
            if (wParam==TIMER_SAVE_DDC) { KillTimer(taskbarOwner_,TIMER_SAVE_DDC); model_.save(); return 0; }
            if (wParam==TIMER_SAVE_WINDOW) { KillTimer(taskbarOwner_,TIMER_SAVE_WINDOW); model_.save(); return 0; }
            if (wParam==TIMER_GAMMA && gammaHelper_ && WaitForSingleObject(gammaHelper_,0)==WAIT_OBJECT_0) {
                DWORD code=1; GetExitCodeProcess(gammaHelper_, &code);
                CloseHandle(gammaHelper_); gammaHelper_=nullptr;
                KillTimer(taskbarOwner_,TIMER_GAMMA);
                EnableWindow(btnGamma_,TRUE);
                const bool ok=code==0 && nightlight::gammaRangeUnlocked();
                syncGammaButton();
                MessageBoxW(hwnd, ok ? tr(L"Extended gamma range enabled. Restart Windows to activate it for independent monitor colors.",
                    L"Intervalo gama alargado ativado. Reinicie o Windows para o aplicar às cores independentes por ecrã.").c_str() :
                    tr(L"Windows could not enable the extended gamma range.", L"O Windows não conseguiu ativar o intervalo gama alargado.").c_str(),
                    L"NightLight", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONERROR));
                model_.applyAll();
            }
            if (wParam==TIMER_DISPLAYS) {
                KillTimer(taskbarOwner_,TIMER_DISPLAYS);
                if (!displayAwake_ || !displayRecoveryActive_) return 0;
                if (screenOffGuard_.guarding()) {
                    SetTimer(taskbarOwner_,TIMER_DISPLAYS,1000,nullptr);
                    return 0;
                }
                // Count successful topology samples separately from restore
                // passes. Slow displays must receive the same full sequence
                // even if enumeration takes several seconds after wake.
                bool stable=false;
                const auto selectedKey=hasMonitor()?
                    nightlight::monitorProfileKey(*selectedMonitor()):L"";
                const bool changed=model_.refreshMonitors(true,&stable);
                syncStartupColorTimer();
                if(!stable) {
                    recoveryHardwareStable_=false;
                    if(recoveryPass_!=0) ddc_.invalidateTopology();
                    manualRecoveryHardware_.clear();
                    recoveryPass_=0;
                    syncHardware();
                    recoveryPendingWaits_=0;
                    recoverySettleChecks_=0;
                    recoveryVerificationIssued_=false;
                    SetTimer(taskbarOwner_,TIMER_DISPLAYS,1000,nullptr);
                    return 0;
                }
                if(changed) {
                    // GDI display numbers may have swapped. Never reuse the
                    // former device's queued DDC jobs or cached percentages.
                    ddc_.invalidateTopology();
                    manualRecoveryHardware_.clear();
                    recoveryPass_=0;
                    recoveryPendingWaits_=0;
                    recoverySettleChecks_=0;
                    recoveryVerificationIssued_=false;
                    restoreDdcAfterWake_=true;
                    const auto& monitors=model_.monitors();
                    const auto found=std::find_if(monitors.begin(),monitors.end(),
                        [&](const Monitor& mon) {
                            return nightlight::monitorProfileKey(mon)==selectedKey;
                        });
                    selected_=found==monitors.end()?0:
                        static_cast<size_t>(found-monitors.begin());
                    refreshTabs();
                }
                recoveryHardwareStable_=true;
                // A notification may have temporarily blocked controls during
                // a later verification pass; re-enable on the stable sample.
                if(recoveryPass_>0)syncHardware();
                constexpr UINT delays[]{1000,2000,4000,7000};
                if(recoveryPass_<std::size(delays)) {
                    // Reassert ALL screens, including ones already marked
                    // successful. A driver can accept a LUT before its
                    // display pipeline is completely awake. Pending work
                    // is not canceled or starved by the next pass.
                    model_.reassertWakeColors();
                    ensureHardwareRows();
                    for(const auto& mon:model_.monitors()) {
                        const auto brightness=model_.hardwarePercent(mon.device,false);
                        const auto contrast=model_.hardwarePercent(mon.device,true);
                        const bool savedBrightness=model_.hasHardwarePercent(mon.device,false);
                        const bool savedContrast=model_.hasHardwarePercent(mon.device,true);
                        ddc_.seed(mon.device,brightness,contrast,savedBrightness,savedContrast);
                        const auto current=ddc_.state(mon.device);
                        if(restoreDdcAfterWake_) {
                            const bool needBrightness=savedBrightness &&
                                !manualRecoveryHardware_.count({nightlight::monitorProfileKey(mon),false}) &&
                                !(recoveryPass_>0 && current.brightness.restoreVerified);
                            const bool needContrast=savedContrast &&
                                !manualRecoveryHardware_.count({nightlight::monitorProfileKey(mon),true}) &&
                                !(recoveryPass_>0 && current.contrast.restoreVerified);
                            if(needBrightness || needContrast)
                                ddc_.restore(mon.device,brightness,contrast,needBrightness,needContrast,mon.physicalId);
                        }
                        // Slow-booting monitors without saved DDC values still
                        // need discovery retried if pass 0/1 found nothing yet.
                        if(recoveryPass_>0 && !current.loading &&
                           !current.brightness.supported && !current.contrast.supported)
                            ddc_.refresh(mon.device);
                    }
                    const auto delay=delays[recoveryPass_++];
                    if(recoveryPass_==1) refreshHardware();
                    syncHardware();
                    updateTrayTooltip();
                    repaint();
                    SetTimer(taskbarOwner_,TIMER_DISPLAYS,delay,nullptr);
                    return 0;
                }
                // After the last delayed write, explicitly read the monitors
                // back even when the controls have never been opened. A
                // successful transport call is not proof of actual brightness.
                // Keep saved targets protected throughout this verification.
                if(restoreDdcAfterWake_ && !recoveryVerificationIssued_) {
                    bool writePending=false;
                    for(const auto& mon:model_.monitors()) {
                        const auto current=ddc_.state(mon.device);
                        writePending=writePending || current.brightness.pending || current.contrast.pending;
                    }
                    if(writePending && recoveryPendingWaits_<3) {
                        ++recoveryPendingWaits_;
                        SetTimer(taskbarOwner_,TIMER_DISPLAYS,4000,nullptr);
                        return 0;
                    }
                    for(const auto& mon:model_.monitors()) ddc_.refresh(mon.device);
                    recoveryVerificationIssued_=true;
                    SetTimer(taskbarOwner_,TIMER_DISPLAYS,2000,nullptr);
                    return 0;
                }
                // Wait for the actual workers; retry a bounded number of
                // times on a failed write or a mismatching settled readback.
                model_.collectGammaResults();
                bool pending=model_.wakeColorsPending();
                bool failed=false;
                for(const auto& mon:model_.monitors()) {
                    failed=failed || mon.gammaStatus==0;
                    const auto current=ddc_.state(mon.device);
                    pending=pending || current.loading || current.brightness.pending || current.contrast.pending;
                    const bool retryBrightness=restoreDdcAfterWake_ && !manualRecoveryHardware_.count({nightlight::monitorProfileKey(mon),false}) && current.brightness.failed &&
                        model_.hasHardwarePercent(mon.device,false);
                    const bool retryContrast=restoreDdcAfterWake_ && !manualRecoveryHardware_.count({nightlight::monitorProfileKey(mon),true}) && current.contrast.failed &&
                        model_.hasHardwarePercent(mon.device,true);
                    failed=failed || retryBrightness || retryContrast;
                    if(recoverySettleChecks_<3 && (retryBrightness || retryContrast))
                        ddc_.restore(mon.device,model_.hardwarePercent(mon.device,false),
                            model_.hardwarePercent(mon.device,true),retryBrightness,retryContrast,mon.physicalId);
                }
                if((pending || failed) && recoverySettleChecks_++<3) {
                    model_.retryFailedColors();
                    // A retry needs another verification after its grace period.
                    if(failed) { recoveryVerificationIssued_=false; recoveryPendingWaits_=0; }
                    SetTimer(taskbarOwner_,TIMER_DISPLAYS,5000,nullptr);
                    return 0;
                }
                ddc_.finishRestore();
                manualRecoveryHardware_.clear();
                displayRecoveryActive_=false;
                restoreDdcAfterWake_=false;
                if(model_.preferences().colorSchedule.enabled)tickColorSchedule();
                syncInactiveDimming();
                recoveryPass_=0;
                recoveryPendingWaits_=0;
                recoveryVerificationIssued_=false;
                syncHardware();
                syncColorWatchdog(); syncHardwarePoll();
                updateTrayTooltip(); repaint();
            }
            return 0;
        case WM_QUERYENDSESSION:
            if(settingsWindow_)settingsWindow_->savePlacement();
            if(dimSettings_) dimSettings_->savePlacement();
            noteWindowPosition(true); commitDrag(); model_.save(); return TRUE;
        case WM_ENDSESSION:
            if (wParam) {
                if(settingsWindow_)settingsWindow_->savePlacement();
                noteWindowPosition(true);
                model_.save();
                if(dimSettings_) dimSettings_->cancelTest();
                dimOverlays_.clear();
                ddc_.stop();
                model_.restoreOriginals();
            }
            return 0;
        case WM_DESTROY:
            shuttingDown_=true;
            stopTrayWheel();KillTimer(taskbarOwner_,TIMER_CAPTURE_LOG);
            KillTimer(taskbarOwner_,TIMER_FAST_COLOR_REASSERT);
            if(settingsWindow_)settingsWindow_->close();
            clearGlobalHotkeys();KillTimer(taskbarOwner_,TIMER_COLOR_SCHEDULE);KillTimer(taskbarOwner_,TIMER_FOCUS_TO_TRAY);
            if(updateWindow_)updateWindow_->close();
            KillTimer(taskbarOwner_,TIMER_UPDATE);updateRequest_.reset();
            if(dimSettings_) dimSettings_->close();
            KillTimer(taskbarOwner_,TIMER_INACTIVE_DIM);
            KillTimer(taskbarOwner_,TIMER_STARTUP_COLOR);
            startupColorTimer_=false;
            dimTimerRunning_=false;
            setKeyboardActivity(false);
            resetDimActivity();
            KillTimer(taskbarOwner_,TIMER_TRAY_RETRY);
            KillTimer(taskbarOwner_,TIMER_SCREEN_OFF_ACTION);
            screenOffGuard_.stop();
            noteWindowPosition(true);
            shuttingDown_=true;
            endHardwareDrag();finishScreenDrag();
             stopAnimationTimer();
            KillTimer(taskbarOwner_,TIMER_VERIFY_COLOR); KillTimer(taskbarOwner_,TIMER_READ_DDC); KillTimer(taskbarOwner_,TIMER_DISPLAYS);
            if (displayPowerNotification_) { UnregisterPowerSettingNotification(displayPowerNotification_); displayPowerNotification_=nullptr; }
            if (monitorNotify_) { UnregisterDeviceNotification(monitorNotify_); monitorNotify_=nullptr; }
            if (displayArrivalNotify_) { UnregisterDeviceNotification(displayArrivalNotify_); displayArrivalNotify_=nullptr; }
            if (sessionNotifyRegistered_) { WTSUnRegisterSessionNotification(taskbarOwner_); sessionNotifyRegistered_=false; }
            KillTimer(taskbarOwner_,TIMER_GAMMA);
            KillTimer(taskbarOwner_,TIMER_SAVE_DDC);
            KillTimer(taskbarOwner_,TIMER_SAVE_WINDOW);
            commitDrag();
                model_.save();
            model_.restoreOriginals();
            ddc_.stop();
            if (gammaHelper_) { CloseHandle(gammaHelper_); gammaHelper_=nullptr; }
            removeTray();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd,msg,wParam,lParam);
    }
    static LRESULT CALLBACK staticWindowProc(HWND hwnd,UINT msg,WPARAM wParam,LPARAM lParam) {
        NativeApp* app=reinterpret_cast<NativeApp*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        if (msg==WM_NCCREATE) {
            const auto* create=reinterpret_cast<const CREATESTRUCTW*>(lParam);
            app=static_cast<NativeApp*>(create->lpCreateParams);
            if(!app->replacingFrame_) app->window_=hwnd;
            SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(app));
        }
        // The fresh frame's creation and retired frame's destruction must
        // never run the main app's WM_CREATE/WM_DESTROY lifecycle handlers.
        if(!app || hwnd!=app->window_)
            return DefWindowProcW(hwnd,msg,wParam,lParam);
        if(app->taskbarCreated_ && msg==app->taskbarCreated_) return 0;
        return app->dispatch(hwnd,msg,wParam,lParam);
    }
    static LRESULT CALLBACK serviceWindowProc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp) {
        auto* app=reinterpret_cast<NativeApp*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        if(msg==WM_NCCREATE) {
            const auto* create=reinterpret_cast<const CREATESTRUCTW*>(lp);
            app=static_cast<NativeApp*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(app));
        }
        if(app && app->trayMenuOpen_ && lp){
            if(msg==WM_MEASUREITEM && app->measureTrayItem(*reinterpret_cast<MEASUREITEMSTRUCT*>(lp)))return TRUE;
            if(msg==WM_DRAWITEM && app->drawTrayItem(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp)))return TRUE;
        }
        if(app && msg==WM_DIM_POINTER_ACTIVITY && !app->shuttingDown_) {
            app->tickInactiveDimming();
            return 0;
        }
        if(app && msg==WM_INPUT && !app->shuttingDown_) {
            // Only keyboard TLC was registered. Do not fetch raw keystrokes.
            app->keyboardDisplayActivity();
            return DefWindowProcW(hwnd,msg,wp,lp);
        }
        // All callbacks remain addressed to this stable HWND; the current
        // frame only supplies UI context. Broadcast display/resume messages
        // are handled by the actual frame to avoid duplicate processing.
        if(app && app->window_ && IsWindow(app->window_) && !app->shuttingDown_ &&
           (msg==WM_TIMER || msg==WM_HOTKEY || msg==WM_TRAY_ICON || msg==WM_TRAY_WHEEL || msg==WM_GAMMA_COMPLETE ||
            msg==nightlight::WM_DDC_COMPLETE || msg==WM_WTSSESSION_CHANGE || msg==WM_DEVICECHANGE ||
            (app->taskbarCreated_ && msg==app->taskbarCreated_) ||
            (msg==WM_POWERBROADCAST && wp==PBT_POWERSETTINGCHANGE)))
            return app->dispatch(app->window_,msg,wp,lp);
        return DefWindowProcW(hwnd,msg,wp,lp);
    }
};
} // namespace

int WINAPI wWinMain(HINSTANCE instance,HINSTANCE, PWSTR, int show) {
    // The narrow elevated helper must run before singleton/UI/config initialization.
    int helperArgc=0;
    LPWSTR* helperArgs=CommandLineToArgvW(GetCommandLineW(), &helperArgc);
    const bool helper=helperArgs && helperArgc==2 && wcscmp(helperArgs[1], L"--unlock-gamma")==0;
    if (helperArgs) LocalFree(helperArgs);
    if (helper) return static_cast<int>(nightlight::unlockGammaRange());
    HANDLE mutex=CreateMutexW(nullptr,TRUE,L"NightLight_SingleInstance_Mutex");
    if (!mutex) return 1;
    if (GetLastError()==ERROR_ALREADY_EXISTS) {
        // Scheduled Tasks, autorun, and a second manual launch must not
        // bring the existing window to the foreground. The tray icon is
        // the sole control for showing and hiding the main window.
        CloseHandle(mutex);
        return 0;
    }
    int exitCode=1;
    try {
        NativeApp app(instance);
        exitCode=app.run(show);
    } catch (const std::exception&) {
        wchar_t localeName[LOCALE_NAME_MAX_LENGTH]{}; GetUserDefaultLocaleName(localeName,LOCALE_NAME_MAX_LENGTH);
        MessageBoxW(nullptr,nightlight::translate(nightlight::languageIndex(localeName),L"NightLight could not initialize."),
                    L"NightLight",MB_OK|MB_ICONERROR);
    }
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return exitCode;
}

