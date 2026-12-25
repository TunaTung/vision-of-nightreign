#include "overlay.h"

#include <Windows.h>
#include <objidl.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <string>
#include <thread>

// gdiplus.h references unqualified min/max in some Windows SDK headers even under NOMINMAX.
#ifndef max
#define max(a, b) (((a) > (b)) ? (a) : (b))
#define VON_TEMP_MAX
#endif
#ifndef min
#define min(a, b) (((a) < (b)) ? (a) : (b))
#define VON_TEMP_MIN
#endif
#include <gdiplus.h>
#ifdef VON_TEMP_MAX
#undef max
#undef VON_TEMP_MAX
#endif
#ifdef VON_TEMP_MIN
#undef min
#undef VON_TEMP_MIN
#endif

#pragma comment(lib, "gdiplus.lib")

namespace nightreign {

static std::string GetModuleDir()
{
    char path[MAX_PATH] = {};
    HMODULE hm = nullptr;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&GetModuleDir),
            &hm) && hm)
    {
        GetModuleFileNameA(hm, path, MAX_PATH);
        return std::filesystem::path(path).parent_path().string();
    }
    return ".";
}

static std::string GetConfigPath()
{
    return GetModuleDir() + "\\VisionOfNightreign.ini";
}

static std::string GetLogPath()
{
    return GetModuleDir() + "\\VisionOfNightreign.log";
}

static void Log(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    auto now = std::chrono::system_clock::now();
    std::time_t now_c = std::chrono::system_clock::to_time_t(now);
    std::tm parts{};
    localtime_s(&parts, &now_c);

    std::ofstream logFile(GetLogPath(), std::ios::app);
    if (logFile.is_open()) {
        logFile << "[" << std::put_time(&parts, "%H:%M:%S") << "] [GDI+ Overlay] " << buf << "\n";
    }
}

// Thread-safe settings (read/written under g_Mutex or atomic).
static std::mutex g_Mutex;
static float g_Alpha = 0.68f;
static float g_UIScale = 0.72f;
static float g_FontScale = 0.90f;
static float g_PosX = 40.0f;
static float g_PosY = 141.0f;
static bool  g_AlwaysShowStagger = true;
static bool  g_AlwaysShowEffects = false;
static bool  g_ShowNumericalValues = true;
static int   g_MenuKeyVSC = VK_OEM_3;
static bool  g_ShowSettings = false;
static bool  g_SettingsDirty = false;
static EnemyStatus g_LatestStatus{};

static std::atomic<bool> g_StopRequested{ false };
static std::thread       g_UiThread;
static DWORD             g_UiThreadId = 0;
static HWND              g_OverlayHwnd = nullptr;
static HWND              g_SettingsHwnd = nullptr;
static HWND              g_GameHwnd = nullptr;
static bool              g_OverlayVisible = false;
static bool              g_LastHadData = false;
static EnemyStatus       g_LastRendered{};
static int               g_LastClientW = 0;
static int               g_LastClientH = 0;
static int               g_LastScreenX = -99999;
static int               g_LastScreenY = -99999;
static int               g_LastBmpW = 0;
static int               g_LastBmpH = 0;
static bool              g_LastShowSettings = false;

static void LoadSettings()
{
    std::string path = GetConfigPath();
    if (!std::filesystem::exists(path)) return;
    auto readInt = [&](const char* key, int def) {
        return GetPrivateProfileIntA("Settings", key, def, path.c_str());
    };
    auto readFloat = [&](const char* key, const char* def) {
        char buf[64] = {};
        GetPrivateProfileStringA("Settings", key, def, buf, 64, path.c_str());
        try { return std::stof(buf); } catch (...) { return std::stof(def); }
    };
    std::lock_guard<std::mutex> lock(g_Mutex);
    g_Alpha = std::clamp(readFloat("Opacity", "0.68"), 0.15f, 1.0f);
    g_UIScale = std::clamp(readFloat("UIScale", "0.72"), 0.4f, 2.5f);
    g_FontScale = std::clamp(readFloat("FontScale", "0.90"), 0.5f, 2.0f);
    g_PosX = readFloat("PosX", "40.0");
    g_PosY = readFloat("PosY", "141.0");
    g_AlwaysShowStagger = readInt("AlwaysShowStagger", 1) != 0;
    g_AlwaysShowEffects = readInt("AlwaysShowEffects", 0) != 0;
    g_ShowNumericalValues = readInt("ShowNumericalValues", 1) != 0;
    g_MenuKeyVSC = readInt("MenuKeyCode", VK_OEM_3);
    g_SettingsDirty = true;
}

