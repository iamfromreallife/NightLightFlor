#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>
#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <array>
#include <thread>
#include "json.hpp"
#include "automation.hpp"
#include "media_policy.hpp"
#include "dim_timeout.hpp"

namespace nightlight {
struct Ramp {
    WORD red[256] = {};
    WORD green[256] = {};
    WORD blue[256] = {};
};

struct Monitor {
    // GDI source (\\.\DISPLAYx) can be reassigned after display sleep.
    std::wstring device;
    // Device interface path of the physical display target (stable across
    // source-number changes); empty on drivers that cannot provide it.
    std::wstring physicalId;
    std::wstring windowsName;
    std::wstring alias;
    bool primary = false;
    bool enabled = true;
    int kelvin = 5000;
    // -1 pending, 0 failed/unavailable, 1 applied/accepted or inactive
    int gammaStatus = -1;
    bool hardwareColor = false; // opt-in physical RGB gain control
    bool nvidiaTargetColor = false; // opt-in Control Panel-style target gamma
    std::wstring displayName() const { return alias.empty() ? windowsName : alias; }
};

// Use the physical target ID for profile persistence and wake remapping.
// Leave GDI identifiers solely for CreateDC and DDC/WMI I/O.
std::wstring monitorProfileKey(const Monitor& monitor);
bool samePhysicalMonitor(const Monitor& a,const Monitor& b);
bool wakeTopologyIsUsable(const std::vector<Monitor>& previous,
                          const std::vector<Monitor>& detected);

struct Preferences {
    std::wstring locale = L"en-US";
    std::wstring theme = L"system"; // system, light, dark
    bool closeByClickingOutside = true;
    bool ddcControls=true;
    bool linkDisplays=false, trayWheelEnabled=false;
    int trayWheelMode=0; // 0 temperature, 1 brightness, 2 contrast
    ColorSchedule colorSchedule;
    HotkeyBindings hotkeys,hotkeySteps;
    bool dimInactive=false;
    int dimAmount=90; // black overlay opacity percentage
    int dimSeconds=300;
    bool dimAll=true;
    std::set<std::wstring> dimDisplays; // stable physical profile keys
    bool dims(const Monitor& monitor) const {
        // An overlay needs a live desktop output, not DDC/CCD identity.
        // Prefer the physical key, falling back to the GDI device only
        // when no physical identity is available.
        return !monitor.device.empty() &&
            (dimAll || dimDisplays.count(monitorProfileKey(monitor))!=0);
    }
};
inline constexpr BYTE dimOverlayAlpha(int amount) {
    return static_cast<BYTE>(((std::max)(0,(std::min)(99,amount))*255+50)/100);
}
inline constexpr std::uint64_t kDimFadeInMs=2000,kDimFadeOutMs=200;
inline constexpr std::uint64_t dimFadeDuration(BYTE from,BYTE to) {
    return to>from?kDimFadeInMs:kDimFadeOutMs;
}
inline constexpr std::uint64_t kStartupColorMs=1000;
// Smoothstep in Kelvin: zero slope at both endpoints, exact saved target.
inline constexpr int startupColorKelvin(int target,std::uint64_t elapsed) {
    target=(std::max)(1000,(std::min)(6500,target));
    if(elapsed>=kStartupColorMs) return target;
    constexpr auto duration=kStartupColorMs;
    constexpr auto denominator=duration*duration*duration;
    const auto eased=elapsed*elapsed*(3*duration-2*elapsed);
    return 6500-static_cast<int>(((6500-target)*eased+denominator/2)/denominator);
}
// LASTINPUTINFO uses the 32-bit tick clock even on 64-bit Windows.
// Unsigned subtraction handles rollover; a very large backwards jump is
// treated as a recent input instead of spuriously dimming the desktop.
inline constexpr std::uint64_t sessionInputAge(DWORD clock,DWORD input) {
    const DWORD elapsed=clock-input;
    return elapsed>0x7fffffffu?0:elapsed;
}
inline constexpr BYTE dimFadeAlpha(BYTE from,BYTE to,std::uint64_t elapsed) {
    const auto duration=dimFadeDuration(from,to);
    if(elapsed>=duration) return to;
    const auto remaining=duration-elapsed;
    return static_cast<BYTE>((from*remaining+to*elapsed+duration/2)/duration);
}

// System app mode is AppsUseLightTheme (not the separate system/taskbar mode).
// Read this only on startup and Windows setting-change notifications.
bool systemAppsUseDarkTheme();
// Windows shell/taskbar mode is independent of the app-mode setting.
bool systemTaskbarUsesDarkTheme();
bool effectiveDarkTheme(const std::wstring& preference,bool systemDark);

std::wstring fromUtf8(const std::string& input);
std::string toUtf8(const std::wstring& input);
std::filesystem::path executableDirectory();
// 6500 K is an identity (neutral D65/sRGB-reference) LUT. Disabled filters
// and clean shutdown use the original captured monitor ramp instead.
Ramp buildKelvinRamp(int kelvin);
Ramp buildAppliedRamp(int kelvin, bool enabled, const Ramp* originalRamp);
Ramp sanitizeOriginalRamp(const Ramp& captured);
bool sameRamp(const Ramp& a, const Ramp& b);

// A generous, DPI-scaled mouse target independent of the narrow visual rail.
int sliderPositionFromX(int x,int left,int right,int minimum,int maximum);
// Pure, shared geometry for DDC mouse hit testing and custom thumb painting.
inline int sliderXFromPosition(int position,int left,int right,int minimum,int maximum) {
    if(right<=left || maximum<=minimum)return left;
    const auto span=static_cast<std::int64_t>(right)-left;
    const auto range=static_cast<std::int64_t>(maximum)-minimum;
    const auto value=static_cast<std::int64_t>(std::clamp(position,minimum,maximum))-minimum;
    return left+static_cast<int>((span*value+range/2)/range);
}
struct DdcTrackBounds { int left,right; };
inline DdcTrackBounds ddcTrackBounds(int width,int inset) {
    width=std::max(1,width);
    const int padding=std::clamp(inset,0,(width-1)/2);
    return {padding,std::max(padding+1,width-padding)};
}
RECT sliderHitRect(RECT visualTrack, int horizontalPadding, int verticalPadding);

// DIP-based DDC/CI spacing shared by layout and minimum-size calculations.
// Each row fits a 32-DIP monitor button and two 28-DIP sliders; errors
// appear beside the name instead of reserving a blank footer.
inline constexpr int kDdcFirstRowTopDip = 46; // +10 DIP below title, before first monitor
inline constexpr int kDdcRowStepDip = 110;     // +10 DIP before each later monitor
inline constexpr int kDdcSectionBaseDip = 34; // Retain bottom padding of 4 DIP

// Spacing around the three cards (DIPs, scaled with Windows DPI).
// The outer edges (top/left/right/bottom) remain 16 DIP; gaps between
// cards are now 12 DIP. Internal content padding stays 16 DIP.
inline constexpr int kCardOuterMarginDip = 16;
inline constexpr int kCardsTopMarginDip = kCardOuterMarginDip;
inline constexpr int kCardsGapDip = 12;
inline constexpr int kCardInnerInsetDip = 16;
// GDI+ rounded() takes a DIAMETER; a radius of 8 DIP is 16 DIP.
inline constexpr int kCardCornerRadiusDip = 8;

// Initial silent startup and external-minimize fallback: hide without
// activation or changing normal geometry. Fresh native frames supply the
// normal first-show DWM transition on each interactive reopening.
inline constexpr bool trayWindowPresented(bool visible,bool iconic) {
    return visible && !iconic;
}
inline constexpr UINT kHideToTrayFlags =
    SWP_HIDEWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE |
    SWP_NOZORDER | SWP_NOOWNERZORDER;

// Screen-off protection follows the Windhawk mod: allow the releasing
// mouse click to finish before activating low-level input filters; during
// the next 3 seconds, only react to real input/wake events. Rate-limit
// corrective sleep requests (never retry periodically).
inline constexpr unsigned kScreenOffActionDelayMs = 250;
inline constexpr unsigned kScreenOffInputGuardMs = 3000;
inline constexpr unsigned kScreenOffMinCorrectionIntervalMs = 450;
inline constexpr unsigned kScreenOffMaxCorrections = 8;
bool shouldCorrectScreenWake(std::uint64_t nowMs,std::uint64_t previousMs,
                             unsigned correctionCount);
// Match the adjacent refresh button in the Displays card header.
inline constexpr int kScreenOffButtonSizeDip = 32;

// DDC/CI row geometry: the native trackbar keeps its own thumb inset.
// Percentages use the measured "100 %" width and share 6500 K's right edge.
inline constexpr int kDdcSliderLeftInsetDip = 24;

// Compact temperature card: title and Kelvin value share the first row,
// gradient sits immediately below, and its scale labels use the last row.
// The gamma-unlock button, when present, fits below the scale labels.
inline constexpr int kTemperatureUnlockedHeightDip = 80;
inline constexpr int kTemperatureLockedHeightDip = 112;
inline constexpr int kTemperatureNarrowExtraDip = 24;
inline constexpr int kTemperatureSliderTopDip = 42;
inline constexpr int kTemperatureScaleTopDip = 56;
inline constexpr int kTemperatureGammaTopDip = 75;

// Minimum dimensions are derived from the live monitor-tab wrapping and the
// visible sections. The computation is independent of the window manager so
// it can be verified by native regression tests.
struct WindowContentMinimum {
    int clientWidth = 0;
    int clientHeight = 0;
    int screenRows = 1;
};
WindowContentMinimum calculateWindowContentMinimum(int dpi, int clientWidth,
    const std::vector<int>& tabDesiredWidths, size_t ddcMonitorRows,
    bool gammaUnlocked, bool ddcVisible);
// Shared DPI-aware widths used by the live temperature and DDC sliders.
// Neither slider has a fixed maximum width.
int temperatureSliderWidth(int dpi, int clientWidth);
// These bounds follow the exact visual slider endpoints at any window width,
// not the card's fixed insets. Left label starts at track.left; right label
// ends at track.right.
struct TemperatureScaleLabelRects { RECT low{}, high{}; };
TemperatureScaleLabelRects temperatureScaleLabelRects(
    const RECT& sliderTrack, int top, int height);
// Right-align the Kelvin value to the visual gradient's right endpoint.
RECT temperatureValueRect(const RECT& sliderTrack,int desiredWidth,int top,int height);

// Convert tray notifications into one immediate activation per physical
// click. In particular the second click arrives as a double-click message,
// and its later mouse-up/select must not toggle a second time.
enum class TrayClickEvent { MouseDown, MouseDoubleClick, MouseUp, Select, KeySelect };
struct TrayClickFilter {
    bool mousePressPending = false;
    bool recentRelease = false;
    unsigned long releaseTime = 0;
    bool shouldToggle(TrayClickEvent event,unsigned long timestamp);
};
// The DDC percentages are right-aligned to the same endpoint as 6500 K.
// Reserve the measured width of "100 %" (using the live small font) so
// trackbar widths never jump when the displayed percentage changes.
RECT ddcPercentageRect(int dpi, int clientWidth, int maxPercentTextWidth,
                       int top, int height);
int ddcSliderWidth(int dpi, int clientWidth, int maxPercentTextWidth);
// Returns the exact centre of a DDC slider's horizontal track in parent
// coordinates. Use this for glyphs, not the font's typographic line box.
POINT ddcSliderIconCenter(int iconColumnCenterX, int sliderTop, int sliderHeight);
// A mildly warm-biased slider curve makes the pointer produce a larger
// Kelvin reduction near the cool end without changing the actual gamma
// ramp or the displayed Kelvin value. These two functions are inverses.
int kelvinFromTemperatureSliderX(int x, int left, int right);
int temperatureSliderXFromKelvin(int kelvin, int left, int right);

// Kelvin colour gains applied through each monitor's hardware gamma LUT.
// Do not use a fullscreen colour matrix: it can tint the mouse pointer.
struct ColorGains { double red, green, blue; };
ColorGains kelvinGains(int kelvin);
DWORD hardwareGainTarget(DWORD minimum,DWORD baseline,double factor);
enum class ColorBackend { GpuGamma, MonitorHardware, NvidiaTargetGamma };
inline bool monitorNeedsColorWatchdog(const Monitor& mon) {
    return !mon.nvidiaTargetColor || mon.gammaStatus==0;
}
using NvidiaTargetRamp=std::array<float,3072>;
NvidiaTargetRamp buildNvidiaTargetRamp(int kelvin);
std::wstring monitorTooltip(const std::vector<Monitor>& monitors);
bool gammaRangeUnlocked();
DWORD unlockGammaRange();

// Undo the software-cursor setting used by older NightLight cursor tests:
// MouseTrails=-1 causes Windows to draw the pointer in software on some
// systems. Clearing that override lets Windows select its hardware cursor
// plane again, which usually bypasses per-monitor gamma ramps.
// Other user mouse-trail preferences are deliberately left unchanged.
bool legacySoftwareCursorOverride(const std::wstring& value);
bool clearLegacySoftwareCursorOverride();

enum class GammaRefresh { Normal, Verify, Restore };
// A neutral reset is authorized by the persisted journal or by the user's
// explicit selection of the experimental NVIDIA backend with forced refresh.
inline constexpr bool nvidiaNeutralWriteRequired(bool owned,bool optedIn,GammaRefresh refresh) {
    return owned || (optedIn && refresh==GammaRefresh::Restore);
}
inline constexpr bool nvidiaCanSkipClean(bool clean,GammaRefresh refresh) {
    return clean && refresh!=GammaRefresh::Restore;
}
struct GammaRampState { Ramp ramp{}; bool valid=false; };
// Injectable transport keeps reset recovery and no-op suppression testable
// without changing the test machine's displays.
bool updateGammaRamp(const Ramp& target,GammaRefresh refresh,GammaRampState& state,
    const std::function<bool(Ramp&)>& read,const std::function<bool(const Ramp&)>& write);

class Model {
public:
    Model();
    explicit Model(std::filesystem::path directory);
    ~Model();

