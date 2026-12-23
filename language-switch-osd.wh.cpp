// ==WindhawkMod==
// @id              language-switch-osd
// @name            Language Switch OSD
// @description     Shows a frosted-glass OSD badge (УКР / ENG) with Dark/Light theme & smooth animation on layout change, Caps Lock, and text focus.
// @version         1.3
// @author          RostikProgrammer
// @include         explorer.exe
// @compilerOptions -lgdi32 -lgdiplus -luser32 -lole32 -loleaut32 -luiautomationcore -luuid -ladvapi32
// ==/WindhawkMod==

// ==WindhawkModSettings==
/*
- theme: system
  $name: Theme
  $description: Color theme of the popup badge (System automatically follows Windows Dark/Light mode).
  $options:
  - system: System (follow Windows theme)
  - dark: Dark
  - light: Light
- glassOpacity: 24
  $name: Glass tint opacity (%)
  $description: Opacity of the frosted glass tint (0-95, lower = more transparent background).
- durationMs: 700
  $name: Display duration (ms)
  $description: How long the popup stays on screen (including smooth fade animation).
- fontSize: 28
  $name: Font size
  $description: Text size inside the popup badge.
- offsetY: 120
  $name: Vertical position from bottom (px)
  $description: Distance from the bottom edge of the screen.
- showCapsLock: true
  $name: Show Caps Lock indicator
  $description: Show an OSD badge when Caps Lock is toggled on or off (and mark active Caps Lock on language popups).
- showOnTextFocus: true
  $name: Show language on text input focus
  $description: Show the current keyboard language badge when placing the cursor into a text field.
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <gdiplus.h>
#include <uiautomation.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <memory>
#include <string>
#include <thread>
#include <vector>

enum class ThemeMode : int {
    System = 0,
    Light = 1,
    Dark = 2
};

struct {
    std::atomic<int> themeMode{static_cast<int>(ThemeMode::System)};
    std::atomic<int> glassOpacity{24};
    std::atomic<int> durationMs{700};
    std::atomic<int> fontSize{28};
    std::atomic<int> offsetY{120};
    std::atomic<bool> showCapsLock{true};
    std::atomic<bool> showOnTextFocus{true};
} g_settings;

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    explicit ComPtr(T* ptr) : m_ptr(ptr) {}
    ~ComPtr() { Reset(); }

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    void Reset(T* ptr = nullptr) {
        if (m_ptr) {
            m_ptr->Release();
        }
        m_ptr = ptr;
    }

    T* Get() const { return m_ptr; }
    T* operator->() const { return m_ptr; }
    explicit operator bool() const { return m_ptr != nullptr; }

private:
    T* m_ptr = nullptr;
};

constexpr UINT_PTR kTimerIdHide = 1;
constexpr UINT_PTR kTimerIdPoll = 2;
constexpr UINT_PTR kTimerIdFocusDebounce = 3;
constexpr UINT_PTR kTimerIdAnim = 4;
constexpr UINT kMsgPreviewOsd = WM_APP + 1;

// Fast, snappy animation timings
constexpr DWORD kAnimInMs = 110;
constexpr DWORD kAnimOutMs = 120;
constexpr float kSlideInPx = 10.0f;
constexpr float kSlideOutPx = 6.0f;

// Frosted liquid-glass geometry & backdrop parameters
constexpr float kBackdropSaturation = 2.61f;
constexpr float kBorderRadiusMax = 38.0f;
constexpr float kShadowOffsetY = 8.0f;

constexpr int kShadowPadL = 40;
constexpr int kShadowPadR = 40;
constexpr int kShadowPadT = 34;
constexpr int kShadowPadB = 48;
constexpr int kBackdropBleed = 32;

enum class BadgeMode {
    Language,
    LanguageWithCaps,
    CapsOn,
    CapsOff
};

enum class AnimPhase {
    Hidden,
    FadeIn,
    Hold,
    FadeOut
};

struct BackdropCache {
    bool valid = false;
    HMONITOR monitor = nullptr;
    int screenX = 0;
    int screenY = 0;
    int width = 0;
    int height = 0;
    int downW = 0;
    int downH = 0;
    std::vector<float> r;
    std::vector<float> g;
    std::vector<float> b;
};

struct OsdSurface {
    HDC memDc = nullptr;
    HBITMAP hBmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    uint32_t* bits = nullptr;
    int winW = 0;
    int winH = 0;
    int winX = 0;
    int winY = 0;

    void Release() {
        if (memDc) {
            if (oldBmp) {
                SelectObject(memDc, oldBmp);
                oldBmp = nullptr;
            }
            DeleteDC(memDc);
            memDc = nullptr;
        }
        if (hBmp) {
            DeleteObject(hBmp);
            hBmp = nullptr;
        }
        bits = nullptr;
        winW = 0;
        winH = 0;
    }
};

static std::atomic<bool> g_running{false};
static std::atomic<DWORD> g_workerThreadId{0};
static std::thread g_thread;
static std::atomic<HWND> g_hwndOsd{nullptr};

static OsdSurface g_surface;
static BackdropCache g_backdropCache;
static AnimPhase g_animPhase = AnimPhase::Hidden;
static ULONGLONG g_animStartTick = 0;
static float g_animStartAlpha = 0.0f;
static float g_currentAlpha = 0.0f;

static DWORD g_lastLangId = 0;
static bool g_lastCapsLock = false;
static bool g_prevLbtnDown = false;

static ComPtr<IUIAutomation> g_uia;
static bool g_wasInTextInput = false;
static std::vector<int> g_lastFocusRuntimeId;
static HWND g_lastTextFocusHwnd = nullptr;
static ULONGLONG g_lastLangPopupTick = 0;
static ULONGLONG g_lastFocusPopupTick = 0;
static bool g_pendingClickEvent = false;
static bool g_pendingCaretEvent = false;

inline float ClampF(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

inline int ClampI(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

void LoadSettings() {
    ThemeMode themeMode = ThemeMode::System;
    if (PCWSTR themeStr = Wh_GetStringSetting(L"theme")) {
        if (lstrcmpiW(themeStr, L"light") == 0) {
            themeMode = ThemeMode::Light;
        } else if (lstrcmpiW(themeStr, L"dark") == 0) {
            themeMode = ThemeMode::Dark;
        }
        Wh_FreeStringSetting(themeStr);
    }
    g_settings.themeMode.store(static_cast<int>(themeMode));

    int glassOpacity = ClampI(Wh_GetIntSetting(L"glassOpacity"), 0, 95);
    g_settings.glassOpacity.store(glassOpacity);

    int durationMs = Wh_GetIntSetting(L"durationMs");
    if (durationMs < 200) durationMs = 200;
    g_settings.durationMs.store(durationMs);

    int fontSize = Wh_GetIntSetting(L"fontSize");
    if (fontSize < 12) fontSize = 12;
    g_settings.fontSize.store(fontSize);

    g_settings.offsetY.store(Wh_GetIntSetting(L"offsetY"));
    g_settings.showCapsLock.store(Wh_GetIntSetting(L"showCapsLock") != 0);
    g_settings.showOnTextFocus.store(Wh_GetIntSetting(L"showOnTextFocus") != 0);
}

bool IsSystemDarkTheme() {
    DWORD lightTheme = 1;
    DWORD dataSize = sizeof(lightTheme);
    constexpr wchar_t kPersonalizeKey[] =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

    if (RegGetValueW(HKEY_CURRENT_USER, kPersonalizeKey, L"SystemUsesLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &lightTheme, &dataSize) == ERROR_SUCCESS) {
        return lightTheme == 0;
    }

    dataSize = sizeof(lightTheme);
    if (RegGetValueW(HKEY_CURRENT_USER, kPersonalizeKey, L"AppsUseLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &lightTheme, &dataSize) == ERROR_SUCCESS) {
        return lightTheme == 0;
    }

    return false;
}

bool ResolveIsDarkTheme() {
    ThemeMode mode = static_cast<ThemeMode>(g_settings.themeMode.load());
    if (mode == ThemeMode::Dark) return true;
    if (mode == ThemeMode::Light) return false;
    return IsSystemDarkTheme();
}

std::wstring GetLangLabel(LANGID langId) {
    WORD primary = PRIMARYLANGID(langId);
    if (primary == LANG_UKRAINIAN) return L"УКР";
    if (primary == LANG_ENGLISH) return L"ENG";
    if (primary == LANG_RUSSIAN) return L"РУС";
    wchar_t buf[16] = {};
    GetLocaleInfoW(MAKELCID(langId, SORT_DEFAULT), LOCALE_SISO639LANGNAME, buf, 16);
    for (wchar_t* p = buf; *p; ++p) *p = std::towupper(*p);
    return buf[0] ? buf : L"LANG";
}

struct UwpChildSearch {
    DWORD fgPid;
    DWORD childTid;
};

BOOL CALLBACK FindUwpChildProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<UwpChildSearch*>(lp);
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (tid != 0 && pid != ctx->fgPid) {
        ctx->childTid = tid;
        return FALSE;
    }
    return TRUE;
}

DWORD GetActiveThreadId(HWND fg) {
    if (!fg) return 0;

    DWORD fgPid = 0;
    DWORD tid = GetWindowThreadProcessId(fg, &fgPid);
    if (!tid) return 0;

    wchar_t cls[64] = {};
    if (GetClassNameW(fg, cls, 64) > 0 && lstrcmpW(cls, L"ApplicationFrameWindow") == 0) {
        UwpChildSearch ctx{fgPid, 0};
        EnumChildWindows(fg, FindUwpChildProc, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.childTid != 0) {
            tid = ctx.childTid;
        }
    }

    GUITHREADINFO gti = {};
    gti.cbSize = sizeof(gti);
    if (GetGUIThreadInfo(tid, &gti) && gti.hwndFocus) {
        DWORD focusTid = GetWindowThreadProcessId(gti.hwndFocus, nullptr);
        if (focusTid != 0) {
            tid = focusTid;
        }
    }

    return tid;
}

DWORD GetActiveLangId(HWND fg, DWORD* outTid = nullptr) {
    DWORD tid = GetActiveThreadId(fg);
    if (outTid) *outTid = tid;
    if (!tid) return 0;
    HKL hkl = GetKeyboardLayout(tid);
    return LOWORD(reinterpret_cast<DWORD_PTR>(hkl));
}

// Fast O(1)-per-pixel separable box blur (3 passes approximate a true Gaussian blur)
void BoxBlurH(const float* src, float* dst, int w, int h, int r) {
    float inv = 1.0f / static_cast<float>(r * 2 + 1);
    for (int y = 0; y < h; ++y) {
        const float* row = src + y * w;
        float* out = dst + y * w;
        float sum = row[0] * static_cast<float>(r + 1);
        for (int i = 1; i <= r; ++i) {
            sum += row[i < w ? i : (w - 1)];
        }
        for (int x = 0; x < w; ++x) {
            out[x] = sum * inv;
            int addIdx = x + r + 1;
            if (addIdx >= w) addIdx = w - 1;
            int remIdx = x - r;
            if (remIdx < 0) remIdx = 0;
            sum += row[addIdx] - row[remIdx];
        }
    }
}

void BoxBlurV(const float* src, float* dst, int w, int h, int r) {
    float inv = 1.0f / static_cast<float>(r * 2 + 1);
    for (int x = 0; x < w; ++x) {
        float sum = src[x] * static_cast<float>(r + 1);
        for (int i = 1; i <= r; ++i) {
            int idx = (i < h ? i : (h - 1)) * w + x;
            sum += src[idx];
        }
        for (int y = 0; y < h; ++y) {
            dst[y * w + x] = sum * inv;
            int addY = y + r + 1;
            if (addY >= h) addY = h - 1;
            int remY = y - r;
            if (remY < 0) remY = 0;
            sum += src[addY * w + x] - src[remY * w + x];
        }
    }
}

void GaussianBlurChannel(std::vector<float>& channel, std::vector<float>& temp, int w, int h, int radius) {
    if (w <= 1 || h <= 1 || radius <= 0) return;
    for (int pass = 0; pass < 3; ++pass) {
        BoxBlurH(channel.data(), temp.data(), w, h, radius);
        BoxBlurV(temp.data(), channel.data(), w, h, radius);
    }
}

float SampleBilinear(const std::vector<float>& buf, int w, int h, float fx, float fy) {
    fx = ClampF(fx, 0.0f, static_cast<float>(w - 1));
    fy = ClampF(fy, 0.0f, static_cast<float>(h - 1));
    int x0 = static_cast<int>(fx);
    int y0 = static_cast<int>(fy);
    int x1 = x0 + 1 < w ? x0 + 1 : x0;
    int y1 = y0 + 1 < h ? y0 + 1 : y0;
    float tx = fx - static_cast<float>(x0);
    float ty = fy - static_cast<float>(y0);

    float c00 = buf[y0 * w + x0];
    float c10 = buf[y0 * w + x1];
    float c01 = buf[y1 * w + x0];
    float c11 = buf[y1 * w + x1];
    float top = c00 + (c10 - c00) * tx;
    float bot = c01 + (c11 - c01) * tx;
    return top + (bot - top) * ty;
}

float RoundedRectSdf(float x, float y, float cx, float cy, float hx, float hy, float r) {
    float px = fabsf(x - cx) - (hx - r);
    float py = fabsf(y - cy) - (hy - r);
    float ox = px > 0.0f ? px : 0.0f;
    float oy = py > 0.0f ? py : 0.0f;
    float outside = sqrtf(ox * ox + oy * oy);
    float inside = (px > py ? px : py);
    if (inside > 0.0f) inside = 0.0f;
    return outside + inside - r;
}

std::unique_ptr<Gdiplus::Font> CreateOsdGdiplusFont(int fontSize) {
    Gdiplus::FontFamily nunito(L"Nunito");
    if (nunito.IsAvailable()) {
        return std::make_unique<Gdiplus::Font>(
            &nunito, static_cast<Gdiplus::REAL>(fontSize),
            Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    }

    Gdiplus::FontFamily nunitoBold(L"Nunito Bold");
    if (nunitoBold.IsAvailable()) {
        return std::make_unique<Gdiplus::Font>(
            &nunitoBold, static_cast<Gdiplus::REAL>(fontSize),
            Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    }

    Gdiplus::FontFamily segoe(L"Segoe UI");
    if (segoe.IsAvailable()) {
        return std::make_unique<Gdiplus::Font>(
            &segoe, static_cast<Gdiplus::REAL>(fontSize),
            Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    }

    return std::make_unique<Gdiplus::Font>(
        Gdiplus::FontFamily::GenericSansSerif(),
        static_cast<Gdiplus::REAL>(fontSize),
        Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
}

bool EnsureBackdropCache(HMONITOR hMon, int pillX, int pillY, int pillW, int pillH) {
    bool needsRecapture = !g_backdropCache.valid ||
                          g_backdropCache.monitor != hMon ||
                          pillX < g_backdropCache.screenX + kBackdropBleed ||
                          pillY < g_backdropCache.screenY + kBackdropBleed ||
                          pillX + pillW > g_backdropCache.screenX + g_backdropCache.width - kBackdropBleed ||
                          pillY + pillH > g_backdropCache.screenY + g_backdropCache.height - kBackdropBleed;

    if (!needsRecapture) {
        return true;
    }

    int capW = (pillW > 560 ? pillW : 560) + kBackdropBleed * 2;
    int capH = (pillH > 120 ? pillH : 120) + kBackdropBleed * 2;
    int capX = pillX + pillW / 2 - capW / 2;
    int capY = pillY + pillH / 2 - capH / 2;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;

    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = capW;
    bmi.bmiHeader.biHeight = -capH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* rawBits = nullptr;
    HBITMAP hBmp = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
    bool ok = false;

    if (memDc && hBmp && rawBits) {
        HGDIOBJ oldBmp = SelectObject(memDc, hBmp);
        // Capture underlying desktop pixels
        BitBlt(memDc, 0, 0, capW, capH, screenDc, capX, capY, SRCCOPY);
        SelectObject(memDc, oldBmp);

        const uint8_t* src = static_cast<const uint8_t*>(rawBits);
        int dw = (capW + 1) / 2;
        int dh = (capH + 1) / 2;
        size_t count = static_cast<size_t>(dw) * static_cast<size_t>(dh);

        g_backdropCache.r.assign(count, 128.0f);
        g_backdropCache.g.assign(count, 128.0f);
        g_backdropCache.b.assign(count, 128.0f);

        // Downsample 2x with 2x2 box average
        for (int dy = 0; dy < dh; ++dy) {
            int sy0 = dy * 2;
            int sy1 = sy0 + 1 < capH ? sy0 + 1 : sy0;
            for (int dx = 0; dx < dw; ++dx) {
                int sx0 = dx * 2;
                int sx1 = sx0 + 1 < capW ? sx0 + 1 : sx0;
                const uint8_t* p00 = src + (sy0 * capW + sx0) * 4;
                const uint8_t* p10 = src + (sy0 * capW + sx1) * 4;
                const uint8_t* p01 = src + (sy1 * capW + sx0) * 4;
                const uint8_t* p11 = src + (sy1 * capW + sx1) * 4;

                size_t idx = static_cast<size_t>(dy) * dw + dx;
                g_backdropCache.b[idx] = (p00[0] + p10[0] + p01[0] + p11[0]) * 0.25f;
                g_backdropCache.g[idx] = (p00[1] + p10[1] + p01[1] + p11[1]) * 0.25f;
                g_backdropCache.r[idx] = (p00[2] + p10[2] + p01[2] + p11[2]) * 0.25f;
            }
        }

        // 3-pass box blur radius 7 at 2x scale => Gaussian sigma ~15px at 1x => CSS blur(30px)
        std::vector<float> tmp(count);
        GaussianBlurChannel(g_backdropCache.r, tmp, dw, dh, 7);
        GaussianBlurChannel(g_backdropCache.g, tmp, dw, dh, 7);
        GaussianBlurChannel(g_backdropCache.b, tmp, dw, dh, 7);

        // Apply CSS saturate(261%) using Rec.709 luminance weights
        for (size_t i = 0; i < count; ++i) {
            float rr = g_backdropCache.r[i];
            float gg = g_backdropCache.g[i];
            float bb = g_backdropCache.b[i];
            float lum = 0.2126f * rr + 0.7152f * gg + 0.0722f * bb;
            g_backdropCache.r[i] = ClampF(lum + kBackdropSaturation * (rr - lum), 0.0f, 255.0f);
            g_backdropCache.g[i] = ClampF(lum + kBackdropSaturation * (gg - lum), 0.0f, 255.0f);
            g_backdropCache.b[i] = ClampF(lum + kBackdropSaturation * (bb - lum), 0.0f, 255.0f);
        }

        g_backdropCache.valid = true;
        g_backdropCache.monitor = hMon;
        g_backdropCache.screenX = capX;
        g_backdropCache.screenY = capY;
        g_backdropCache.width = capW;
        g_backdropCache.height = capH;
        g_backdropCache.downW = dw;
        g_backdropCache.downH = dh;
        ok = true;
    }

    if (hBmp) DeleteObject(hBmp);
    if (memDc) DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return ok;
}

bool RenderOsdSurface(const std::wstring& text, BadgeMode mode) {
    int fontSize = g_settings.fontSize.load();
    bool isDark = ResolveIsDarkTheme();
    float tintAlpha = static_cast<float>(ClampI(g_settings.glassOpacity.load(), 0, 95)) / 100.0f;
    float shadowOpacity = isDark ? 0.34f : 0.20f;

    auto font = CreateOsdGdiplusFont(fontSize);

    bool showDot = (mode == BadgeMode::CapsOn || mode == BadgeMode::CapsOff || mode == BadgeMode::LanguageWithCaps);
    float dotDiameter = ClampF(static_cast<float>(fontSize) * 0.34f, 8.0f, 14.0f);
    float dotGap = showDot ? ClampF(static_cast<float>(fontSize) * 0.36f, 9.0f, 14.0f) : 0.0f;

    // 1. Measure exact rendered ink pixel bounds on a scratch ARGB buffer so uppercase
    //    labels (with zero descenders) are centered to the exact pixel both X and Y.
    Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
    fmt.SetFormatFlags(fmt.GetFormatFlags() | Gdiplus::StringFormatFlagsMeasureTrailingSpaces | Gdiplus::StringFormatFlagsNoWrap);

    float roughW = static_cast<float>(fontSize) * static_cast<float>(text.size() + 2);
    float roughH = static_cast<float>(fontSize) * 2.0f;
    {
        Gdiplus::Bitmap dummy(1, 1, PixelFormat32bppPARGB);
        Gdiplus::Graphics g(&dummy);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        Gdiplus::RectF bounds;
        if (g.MeasureString(text.c_str(), -1, font.get(), Gdiplus::PointF(0.0f, 0.0f), &fmt, &bounds) == Gdiplus::Ok) {
            roughW = bounds.Width;
            roughH = bounds.Height;
        }
    }

    int scratchPad = 20;
    int scratchW = static_cast<int>(ceilf(roughW)) + scratchPad * 2;
    int scratchH = static_cast<int>(ceilf(roughH)) + scratchPad * 2;
    if (scratchW < 64) scratchW = 64;
    if (scratchH < 64) scratchH = 64;

    float inkOffsetX = 0.0f;
    float inkOffsetY = 0.0f;
    float inkW = roughW;
    float inkH = roughH;

    {
        std::vector<uint32_t> scratchBits(static_cast<size_t>(scratchW) * scratchH, 0);
        Gdiplus::Bitmap scratchBmp(scratchW, scratchH, scratchW * 4, PixelFormat32bppPARGB,
                                   reinterpret_cast<BYTE*>(scratchBits.data()));
        Gdiplus::Graphics gs(&scratchBmp);
        gs.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        gs.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        Gdiplus::SolidBrush whiteBrush(Gdiplus::Color(255, 255, 255, 255));
        gs.DrawString(text.c_str(), -1, font.get(),
                      Gdiplus::PointF(static_cast<float>(scratchPad), static_cast<float>(scratchPad)),
                      &fmt, &whiteBrush);

        int minX = scratchW, maxX = -1;
        int minY = scratchH, maxY = -1;
        for (int y = 0; y < scratchH; ++y) {
            const uint32_t* row = scratchBits.data() + static_cast<size_t>(y) * scratchW;
            for (int x = 0; x < scratchW; ++x) {
                if ((row[x] >> 24) >= 16) {
                    if (x < minX) minX = x;
                    if (x > maxX) maxX = x;
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
            }
        }

        if (maxX >= minX && maxY >= minY) {
            inkOffsetX = static_cast<float>(minX - scratchPad);
            inkOffsetY = static_cast<float>(minY - scratchPad);
            inkW = static_cast<float>(maxX - minX + 1);
            inkH = static_cast<float>(maxY - minY + 1);
        }
    }

    float contentW = inkW + (showDot ? (dotDiameter + dotGap) : 0.0f);
    int padX = static_cast<int>(fontSize * 1.15f);
    if (padX < 28) padX = 28;
    int pillW = static_cast<int>(ceilf(contentW)) + padX * 2;
    if (pillW < 142) pillW = 142;

    int pillH = fontSize + 38;
    if (pillH < 64) pillH = 64;

    float radius = kBorderRadiusMax;
    float maxR = static_cast<float>(pillH) * 0.5f;
    if (radius > maxR) radius = maxR;

    // Position pill on active monitor
    RECT monRect = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    HWND fg = GetForegroundWindow();
    HWND hwndOsd = g_hwndOsd.load();
    HMONITOR hMon = MonitorFromWindow(fg ? fg : hwndOsd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        monRect = mi.rcMonitor;
    }

    int pillX = monRect.left + ((monRect.right - monRect.left) - pillW) / 2;
    int pillY = monRect.bottom - pillH - g_settings.offsetY.load();

    int winW = pillW + kShadowPadL + kShadowPadR;
    int winH = pillH + kShadowPadT + kShadowPadB;
    int winX = pillX - kShadowPadL;
    int winY = pillY - kShadowPadT;

    // Capture fresh backdrop only if hidden or monitor/bounds changed (avoids self-capture)
    if (g_animPhase == AnimPhase::Hidden) {
        g_backdropCache.valid = false;
    }
    EnsureBackdropCache(hMon, pillX, pillY, pillW, pillH);

    // Allocate/recreate 32-bit top-down premultiplied ARGB DIB
    g_surface.Release();
    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;

    g_surface.memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = winW;
    bmi.bmiHeader.biHeight = -winH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* rawBits = nullptr;
    g_surface.hBmp = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
    ReleaseDC(nullptr, screenDc);

    if (!g_surface.memDc || !g_surface.hBmp || !rawBits) {
        g_surface.Release();
        return false;
    }

    g_surface.oldBmp = SelectObject(g_surface.memDc, g_surface.hBmp);
    g_surface.bits = static_cast<uint32_t*>(rawBits);
    g_surface.winW = winW;
    g_surface.winH = winH;
    g_surface.winX = winX;
    g_surface.winY = winY;
    std::memset(g_surface.bits, 0, static_cast<size_t>(winW) * winH * 4);

    float pillCx = static_cast<float>(kShadowPadL) + static_cast<float>(pillW) * 0.5f;
    float pillCy = static_cast<float>(kShadowPadT) + static_cast<float>(pillH) * 0.5f;
    float pillHx = static_cast<float>(pillW) * 0.5f;
    float pillHy = static_cast<float>(pillH) * 0.5f;

    // 2. Render blurred soft drop shadow: box-shadow: 0 8px 32px
    int sw = (winW + 1) / 2;
    int sh = (winH + 1) / 2;
    std::vector<float> shadowMask(static_cast<size_t>(sw) * sh, 0.0f);
    std::vector<float> shadowTmp(static_cast<size_t>(sw) * sh, 0.0f);

    for (int sy = 0; sy < sh; ++sy) {
        float fy = static_cast<float>(sy) * 2.0f + 1.0f;
        for (int sx = 0; sx < sw; ++sx) {
            float fx = static_cast<float>(sx) * 2.0f + 1.0f;
            float d = RoundedRectSdf(fx, fy, pillCx, pillCy + kShadowOffsetY, pillHx, pillHy, radius);
            shadowMask[static_cast<size_t>(sy) * sw + sx] = ClampF(0.5f - d, 0.0f, 1.0f);
        }
    }
    // 3-pass box blur radius 8 at 2x scale => Gaussian blur ~32px
    GaussianBlurChannel(shadowMask, shadowTmp, sw, sh, 8);

    // Theme tint target RGB
    const float tintR = isDark ? 20.0f : 255.0f;
    const float tintG = isDark ? 22.0f : 255.0f;
    const float tintB = isDark ? 30.0f : 255.0f;

    // 3. Composite shadow + translucent frosted glass pill (blur + saturate(261%) + theme tint + specular rim)
    for (int y = 0; y < winH; ++y) {
        float fy = static_cast<float>(y) + 0.5f;
        float shadowSy = (fy - 1.0f) * 0.5f;
        float relY = ClampF((fy - static_cast<float>(kShadowPadT)) / static_cast<float>(pillH), 0.0f, 1.0f);

        for (int x = 0; x < winW; ++x) {
            float fx = static_cast<float>(x) + 0.5f;
            float sa = SampleBilinear(shadowMask, sw, sh, (fx - 1.0f) * 0.5f, shadowSy) * shadowOpacity;

            float d = RoundedRectSdf(fx, fy, pillCx, pillCy, pillHx, pillHy, radius);
            float pa = ClampF(0.5f - d, 0.0f, 1.0f);

            if (pa <= 0.0f && sa <= 0.001f) {
                continue;
            }

            uint8_t outR = 0;
            uint8_t outG = 0;
            uint8_t outB = 0;
            uint8_t outA = 0;

            if (pa > 0.0f) {
                float br = isDark ? 28.0f : 232.0f;
                float bg = isDark ? 30.0f : 235.0f;
                float bb = isDark ? 38.0f : 242.0f;

                if (g_backdropCache.valid) {
                    float bx = static_cast<float>(winX + x - g_backdropCache.screenX) * 0.5f;
                    float by = static_cast<float>(winY + y - g_backdropCache.screenY) * 0.5f;
                    br = SampleBilinear(g_backdropCache.r, g_backdropCache.downW, g_backdropCache.downH, bx, by);
                    bg = SampleBilinear(g_backdropCache.g, g_backdropCache.downW, g_backdropCache.downH, bx, by);
                    bb = SampleBilinear(g_backdropCache.b, g_backdropCache.downW, g_backdropCache.downH, bx, by);
                }

                // Translucent theme tint over blurred backdrop
                float pr = br * (1.0f - tintAlpha) + tintR * tintAlpha;
                float pg = bg * (1.0f - tintAlpha) + tintG * tintAlpha;
                float pb = bb * (1.0f - tintAlpha) + tintB * tintAlpha;

                if (isDark) {
                    // Subtle vertical glass sheen so dark glass still has a sleek surface on pure #000000
                    float sheen = (1.0f - relY) * 0.05f;
                    pr += (255.0f - pr) * sheen;
                    pg += (255.0f - pg) * sheen;
                    pb += (255.0f - pb) * sheen;

                    // Crisp dark-mode glass specular rim
                    if (d > -1.5f && d < 0.5f) {
                        float rimProfile = 1.0f - ClampF(fabsf(d + 0.5f) / 1.0f, 0.0f, 1.0f);
                        float topBias = 1.0f - relY;
                        float rimStrength = rimProfile * (0.09f + 0.21f * topBias);
                        pr += (255.0f - pr) * rimStrength;
                        pg += (255.0f - pg) * rimStrength;
                        pb += (255.0f - pb) * rimStrength;
                    }
                } else {
                    // Light-mode inner specular rim + ultra-subtle outer contour so it stays defined on pure #FFFFFF
                    if (d > -1.9f && d < 0.5f) {
                        float innerRim = 1.0f - ClampF(fabsf(d + 0.85f) / 1.05f, 0.0f, 1.0f);
                        float topBias = 1.0f - relY;
                        float rimStrength = innerRim * (0.20f + 0.42f * topBias);
                        pr += (255.0f - pr) * rimStrength;
                        pg += (255.0f - pg) * rimStrength;
                        pb += (255.0f - pb) * rimStrength;

                        if (d > -0.6f) {
                            float outerContour = 1.0f - ClampF(fabsf(d + 0.05f) / 0.55f, 0.0f, 1.0f);
                            float darken = outerContour * 0.055f;
                            pr *= (1.0f - darken);
                            pg *= (1.0f - darken);
                            pb *= (1.0f - darken);
                        }
                    }
                }

                // Porter-Duff source-over: glass pill over drop shadow
                float finalA = pa + sa * (1.0f - pa);
                outR = static_cast<uint8_t>(ClampI(static_cast<int>(pr * pa + 0.5f), 0, 255));
                outG = static_cast<uint8_t>(ClampI(static_cast<int>(pg * pa + 0.5f), 0, 255));
                outB = static_cast<uint8_t>(ClampI(static_cast<int>(pb * pa + 0.5f), 0, 255));
                outA = static_cast<uint8_t>(ClampI(static_cast<int>(finalA * 255.0f + 0.5f), 0, 255));
            } else {
                outA = static_cast<uint8_t>(ClampI(static_cast<int>(sa * 255.0f + 0.5f), 0, 255));
            }

            g_surface.bits[y * winW + x] =
                (static_cast<uint32_t>(outA) << 24) |
                (static_cast<uint32_t>(outR) << 16) |
                (static_cast<uint32_t>(outG) << 8) |
                static_cast<uint32_t>(outB);
        }
    }

    // 4. Draw crisp Nunito Bold (700) typography and optional Caps status dot centered by exact ink bounds
    {
        Gdiplus::Bitmap bmp(winW, winH, winW * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(g_surface.bits));
        Gdiplus::Graphics g(&bmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);

        float startX = pillCx - contentW * 0.5f;
        float targetInkLeft = startX;

        if (showDot) {
            float dotY = pillCy - dotDiameter * 0.5f;
            Gdiplus::Color dotColor;
            if (mode == BadgeMode::CapsOff) {
                dotColor = isDark ? Gdiplus::Color(195, 148, 155, 170)
                                  : Gdiplus::Color(190, 122, 128, 140);
            } else {
                dotColor = isDark ? Gdiplus::Color(250, 255, 184, 36)
                                  : Gdiplus::Color(245, 240, 142, 10);
            }

            if (mode == BadgeMode::CapsOn || mode == BadgeMode::LanguageWithCaps) {
                Gdiplus::Color glowColor = isDark ? Gdiplus::Color(80, 255, 184, 36)
                                                  : Gdiplus::Color(68, 245, 148, 12);
                Gdiplus::SolidBrush glowBrush(glowColor);
                g.FillEllipse(&glowBrush, startX - 2.5f, dotY - 2.5f, dotDiameter + 5.0f, dotDiameter + 5.0f);
            }

            Gdiplus::SolidBrush dotBrush(dotColor);
            g.FillEllipse(&dotBrush, startX, dotY, dotDiameter, dotDiameter);
            targetInkLeft = startX + dotDiameter + dotGap;
        }

        float targetInkTop = pillCy - inkH * 0.5f;
        float drawX = roundf(targetInkLeft - inkOffsetX);
        float drawY = roundf(targetInkTop - inkOffsetY);

        // Subtle ambient glyph shadow/halo so transparent glass remains 100% readable on any background
        Gdiplus::Color haloColor = isDark ? Gdiplus::Color(36, 0, 0, 0)
                                          : Gdiplus::Color(42, 255, 255, 255);
        Gdiplus::SolidBrush haloBrush(haloColor);
        const float offsets[4][2] = {{-1.0f, 1.0f}, {1.0f, 1.0f}, {0.0f, 2.0f}, {0.0f, 1.0f}};
        for (const auto& off : offsets) {
            g.DrawString(text.c_str(), -1, font.get(),
                         Gdiplus::PointF(drawX + off[0], drawY + off[1]), &fmt, &haloBrush);
        }

        Gdiplus::Color textColor;
        if (isDark) {
            textColor = (mode == BadgeMode::CapsOff)
                            ? Gdiplus::Color(210, 190, 196, 210)
                            : Gdiplus::Color(248, 255, 255, 255);
        } else {
            textColor = (mode == BadgeMode::CapsOff)
                            ? Gdiplus::Color(205, 68, 74, 86)
                            : Gdiplus::Color(240, 18, 20, 28);
        }

        Gdiplus::SolidBrush textBrush(textColor);
        g.DrawString(text.c_str(), -1, font.get(), Gdiplus::PointF(drawX, drawY), &fmt, &textBrush);
    }

    return true;
}

void BlitOsdFrame(float alpha, int yOffsetPx, bool ensureShown) {
    HWND hwndOsd = g_hwndOsd.load();
    if (!hwndOsd || !g_surface.memDc) return;

    BYTE byteAlpha = static_cast<BYTE>(ClampI(static_cast<int>(alpha * 255.0f + 0.5f), 0, 255));
    POINT ptDst = {g_surface.winX, g_surface.winY + yOffsetPx};
    SIZE sz = {g_surface.winW, g_surface.winH};
    POINT ptSrc = {0, 0};

    BLENDFUNCTION blend = {};
    blend.BlendOp = AC_SRC_OVER;
    blend.BlendFlags = 0;
    blend.SourceConstantAlpha = byteAlpha;
    blend.AlphaFormat = AC_SRC_ALPHA;

    HDC screenDc = GetDC(nullptr);
    if (screenDc) {
        UpdateLayeredWindow(hwndOsd, screenDc, &ptDst, &sz, g_surface.memDc, &ptSrc, 0, &blend, ULW_ALPHA);
        ReleaseDC(nullptr, screenDc);
    }

    if (ensureShown) {
        SetWindowPos(hwndOsd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

UINT GetHoldDurationMs() {
    int total = g_settings.durationMs.load();
    int hold = total - static_cast<int>(kAnimInMs + kAnimOutMs) + 50;
    if (hold < 140) hold = 140;
    return static_cast<UINT>(hold);
}

void OnAnimTick() {
    HWND hwndOsd = g_hwndOsd.load();
    if (!hwndOsd) return;

    ULONGLONG now = GetTickCount64();

    if (g_animPhase == AnimPhase::FadeIn) {
        float t = ClampF(static_cast<float>(now - g_animStartTick) / static_cast<float>(kAnimInMs), 0.0f, 1.0f);
        float inv = 1.0f - t;
        float eased = 1.0f - inv * inv * inv; // easeOutCubic
        g_currentAlpha = g_animStartAlpha + (1.0f - g_animStartAlpha) * eased;
        int dy = static_cast<int>(roundf(kSlideInPx * (1.0f - eased)));
        BlitOsdFrame(g_currentAlpha, dy, false);

        if (t >= 1.0f) {
            KillTimer(hwndOsd, kTimerIdAnim);
            g_animPhase = AnimPhase::Hold;
            g_currentAlpha = 1.0f;
            SetTimer(hwndOsd, kTimerIdHide, GetHoldDurationMs(), nullptr);
        }
    } else if (g_animPhase == AnimPhase::FadeOut) {
        float t = ClampF(static_cast<float>(now - g_animStartTick) / static_cast<float>(kAnimOutMs), 0.0f, 1.0f);
        float eased = t * t * t; // easeInCubic
        g_currentAlpha = g_animStartAlpha * (1.0f - eased);
        int dy = static_cast<int>(roundf(kSlideOutPx * eased));
        BlitOsdFrame(g_currentAlpha, dy, false);

        if (t >= 1.0f) {
            KillTimer(hwndOsd, kTimerIdAnim);
            g_animPhase = AnimPhase::Hidden;
            g_currentAlpha = 0.0f;
            ShowWindow(hwndOsd, SW_HIDE);
            g_backdropCache.valid = false;
        }
    } else {
        KillTimer(hwndOsd, kTimerIdAnim);
    }
}

void ShowOsd(const std::wstring& text, BadgeMode mode) {
    HWND hwndOsd = g_hwndOsd.load();
    if (!hwndOsd) return;

    AnimPhase prevPhase = g_animPhase;
    if (!RenderOsdSurface(text, mode)) return;

    if (prevPhase == AnimPhase::Hidden) {
        g_animPhase = AnimPhase::FadeIn;
        g_animStartTick = GetTickCount64();
        g_animStartAlpha = 0.0f;
        g_currentAlpha = 0.12f;
        KillTimer(hwndOsd, kTimerIdHide);
        BlitOsdFrame(g_currentAlpha, static_cast<int>(kSlideInPx), true);
        SetTimer(hwndOsd, kTimerIdAnim, 16, nullptr);
    } else if (prevPhase == AnimPhase::FadeOut) {
        g_animPhase = AnimPhase::FadeIn;
        g_animStartTick = GetTickCount64();
        g_animStartAlpha = g_currentAlpha;
        KillTimer(hwndOsd, kTimerIdHide);
        BlitOsdFrame(g_currentAlpha, 0, true);
        SetTimer(hwndOsd, kTimerIdAnim, 16, nullptr);
    } else if (prevPhase == AnimPhase::FadeIn) {
        int dy = static_cast<int>(roundf(kSlideInPx * (1.0f - g_currentAlpha)));
        BlitOsdFrame(g_currentAlpha, dy, true);
    } else {
        // Already in Hold: update immediately and extend hold timer
        g_currentAlpha = 1.0f;
        BlitOsdFrame(1.0f, 0, true);
        SetTimer(hwndOsd, kTimerIdHide, GetHoldDurationMs(), nullptr);
    }
}

void ShowLanguageOsd(LANGID langId) {
    std::wstring label = GetLangLabel(langId);
    bool capsOn = (GetKeyState(VK_CAPITAL) & 1) != 0;
    if (g_settings.showCapsLock.load() && capsOn) {
        ShowOsd(label + L" · CAPS", BadgeMode::LanguageWithCaps);
    } else {
        ShowOsd(label, BadgeMode::Language);
    }
}

bool IsFocusedElementEditable(HWND fg, DWORD activeTid, std::vector<int>* outRuntimeId) {
    if (outRuntimeId) {
        outRuntimeId->clear();
    }

    // 1. UI Automation check (Chrome/Edge/Firefox, Electron/VS Code/Discord, WinUI/UWP, Qt/Telegram, WPF, Win32)
    if (g_uia) {
        IUIAutomationElement* rawElem = nullptr;
        if (SUCCEEDED(g_uia->GetFocusedElement(&rawElem)) && rawElem) {
            ComPtr<IUIAutomationElement> elem(rawElem);

            BOOL isEnabled = FALSE;
            if (FAILED(elem->get_CurrentIsEnabled(&isEnabled)) || !isEnabled) {
                return false;
            }

            if (outRuntimeId) {
                SAFEARRAY* sa = nullptr;
                if (SUCCEEDED(elem->GetRuntimeId(&sa)) && sa) {
                    LONG lb = 0, ub = -1;
                    if (SUCCEEDED(SafeArrayGetLBound(sa, 1, &lb)) &&
                        SUCCEEDED(SafeArrayGetUBound(sa, 1, &ub)) && ub >= lb) {
                        int* data = nullptr;
                        if (SUCCEEDED(SafeArrayAccessData(sa, reinterpret_cast<void**>(&data))) && data) {
                            outRuntimeId->assign(data, data + (ub - lb + 1));
                            SafeArrayUnaccessData(sa);
                        }
                    }
                    SafeArrayDestroy(sa);
                }
            }

            CONTROLTYPEID ctrlType = 0;
            elem->get_CurrentControlType(&ctrlType);

            bool hasValuePattern = false;
            bool valueIsReadOnly = false;
            IUIAutomationValuePattern* rawValPat = nullptr;
            if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&rawValPat))) && rawValPat) {
                ComPtr<IUIAutomationValuePattern> valPat(rawValPat);
                hasValuePattern = true;
                BOOL ro = FALSE;
                if (SUCCEEDED(valPat->get_CurrentIsReadOnly(&ro))) {
                    valueIsReadOnly = (ro != FALSE);
                }
            }

            if (ctrlType == UIA_EditControlTypeId) {
                return !(hasValuePattern && valueIsReadOnly);
            }

            if (ctrlType == UIA_ComboBoxControlTypeId) {
                return hasValuePattern && !valueIsReadOnly;
            }

            if (ctrlType == UIA_DocumentControlTypeId) {
                if (hasValuePattern) {
                    return !valueIsReadOnly;
                }

                IUIAutomationTextPattern2* rawTextPat2 = nullptr;
                if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&rawTextPat2))) && rawTextPat2) {
                    ComPtr<IUIAutomationTextPattern2> textPat2(rawTextPat2);
                    BOOL isActive = FALSE;
                    IUIAutomationTextRange* rawCaretRange = nullptr;
                    if (SUCCEEDED(textPat2->GetCaretRange(&isActive, &rawCaretRange)) && isActive && rawCaretRange) {
                        ComPtr<IUIAutomationTextRange> caretRange(rawCaretRange);
                        VARIANT v;
                        VariantInit(&v);
                        bool isReadOnlyAttr = false;
                        if (SUCCEEDED(caretRange->GetAttributeValue(UIA_IsReadOnlyAttributeId, &v))) {
                            if (v.vt == VT_BOOL && v.boolVal == VARIANT_TRUE) {
                                isReadOnlyAttr = true;
                            }
                            VariantClear(&v);
                        }
                        if (!isReadOnlyAttr) {
                            return true;
                        }
                    }
                }
            }

            if (hasValuePattern && !valueIsReadOnly) {
                IUIAutomationTextPattern2* rawTextPat2 = nullptr;
                if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&rawTextPat2))) && rawTextPat2) {
                    ComPtr<IUIAutomationTextPattern2> textPat2(rawTextPat2);
                    BOOL isActive = FALSE;
                    IUIAutomationTextRange* rawCaretRange = nullptr;
                    if (SUCCEEDED(textPat2->GetCaretRange(&isActive, &rawCaretRange)) && isActive && rawCaretRange) {
                        ComPtr<IUIAutomationTextRange> caretRange(rawCaretRange);
                        return true;
                    }
                }
            }
        }
    }

    // 2. Fallback: classic Win32 caret check (GetGUIThreadInfo)
    if (activeTid != 0) {
        GUITHREADINFO gti = {};
        gti.cbSize = sizeof(gti);
        if (GetGUIThreadInfo(activeTid, &gti) && gti.hwndCaret != nullptr) {
            bool hasRect = (gti.rcCaret.right > gti.rcCaret.left) ||
                           (gti.rcCaret.bottom > gti.rcCaret.top);
            if (hasRect || (gti.flags & GUI_CARETBLINKING)) {
                wchar_t cls[64] = {};
                GetClassNameW(gti.hwndCaret, cls, 64);
                if (lstrcmpiW(cls, L"Edit") == 0) {
                    LONG_PTR style = GetWindowLongPtrW(gti.hwndCaret, GWL_STYLE);
                    if (style & ES_READONLY) {
                        return false;
                    }
                }
                return true;
            }
        }
    }

    // 3. Classic Windows console (cmd.exe / powershell.exe)
    if (fg) {
        wchar_t cls[64] = {};
        if (GetClassNameW(fg, cls, 64) > 0 && lstrcmpW(cls, L"ConsoleWindowClass") == 0) {
            return true;
        }
    }

    return false;
}

void CheckTextInputFocus(bool fromClick, bool fromCaret) {
    if (!g_settings.showOnTextFocus.load()) {
        g_wasInTextInput = false;
        return;
    }

    HWND fg = GetForegroundWindow();
    if (!fg || fg == g_hwndOsd.load()) {
        g_wasInTextInput = false;
        return;
    }

    DWORD activeTid = 0;
    DWORD langId = GetActiveLangId(fg, &activeTid);
    if (!langId) {
        return;
    }

    std::vector<int> runtimeId;
    if (!IsFocusedElementEditable(fg, activeTid, &runtimeId)) {
        g_wasInTextInput = false;
        g_lastFocusRuntimeId.clear();
        return;
    }

    ULONGLONG now = GetTickCount64();
    bool enteredTextInput = !g_wasInTextInput;
    bool elementChanged = !runtimeId.empty() && runtimeId != g_lastFocusRuntimeId;
    bool windowChanged = (fg != g_lastTextFocusHwnd);
    bool clickCooldownElapsed = fromClick && (now - g_lastFocusPopupTick >= 2000);
    bool caretReappeared = fromCaret && (now - g_lastFocusPopupTick >= 1500);

    if (enteredTextInput || elementChanged || windowChanged || clickCooldownElapsed || caretReappeared) {
        if (now - g_lastLangPopupTick >= 250) {
            g_lastFocusPopupTick = now;
            g_lastLangId = langId;
            ShowLanguageOsd(static_cast<LANGID>(langId));
        }
    }

    g_wasInTextInput = true;
    g_lastFocusRuntimeId = std::move(runtimeId);
    g_lastTextFocusHwnd = fg;
}

void ScheduleFocusCheck(bool fromClick, bool fromCaret) {
    HWND hwndOsd = g_hwndOsd.load();
    if (!hwndOsd || !g_settings.showOnTextFocus.load()) return;
    if (fromClick) g_pendingClickEvent = true;
    if (fromCaret) g_pendingCaretEvent = true;
    SetTimer(hwndOsd, kTimerIdFocusDebounce, 45, nullptr);
}

void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG, DWORD, DWORD) {
    HWND hwndOsd = g_hwndOsd.load();
    if (!g_settings.showOnTextFocus.load() || !hwndOsd) return;
    if (hwnd == hwndOsd) return;

    if (event == EVENT_OBJECT_CREATE || event == EVENT_OBJECT_SHOW) {
        if (idObject != OBJID_CARET) return;
        ScheduleFocusCheck(false, true);
        return;
    }

    if (event == EVENT_OBJECT_FOCUS || event == EVENT_SYSTEM_FOREGROUND) {
        ScheduleFocusCheck(false, false);
    }
}

void OnPollTick() {
    // 1. Keyboard layout change check
    HWND fg = GetForegroundWindow();
    if (fg && fg != g_hwndOsd.load()) {
        DWORD langId = GetActiveLangId(fg);
        if (langId != 0) {
            if (g_lastLangId != 0 && langId != g_lastLangId) {
                g_lastLangPopupTick = GetTickCount64();
                ShowLanguageOsd(static_cast<LANGID>(langId));
            }
            g_lastLangId = langId;
        }
    }

    // 2. Caps Lock toggle check
    bool capsLock = (GetKeyState(VK_CAPITAL) & 1) != 0;
    if (capsLock != g_lastCapsLock) {
        g_lastCapsLock = capsLock;
        if (g_settings.showCapsLock.load()) {
            ShowOsd(capsLock ? L"CAPS ON" : L"CAPS OFF",
                    capsLock ? BadgeMode::CapsOn : BadgeMode::CapsOff);
        }
    }

    // 3. Mouse click release check for placing cursor in an already-focused text field
    if (g_settings.showOnTextFocus.load()) {
        bool lbtnDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        if (g_prevLbtnDown && !lbtnDown) {
            ScheduleFocusCheck(true, false);
        }
        g_prevLbtnDown = lbtnDown;
    } else {
        g_wasInTextInput = false;
        g_prevLbtnDown = false;
    }
}

LRESULT CALLBACK OsdWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case kMsgPreviewOsd: {
            LANGID langId = static_cast<LANGID>(g_lastLangId ? g_lastLangId : MAKELANGID(LANG_UKRAINIAN, SUBLANG_DEFAULT));
            if (HWND fg = GetForegroundWindow(); fg && fg != hwnd) {
                if (DWORD activeLang = GetActiveLangId(fg)) {
                    langId = static_cast<LANGID>(activeLang);
                }
            }
            ShowLanguageOsd(langId);
            return 0;
        }
        case WM_TIMER:
            if (wp == kTimerIdHide) {
                KillTimer(hwnd, kTimerIdHide);
                if (g_animPhase == AnimPhase::Hold) {
                    g_animPhase = AnimPhase::FadeOut;
                    g_animStartTick = GetTickCount64();
                    g_animStartAlpha = g_currentAlpha;
                    SetTimer(hwnd, kTimerIdAnim, 16, nullptr);
                }
            } else if (wp == kTimerIdAnim) {
                OnAnimTick();
            } else if (wp == kTimerIdPoll) {
                OnPollTick();
            } else if (wp == kTimerIdFocusDebounce) {
                KillTimer(hwnd, kTimerIdFocusDebounce);
                bool fromClick = g_pendingClickEvent;
                bool fromCaret = g_pendingCaretEvent;
                g_pendingClickEvent = false;
                g_pendingCaretEvent = false;
                CheckTextInputFocus(fromClick, fromCaret);
            }
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kTimerIdHide);
            KillTimer(hwnd, kTimerIdAnim);
            KillTimer(hwnd, kTimerIdPoll);
            KillTimer(hwnd, kTimerIdFocusDebounce);
            g_hwndOsd.store(nullptr);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void WorkerLoop() {
    g_workerThreadId.store(GetCurrentThreadId());

    MSG msg;
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    Gdiplus::GdiplusStartupInput gdiplusStartupInput;
    ULONG_PTR gdiplusToken = 0;
    bool gdiplusOk = (Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, nullptr) == Gdiplus::Ok);

    bool comInitialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    if (comInitialized) {
        IUIAutomation* rawUia = nullptr;
        if (SUCCEEDED(CoCreateInstance(
                CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                IID_IUIAutomation, reinterpret_cast<void**>(&rawUia))) && rawUia) {
            g_uia.Reset(rawUia);
        }
    }

    WNDCLASSW wc = {};
    wc.lpfnWndProc = OsdWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"WhLangOsdClass";
    RegisterClassW(&wc);

    HWND hwndOsd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        wc.lpszClassName, L"", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    g_hwndOsd.store(hwndOsd);

    if (hwndOsd && gdiplusOk && g_running.load()) {
        g_animPhase = AnimPhase::Hidden;
        g_currentAlpha = 0.0f;
        g_backdropCache.valid = false;

        g_lastCapsLock = (GetKeyState(VK_CAPITAL) & 1) != 0;
        if (HWND fg = GetForegroundWindow()) {
            g_lastLangId = GetActiveLangId(fg);
        }
        g_wasInTextInput = false;
        g_lastFocusRuntimeId.clear();
        g_lastTextFocusHwnd = nullptr;
        g_prevLbtnDown = false;
        g_pendingClickEvent = false;
        g_pendingCaretEvent = false;

        HWINEVENTHOOK hHookFg = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
            nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);
        HWINEVENTHOOK hHookCaret = SetWinEventHook(
            EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW,
            nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);
        HWINEVENTHOOK hHookFocus = SetWinEventHook(
            EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS,
            nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);

        SetTimer(hwndOsd, kTimerIdPoll, 80, nullptr);

        while (g_running.load() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (hHookFg) UnhookWinEvent(hHookFg);
        if (hHookCaret) UnhookWinEvent(hHookCaret);
        if (hHookFocus) UnhookWinEvent(hHookFocus);
    }

    if (HWND remaining = g_hwndOsd.exchange(nullptr)) {
        DestroyWindow(remaining);
    }

    g_surface.Release();
    g_backdropCache.valid = false;

    g_uia.Reset();
    if (comInitialized) {
        CoUninitialize();
    }

    if (gdiplusOk) {
        Gdiplus::GdiplusShutdown(gdiplusToken);
    }

    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    g_workerThreadId.store(0);
}

BOOL Wh_ModInit() {
    LoadSettings();
    g_running.store(true);
    g_thread = std::thread(WorkerLoop);
    return TRUE;
}

void Wh_ModUninit() {
    g_running.store(false);
    if (HWND hwndOsd = g_hwndOsd.load()) {
        PostMessageW(hwndOsd, WM_CLOSE, 0, 0);
    } else if (DWORD tid = g_workerThreadId.load(); tid != 0) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (g_thread.joinable()) {
        g_thread.join();
    }
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    if (HWND hwndOsd = g_hwndOsd.load()) {
        PostMessageW(hwndOsd, kMsgPreviewOsd, 0, 0);
    }
}