static void SaveSettings()
{
    float alpha, uiScale, fontScale, posX, posY;
    bool alwaysStagger, alwaysEffects, showVals;
    int menuKey;
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        alpha = g_Alpha;
        uiScale = g_UIScale;
        fontScale = g_FontScale;
        posX = g_PosX;
        posY = g_PosY;
        alwaysStagger = g_AlwaysShowStagger;
        alwaysEffects = g_AlwaysShowEffects;
        showVals = g_ShowNumericalValues;
        menuKey = g_MenuKeyVSC;
    }
    std::string path = GetConfigPath();
    auto writeStr = [&](const char* key, const std::string& val) {
        WritePrivateProfileStringA("Settings", key, val.c_str(), path.c_str());
    };
    writeStr("Opacity", std::to_string(alpha));
    writeStr("UIScale", std::to_string(uiScale));
    writeStr("FontScale", std::to_string(fontScale));
    writeStr("PosX", std::to_string(posX));
    writeStr("PosY", std::to_string(posY));
    writeStr("AlwaysShowStagger", alwaysStagger ? "1" : "0");
    writeStr("AlwaysShowEffects", alwaysEffects ? "1" : "0");
    writeStr("ShowNumericalValues", showVals ? "1" : "0");
    writeStr("MenuKeyCode", std::to_string(menuKey));
}

struct FindWndCtx {
    DWORD pid = 0;
    HWND  best = nullptr;
    int   bestArea = 0;
};

static BOOL CALLBACK EnumGameWindowProc(HWND hwnd, LPARAM lParam)
{
    auto* ctx = reinterpret_cast<FindWndCtx*>(lParam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (hwnd == g_OverlayHwnd || hwnd == g_SettingsHwnd) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return TRUE;

    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return TRUE;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w < 640 || h < 360) return TRUE;

    wchar_t title[256] = {};
    GetWindowTextW(hwnd, title, 256);
    int area = w * h;
    if (wcsstr(title, L"NIGHTREIGN") != nullptr) {
        area += 100000000;
    }
    if (area > ctx->bestArea) {
        ctx->bestArea = area;
        ctx->best = hwnd;
    }
    return TRUE;
}

static HWND FindGameWindow()
{
    FindWndCtx ctx{};
    ctx.pid = GetCurrentProcessId();
    EnumWindows(EnumGameWindowProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.best;
}

static void AddRoundedRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r)
{
    float d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    if (d <= 0.1f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

static void DrawBar(
    Gdiplus::Graphics& g,
    float x, float y, float w, float h,
    float ratio,
    const Gdiplus::Color& fillColor,
    const Gdiplus::Color& bgColor,
    const Gdiplus::Color& borderColor)
{
    ratio = std::clamp(ratio, 0.0f, 1.0f);
    float radius = std::min(h * 0.35f, 3.0f);

    Gdiplus::GraphicsPath bgPath;
    AddRoundedRectPath(bgPath, x, y, w, h, radius);
    Gdiplus::SolidBrush bgBrush(bgColor);
    g.FillPath(&bgBrush, &bgPath);

    float fw = w * ratio;
    if (fw > 1.0f) {
        Gdiplus::GraphicsPath fgPath;
        AddRoundedRectPath(fgPath, x, y, fw, h, radius);
        Gdiplus::SolidBrush fgBrush(fillColor);
        g.FillPath(&fgBrush, &fgPath);
    }

    Gdiplus::Pen borderPen(borderColor, 1.0f);
    g.DrawPath(&borderPen, &bgPath);
}

static std::wstring ToWide(const char* s)
{
    if (!s || !*s) return L"";
    int len = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (len <= 1) return L"";
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), len - 1);
    return out;
}

static bool StatusEqual(const EnemyStatus& a, const EnemyStatus& b)
{
    if (a.valid != b.valid || a.hp != b.hp || a.maxHp != b.maxHp) return false;
    if (static_cast<int>(std::lround(a.stagger)) != static_cast<int>(std::lround(b.stagger))) return false;
    if (static_cast<int>(std::lround(a.maxStagger)) != static_cast<int>(std::lround(b.maxStagger))) return false;
    for (int i = 0; i < 7; i++) {
        if (a.effects[i].current != b.effects[i].current || a.effects[i].max != b.effects[i].max) return false;
    }
    return true;
}