    bool load();
    bool save();
    bool refreshMonitors(bool afterWake=false,bool* stable=nullptr);
    bool topologyMatchesCurrent() const;
    void beginDisplayRecovery();
    void resetWakeStability();
    void reassertWakeColors();
    void armStartupColorTransition() { startupColorArmed_=true; }
    bool startupColorActive() const { return !startupColorKeys_.empty(); }
    void advanceStartupColorTransition(bool finish=false);
    bool wakeColorsPending() const;
    bool moveMonitor(size_t from,size_t to);
    void applyAll(GammaRefresh refresh=GammaRefresh::Normal);
    bool needsColorWatchdog() const;
    void retryFailedColors();
    void setStatusWindow(HWND window);
    bool collectGammaResults();
    bool previewKelvin(size_t index, int kelvin);
    void previewScheduleColor(int kelvin);
    bool updateKelvin(size_t index, int kelvin);
    bool updateEnabled(size_t index, bool enabled);
    bool updateColorBackend(size_t index,ColorBackend backend);
    bool renameMonitor(size_t index, const std::wstring& alias);
    void updatePreferences(const Preferences& updated);
    bool updateColorSchedule(ColorSchedule schedule);
    bool hasHardwarePercent(const std::wstring& device,bool contrast) const;
    int hardwarePercent(const std::wstring& device,bool contrast) const;
    bool rememberHardwarePercent(const std::wstring& device,bool contrast,int percent);
    // Physical desktop coordinates; keep negative values for monitors to the left.
    bool rememberWindowPosition(int x, int y);
    bool rememberWindowSize(int width, int height);
    std::optional<POINT> windowPosition() const { return windowPosition_; }
    std::optional<SIZE> windowSize() const { return windowSize_; }
    bool rememberSettingsWindowPosition(int x,int y);
    std::optional<POINT> settingsWindowPosition() const { return settingsWindowPosition_; }
    bool rememberInactiveWindowGeometry(const RECT& rect);
    std::optional<RECT> inactiveWindowGeometry() const { return inactiveWindowGeometry_; }
    void restoreOriginals();
    void migrateAutorunEntry() const;