static void RenderOverlayBitmap(
    HWND hwnd,
    const EnemyStatus& rawStatus,
    int clientW, int clientH,
    int screenX, int screenY,
    float alpha, float uiScale, float fontScale,
    bool alwaysStagger, bool alwaysEffects, bool showVals,
    bool showSettings)
{
    static const Gdiplus::Color kStatusColors[7] = {
        Gdiplus::Color(255, 115, 166,  38), // Poison
        Gdiplus::Color(255, 191,  64,  26), // Rot
        Gdiplus::Color(255, 217,  26,  26), // Bleed
        Gdiplus::Color(255, 140, 140, 115), // Blight
        Gdiplus::Color(255, 102, 179, 230), // Frost
        Gdiplus::Color(255, 128, 102, 191), // Sleep
        Gdiplus::Color(255, 242, 179,  26), // Madness
    };
    static const wchar_t* kStatusNames[7] = {
        L"Poison", L"Rot", L"Bleed", L"Blight", L"Frost", L"Sleep", L"Madness"
    };

    EnemyStatus st = rawStatus;
    bool isPreview = false;
    if (!st.valid && showSettings) {
        st.valid = true;
        st.hp = 6800;
        st.maxHp = 10000;
        st.stagger = 42.0f;
        st.maxStagger = 120.0f;
        isPreview = true;
    }
    (void)clientW;

    float baseScale = (static_cast<float>(clientH) / 1080.0f) * uiScale;
    baseScale = std::max(baseScale, 0.35f);

    float padX = 12.0f * baseScale;
    float padY = 10.0f * baseScale;
    float contentW = 320.0f * baseScale;
    int bmpW = std::max(120, static_cast<int>(std::ceil(contentW + padX * 2.0f)));

    float fontPx = std::max(10.0f, 15.0f * baseScale * fontScale);
    float rowLabelH = fontPx * 1.32f;
    float hpBarH = std::max(5.0f, 11.0f * baseScale);
    float poiseBarH = std::max(4.0f, 7.0f * baseScale);
    float effBarH = std::max(3.0f, 5.0f * baseScale);
    float gap = std::max(3.0f, 5.0f * baseScale);

    bool showPoise = alwaysStagger || st.stagger > 0.0f;
    int effCount = 0;
    for (int i = 0; i < 7; i++) {
        if (alwaysEffects || st.effects[i].current > 0) effCount++;
    }

    float totalH = padY * 2.0f + rowLabelH + hpBarH;
    if (showPoise) {
        totalH += gap + rowLabelH + poiseBarH;
    }
    if (effCount > 0) {
        totalH += gap * 2.0f + 1.0f;
        totalH += effCount * (rowLabelH + effBarH + gap);
    }
    int bmpH = std::max(40, static_cast<int>(std::ceil(totalH)));

    BYTE a255 = static_cast<BYTE>(std::clamp(alpha, 0.15f, 1.0f) * 255.0f);
    BYTE bgA = static_cast<BYTE>(std::clamp(alpha * (showSettings ? 0.72f : 0.42f), 0.10f, 0.90f) * 255.0f);
    BYTE barBgA = static_cast<BYTE>(std::clamp(alpha * 0.75f, 0.25f, 0.95f) * 255.0f);
    BYTE brdA = static_cast<BYTE>(showSettings ? 160 : 75);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = bmpW;
    bmi.bmiHeader.biHeight = -bmpH; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screenDC = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(screenDC);
    void* bits = nullptr;
    HBITMAP hBmp = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hBmp || !bits) {
        if (hBmp) DeleteObject(hBmp);
        DeleteDC(memDC);
        ReleaseDC(nullptr, screenDC);
        return;
    }
    std::memset(bits, 0, static_cast<size_t>(bmpW) * static_cast<size_t>(bmpH) * 4);
    HGDIOBJ oldBmp = SelectObject(memDC, hBmp);

    {
        Gdiplus::Bitmap wrapper(bmpW, bmpH, bmpW * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(bits));
        Gdiplus::Graphics g(&wrapper);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        // Backdrop panel
        Gdiplus::GraphicsPath cardPath;
        AddRoundedRectPath(cardPath, 0.5f, 0.5f, static_cast<float>(bmpW - 1), static_cast<float>(bmpH - 1), 6.0f * baseScale);
        Gdiplus::SolidBrush cardBrush(Gdiplus::Color(bgA, 12, 12, 16));
        g.FillPath(&cardBrush, &cardPath);
        Gdiplus::Pen cardPen(Gdiplus::Color(brdA, showSettings ? 255 : 200, showSettings ? 220 : 200, showSettings ? 120 : 210), 1.0f);
        g.DrawPath(&cardPen, &cardPath);

        Gdiplus::FontFamily fam(L"Segoe UI");
        Gdiplus::Font font(&fam, fontPx, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::StringFormat leftFmt;
        leftFmt.SetAlignment(Gdiplus::StringAlignmentNear);
        leftFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        Gdiplus::StringFormat rightFmt;
        rightFmt.SetAlignment(Gdiplus::StringAlignmentFar);
        rightFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);

        Gdiplus::Color colHp(a255, 224, 62, 50);
        Gdiplus::Color colHpFill(a255, 194, 42, 32);
        Gdiplus::Color colStag(a255, 232, 232, 238);
        Gdiplus::Color colBarBg(barBgA, 28, 30, 38);
        Gdiplus::Color colBarBrd(std::min<BYTE>(255, static_cast<BYTE>(barBgA + 20)), 180, 180, 190);
        Gdiplus::SolidBrush shadowBrush(Gdiplus::Color(static_cast<BYTE>(a255 * 0.8f), 0, 0, 0));

        auto drawRowText = [&](float ry, const std::wstring& left, const std::wstring& right, const Gdiplus::Color& col) {
            Gdiplus::RectF rc(padX, ry, contentW, rowLabelH);
            Gdiplus::RectF rcS(padX + 1.0f, ry + 1.0f, contentW, rowLabelH);
            Gdiplus::SolidBrush br(col);
            g.DrawString(left.c_str(), -1, &font, rcS, &leftFmt, &shadowBrush);
            g.DrawString(left.c_str(), -1, &font, rc, &leftFmt, &br);
            if (showVals && !right.empty()) {
                g.DrawString(right.c_str(), -1, &font, rcS, &rightFmt, &shadowBrush);
                g.DrawString(right.c_str(), -1, &font, rc, &rightFmt, &br);
            }
        };

        float y = padY;
        wchar_t valBuf[64];

        // HP
        swprintf_s(valBuf, L"%d / %d", st.hp, st.maxHp);
        drawRowText(y, isPreview ? L"HP (Preview)" : L"HP", valBuf, colHp);
        y += rowLabelH;
        float hpRatio = (st.maxHp > 0) ? static_cast<float>(st.hp) / static_cast<float>(st.maxHp) : 0.0f;
        DrawBar(g, padX, y, contentW, hpBarH, hpRatio, colHpFill, colBarBg, colBarBrd);
        y += hpBarH;

        // Poise / Stagger
        if (showPoise) {
            y += gap;
            float sCur = std::max(0.0f, st.stagger);
            float sMax = std::max(0.0f, st.maxStagger);
            if (st.maxStagger < 0.0f) {
                swprintf_s(valBuf, L"- / -");
            } else {
                swprintf_s(valBuf, L"%.0f / %.0f", sCur, sMax);
            }
            drawRowText(y, L"Poise", valBuf, colStag);
            y += rowLabelH;
            float sRatio = (sMax > 0.0f) ? (sCur / sMax) : 0.0f;
            DrawBar(g, padX, y, contentW, poiseBarH, sRatio, colStag, colBarBg, colBarBrd);
            y += poiseBarH;
        }

        // Status Effects
        if (effCount > 0) {
            y += gap;
            Gdiplus::Pen sepPen(Gdiplus::Color(static_cast<BYTE>(a255 * 0.35f), 220, 220, 230), 1.0f);
            g.DrawLine(&sepPen, padX, y, padX + contentW, y);
            y += gap;

            for (int i = 0; i < 7; i++) {
                if (!alwaysEffects && st.effects[i].current <= 0) continue;
                Gdiplus::Color ec(a255, kStatusColors[i].GetR(), kStatusColors[i].GetG(), kStatusColors[i].GetB());
                std::wstring nm = (st.effects[i].name && *st.effects[i].name) ? ToWide(st.effects[i].name) : kStatusNames[i];
                swprintf_s(valBuf, L"%d / %d", st.effects[i].current, st.effects[i].max);
                drawRowText(y, nm, valBuf, ec);
                y += rowLabelH;
                float eRatio = (st.effects[i].max > 0) ? static_cast<float>(st.effects[i].current) / static_cast<float>(st.effects[i].max) : 0.0f;
                DrawBar(g, padX, y, contentW, effBarH, eRatio, ec, colBarBg, colBarBrd);
                y += effBarH + gap;
            }
        }
    }

    POINT dstPt{ screenX, screenY };
    SIZE wndSz{ bmpW, bmpH };
    POINT srcPt{ 0, 0 };
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(hwnd, screenDC, &dstPt, &wndSz, memDC, &srcPt, 0, &bf, ULW_ALPHA);

    g_LastBmpW = bmpW;
    g_LastBmpH = bmpH;

    SelectObject(memDC, oldBmp);
    DeleteObject(hBmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
}