    const std::vector<Monitor>& monitors() const { return monitors_; }
    const Preferences& preferences() const { return preferences_; }
    const std::filesystem::path& configPath() const { return configPath_; }
    const std::wstring& lastError() const { return lastError_; }
    bool isReady() const { return loaded_; }
private:
    bool persistProfile(size_t index);
    void readProfile(Monitor& monitor) const;
    std::wstring profileKeyForDevice(const std::wstring& device) const;
    bool applyDisplay(Monitor& monitor,GammaRefresh refresh);
    void adoptOriginal(const std::wstring& device, HDC dc);
    void queueGamma(const Monitor& monitor, const Ramp& ramp, GammaRefresh refresh);
    void pauseColorWrites();
    bool applyHardwareColor(const Monitor& monitor,bool active);
    std::set<std::wstring> cleanHardware_,cleanTarget_;
    bool applyNvidiaTargetColor(const Monitor& monitor,bool active,GammaRefresh refresh);
    struct NvidiaApiHolder;
    std::unique_ptr<NvidiaApiHolder> nvidiaApi_;
    portable::Json hardwareJournal_=portable::Json::object();
    bool hardwareJournalLoaded_=false;
    portable::Json nvidiaJournal_=portable::Json::object();
    bool nvidiaJournalLoaded_=false;
    std::map<std::wstring,int> targetGammaAccepted_; // worker-only cache, not readback
    std::set<std::wstring> gammaTouched_; // worker only, read after join
    void gammaLoop();
    void stopGamma();