// Lightweight native Win32 settings popup (toggled by ~ or Insert; real clickable cursor).
enum SettingsCtrlId : int {
    ID_CHK_STAGGER = 101,
    ID_CHK_EFFECTS = 102,
    ID_CHK_VALUES  = 103,
    ID_BTN_OP_DN   = 110,
    ID_BTN_OP_UP   = 111,
    ID_BTN_UI_DN   = 112,
    ID_BTN_UI_UP   = 113,
    ID_BTN_FN_DN   = 114,
    ID_BTN_FN_UP   = 115,
    ID_BTN_LEFT    = 120,
    ID_BTN_RIGHT   = 121,
    ID_BTN_UP      = 122,
    ID_BTN_DOWN    = 123,
    ID_BTN_RELOAD  = 130,
    ID_BTN_RESET   = 131,
    ID_BTN_CLOSE   = 132,
    ID_LBL_INFO    = 140,
};

static void RefreshSettingsLabels(HWND hwnd)
{
    if (!hwnd) return;
    float alpha, uiScale, fontScale, posX, posY;
    bool stag, eff, vals;
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        alpha = g_Alpha; uiScale = g_UIScale; fontScale = g_FontScale;
        posX = g_PosX; posY = g_PosY;
        stag = g_AlwaysShowStagger; eff = g_AlwaysShowEffects; vals = g_ShowNumericalValues;
    }
    CheckDlgButton(hwnd, ID_CHK_STAGGER, stag ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, ID_CHK_EFFECTS, eff ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, ID_CHK_VALUES, vals ? BST_CHECKED : BST_UNCHECKED);
    wchar_t buf[160];
    swprintf_s(buf, L"Opacity: %.2f   Scale: %.2f   Font: %.2f   Pos: (%.0f, %.0f)", alpha, uiScale, fontScale, posX, posY);
    SetDlgItemTextW(hwnd, ID_LBL_INFO, buf);
}

static LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        HFONT hf = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id) {
            HWND c = CreateWindowW(cls, txt, WS_CHILD | WS_VISIBLE | style, x, y, w, h, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
            SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(hf), TRUE);
            return c;
        };
        mk(L"STATIC", L"Opacity: --   Scale: --   Font: --   Pos: (--, --)", 0, 12, 10, 326, 20, ID_LBL_INFO);
        mk(L"BUTTON", L"Opacity -", BS_PUSHBUTTON, 12, 34, 76, 24, ID_BTN_OP_DN);
        mk(L"BUTTON", L"Opacity +", BS_PUSHBUTTON, 92, 34, 76, 24, ID_BTN_OP_UP);
        mk(L"BUTTON", L"Scale -",   BS_PUSHBUTTON, 180, 34, 76, 24, ID_BTN_UI_DN);
        mk(L"BUTTON", L"Scale +",   BS_PUSHBUTTON, 260, 34, 76, 24, ID_BTN_UI_UP);
        mk(L"BUTTON", L"Font -",    BS_PUSHBUTTON, 12, 64, 76, 24, ID_BTN_FN_DN);
        mk(L"BUTTON", L"Font +",    BS_PUSHBUTTON, 92, 64, 76, 24, ID_BTN_FN_UP);
        mk(L"BUTTON", L"Pos X-",    BS_PUSHBUTTON, 180, 64, 38, 24, ID_BTN_LEFT);
        mk(L"BUTTON", L"X+",        BS_PUSHBUTTON, 220, 64, 36, 24, ID_BTN_RIGHT);
        mk(L"BUTTON", L"Y-",        BS_PUSHBUTTON, 260, 64, 36, 24, ID_BTN_UP);
        mk(L"BUTTON", L"Y+",        BS_PUSHBUTTON, 300, 64, 36, 24, ID_BTN_DOWN);
        mk(L"BUTTON", L"Always Show Poise",   BS_AUTOCHECKBOX, 12, 98, 160, 22, ID_CHK_STAGGER);
        mk(L"BUTTON", L"Always Show Status",  BS_AUTOCHECKBOX, 180, 98, 160, 22, ID_CHK_EFFECTS);
        mk(L"BUTTON", L"Show Numeric Values", BS_AUTOCHECKBOX, 12, 124, 180, 22, ID_CHK_VALUES);
        mk(L"BUTTON", L"Reload INI", BS_PUSHBUTTON, 12, 156, 100, 26, ID_BTN_RELOAD);
        mk(L"BUTTON", L"Reset",      BS_PUSHBUTTON, 124, 156, 90, 26, ID_BTN_RESET);
        mk(L"BUTTON", L"Save & Close", BS_PUSHBUTTON, 226, 156, 110, 26, ID_BTN_CLOSE);
        RefreshSettingsLabels(hwnd);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        bool changed = true;
        switch (id) {
        case ID_CHK_STAGGER: { std::lock_guard<std::mutex> l(g_Mutex); g_AlwaysShowStagger = (IsDlgButtonChecked(hwnd, id) == BST_CHECKED); g_SettingsDirty = true; break; }
        case ID_CHK_EFFECTS: { std::lock_guard<std::mutex> l(g_Mutex); g_AlwaysShowEffects = (IsDlgButtonChecked(hwnd, id) == BST_CHECKED); g_SettingsDirty = true; break; }
        case ID_CHK_VALUES:  { std::lock_guard<std::mutex> l(g_Mutex); g_ShowNumericalValues = (IsDlgButtonChecked(hwnd, id) == BST_CHECKED); g_SettingsDirty = true; break; }
        case ID_BTN_OP_DN:   { std::lock_guard<std::mutex> l(g_Mutex); g_Alpha = std::max(0.15f, g_Alpha - 0.05f); g_SettingsDirty = true; break; }
        case ID_BTN_OP_UP:   { std::lock_guard<std::mutex> l(g_Mutex); g_Alpha = std::min(1.00f, g_Alpha + 0.05f); g_SettingsDirty = true; break; }
        case ID_BTN_UI_DN:   { std::lock_guard<std::mutex> l(g_Mutex); g_UIScale = std::max(0.40f, g_UIScale - 0.05f); g_SettingsDirty = true; break; }
        case ID_BTN_UI_UP:   { std::lock_guard<std::mutex> l(g_Mutex); g_UIScale = std::min(2.50f, g_UIScale + 0.05f); g_SettingsDirty = true; break; }
        case ID_BTN_FN_DN:   { std::lock_guard<std::mutex> l(g_Mutex); g_FontScale = std::max(0.50f, g_FontScale - 0.05f); g_SettingsDirty = true; break; }
        case ID_BTN_FN_UP:   { std::lock_guard<std::mutex> l(g_Mutex); g_FontScale = std::min(2.00f, g_FontScale + 0.05f); g_SettingsDirty = true; break; }
        case ID_BTN_LEFT:    { std::lock_guard<std::mutex> l(g_Mutex); g_PosX -= 15.0f; g_SettingsDirty = true; break; }
        case ID_BTN_RIGHT:   { std::lock_guard<std::mutex> l(g_Mutex); g_PosX += 15.0f; g_SettingsDirty = true; break; }
        case ID_BTN_UP:      { std::lock_guard<std::mutex> l(g_Mutex); g_PosY -= 15.0f; g_SettingsDirty = true; break; }
        case ID_BTN_DOWN:    { std::lock_guard<std::mutex> l(g_Mutex); g_PosY += 15.0f; g_SettingsDirty = true; break; }
        case ID_BTN_RELOAD:  LoadSettings(); break;
        case ID_BTN_RESET: {
            std::lock_guard<std::mutex> l(g_Mutex);
            g_Alpha = 0.68f; g_UIScale = 0.72f; g_FontScale = 0.90f;
            g_PosX = 40.0f; g_PosY = 141.0f;
            g_AlwaysShowStagger = true; g_AlwaysShowEffects = false; g_ShowNumericalValues = true;
            g_SettingsDirty = true;
            break;
        }
        case ID_BTN_CLOSE: {
            SaveSettings();
            std::lock_guard<std::mutex> l(g_Mutex);
            g_ShowSettings = false;
            g_SettingsDirty = true;
            ShowWindow(hwnd, SW_HIDE);
            break;
        }
        default: changed = false; break;
        }
        if (changed) RefreshSettingsLabels(hwnd);
        return 0;
    }
    case WM_CLOSE: {
        SaveSettings();
        std::lock_guard<std::mutex> l(g_Mutex);
        g_ShowSettings = false;
        g_SettingsDirty = true;
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void UiThreadMain()
{
    g_UiThreadId = GetCurrentThreadId();

    Gdiplus::GdiplusStartupInput gdipInput;
    ULONG_PTR gdipToken = 0;
    if (Gdiplus::GdiplusStartup(&gdipToken, &gdipInput, nullptr) != Gdiplus::Ok) {
        Log("GdiplusStartup failed.");
        return;
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"VoNGdiOverlay";
    RegisterClassExW(&wc);

    WNDCLASSEXW swc{};
    swc.cbSize = sizeof(swc);
    swc.lpfnWndProc = SettingsWndProc;
    swc.hInstance = hInst;
    swc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    swc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    swc.lpszClassName = L"VoNGdiSettings";
    RegisterClassExW(&swc);

    g_OverlayHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"VoNGdiOverlay", L"", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInst, nullptr);

    g_SettingsHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        L"VoNGdiSettings", L"Vision of Nightreign Settings [~/Insert]",
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        40, 260, 360, 226, nullptr, nullptr, hInst, nullptr);

    if (!g_OverlayHwnd) {
        Log("CreateWindowExW(overlay) failed: err=%lu", GetLastError());
        Gdiplus::GdiplusShutdown(gdipToken);
        return;
    }
    Log("Overlay window ready (zero DX12/DXGI hooks).");

    bool wasMenuKey = false;
    ULONGLONG lastWndSearch = 0;

    while (!g_StopRequested.load(std::memory_order_acquire)) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_StopRequested.store(true, std::memory_order_release);
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_StopRequested.load(std::memory_order_acquire)) break;

        ULONGLONG now = GetTickCount64();
        if (!g_GameHwnd || !IsWindow(g_GameHwnd) || (now - lastWndSearch) > 1500) {
            HWND found = FindGameWindow();
            if (found && found != g_GameHwnd) {
                g_GameHwnd = found;
                Log("Game window found: %p", g_GameHwnd);
            }
            lastWndSearch = now;
        }

        EnemyStatus st{};
        float alpha, uiScale, fontScale, posX, posY;
        bool alwaysStagger, alwaysEffects, showVals, showSettings, dirty;
        int menuKey;
        {
            std::lock_guard<std::mutex> lock(g_Mutex);
            st = g_LatestStatus;
            alpha = g_Alpha;
            uiScale = g_UIScale;
            fontScale = g_FontScale;
            posX = g_PosX;
            posY = g_PosY;
            alwaysStagger = g_AlwaysShowStagger;
            alwaysEffects = g_AlwaysShowEffects;
            showVals = g_ShowNumericalValues;
            showSettings = g_ShowSettings;
            dirty = g_SettingsDirty;
            menuKey = g_MenuKeyVSC;
        }

        HWND fg = GetForegroundWindow();
        bool gameActive = g_GameHwnd && !IsIconic(g_GameHwnd) && (fg == g_GameHwnd || fg == g_SettingsHwnd);

        // Toggle settings popup with [~] (or configured MenuKeyCode) or [Insert]
        if (gameActive) {
            bool isMenuKey = ((GetAsyncKeyState(menuKey) & 0x8000) != 0) || ((GetAsyncKeyState(VK_INSERT) & 0x8000) != 0);
            if (isMenuKey && !wasMenuKey) {
                showSettings = !showSettings;
                {
                    std::lock_guard<std::mutex> lock(g_Mutex);
                    g_ShowSettings = showSettings;
                    g_SettingsDirty = true;
                }
                dirty = true;
                if (g_SettingsHwnd) {
                    if (showSettings) {
                        RefreshSettingsLabels(g_SettingsHwnd);
                        ShowWindow(g_SettingsHwnd, SW_SHOW);
                        SetForegroundWindow(g_SettingsHwnd);
                    } else {
                        SaveSettings();
                        ShowWindow(g_SettingsHwnd, SW_HIDE);
                    }
                }
            }
            wasMenuKey = isMenuKey;
        } else {
            wasMenuKey = false;
        }

        bool wantVisible = gameActive && (st.valid || showSettings);
        if (!wantVisible) {
            if (g_OverlayVisible) {
                ShowWindow(g_OverlayHwnd, SW_HIDE);
                g_OverlayVisible = false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        RECT rc{};
        POINT origin{ 0, 0 };
        if (!GetClientRect(g_GameHwnd, &rc) || !ClientToScreen(g_GameHwnd, &origin)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        int clientW = rc.right - rc.left;
        int clientH = rc.bottom - rc.top;
        if (clientW < 200 || clientH < 200) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        int screenX = origin.x + static_cast<int>(std::lround(posX));
        int screenY = origin.y + static_cast<int>(std::lround(posY));

        bool needRedraw = dirty || !g_LastHadData || (showSettings != g_LastShowSettings)
            || (clientW != g_LastClientW) || (clientH != g_LastClientH)
            || !StatusEqual(st, g_LastRendered);

        if (needRedraw) {
            RenderOverlayBitmap(
                g_OverlayHwnd, st, clientW, clientH, screenX, screenY,
                alpha, uiScale, fontScale, alwaysStagger, alwaysEffects, showVals, showSettings);
            g_LastRendered = st;
            g_LastHadData = true;
            g_LastShowSettings = showSettings;
            g_LastClientW = clientW;
            g_LastClientH = clientH;
            g_LastScreenX = screenX;
            g_LastScreenY = screenY;
            if (dirty) {
                std::lock_guard<std::mutex> lock(g_Mutex);
                g_SettingsDirty = false;
            }
        } else if (screenX != g_LastScreenX || screenY != g_LastScreenY) {
            SetWindowPos(g_OverlayHwnd, HWND_TOPMOST, screenX, screenY, g_LastBmpW, g_LastBmpH,
                SWP_NOACTIVATE | SWP_NOSIZE);
            g_LastScreenX = screenX;
            g_LastScreenY = screenY;
        }

        if (!g_OverlayVisible) {
            ShowWindow(g_OverlayHwnd, SW_SHOWNOACTIVATE);
            g_OverlayVisible = true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    if (g_SettingsHwnd) { DestroyWindow(g_SettingsHwnd); g_SettingsHwnd = nullptr; }
    if (g_OverlayHwnd)  { DestroyWindow(g_OverlayHwnd);  g_OverlayHwnd = nullptr; }
    UnregisterClassW(L"VoNGdiSettings", hInst);
    UnregisterClassW(L"VoNGdiOverlay", hInst);
    Gdiplus::GdiplusShutdown(gdipToken);
}

bool Overlay::Initialize()
{
    LoadSettings();
    std::ofstream logFile(GetLogPath(), std::ios::trunc);
    logFile.close();
    Log("--- Overlay Starting (Zero-DX12 UpdateLayeredWindow GDI+ Mode - ERSS/DLSS-FG Safe) ---");

    g_StopRequested.store(false, std::memory_order_release);
    g_UiThread = std::thread(UiThreadMain);
    return true;
}

void Overlay::UpdateAndRender(const EnemyStatus& status)
{
    std::lock_guard<std::mutex> lock(g_Mutex);
    g_LatestStatus = status;
}

void Overlay::Render(const EnemyStatus&)
{
    // Unused in zero-DX12 GDI+ overlay mode (kept for overlay.h compatibility).
}

void Overlay::Shutdown()
{
    SaveSettings();
    g_StopRequested.store(true, std::memory_order_release);
    if (g_UiThreadId != 0) {
        PostThreadMessageW(g_UiThreadId, WM_QUIT, 0, 0);
    }
    if (g_UiThread.joinable()) {
        g_UiThread.join();
    }
    g_UiThreadId = 0;
}

} // namespace nightreign