    struct GammaJob {
        std::uint64_t generation = 0;
        Ramp ramp{};
        GammaRefresh refresh=GammaRefresh::Normal;
        Monitor monitor;
    };
    std::mutex gammaMutex_;
    std::condition_variable gammaWake_;
    std::map<std::wstring, GammaJob> pendingGamma_;
    std::map<std::wstring, std::uint64_t> newestGeneration_;
    std::map<std::wstring, int> gammaResults_;
    std::uint64_t gammaTopologyEpoch_=0;
    HANDLE gammaEvent_=nullptr;
    std::thread gammaThread_;
    bool gammaStopping_ = false;
    HWND statusWindow_ = nullptr;

    std::filesystem::path directory_;
    std::filesystem::path configPath_;
    portable::Json root_ = portable::Json::object();
    Preferences preferences_;
    std::optional<POINT> windowPosition_,settingsWindowPosition_;
    std::optional<SIZE> windowSize_;
    std::optional<RECT> inactiveWindowGeometry_;
    std::vector<Monitor> monitors_;
    std::vector<Monitor> wakeCandidate_;
    unsigned wakeConsistentSamples_=0;
    bool colorWritesPaused_=false; // UI thread only
    // Transient launch-only values; never modify a profile or the UI's
    // saved Kelvin. Hardware DDC gain writes retain their normal timing.
    bool startupColorArmed_=false;
    std::uint64_t startupColorStarted_=0,startupColorElapsed_=0;
    std::set<std::wstring> startupColorKeys_;
    std::map<std::wstring, Ramp> originals_;
    std::string savedDocument_;
    FILETIME savedStamp_{};
    bool savedStampValid_=false;
    bool loaded_ = false;
    std::wstring lastError_;
};
} // namespace nightlight
