// TerrainClip.cpp —— 地形剪贴板（FA2sp 内部实现）
//
// 热键（默认 Alt+C / Alt+V / Alt+X / Ctrl+Alt+T，可在 exe 目录的 TerrainClip.ini 里改）：
// 2026-11-30：不再用 RegisterHotKey 抢全局热键——只在编辑器是前台窗口时生效，
// 编辑器一失去焦点，按键全部还给系统/其他程序。详见 PollHotkeys()。
// 2026-12-14 晚：按用户要求用 Alt+字母（老的 Alt 吞 syskey 代码已删，输入法问题已排除）。
//   Alt+C  进入编辑器自带的"复制"模式（等同菜单 复制/40171），
//          你在图上拖框完成复制后，自动把结果存进一个槽（不用再按第二次）
//   Alt+V  对最后一个槽发起"跟随鼠标的预览粘贴"（等同菜单 粘贴/40173）
//   Alt+X  打开槽列表；单击某一项 → 对该槽发起预览粘贴
//
// 预览粘贴：把槽载荷写回剪贴板，然后触发编辑器自己的"粘贴"命令，
// 于是由 FA 原生的 paste 流程负责"跟随鼠标预览、点击落地"。
//
// 剪贴板载荷格式（以 CopyPaste.cpp 写入/读取两端互相印证）：
//   偏移 0 : int   flag（0=新格式）
//   偏移 4 : size_t 单元格数（x86 = 4 字节）
//   偏移 8 : int   theater
//   偏移 12: int   objectMask
//   偏移 16: MyClipboardData[count]（pack(1)，本工程 83 字节/条）
//   之后   : 字符串池；StringField.Offset 相对"偏移 16"，
//            所以整块缓冲区必须原样保留。

#include "../FA2sp.h"
#include "TerrainClip.h"

#include "MultiSelection.h"
#include "CopyPaste.h"
#include <CFinalSunApp.h>
#include <CFinalSunDlg.h>
#include <CINI.h>
#include <CIsoView.h>
#include <CMapData.h>
#include <CLoading.h>
#include <Helpers/Macro.h>
#include "../Ext/CMapData/Body.h"
#include "../Logger.h"

#include "../Algorithms/base64.h"
#include "../Algorithms/lzo.h"

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <climits>
#include <string>
#include <set>
#include <objbase.h>
#include <ole2.h>
#include <map>
#include <vector>
#include <utility>
#include <algorithm>
#include <atomic>

namespace
{
    std::vector<TerrainClip::Slot> g_slots;
    std::atomic<HWND> g_hwnd{ nullptr };
    HANDLE g_thread = nullptr;
    DWORD g_threadId = 0;
    bool  g_stopping = false;
    bool  g_dbgDisableHotkeys = false;   // [Debug] DisableHotkeys / DisableAll
    bool  g_dbgDisableWinEvent = false;  // [Debug] DisableWinEvent / DisableAll

    constexpr int HOTKEY_CAPTURE = 0xA201;
    constexpr int HOTKEY_PASTE   = 0xA202;
    constexpr int HOTKEY_WINDOW  = 0xA203;
    constexpr int HOTKEY_IMPORT  = 0xA204;

    constexpr UINT_PTR MAIN_TIMER_ID = 0xA2F0;
    constexpr UINT     MAIN_TIMER_MS = 30;

    // 自动捕获：Alt+C 触发一次复制后，等剪贴板变化就自动存槽
    volatile LONG g_pendingCopy       = 0;
    volatile LONG g_autoCapture       = 0;
    DWORD g_autoCaptureBaseline = 0;
    DWORD g_autoCaptureStart    = 0;

    volatile LONG g_pendingPaste     = 0;
    volatile LONG g_pendingPasteSlot = -1;

    HWND g_win = nullptr;
    HWND g_list = nullptr;
    HWND g_combo = nullptr;

    // 剧场筛选：0=当前地图 1=全部 2..7=指定剧场
    int g_filter = 0;
    HFONT g_smallFont = nullptr;      // 小窗口用的小字体
// 两个「允许全部」各管一边（同志要求分开）：
//   g_allowAllPaste  —— 剪贴板里贴块时的跨剧场提醒
//   g_allowAllImport —— 导入窗口写地形集时的跨剧场提醒
bool g_allowAllPaste = false;
bool g_allowAllImport = false;
int  g_progDoneClasses = 0;      // 进度条用：已经处理完几个 (类, 剧场)

#include "TcPrompt.inc"           // 三按钮提示框 + 简易进度条（导入时用，得放在导入函数之前）
        // 列表项下标 -> 真实槽号（加筛选后必须用它，不能拿 itemID 当槽号）
    std::vector<size_t> g_visible;

    // 可配置热键
    // 2026-12-14 晚：按用户要求改回 Alt+字母（他习惯这套；输入法问题已排除、吞 Alt syskey 的代码也已移除）
    struct HotkeyDef { UINT mods; UINT vk; };
    HotkeyDef g_hkCapture{ MOD_ALT, 'C' };
    HotkeyDef g_hkPaste  { MOD_ALT, 'V' };
    HotkeyDef g_hkWindow { MOD_ALT, 'X' };
    // 注意不能用 Ctrl+Space：那是输入法的中英文切换键，注册成全局热键后编辑器就打不出中文了
    HotkeyDef g_hkImport { MOD_CONTROL | MOD_ALT, 'T' };

    // 2026-11-30：改成窗口内生效（不注册全局热键），用上一轮按键状态做边沿检测
    bool g_prevDown[4] = { false, false, false, false };

    // 2026-12-03b：改成「编辑器是前台时 RegisterHotKey，失焦立刻注销」（2026-12-14 晚改成 Global=1 常驻，见 LoadHotkeyConfig）。
    //   为什么：30ms 轮询会丢快按（实测瞬时发 Alt+X 叫不出窗口，按住 300ms 才稳）；
    //           RegisterHotKey 是系统边沿触发，按多快都不会丢。
    //   为什么不回到老版：老版是常驻全局注册，会一直占着 Alt+C/V/X，别的程序按不出来。
    //   g_hotkeysRegistered 只在插件线程改；PollHotkeys 只读它做兜底。
    std::atomic_bool g_hotkeysRegistered{ false };
    bool g_hkGlobal = true;          // [Hotkeys] Global：1=常驻全局热键，0=仅编辑器前台
    std::atomic_bool g_lastFgOurs{ false };
    bool g_hotkeyRegistrationInitialized = false;
    HWINEVENTHOOK g_fgHook = nullptr;
    constexpr UINT kHotkeySyncMsg = WM_APP + 7;   // 主线程发现前台变了 -> 喊插件线程重算注册
    constexpr UINT kOpenWindowMsg = WM_APP + 8;
    void UpdateHotkeyRegistration();

    void ShowSlotWindow();
    void RefreshSlotList();
std::vector<size_t> SelectedSlotIndices();
    void CALLBACK MainTimerProc(HWND, UINT, UINT_PTR, DWORD);
    void HandleHotkey(int id);

    // 后面才定义的，先声明（LoadSlotsFromDisk 里要用到）
    bool MoveSlotFile(TerrainClip::Slot& s, const std::string& targetDir);
    std::string TrashTheaterDir(int theater);
    std::string FileNameOf(const std::string& p);
    void PurgeUnarchived();
    std::set<std::string> LoadUnarchivedSet();

    // 未归档（临时）槽的文件名集合。默认所有槽都是已归档，
    // 这里只记“例外”，所以这个文件丢了/被删了只会导致“什么都不清”，不会误删数据。
    std::set<std::string> g_unarchived;

    const char* kClass = "FA2TerrainClipHiddenWnd";

    void Log(const char* msg)
    {
        Logger::Raw("[TerrainClip] ");
        Logger::Raw(msg);
        Logger::Raw("\n");
    }

    void LogF(const char* fmt, ...)
    {
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
        va_end(ap);
        Log(buf);
    }

    // ---------------- 复制结果提示条（toast） ----------------
    // 2026-12-14：同志要求复制地形块成功时也给提示（以前只有失败/导入之类才有）。
    // 复制是高频操作，不弹 MessageBox（每次都要点确定太打断），改为：
    //   · 无边框小条，成功绿底、失败红底，显示 2.2 秒自动消失
    //   · WS_EX_NOACTIVATE | WS_EX_TRANSPARENT：不抢焦点、鼠标穿透，不挡操作
    //   · 位置：编辑器主窗口右下角
    constexpr const char* kToastClass = "FA2TerrainClipToast";
    HWND g_toast = nullptr;
    std::string g_toastText;
    bool g_toastOk = true;

    LRESULT CALLBACK ToastWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        switch (m)
        {
        case WM_PAINT:
        {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(h, &ps);
            RECT rc{};
            GetClientRect(h, &rc);
            HBRUSH bg = CreateSolidBrush(g_toastOk ? RGB(24, 104, 52) : RGB(140, 36, 36));
            FillRect(dc, &rc, bg);
            DeleteObject(bg);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            HFONT f = CreateFontA(-15, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  DEFAULT_PITCH, "Microsoft YaHei");
            HGDIOBJ oldF = SelectObject(dc, f);
            RECT tr = rc;
            tr.left += 12;
            tr.right -= 12;
            DrawTextA(dc, g_toastText.c_str(), -1, &tr,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            SelectObject(dc, oldF);
            DeleteObject(f);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_TIMER:
            KillTimer(h, 1);
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            if (h == g_toast) g_toast = nullptr;
            return 0;
        }
        return DefWindowProcA(h, m, w, l);
    }

    void ShowToast(bool ok, const std::string& text)
    {
        g_toastOk = ok;
        g_toastText = text;
        HINSTANCE hi = (HINSTANCE)GetModuleHandleA(nullptr);
        static bool classReady = false;
        if (!classReady)
        {
            WNDCLASSEXA wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = ToastWndProc;
            wc.hInstance = hi;
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
            wc.lpszClassName = kToastClass;
            if (!RegisterClassExA(&wc)) { Log("toast: RegisterClassEx failed"); return; }
            classReady = true;
        }
        if (g_toast) { DestroyWindow(g_toast); g_toast = nullptr; }

        // 宽度按文字量算
        HDC dc = GetDC(nullptr);
        HFONT f = CreateFontA(-15, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH, "Microsoft YaHei");
        HGDIOBJ oldF = SelectObject(dc, f);
        SIZE sz{};
        GetTextExtentPoint32A(dc, g_toastText.c_str(), (int)g_toastText.size(), &sz);
        SelectObject(dc, oldF);
        DeleteObject(f);
        ReleaseDC(nullptr, dc);
        const int w = (std::max)(260, (int)sz.cx + 40);
        const int h = 40;

        // 位置：编辑器主窗口右下角；拿不到主窗口就用屏幕
        RECT base{};
        bool have = false;
        if (auto* dlg = CFinalSunDlg::Instance.get())
        {
            if (dlg->m_hWnd && GetWindowRect(dlg->m_hWnd, &base)) have = true;
        }
        if (!have)
        {
            base.left = 0;
            base.top = 0;
            base.right = GetSystemMetrics(SM_CXSCREEN);
            base.bottom = GetSystemMetrics(SM_CYSCREEN);
        }
        const int x = base.right - w - 28;
        const int y = base.bottom - h - 72;
        g_toast = CreateWindowExA(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT,
                                  kToastClass, "", WS_POPUP,
                                  x, y, w, h, nullptr, nullptr, hi, nullptr);
        if (!g_toast) { Log("toast: CreateWindowEx failed"); return; }
        ShowWindow(g_toast, SW_SHOWNOACTIVATE);
        SetTimer(g_toast, 1, 2200, nullptr);
        LogF("toast: %s \"%s\"", ok ? "ok" : "fail", text.c_str());
    }

    // ---------------- 热键配置 ----------------

    bool ParseHotkey(const char* s, HotkeyDef& out)
    {
        if (!s || !*s) return false;
        UINT mods = 0;
        std::string part;
        const char* p = s;
        while (*p)
        {
            if (*p == '+')
            {
                if (_stricmp(part.c_str(), "ctrl")    == 0) mods |= MOD_CONTROL;
                else if (_stricmp(part.c_str(), "alt")     == 0) mods |= MOD_ALT;
                else if (_stricmp(part.c_str(), "shift")   == 0) mods |= MOD_SHIFT;
                part.clear();
            }
            else part += *p;
            ++p;
        }
        if (part.empty()) return false;

        UINT vk = 0;
        if (part.size() == 1)
        {
            char c = (char)toupper(part[0]);
            vk = (UINT)c;
        }
        else if (part.size() >= 2 && (part[0] == 'F' || part[0] == 'f') && isdigit((unsigned char)part[1]))
        {
            int n = atoi(part.c_str() + 1);
            if (n >= 1 && n <= 24) vk = VK_F1 + (n - 1);
        }
        else
        {
            // 具名键：Ctrl+Space 这类必须能被认出来
            static const struct { const char* name; UINT vk; } kNamed[] = {
                { "space",     VK_SPACE },   { "空格",     VK_SPACE },
                { "tab",       VK_TAB },     { "enter",    VK_RETURN },
                { "return",    VK_RETURN },  { "esc",      VK_ESCAPE },
                { "insert",    VK_INSERT },  { "ins",      VK_INSERT },
                { "delete",    VK_DELETE },  { "del",      VK_DELETE },
                { "home",      VK_HOME },    { "end",      VK_END },
                { "pageup",    VK_PRIOR },   { "pagedown", VK_NEXT },
                { "up",        VK_UP },      { "down",     VK_DOWN },
                { "left",      VK_LEFT },    { "right",    VK_RIGHT },
                { "backspace", VK_BACK },
            };
            for (const auto& k : kNamed)
            {
                if (_stricmp(part.c_str(), k.name) == 0) { vk = k.vk; break; }
            }
            if (vk == 0) return false;
        }
        out.mods = mods ? mods : MOD_ALT;
        out.vk = vk;
        return true;
    }

    void LoadHotkeyConfig()
    {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        char* slash = strrchr(path, '\\');
        if (slash) *(slash + 1) = 0;
        strcat_s(path, "TerrainClip.ini");

        char buf[64];
        GetPrivateProfileStringA("Hotkeys", "Capture", "Alt+C", buf, sizeof(buf), path);
        ParseHotkey(buf, g_hkCapture);
        GetPrivateProfileStringA("Hotkeys", "Paste", "Alt+V", buf, sizeof(buf), path);
        ParseHotkey(buf, g_hkPaste);
        GetPrivateProfileStringA("Hotkeys", "Window", "Alt+X", buf, sizeof(buf), path);
        ParseHotkey(buf, g_hkWindow);
        // 导入地形集：与窗口里的「导入地形集」按钮同一件事
        GetPrivateProfileStringA("Hotkeys", "Import", "Ctrl+Alt+T", buf, sizeof(buf), path);
        ParseHotkey(buf, g_hkImport);
        // 兼容老的 ini：Ctrl+Space 是输入法的中英文切换键，抢了它编辑器就打不出中文
        if (g_hkImport.mods == MOD_CONTROL && g_hkImport.vk == VK_SPACE)
        {
            Log("hotkey config: Import=Ctrl+Space would steal the IME toggle, forcing Ctrl+Alt+T");
            g_hkImport = HotkeyDef{ MOD_CONTROL | MOD_ALT, 'T' };
            // 顺手把 ini 里的旧值也改掉：Ctrl+Space 还给输入法（同志 2026-11-22 要求）
            WritePrivateProfileStringA("Hotkeys", "Import", "Ctrl+Alt+T", path);
        }

        // 2026-12-14 晚：用户要求用 Alt+C/V/X 这套，不再强制改键。
        // （之前为了绕开"Alt 弄坏输入"才改写，现在输入问题已排除、吞 Alt syskey 的代码也删了。）

        // 2026-12-14：Global=1（默认）= 常驻全局热键，编辑器不在前台也能按（老版行为，用户要求"随时唤醒"）；
        //               Global=0 = 只在编辑器前台时生效（不占用别的程序的快捷键）。
        // 冲突提醒：Alt+C/V/X 在部分软件里也有用途；被占了就在 ini 里改键或设 Global=0。
        g_hkGlobal = GetPrivateProfileIntA("Hotkeys", "Global", 1, path) != 0;
        LogF("hotkey config: Global=%d (1=always-on global hotkeys, 0=foreground only)", (int)g_hkGlobal);

        LogF("hotkey config: capture=mods%d/vk%d paste=mods%d/vk%d window=mods%d/vk%d import=mods%d/vk%d (ini: %s)",
             (int)g_hkCapture.mods, (int)g_hkCapture.vk,
             (int)g_hkPaste.mods, (int)g_hkPaste.vk,
             (int)g_hkWindow.mods, (int)g_hkWindow.vk,
             (int)g_hkImport.mods, (int)g_hkImport.vk, path);
    }

    // ---------------- 落盘 / 共用文件 ----------------
    //
    // 一个地形组 = 一个 .tcb 文件（自包含：载荷 + 缩略图 + 元数据）。
    // 发给别人丢进 slots 目录就能用，不需要任何额外配置。

    std::string SlotsDir()
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        char* slash = strrchr(exe, '\\');
        if (slash) *(slash + 1) = 0;
        std::string dir = exe;
        dir += "TerrainClip\\slots";
        return dir;
    }

    void EnsureDir(const std::string& dir)
    {
        std::string cur;
        for (size_t i = 0; i < dir.size(); ++i)
        {
            cur += dir[i];
            if (dir[i] == '\\' || dir[i] == '/') CreateDirectoryA(cur.c_str(), nullptr);
        }
        CreateDirectoryA(dir.c_str(), nullptr);
    }

    const char* TheaterNameOf(char id)
    {
        switch (id)
        {
        case 'T': return "TEMPERATE";
        case 'A': return "SNOW";
        case 'U': return "URBAN";
        case 'N': return "NEWURBAN";
        case 'L': return "LUNAR";
        case 'D': return "DESERT";
        default:  return "UNKNOWN";
        }
    }

    // 折叠目录：<exe>\TerrainClip\fold\<剧场名>\ 下
    //
    // 注意：LoadSlotsFromDisk 用的是 slots\*.tcb 非递归查找，fold\ 天然不会被误读；
    // 折叠/展开只是把同一个 .tcb 在两个目录之间移动，文件名保持不变，
    // 所以「折叠」天然可逆，不需要额外的清单文件。
    std::string FoldRootDir()
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        char* slash = strrchr(exe, '\\');
        if (slash) *(slash + 1) = 0;
        std::string dir = exe;
        dir += "TerrainClip\\fold";
        return dir;
    }

    std::string FoldTheaterDir(int theater)
    {
        std::string dir = FoldRootDir();
        dir += "\\";
        dir += TheaterNameOf((char)theater);
        return dir;
    }

    // 所有可能的剧场目录（用于启动时扫描折叠）
    const char kAllTheaterIds[] = { 'T', 'A', 'U', 'N', 'L', 'D' };

    char CurrentTheaterId()
    {
        if (!CLoading::Instance) return 0;
        return CLoading::Instance->TheaterIdentifier;
    }

    char FilterTheaterId(int filter)
    {
        switch (filter)
        {
        case 2: return 'T';
        case 3: return 'A';
        case 4: return 'U';
        case 5: return 'N';
        case 6: return 'L';
        case 7: return 'D';
        default: return 0;
        }
    }

    struct TcbHeader
    {
        char     magic[4];     // "TCB1"
        uint32_t version;      // 1
        uint32_t theater;
        uint32_t cells;
        uint32_t payloadLen;
        uint32_t thumbW, thumbH;
        int32_t  minX, minY, maxX, maxY;
        int32_t  minH, maxH;
        uint32_t sameHeight;
        uint32_t nameLen;
        uint32_t categoryLen;
        uint32_t reserved;
    };

    bool WriteAll(FILE* f, const void* p, size_t n)
    {
        return n == 0 || fwrite(p, 1, n, f) == n;
    }

    bool SaveSlotToDisk(TerrainClip::Slot& s)
    {
        if (s.buf.empty()) return false;
        const std::string dir = SlotsDir();
        EnsureDir(dir);

        char stamp[32];
        SYSTEMTIME st; GetLocalTime(&st);
        sprintf_s(stamp, "%04d%02d%02d-%02d%02d%02d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

        char fname[256];
        sprintf_s(fname, "%s_%s_%03d_%d.tcb",
                  TheaterNameOf((char)s.theater), stamp, s.cells, (int)GetTickCount() % 1000);

        std::string path = dir + "\\" + fname;
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) return false;

        TcbHeader h{};
        memcpy(h.magic, "TCB1", 4);
        h.version = 1;
        h.theater = (uint32_t)s.theater;
        h.cells = (uint32_t)s.cells;
        h.payloadLen = (uint32_t)s.buf.size();
        h.thumbW = 96; h.thumbH = 96;
        h.minX = s.minX; h.minY = s.minY; h.maxX = s.maxX; h.maxY = s.maxY;
        h.minH = s.minHeight; h.maxH = s.maxHeight;
        h.sameHeight = s.sameHeight ? 1 : 0;
        h.nameLen = (uint32_t)s.name.size();
        h.categoryLen = (uint32_t)s.category.size();

        bool ok = WriteAll(f, &h, sizeof(h))
               && WriteAll(f, s.category.data(), s.category.size())
               && WriteAll(f, s.name.data(), s.name.size())
               && WriteAll(f, s.buf.data(), s.buf.size());
        if (ok && s.thumbRaw.size() == 96u * 96u * 4u)
            ok = WriteAll(f, s.thumbRaw.data(), s.thumbRaw.size());

        fclose(f);
        if (!ok) { DeleteFileA(path.c_str()); return false; }
        s.filePath = path;
        LogF("saved slot -> %s (%u bytes)", fname, (unsigned)(s.buf.size()));
        return true;
    }

    HBITMAP BitmapFromRaw(const std::vector<unsigned char>& raw)
    {
        if (raw.size() != 96u * 96u * 4u) return nullptr;
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = 96;
        bi.bmiHeader.biHeight = -96;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC screen = GetDC(nullptr);
        HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp && bits) memcpy(bits, raw.data(), raw.size());
        ReleaseDC(nullptr, screen);
        return bmp;
    }

    // 扫描一个目录里的 *.tcb 并追加进 g_slots。
    // folded 只影响「默认是否在列表里显示」，槽号仍是追加顺序、永不重排，
    // 这样 g_visible 的「列表项下标 != 槽号」映射不用改也不会有歧义。
    int LoadSlotsFromDir(const std::string& dir, bool folded)
    {
        // 这里不建目录：折叠目录只在该有东西搬进去时由 MoveSlotFile 创建，
        // 否则光是启动就会在 TerrainClip\fold\ 下建出 6 个空剧场目录。
        if (GetFileAttributesA(dir.c_str()) == INVALID_FILE_ATTRIBUTES) return 0;

        WIN32_FIND_DATAA fd{};
        std::string pattern = dir + "\\*.tcb";
        HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE) return 0;

        int loaded = 0;
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::string path = dir + "\\" + fd.cFileName;
            FILE* f = nullptr;
            if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) continue;

            TcbHeader h{};
            if (fread(&h, 1, sizeof(h), f) != sizeof(h) || memcmp(h.magic, "TCB1", 4) != 0
                || h.version != 1 || h.payloadLen == 0 || h.payloadLen > 8u * 1024u * 1024u
                || h.categoryLen > 4096u || h.nameLen > 4096u
                || h.cells == 0
                || 16u + (size_t)h.cells * sizeof(MyClipboardData) > (size_t)h.payloadLen)
            {
                fclose(f);
                continue;
            }

            TerrainClip::Slot s;
            s.category.resize(h.categoryLen);
            s.name.resize(h.nameLen);
            s.buf.resize(h.payloadLen);
            bool ok = (h.categoryLen == 0 || fread(&s.category[0], 1, h.categoryLen, f) == h.categoryLen)
                   && (h.nameLen == 0 || fread(&s.name[0], 1, h.nameLen, f) == h.nameLen)
                   && (fread(s.buf.data(), 1, h.payloadLen, f) == h.payloadLen);

            s.thumbRaw.resize(96u * 96u * 4u);
            if (ok) ok = fread(s.thumbRaw.data(), 1, s.thumbRaw.size(), f) == s.thumbRaw.size();
            fclose(f);
            if (!ok) continue;

            s.theater = (int)h.theater;
            s.cells = (int)h.cells;
            s.minX = h.minX; s.minY = h.minY; s.maxX = h.maxX; s.maxY = h.maxY;
            s.minHeight = h.minH; s.maxHeight = h.maxH;
            s.sameHeight = h.sameHeight != 0;
            s.theaterName = TheaterNameOf((char)h.theater);
            s.filePath = path;
            s.folded = folded;
            s.thumb = BitmapFromRaw(s.thumbRaw);
            g_slots.push_back(std::move(s));
            ++loaded;
        } while (FindNextFileA(hFind, &fd));
        FindClose(hFind);

        return loaded;
    }

    int LoadSlotsFromDisk()
    {
        EnsureDir(SlotsDir());          // slots 目录首次运行就要有；折叠目录不预建

        // 先读“未归档例外表”（默认所有槽都是已归档）
        g_unarchived = LoadUnarchivedSet();

        const int active = LoadSlotsFromDir(SlotsDir(), false);
        if (active == 0) Log("slots: none on disk");

        int foldedCount = 0;
        for (const char th : kAllTheaterIds)
            foldedCount += LoadSlotsFromDir(FoldTheaterDir(th), true);

        // 按例外表还原归档标记
        int unarch = 0;
        for (auto& s : g_slots)
        {
            s.archived = (g_unarchived.count(FileNameOf(s.filePath)) == 0);
            if (!s.archived) ++unarch;
        }

        LogF("slots: loaded %d block(s) from disk (%d folded, %d unarchived)",
             active + foldedCount, foldedCount, unarch);

        // 未归档是“临时块”：上次会话留下的，这次启动清进 trash\（不真删）
        PurgeUnarchived();

        return active + foldedCount;
    }

    // ---------------- 归档标记 / 临时块清理 ----------------
    //
    // 「折叠」和「归档」是两个独立开关：
    //   折叠 folded  —— 只在 fold\ 目录里，列表默认不显示；不影响能不能导入；
    //   归档 archived —— 素材库成员资格，默认 true；只有它才能导入地图集；
    //                    取消归档 = 临时块，下次启动清进 trash\（不真删）。
    // 例外表只记“未归档”的文件名，所以文件丢了 = 什么都不清，不会误删。

    std::string UnarchivedListPath()
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        char* slash = strrchr(exe, '\\');
        if (slash) *(slash + 1) = 0;
        std::string p = exe;
        p += "TerrainClip\\unarchived.txt";
        return p;
    }

    std::set<std::string> LoadUnarchivedSet()
    {
        std::set<std::string> out;
        FILE* f = nullptr;
        if (fopen_s(&f, UnarchivedListPath().c_str(), "r") == 0 && f)
        {
            char line[MAX_PATH];
            while (fgets(line, sizeof(line), f))
            {
                std::string t(line);
                while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ' || t.back() == '\t'))
                    t.pop_back();
                if (!t.empty()) out.insert(t);
            }
            fclose(f);
        }
        return out;
    }

    void SaveUnarchivedSet()
    {
        const std::string p = UnarchivedListPath();
        EnsureDir(SlotsDir());          // 保证 TerrainClip\ 存在
        FILE* f = nullptr;
        if (fopen_s(&f, p.c_str(), "w") == 0 && f)
        {
            for (const auto& n : g_unarchived) fprintf(f, "%s\n", n.c_str());
            fclose(f);
        }
        else
        {
            Log("archive: failed to write unarchived.txt");
        }
    }

    // 取消归档的临时块：启动时清进 trash\（不真删）
    void PurgeUnarchived()
    {
        int n = 0;
        for (size_t i = 0; i < g_slots.size(); ++i)
        {
            auto& s = g_slots[i];
            if (s.deleted || s.archived) continue;
            if (!MoveSlotFile(s, TrashTheaterDir(s.theater)))
            {
                LogF("purge: slot=%d move-to-trash failed, left in place", (int)i);
                continue;
            }
            s.deleted = true;
            ++n;
            LogF("purge: slot=%d unarchived -> trash", (int)i);
        }
        if (n > 0) LogF("purge: %d unarchived block(s) moved to trash", n);
    }

    bool SetSlotArchivedFlag(size_t index, bool want)
    {
        if (index >= g_slots.size()) return false;
        auto& s = g_slots[index];
        if (s.archived == want) return true;

        s.archived = want;
        const std::string name = FileNameOf(s.filePath);
        if (!name.empty())
        {
            if (want) g_unarchived.erase(name);
            else      g_unarchived.insert(name);
            SaveUnarchivedSet();
        }
        LogF("archive: slot=%d %s%s", (int)index,
             want ? "archived" : "unarchived",
             want ? "" : " (temporary; purged to trash on next start)");
        return true;
    }

    // ---------------- 折叠 / 取消折叠 ----------------
    //
    // 全部保留、绝不删除：只是把 .tcb 在 slots\ 和 fold\<剧场>\ 之间移动。
    // 文件名原样保留，所以「取消折叠」能把文件搬回原位，不需要额外清单。

    bool FileExists(const std::string& p)
    {
        return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES;
    }

    std::string FileNameOf(const std::string& p)
    {
        const size_t slash = p.find_last_of("\\/");
        return (slash == std::string::npos) ? p : p.substr(slash + 1);
    }

    bool MoveSlotFile(TerrainClip::Slot& s, const std::string& targetDir)
    {
        if (s.filePath.empty() || !FileExists(s.filePath)) return false;
        EnsureDir(targetDir);

        const std::string name = FileNameOf(s.filePath);
        std::string dst = targetDir + "\\" + name;
        if (dst == s.filePath) return true;    // 已经在目标目录

        if (FileExists(dst))
        {
            // 绝不覆盖已有文件：加时间戳后缀
            char stamp[32];
            SYSTEMTIME st; GetLocalTime(&st);
            sprintf_s(stamp, "%04d%02d%02d-%02d%02d%02d",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            dst = targetDir + "\\" + name + ".dup" + stamp;
        }

        if (!MoveFileA(s.filePath.c_str(), dst.c_str()))
        {
            LogF("fold: MoveFile failed (%s -> %s) err=%u",
                 s.filePath.c_str(), dst.c_str(), (unsigned)GetLastError());
            return false;
        }
        s.filePath = dst;
        return true;
    }

    bool SetSlotFolded(size_t index, bool want)
    {
        if (index >= g_slots.size()) return false;
        auto& s = g_slots[index];
        if (s.folded == want) return true;

        if (s.filePath.empty() || !FileExists(s.filePath))
        {
            LogF("fold: slot=%d has no file on disk, cannot %s",
                 (int)index, want ? "folded" : "unfolded");
            return false;
        }

        const std::string target = want ? FoldTheaterDir(s.theater) : SlotsDir();
        if (!MoveSlotFile(s, target)) return false;

        s.folded = want;
        LogF("fold: slot=%d %s -> %s", (int)index,
             want ? "folded" : "unfolded", s.filePath.c_str());
        return true;
    }

    // Alt+V 贴「最后一个槽」时跳过折叠的槽
    int LastActiveSlot()
    {
        for (int i = (int)g_slots.size() - 1; i >= 0; --i)
            if (!g_slots[i].folded && !g_slots[i].deleted) return i;
        return -1;
    }

    // ---------------- 删除 / 撤回 / 重做 ----------------
    //
    // 删除不是真删：.tcb 移到 TerrainClip\trash\<剧场>\，槽记录留在 g_slots 里只打 deleted 标记。
    // 这样做有两个好处：
    //   1) 槽号永不重排，g_visible 的「列表项下标 != 槽号」映射不会错位（11-20 那个 bug 的根源）；
    //   2) 撤回 = 文件搬回来 + 清标记，重做 = 再搬去 trash，天然可逆，不需要快照。
    std::vector<size_t> g_undoStack;   // 已删除、可撤回的槽号
    std::vector<size_t> g_redoStack;   // 已撤回、可重做的槽号

    std::string TrashTheaterDir(int theater)
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        char* slash = strrchr(exe, '\\');
        if (slash) *(slash + 1) = 0;
        std::string dir = exe;
        dir += "TerrainClip\\trash\\";
        dir += TheaterNameOf((char)theater);
        return dir;
    }

    bool DeleteSlot(size_t index)
    {
        if (index >= g_slots.size()) return false;
        auto& s = g_slots[index];
        if (s.deleted) return false;

        if (!MoveSlotFile(s, TrashTheaterDir(s.theater)))
        {
            LogF("delete: slot=%d move-to-trash failed", (int)index);
            return false;
        }
        s.deleted = true;
        g_undoStack.push_back(index);
        g_redoStack.clear();           // 有新操作就把重做栈作废，跟编辑器行为一致
        LogF("delete: slot=%d -> trash (undo=%d redo=%d)",
             (int)index, (int)g_undoStack.size(), (int)g_redoStack.size());
        return true;
    }

    bool UndoDelete()
    {
        if (g_undoStack.empty()) { Log("undo: nothing to undo"); return false; }
        const size_t index = g_undoStack.back();
        if (index >= g_slots.size()) { g_undoStack.pop_back(); return false; }

        auto& s = g_slots[index];
        const std::string target = s.folded ? FoldTheaterDir(s.theater) : SlotsDir();
        if (!MoveSlotFile(s, target))
        {
            LogF("undo: slot=%d restore failed", (int)index);
            return false;
        }
        s.deleted = false;
        g_undoStack.pop_back();
        g_redoStack.push_back(index);
        LogF("undo: slot=%d restored (undo=%d redo=%d)",
             (int)index, (int)g_undoStack.size(), (int)g_redoStack.size());
        return true;
    }

    bool RedoDelete()
    {
        if (g_redoStack.empty()) { Log("redo: nothing to redo"); return false; }
        const size_t index = g_redoStack.back();
        if (index >= g_slots.size()) { g_redoStack.pop_back(); return false; }

        auto& s = g_slots[index];
        if (!MoveSlotFile(s, TrashTheaterDir(s.theater)))
        {
            LogF("redo: slot=%d re-delete failed", (int)index);
            return false;
        }
        s.deleted = true;
        g_redoStack.pop_back();
        g_undoStack.push_back(index);
        LogF("redo: slot=%d deleted again (undo=%d redo=%d)",
             (int)index, (int)g_undoStack.size(), (int)g_redoStack.size());
        return true;
    }

    int CountLiveSlots()
    {
        int n = 0;
        for (const auto& s : g_slots) if (!s.deleted) ++n;
        return n;
    }

    // ---------------- 导入：把槽位写进 presets_<剧场>_archive.map ----------------
    //
    // 文件格式全部由真实 presets_*.map 反推（勿再猜）：
    //   [IsoMapPack5]   base64(LZO)，11 字节/条 = <HHi> + sub + level + ice。
    //                   坐标是“游戏坐标”，与 FA2 坐标互为转置：entry.X = FY，entry.Y = FX。
    //   [Annotations]   key = FX0*1000 + FY0
    //                   value = 20,no,no,0x000000,0xFFFFFF,Size=<沿 entry.X>,<沿 entry.Y>
    //                           \nTileSet=<id>\nEnglish-<id>=英文名\nChinese-<id>=中文名,END
    //   hook 4F128A 读注解时：注解 X（key/1000）走 entry.Y，注解 Y（key%1000）走 entry.X；
    //   Size 第一个数扩 entry.X（也就是 FY 方向），第二个数扩 entry.Y（也就是 FX 方向）。
    //   2026-11-21 拿四个剧场共 56 个非方形注解验证过：按这个口径矩形正好把块盖满（填充率 100%），
    //   把 Size 两个数对调就掉到 60~80%。所以这两个数绝对不能换位。
    //
    // 红线：原 presets_<剧场>.map 一个字节都不动，所有产物只写 _archive.map。

    std::string ExeDir()
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        char* slash = strrchr(exe, '\\');
        if (slash) *(slash + 1) = 0;
        return std::string(exe);
    }

    const char* TheaterSuffix(int theater)
    {
        switch ((char)theater)
        {
        case 'T': return "tem";
        case 'A': return "sno";
        case 'U': return "urb";
        case 'N': return "ubn";
        case 'L': return "lun";
        case 'D': return "des";
        default:  return "";
        }
    }

    std::string ArchiveMapPath(int theater)
    {
        std::string p = ExeDir();
        p += "presets_";
        p += TheaterSuffix(theater);
        p += "_archive.map";
        return p;
    }

    // 账本：哪个 .tcb 已经被导进哪几个地形集。
    // 唯一键是 (槽文件, TileSet id) 这一对，所以同一个块可以同时属于多个类，同一对重复则跳过。
    std::string ImportLedgerPath(int theater)
    {
        std::string p = ExeDir();
        p += "TerrainClip\\import_";
        p += TheaterSuffix(theater);
        p += ".ini";
        return p;
    }

    std::string ItoS(int v)
    {
        char b[24];
        sprintf_s(b, "%d", v);
        return std::string(b);
    }

    std::map<std::string, std::vector<int>> LoadImportLedger(int theater)
    {
        std::map<std::string, std::vector<int>> out;
        CINI ini;
        if (ini.ClearAndLoad(ImportLedgerPath(theater).c_str()) != 0) return out;
        if (auto pSec = ini.GetSection("Imported"))
        {
            for (const auto& itr : pSec->GetEntities())
            {
                std::vector<int> ids;
                const char* s = itr.second.GetString();
                while (s && *s)
                {
                    char* end = nullptr;
                    const long id = strtol(s, &end, 10);
                    if (end == s) break;
                    if (id > 0) ids.push_back((int)id);
                    s = end;
                    while (*s == ',' || *s == ' ') ++s;
                }
                out[itr.first.GetString()] = ids;
            }
        }
        return out;
    }

    bool SaveImportLedger(int theater, const std::map<std::string, std::vector<int>>& ledger)
    {
        // 先读旧文件：账本里除了 [Imported]（去重表）还有 [Blocks]（每个块的几何 + 时间，
        // 回滚要靠它），不能一把盖掉。
        CINI ini;
        ini.ClearAndLoad(ImportLedgerPath(theater).c_str());
        ini.AddOrGetSection("Imported");
        for (const auto& itr : ledger)
        {
            std::string val;
            for (size_t i = 0; i < itr.second.size(); ++i)
            {
                if (i) val += ",";
                val += ItoS(itr.second[i]);
            }
            ini.WriteString("Imported", itr.first.c_str(), val.c_str());
        }
        const bool ok = ini.WriteToFile(ImportLedgerPath(theater).c_str());
        LogF("import: ledger %s %s", ok ? "saved" : "FAILED", ImportLedgerPath(theater).c_str());
        return ok;
    }

    // 记一条「这个 TileSet id 是由哪个槽、占了哪块矩形、什么时候导进来的」。
    // 回滚 = 按这个表把对应注解删掉、把矩形里的格子删掉（几何全在这里）。
    void AppendLedgerBlock(int theater, int ts, const std::string& file,
                           int fx0, int fy0, int w, int h)
    {
        CINI ini;
        ini.ClearAndLoad(ImportLedgerPath(theater).c_str());
        ini.AddOrGetSection("Blocks");
        SYSTEMTIME st{};
        GetLocalTime(&st);
        char val[600];
        sprintf_s(val, "%s|FX0=%d|FY0=%d|W=%d|H=%d|%04d%02d%02d-%02d%02d%02d",
                  file.c_str(), fx0, fy0, w, h,
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        ini.WriteString("Blocks", ItoS(ts).c_str(), val);
        ini.WriteToFile(ImportLedgerPath(theater).c_str());
        LogF("import: ledger block TileSet=%d -> %s", ts, val);
    }

    struct PresetFile
    {
        std::vector<IsoMapPack5Entry> entries;
        std::vector<std::pair<std::string, std::string>> anns;   // 原样保留的注解 key/value
        // 块里的“空格”（捕获时本来就没地形，或 tile 0 存不进 IsoMapPack5）。
        // FA2 用 [Waypoints] 表达这些洞：坐标写 x*1000+y，4F128A 会把它们标成 ignore，
        // 粘贴时 ImageData == NULL 就跳过 —— 这样贴出来的块才和剪贴板一模一样。
        std::vector<std::pair<int, int>> holes;   // (FX, FY)
        int maxTileSet = 9999;
    };

    int ParseTileSetId(const std::string& value)
    {
        const size_t p = value.find("TileSet=");
        if (p == std::string::npos) return 0;
        return atoi(value.c_str() + p + 8);
    }

    // 2026-12-15：按“当前注解矩形 + 当前 entries”重算洞表：
    //   · 只保留落在块矩形内、且没有 entry 的格子（去重）
    //   · 清掉历史残留 / 重复的旧洞 —— 旧洞会把新块的有效格子标成 ignore，块就显示成空白
    //     （2026-12-15 同志导入“斜切停车场”后 6 块全空，就是旧洞压着；见 23:45 分支）
    void NormalizeHoles(PresetFile& pf)
    {
        struct Rect { int x0, x1, y0, y1; };
        std::vector<Rect> rects;
        rects.reserve(pf.anns.size());
        for (const auto& a : pf.anns)
        {
            const int key = atoi(a.first.c_str());
            const int fx = key / 1000, fy = key % 1000;
            const size_t sp = a.second.find("Size=");
            int s0 = 0, s1 = 0;
            if (sp != std::string::npos)
                sscanf_s(a.second.c_str() + sp + 5, "%d,%d", &s0, &s1);
            if (s0 > 0 && s1 > 0)
                rects.push_back({ fx, fx + s1, fy, fy + s0 });   // x=FX 范围, y=FY 范围
        }
        std::set<std::pair<int, int>> hasEntry;
        for (const auto& e : pf.entries) hasEntry.insert({ (int)e.Y, (int)e.X });   // (FX, FY)
        std::vector<std::pair<int, int>> holes;
        std::set<std::pair<int, int>> seen;
        for (const auto& r : rects)
        {
            for (int fx = r.x0; fx < r.x1; ++fx)
            {
                for (int fy = r.y0; fy < r.y1; ++fy)
                {
                    if (hasEntry.count({ fx, fy })) continue;
                    if (seen.insert({ fx, fy }).second) holes.emplace_back(fx, fy);
                }
            }
        }
        const int before = (int)pf.holes.size();
        if ((int)holes.size() != before)
            LogF("import: holes normalized %d -> %d", before, (int)holes.size());
        pf.holes.swap(holes);
    }

    bool LoadPresetFile(const std::string& path, PresetFile& pf)
    {
        pf = PresetFile{};
        CINI ini;
        if (ini.ClearAndLoad(path.c_str()) != 0)
        {
            LogF("import: no archive map yet (%s)", path.c_str());
            return false;
        }
        try
        {
            CMapDataExt::UnPackExt(ini, pf.entries);
        }
        catch (...)
        {
            LogF("import: UnPackExt threw on %s, treating as empty", path.c_str());
            pf.entries.clear();
        }
        // [Waypoints] = 之前写进去的“洞”，必须读回来，否则下一次导入重写存档时会把洞丢掉，
        // 那些格子就会被当成 tile 0 贴出去（2026-11-21 第二次导入时被发现）。
        if (auto pSec = ini.GetSection("Waypoints"))
        {
            for (const auto& itr : pSec->GetEntities())
            {
                const std::string vs = itr.second.GetString();
                const int v = atoi(vs.c_str());
                if (v <= 0) continue;
                pf.holes.emplace_back(v / 1000, v % 1000);   // (FX, FY)
            }
            LogF("import: loaded %d hole(s) from [Waypoints]", (int)pf.holes.size());
        }

        if (auto pSec = ini.GetSection("Annotations"))
        {
            for (const auto& itr : pSec->GetEntities())
            {
                std::string key = itr.first.GetString();
                std::string value = itr.second.GetString();
                pf.maxTileSet = (std::max)(pf.maxTileSet, ParseTileSetId(value));
                pf.anns.emplace_back(std::move(key), std::move(value));
            }
        }
        NormalizeHoles(pf);
        LogF("import: loaded %s -> %d entries, %d annotations, max TileSet=%d",
             path.c_str(), (int)pf.entries.size(), (int)pf.anns.size(), pf.maxTileSet);
        return true;
    }

    // presets_xxx_archive.map 是给 4F128A 读的，但 FA2 也把它当地图看：
    // 只有 [IsoMapPack5] + [Annotations] 两节的文件会被判定「FA2 不支持此类型」而打不开。
    // 所以写盘时拿同剧场基础预设 presets_xxx.map 当骨架，去掉它的这两节，其余 [Header]/[Basic]/[Map]…
    // 原样保留（2026-11-21 同志打开时报致命错误才发现）。
    std::string BasePresetForArchive(const std::string& archivePath)
    {
        const std::string suf = "_archive.map";
        std::string p = archivePath;
        const size_t at = p.rfind(suf);
        if (at != std::string::npos && at + suf.size() == p.size())
            p = p.substr(0, at) + ".map";
        return p;
    }

    bool ReadWholeFile(const std::string& path, std::string& out)
    {
        out.clear();
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) return false;
        char buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
        fclose(f);
        return true;
    }

    bool WriteWholeFile(const std::string& path, const std::string& data)
    {
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) return false;
        const size_t w = data.empty() ? 0 : fwrite(data.data(), 1, data.size(), f);
        fclose(f);
        return w == data.size();
    }

    // 取基础预设里除 [IsoMapPack5]/[Annotations] 以外的全部内容
    std::string SkeletonSections(const std::string& basePath)
    {
        std::string t;
        if (!ReadWholeFile(basePath, t) || t.empty()) return std::string();
        std::string out;
        bool skipping = false;
        size_t i = 0;
        while (true)
        {
            size_t e = t.find('\n', i);
            if (e == std::string::npos) e = t.size();
            const std::string line = t.substr(i, e - i);
            const size_t b = line.find_first_not_of(" \t\r");
            if (b != std::string::npos && line[b] == '[')
            {
                std::string name = line.substr(b);
                for (auto& ch : name) ch = (char)toupper((unsigned char)ch);
                skipping = (name.rfind("[ISOMAPPACK5]", 0) == 0) || (name.rfind("[ANNOTATIONS]", 0) == 0)
                        || (name.rfind("[WAYPOINTS]", 0) == 0);   // 洞由我们自己写
            }
            if (!skipping)
            {
                out += line;
                out += "\n";
            }
            if (e >= t.size()) break;
            i = e + 1;
        }
        return out;
    }

    bool SavePresetFile(const std::string& path, const PresetFile& pfIn)
    {
        PresetFile pf = pfIn;
        NormalizeHoles(pf);
        std::string data = lzo::compressIsoMapPack5(
            pf.entries.data(), (int)(pf.entries.size() * sizeof(IsoMapPack5Entry)));
        data = base64::encode(data.data(), data.size());

        CINI ini;
        ini.WriteBase64String("IsoMapPack5", data.data(), (int)data.size());
        for (const auto& itr : pf.anns)
            ini.WriteString("Annotations", itr.first.c_str(), itr.second.c_str());
        // 洞：value = FX*1000 + FY（4F128A 就是这么解的）
        for (size_t i = 0; i < pf.holes.size(); ++i)
        {
            const std::string key = ItoS(300 + (int)i);
            const std::string value = ItoS(pf.holes[i].first * 1000 + pf.holes[i].second);
            ini.WriteString("Waypoints", key.c_str(), value.c_str());
        }

        const bool ok = ini.WriteToFile(path.c_str());
        if (ok)
        {
            // 补骨架：把基础预设的其它节拼到前面，FA2 才肯把这文件当地图打开
            const std::string tmpl = SkeletonSections(BasePresetForArchive(path));
            if (!tmpl.empty())
            {
                std::string own;
                if (ReadWholeFile(path, own))
                {
                    // 拼完必须统一成 CRLF 并以换行结尾：CINI 碰到裸 LF 会整份 loadRet=2，
                    // 等于存档打不开、下拉里也没有我们的类（2026-11-21 被这个坑了一轮）。
                    const std::string merged = tmpl + "\n" + own;
                    std::string fixed;
                    fixed.reserve(merged.size() + merged.size() / 16 + 8);
                    for (size_t i = 0; i < merged.size(); ++i)
                    {
                        const char ch = merged[i];
                        if (ch == '\n')
                        {
                            if (i == 0 || merged[i - 1] != '\r') fixed += '\r';
                            fixed += '\n';
                        }
                        else
                        {
                            fixed += ch;
                        }
                    }
                    if (!fixed.empty() && fixed.back() != '\n') fixed += "\r\n";
                    if (!WriteWholeFile(path, fixed))
                        LogF("import: failed to add map skeleton to %s", path.c_str());
                }
            }
            else
            {
                LogF("import: base preset for skeleton missing (expected %s)",
                     BasePresetForArchive(path).c_str());
            }
        }
        LogF("import: %s %s (%d entries, %d annotations)",
             ok ? "wrote" : "FAILED to write", path.c_str(),
             (int)pf.entries.size(), (int)pf.anns.size());
        return ok;
    }

    // 一条“格”：坐标是 FA2 坐标（X=FX, Y=FY），tile 是 32 位合并后的号
    struct ImportCell { int fx, fy, tile, sub, level, ice; };

    bool SlotCells(const TerrainClip::Slot& s, std::vector<ImportCell>& cells,
                   int& fx0, int& fy0, int& fxs, int& fys)
    {
        cells.clear();
        if (s.buf.size() < 16 + sizeof(MyClipboardData)) return false;
        size_t n = (s.buf.size() - 16) / sizeof(MyClipboardData);
        // 载荷尾巴上还挂着字符串池，按缓冲区长度算会把字符串当成格子读，
        // 所以格数以 .tcb 头里的 cells 为准（2026-11-21 大块导入算出天文数字才发现）。
        if (s.cells > 0 && (size_t)s.cells < n) n = (size_t)s.cells;
        int minX = INT_MAX, minY = INT_MAX, maxX = INT_MIN, maxY = INT_MIN;
        for (size_t i = 0; i < n; ++i)
        {
            MyClipboardData cd;
            memcpy(&cd, s.buf.data() + 16 + i * sizeof(MyClipboardData), sizeof(cd));
            const int tile = (int)cd.TileIndex | ((int)cd.TileIndexHiPart << 16);
            // 只有 65535 算“没有地形”。tile 0 是有效地形（草地/沙地那种），
            // 之前连 0 和 1105 一起当空格滤掉，导致导入出来的块带洞（2026-11-21 模拟实验发现）。
            if (tile == 65535) continue;
            cells.push_back({ cd.X, cd.Y, tile, cd.TileSubIndex, cd.Height, cd.IceGrowth });
            minX = (std::min)(minX, cd.X); maxX = (std::max)(maxX, cd.X);
            minY = (std::min)(minY, cd.Y); maxY = (std::max)(maxY, cd.Y);
        }
        if (cells.empty()) return false;
        fx0 = minX; fy0 = minY;
        fxs = maxX - minX + 1;
        fys = maxY - minY + 1;
        return true;
    }

    typedef std::set<std::pair<int, int>> OccSet;

    // 把某个 TileSet id 的旧内容从 PresetFile 里剔掉（覆盖导入用）：
    //   · 删掉 TileSet==id 的注解
    //   · 这些注解矩形覆盖的格子从 entries 里删掉（别的矩形要用的格子保留）
    // 返回删掉的注解条数（= 旧块数）。
    int DropTileSet(PresetFile& pf, int ts)
    {
        struct Rect { int x0, x1, y0, y1; };
        std::vector<Rect> dead;
        std::vector<std::pair<std::string, std::string>> keep;
        for (const auto& a : pf.anns)
        {
            const int id = ParseTileSetId(a.second);
            if (id != ts) { keep.push_back(a); continue; }
            // 解析 key / Size 得到矩形（key = FX*1000 + FY，Size = <FY跨度>,<FX跨度>）
            const int key = atoi(a.first.c_str());
            const int fx = key / 1000, fy = key % 1000;
            const size_t sp = a.second.find("Size=");
            int s0 = 0, s1 = 0;
            if (sp != std::string::npos)
                sscanf_s(a.second.c_str() + sp + 5, "%d,%d", &s0, &s1);
            if (s0 > 0 && s1 > 0)
                dead.push_back({ fx, fx + s1, fy, fy + s0 });
        }
        const int removed = (int)(pf.anns.size() - keep.size());
        pf.anns.swap(keep);
        if (removed == 0 || dead.empty()) return removed;

        // 保留：不被任何 dead 矩形覆盖的格子
        std::vector<IsoMapPack5Entry> alive;
        alive.reserve(pf.entries.size());
        for (const auto& e : pf.entries)
        {
            bool hit = false;
            for (const auto& r : dead)
            {
                // entry.X = FY, entry.Y = FX
                if ((int)e.X >= r.y0 && (int)e.X < r.y1 && (int)e.Y >= r.x0 && (int)e.Y < r.x1)
                { hit = true; break; }
            }
            if (!hit) alive.push_back(e);
        }
        pf.entries.swap(alive);
        // 旧块占的“洞”（[Waypoints]）也一起清掉：否则新块重用到同一位置时，
        // 这些洞会把有效格子标成 ignore（粘贴时被跳过）。
        if (!pf.holes.empty())
        {
            std::vector<std::pair<int, int>> aliveHoles;
            aliveHoles.reserve(pf.holes.size());
            for (const auto& hp : pf.holes)   // (FX, FY)
            {
                bool hit = false;
                for (const auto& r : dead)    // r.x0..x1 = FX 范围, r.y0..y1 = FY 范围
                {
                    if (hp.first >= r.x0 && hp.first < r.x1 && hp.second >= r.y0 && hp.second < r.y1)
                    { hit = true; break; }
                }
                if (!hit) aliveHoles.push_back(hp);
            }
            pf.holes.swap(aliveHoles);
        }
        return removed;
    }

    // 把一块的格子写进 IsoMapPack5。**注意 entry 是转置存的**：entry.X = FY（行）、entry.Y = FX（列），
    // 因为 4F128A 用 `infos[{e.Y, e.X}]` 取格，而粘贴循环（CIsoView/Body.cpp）是
    //   width  = CustomTile::Height = Size[1] = FX 跨度
    //   height = CustomTile::Width  = Size[0] = FY 跨度
    // 原始 presets_*.map 就是这个口径（key = FX0*1000 + FY0、Size = <FY跨度>,<FX跨度>）。
    //
    // 块里的“空格”**不填实**，而是交给调用方记进 pf.holes → 写进 [Waypoints]：
    // 4F128A 会把 Waypoints 里的坐标标成 ignore，粘贴时 ImageData == NULL 就跳过，
    // 这样贴出来的块和剪贴板逐格一致（2026-11-21 同志指出“块和剪贴板不同”）。
    // 注意 tile 0 / 0xFFFF（sub、level 都是 0）会被 compressIsoMapPack5 删掉，存不进文件，也按洞处理。
    int AppendBlockCells(const std::vector<ImportCell>& cells,
                         int fx0, int fy0, int fxs, int fys,
                         int ex0, int ey0,
                         std::vector<IsoMapPack5Entry>& out, OccSet& occ,
                         std::vector<std::pair<int, int>>& holes)
    {
        if (fxs <= 0 || fys <= 0) return 0;
        auto isEmptyCell = [](const ImportCell& c) {
            return (c.tile == 0 || c.tile == 0xFFFF) && c.sub == 0 && c.level == 0;
        };
        std::vector<const ImportCell*> grid((size_t)fxs * (size_t)fys, nullptr);
        for (const auto& c : cells)
        {
            const int dx = c.fx - fx0, dy = c.fy - fy0;
            if (dx < 0 || dy < 0 || dx >= fxs || dy >= fys) continue;
            if (isEmptyCell(c)) continue;                 // 存不进 IsoMapPack5 → 当洞
            grid[(size_t)dy * (size_t)fxs + (size_t)dx] = &c;
        }

        int holes_here = 0;
        for (int dy = 0; dy < fys; ++dy)
        {
            for (int dx = 0; dx < fxs; ++dx)
            {
                const ImportCell* c = grid[(size_t)dy * (size_t)fxs + (size_t)dx];
                if (!c)
                {
                    holes.emplace_back(ey0 + dx, ex0 + dy);   // (FX, FY)
                    occ.insert(std::make_pair(ex0 + dy, ey0 + dx));
                    ++holes_here;
                    continue;
                }
                IsoMapPack5Entry e{};
                e.X = (short)(ex0 + dy);   // entry.X = FY
                e.Y = (short)(ey0 + dx);   // entry.Y = FX
                e.TileIndex = c->tile;
                e.TileSubIndex = (unsigned char)c->sub;
                e.Level = (unsigned char)c->level;
                e.IceGrowth = (unsigned char)c->ice;
                out.push_back(e);
                occ.insert(std::make_pair((int)e.X, (int)e.Y));
            }
        }
        if (holes_here > 0)
            LogF("import: block %dx%d has %d empty cell(s) -> wrote them to [Waypoints]",
                 fxs, fys, holes_here);
        return holes_here;
    }

    // 在“已占用格集合”里找一块 w x h 的空矩形（w 沿 entry.X，h 沿 entry.Y）。
    // 撞到就跳到挡住那格的右边一格，所以不是逐格 brute force。
    bool FindFreeRect(const OccSet& occ, int w, int h, int& x0, int& y0)
    {
        // 2026-12-15 换行：以前 FY/FX 一路排到 3000（远超存档图 193x189），
        // 现在 FY（x）排到约 189 就换下一行 FX（y），整组块留在存档图可玩区里。
        const int limitX = 190;
        const int limitY = 190;
        if (w <= 0 || h <= 0) return false;
        // 落位从 iso (100,100) 起找：地图是斜二正交画的（两条轴沿菱形对角线），
        // 视图居中看到的正好是菱形中间 ≈ iso(100,100)（presets 骨架是 200x200）。
        // 之前从 (4,4) 起，块全挤在菱形最上尖端，打开存档一片空，肉眼没法查（2026-11-21 同志指出）。
        const int start = 100;
        for (int y = start; y + h <= limitY; ++y)
        {
            int x = start;
            while (x + w <= limitX)
            {
                int bx = -1;
                for (int j = 0; j < h && bx < 0; ++j)
                {
                    for (int i = 0; i < w; ++i)
                    {
                        if (occ.find(std::make_pair(x + i, y + j)) != occ.end()) { bx = x + i; break; }
                    }
                }
                if (bx < 0) { x0 = x; y0 = y; return true; }
                x = bx + 1;
            }
        }
        return false;
    }

    std::string SanitizeLabel(std::string s)
    {
        for (char& c : s) if (c == ',' || c == '=' || c == '\r' || c == '\n') c = ' ';
        return s;
    }

    // 注解里的标记键：4F128A 只认 Size / TileSet / <语言>-<id>，其它键它当没看见，
    // 所以这里塞一行 TerrainClip=<槽文件> 既不影响显示，又能事后靠它认领/回滚。
    constexpr const char* kMarkKey = "TerrainClip";

    // w = 沿 entry.X 的跨度（= FX 跨度，也就是块的宽），h = 沿 entry.Y 的跨度（= FY 跨度，块的高）
    std::string BuildAnnotation(int w, int h, int ts,
                                const std::string& nameCn, const std::string& nameEn,
                                const std::string& sourceFile)
    {
        std::string v = "20,no,no,0x000000,0xFFFFFF,";
        v += "Size=";   v += ItoS(w); v += ","; v += ItoS(h);
        v += "\\nTileSet="; v += ItoS(ts);
        if (!nameEn.empty()) { v += "\\nEnglish-"; v += ItoS(ts); v += "="; v += SanitizeLabel(nameEn); }
        if (!nameCn.empty()) { v += "\\nChinese-"; v += ItoS(ts); v += "="; v += SanitizeLabel(nameCn); }
        if (!sourceFile.empty()) { v += "\\n"; v += kMarkKey; v += "="; v += SanitizeLabel(sourceFile); }
        v += ",END";
        return v;
    }

    // 这条注解有没有起名字（老版本 python 产物只有英文名，中文界面就显示 No Name）
    bool AnnotationHasName(const std::string& value)
    {
        const size_t p = value.find("-");
        if (p == std::string::npos) return false;
        return value.find("English-") != std::string::npos
            || value.find("Chinese-") != std::string::npos;
    }

    // 从注解里取 Size / TileSet / 源文件名（取不到就给默认值）
    void ParseAnnotation(const std::string& value, int& w, int& h, int& ts)
    {
        w = h = 0; ts = 0;
        const size_t ps = value.find("Size=");
        if (ps != std::string::npos)
        {
            int a = 0, b = 0;
            if (sscanf_s(value.c_str() + ps + 5, "%d,%d", &a, &b) == 2) { w = a; h = b; }
        }
        ts = ParseTileSetId(value);
    }

    struct ImportOutcome
    {
        int blocks = 0;
        int cells = 0;
        int skipped = 0;
        int tileSet = 0;
        int purged = 0;      // 清掉的老无名注解个数
    };

    // 导入前的清场：把「没有名字」的老注解连同它的格子一起扔掉，
    // 再顺手扔掉不属于任何保留矩形的孤儿格子。只动 _archive.map，原 presets_*.map 不碰。
    int PurgeUnnamed(PresetFile& pf)
    {
        std::vector<std::pair<std::string, std::string>> keep;
        std::vector<std::pair<int, int>> rects;   // (X 跨度, Y 跨度) + 原点存在下面
        std::vector<std::pair<int, int>> origins; // (X0, Y0)
        int dropped = 0;
        for (const auto& it : pf.anns)
        {
            if (!AnnotationHasName(it.second))
            {
                ++dropped;
                continue;
            }
            keep.push_back(it);
            int w = 0, h = 0, ts = 0;
            ParseAnnotation(it.second, w, h, ts);
            const int key = atoi(it.first.c_str());
            // 注解 X（key/1000）走 entry.Y，注解 Y（key%1000）走 entry.X
            origins.emplace_back(key % 1000, key / 1000);   // (entry.X0, entry.Y0)
            rects.emplace_back(w, h);                        // (entry.X 跨度, entry.Y 跨度)
        }
        if (dropped == 0) return 0;

        std::vector<IsoMapPack5Entry> entries;
        entries.reserve(pf.entries.size());
        for (const auto& e : pf.entries)
        {
            bool inside = false;
            for (size_t i = 0; i < rects.size() && !inside; ++i)
            {
                const int x0 = origins[i].first, y0 = origins[i].second;
                inside = (e.X >= x0 && e.X < x0 + rects[i].first
                       && e.Y >= y0 && e.Y < y0 + rects[i].second);
            }
            if (inside) entries.push_back(e);
        }
        LogF("import: purge %d unnamed annotation(s), entries %d -> %d",
             dropped, (int)pf.entries.size(), (int)entries.size());
        pf.anns.swap(keep);
        pf.entries.swap(entries);
        // 清完之后重算最大 TileSet id，否则被扔掉的那条里的大号会把新 id 顶到天上去
        pf.maxTileSet = 9999;
        for (const auto& it : pf.anns)
            pf.maxTileSet = (std::max)(pf.maxTileSet, ParseTileSetId(it.second));
        return dropped;
    }

    bool ImportSlots(const std::vector<size_t>& slotIdx, int wantTileSet,
                     const std::string& nameCn, const std::string& nameEn, ImportOutcome& out)
    {
        out = ImportOutcome{};
        const auto& slots = TerrainClip::Slots();
        if (slotIdx.empty()) { Log("import: nothing selected"); return false; }

        // 只有同一剧场的块能一起导入（_archive.map 是按剧场分的）
        const int theater = slots[slotIdx[0]].theater;
        std::string badList;
        for (size_t i : slotIdx)
        {
            if (i >= slots.size())
            {
                LogF("import: slot index %d out of range, abort", (int)i);
                return false;
            }
            if (slots[i].theater != theater)
            {
                LogF("import: slot %d is theater %c, not %c, abort",
                     (int)i, (char)slots[i].theater, (char)theater);
                if (!badList.empty()) badList += "、";
                badList += slots[i].theaterName;
            }
        }
        if (!badList.empty())
        {
            char msg[512];
            sprintf_s(msg,
                      "只能一次导入同一剧场的地形块。\n\n"
                      "当前这批里混进了：%s\n"
                      "（第一个块是 %s）\n\n"
                      "地形集是按剧场分文件的，混着导会写错文件，所以先拦下来。\n"
                      "请按剧场分开导。",
                      badList.c_str(), slots[slotIdx[0]].theaterName.c_str());
            MessageBoxA(g_win, msg, "地形剪贴板 · 导入地形集",
                        MB_OK | MB_ICONWARNING | MB_TOPMOST);
            return false;
        }

        const std::string path = ArchiveMapPath(theater);
        PresetFile pf;
        LoadPresetFile(path, pf);

        // 新一轮导入先清掉以前留下的无名块
        out.purged = PurgeUnnamed(pf);

        OccSet occ;
        for (const auto& e : pf.entries) occ.insert(std::make_pair((int)e.X, (int)e.Y));
        // 2026-12-15：洞也算占用 —— 否则新块会排到别的块的空格（旧洞）上，显示成空白
        for (const auto& h : pf.holes) occ.insert(std::make_pair(h.second, h.first));   // (X=FY, Y=FX)

        auto ledger = LoadImportLedger(theater);
        const int ts = wantTileSet > 0 ? wantTileSet : (std::max)(100003, pf.maxTileSet + 1);
        out.tileSet = ts;
        LogF("import: %d slot(s) -> %s, TileSet=%d, %d existing entries",
             (int)slotIdx.size(), path.c_str(), ts, (int)pf.entries.size());

        struct NewBlock { int ts, fx0, fy0, w, h; std::string file; };
        std::vector<NewBlock> newBlocks;

        for (size_t idx : slotIdx)
        {
            const auto& s = slots[idx];
            const std::string file = FileNameOf(s.filePath);
            auto& mine = ledger[file];
            if (std::find(mine.begin(), mine.end(), ts) != mine.end())
            {
                LogF("import: %s already in TileSet %d, skip", file.c_str(), ts);
                ++out.skipped;
                continue;
            }

            std::vector<ImportCell> cells;
            int fx0 = 0, fy0 = 0, fxs = 0, fys = 0;
            if (!SlotCells(s, cells, fx0, fy0, fxs, fys))
            {
                LogF("import: slot=%d %s has no terrain cells, skip", (int)idx, file.c_str());
                ++out.skipped;
                continue;
            }

            // entry 空间：entry.X 走 FX（列），entry.Y 走 FY（行）。
            // 4F128A 给块图取的 Width 就是注解 Size 的第一个数 = entry.X 跨度，
            // 所以 Size 必须先写 FX 跨度，这样 5x2 的块在地形集里也是 5 宽 2 高。
            // （2026-11-21 同志指出之前写反了：块被转置成 2 宽 5 高。）
            int gx0 = 0, gy0 = 0;
            if (!FindFreeRect(occ, fys, fxs, gx0, gy0))
            {
                LogF("import: no free rect for slot=%d (%dx%d), skip", (int)idx, fxs, fys);
                ++out.skipped;
                continue;
            }

            AppendBlockCells(cells, fx0, fy0, fxs, fys, gx0, gy0, pf.entries, occ, pf.holes);

            std::string cn = nameCn;
            if (cn.empty())
            {
                cn = TheaterNameOf((char)theater);
                cn += " ";
                cn += ItoS(fxs);
                cn += "x";
                cn += ItoS(fys);
                cn += " ";
                cn += ItoS((int)cells.size());
                cn += " cells [TC]";
            }
            std::string en = nameEn.empty() ? (file + " [TC]") : nameEn;

            // 注解 X（key/1000）= entry.Y 原点，注解 Y（key%1000）= entry.X 原点
            pf.anns.emplace_back(ItoS(gy0 * 1000 + gx0),
                                 BuildAnnotation(fys, fxs, ts, cn, en, file));
            pf.maxTileSet = (std::max)(pf.maxTileSet, ts);
            mine.push_back(ts);
            newBlocks.push_back({ ts, gx0, gy0, fxs, fys, file });
            ++out.blocks;
            out.cells += (int)cells.size();

            LogF("import: slot=%d %s -> FX=%d FY=%d W=%d H=%d cells=%d",
                 (int)idx, file.c_str(), gy0, gx0, fxs, fys, (int)cells.size());
        }

        if (out.blocks == 0 && out.purged == 0)
        {
            Log("import: nothing written");
            return false;
        }

        if (!SavePresetFile(path, pf))
        {
            MessageBoxA(g_win, "写 presets_<剧场>_archive.map 失败。\n细节见 Fa2sp.log 里的 [TerrainClip] import 行。",
                        "地形剪贴板 · 导入", MB_OK | MB_ICONERROR | MB_TOPMOST);
            return false;
        }
        SaveImportLedger(theater, ledger);
        for (const auto& b : newBlocks)
            AppendLedgerBlock(theater, b.ts, b.file, b.fx0, b.fy0, b.w, b.h);

        {
            PresetFile check;
            LoadPresetFile(path, check);
        }
        return true;
    }

    // ---------------- 预处理：合类 / 撤回重做 / 一次导入 ----------------
    //
    // 工作流（同志 2026-11-21 04:5x 定）：
    //   多选窗口里先把地形块**分成类**（只是预处理，不写盘） → 分类过程用撤回/重做纠错
    //   → 按「导入」一次性把每个类按名字写进 presets_<剧场>_archive.map。
    //   所以回滚不在这里做，分类阶段的撤回/重做就接管了回滚。
    //   类 = 一个 TileSet id；类里的每个块 = 一条同名同 id 的注解。

    const char kDestTheaters[] = { 'T', 'A', 'U', 'N', 'L', 'D' };
    const char* const kDestNames[] = { "Temperate", "Snow", "Urban", "NewUrban", "Lunar", "Desert" };

    int TheaterBit(int theater)
    {
        for (int i = 0; i < 6; ++i)
            if ((int)(unsigned char)kDestTheaters[i] == theater) return 1 << i;
        return 1;
    }

    struct StageClass
    {
        std::string cn;                    // 中文名（空 = No Name）
        std::string en;                    // 英文名（空 = 用中文名顶上）
        int theater = 0;                   // 成员块的来源剧场
        std::vector<std::string> members;  // 槽文件名
        int tileSet = 0;                   // 导入后分到的 id（0 = 还没导）
        // 这个类要写进哪些剧场（位图；0 = 没设置，只写自己那个剧场）
        int dests = 0;
    };

    std::vector<StageClass> g_classes;
    std::set<std::string>   g_hiddenSlots;    // 「视图隐藏」的块（只在窗口里不显示，数据不动）
    std::vector<std::string> g_stageUndo;     // 快照（序列化文本）
    std::vector<std::string> g_stageRedo;

    std::string StagePath()
    {
        std::string p = ExeDir();
        p += "TerrainClip\\stage.ini";
        return p;
    }

    std::string CleanField(const std::string& s)
    {
        std::string r;
        for (char c : s) r += (c == '|' || c == '\r' || c == '\n' || c == ',') ? ' ' : c;
        return r;
    }

    std::string SerializeStage()
    {
        std::string t;
        for (const auto& c : g_classes)
        {
            t += "C|"; t += CleanField(c.cn); t += "|"; t += CleanField(c.en); t += "|";
            t += ItoS(c.theater); t += "|"; t += ItoS(c.tileSet); t += "|";
            t += ItoS(c.dests); t += "|";
            for (size_t i = 0; i < c.members.size(); ++i)
            {
                if (i) t += ",";
                t += CleanField(c.members[i]);
            }
            t += "\n";
        }
        for (const auto& h : g_hiddenSlots) { t += "H|"; t += CleanField(h); t += "\n"; }
        return t;
    }

    // 去掉首尾空白（stage.ini 里老行尾常带空格/CR，原样比较会被判“成员不见了”）
    std::string TrimWs(const std::string& v)
    {
        size_t b = 0, e = v.size();
        while (b < e && (v[b] == ' ' || v[b] == '\t' || v[b] == '\r' || v[b] == '\n')) ++b;
        while (e > b && (v[e - 1] == ' ' || v[e - 1] == '\t' || v[e - 1] == '\r' || v[e - 1] == '\n')) --e;
        return v.substr(b, e - b);
    }

    void ApplyStage(const std::string& text)
    {
        g_classes.clear();
        g_hiddenSlots.clear();
        size_t pos = 0;
        while (pos < text.size())
        {
            size_t eol = text.find('\n', pos);
            if (eol == std::string::npos) eol = text.size();
            std::string line = text.substr(pos, eol - pos);
            pos = eol + 1;
            if (line.empty()) continue;

            std::vector<std::string> f;
            size_t s = 0;
            while (true)
            {
                size_t bar = line.find('|', s);
                if (bar == std::string::npos) { f.push_back(line.substr(s)); break; }
                f.push_back(line.substr(s, bar - s));
                s = bar + 1;
            }
            if (f.empty()) continue;
            // stage.ini 的老行尾常带空格/CR（成员名、H 行都有），统一去掉，否则“最后一个成员”
            // 会被当成不存在的文件（2026-12-15：六神签名/231810 就这么被误清掉）
            for (auto& x : f) x = TrimWs(x);
            if (f[0] == "H" && f.size() >= 2) { g_hiddenSlots.insert(f[1]); continue; }
            if (f[0] != "C" || f.size() < 6) continue;
            StageClass c;
            c.cn = f[1];
            c.en = f[2];
            c.theater = atoi(f[3].c_str());
            c.tileSet = atoi(f[4].c_str());
            // 新格式 C|cn|en|theater|tileSet|dests|members；老格式 6 段没有 dests
            size_t memIdx = 5;
            if (f.size() >= 7) { c.dests = atoi(f[5].c_str()); memIdx = 6; }
            const std::string mem = f[memIdx];
            size_t ms = 0;
            while (ms < mem.size())
            {
                size_t comma = mem.find(',', ms);
                if (comma == std::string::npos)
                {
                    const std::string tok = TrimWs(mem.substr(ms));
                    if (!tok.empty()) c.members.push_back(tok);
                    break;
                }
                {
                    const std::string tok = TrimWs(mem.substr(ms, comma - ms));
                    if (!tok.empty()) c.members.push_back(tok);
                }
                ms = comma + 1;
            }
            g_classes.push_back(std::move(c));
        }
    }

    void SaveStage()
    {
        EnsureDir(ExeDir() + "TerrainClip");
        FILE* f = nullptr;
        if (fopen_s(&f, StagePath().c_str(), "wb") == 0 && f)
        {
            const std::string t = SerializeStage();
            fwrite(t.data(), 1, t.size(), f);
            fclose(f);
        }
    }

    void LoadStage()
    {
        FILE* f = nullptr;
        if (fopen_s(&f, StagePath().c_str(), "rb") != 0 || !f)
        {
            ApplyStage(std::string());      // 文件不在或被删了就当空的，别留着内存里的旧类
            return;
        }
        std::string t;
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) t.append(buf, n);
        fclose(f);
        ApplyStage(t);
        LogF("stage: loaded %d class(es), %d hidden slot(s)",
             (int)g_classes.size(), (int)g_hiddenSlots.size());
    }

    // 撤回/重做只回滚“块归谁”，不增删类（同志 2026-11-21：撤回不能影响已经建立的类）
    std::string SerializeMembers()
    {
        std::string t;
        for (const auto& c : g_classes)
        {
            t += "M|"; t += CleanField(c.cn); t += "|"; t += CleanField(c.en); t += "|";
            t += ItoS(c.theater); t += "|";
            for (size_t i = 0; i < c.members.size(); ++i)
            {
                if (i) t += ",";
                t += CleanField(c.members[i]);
            }
            t += "\n";
        }
        return t;
    }

    void ApplyMembers(const std::string& text)
    {
        size_t pos = 0;
        while (pos < text.size())
        {
            size_t eol = text.find('\n', pos);
            if (eol == std::string::npos) eol = text.size();
            const std::string line = text.substr(pos, eol - pos);
            pos = eol + 1;
            if (line.size() < 3 || line[0] != 'M') continue;
            std::vector<std::string> f;
            size_t s = 0;
            while (true)
            {
                size_t bar = line.find('|', s);
                if (bar == std::string::npos) { f.push_back(line.substr(s)); break; }
                f.push_back(line.substr(s, bar - s));
                s = bar + 1;
            }
            if (f.size() < 5) continue;
            const int theater = atoi(f[3].c_str());
            for (auto& c : g_classes)
            {
                if (c.cn != f[1] || c.en != f[2] || c.theater != theater) continue;
                c.members.clear();
                const std::string& mem = f[4];
                size_t ms = 0;
                while (ms < mem.size())
                {
                    size_t comma = mem.find(',', ms);
                    if (comma == std::string::npos) { c.members.push_back(mem.substr(ms)); break; }
                    if (comma > ms) c.members.push_back(mem.substr(ms, comma - ms));
                    ms = comma + 1;
                }
                break;
            }
        }
    }

    void PushStageUndo()
    {
        g_stageUndo.push_back(SerializeMembers());
        if (g_stageUndo.size() > 64) g_stageUndo.erase(g_stageUndo.begin());
        g_stageRedo.clear();
    }

    bool StageUndo()
    {
        if (g_stageUndo.empty()) return false;
        g_stageRedo.push_back(SerializeMembers());   // 只记成员，类本身不动
        ApplyMembers(g_stageUndo.back());
        g_stageUndo.pop_back();
        SaveStage();
        LogF("stage: undo (%d undo / %d redo left)", (int)g_stageUndo.size(), (int)g_stageRedo.size());
        return true;
    }

    bool StageRedo()
    {
        if (g_stageRedo.empty()) return false;
        g_stageUndo.push_back(SerializeMembers());
        ApplyMembers(g_stageRedo.back());
        g_stageRedo.pop_back();
        SaveStage();
        LogF("stage: redo (%d undo / %d redo left)", (int)g_stageUndo.size(), (int)g_stageRedo.size());
        return true;
    }

    int SlotIndexByFile(const std::string& file)
    {
        const std::string want = TrimWs(file);
        const auto& slots = TerrainClip::Slots();
        for (size_t i = 0; i < slots.size(); ++i)
            if (!slots[i].deleted && FileNameOf(slots[i].filePath) == want) return (int)i;
        return -1;
    }

    // 类里挂着“已经不在槽位列表里”的成员（被删进 trash、或从别的副本删掉）：
    // 这种死引用会让 ClassFullyImportable 判 false —— 旧内容不敢删，但导入又把还在的成员
    // 再追加一遍 → 存档里同一类出现两份（2026-12-14 实测：100005 加 6 块后整类重复）。
    // 导入前统一清掉，让类重新“完整可导”，再走「删旧 → 重写全部」。
    int PruneMissingMembers(const std::set<int>* only = nullptr)
    {
        int pruned = 0;
        for (size_t ci = 0; ci < g_classes.size(); ++ci)
        {
            if (only && !only->count((int)ci)) continue;
            auto& mem = g_classes[ci].members;
            std::vector<std::string> keep;
            keep.reserve(mem.size());
            for (const auto& file : mem)
            {
                if (SlotIndexByFile(file) < 0)
                {
                    ++pruned;
                    LogF("stage: prune missing member %s from class \"%s\"",
                         file.c_str(), g_classes[ci].cn.c_str());
                    continue;
                }
                keep.push_back(file);
            }
            if (keep.size() != mem.size()) mem.swap(keep);
        }
        if (pruned > 0) SaveStage();
        return pruned;
    }

    struct ImportAllOutcome
    {
        int classes = 0, blocks = 0, cells = 0, purged = 0, failed = 0, overwritten = 0;
    };

    // 一次把「所有已经分好的类」导进各自剧场的地形集
    // 删类时用：把这个 TileSet id 从所有剧场的存档里删掉，并清掉台账里对应的序列
    int PurgeClassEverywhere(int ts)
    {
        if (ts <= 0) return 0;
        int removed = 0;
        for (int t = 0; t < 6; ++t)
        {
            const int theater = (int)(unsigned char)kDestTheaters[t];
            const std::string path = ArchiveMapPath(theater);
            if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                PresetFile pf;
                if (LoadPresetFile(path, pf))
                {
                    const int n = DropTileSet(pf, ts);
                    if (n > 0) { SavePresetFile(path, pf); removed += n; }
                }
            }
            // 台账（import_<剧场>.ini）里的旧序列先留着，不影响地图集加载
        }
        LogF("class purge: id=%d removed %d old annotation(s) from archives", ts, removed);
        return removed;
    }

    // 这次导入会覆盖/删除什么？给「覆盖确认」弹窗用。空字符串 = 没变化。
    std::string DescribeClassOverwrite(const std::set<int>& only)
    {
        std::string txt;
        std::map<int, PresetFile> cache;
        for (int ci : only)
        {
            if (ci < 0 || (size_t)ci >= g_classes.size()) continue;
            const auto& c = g_classes[(size_t)ci];
            if (c.tileSet <= 0 || c.theater == 0) continue;
            auto it = cache.find(c.theater);
            if (it == cache.end())
            {
                PresetFile pf;
                LoadPresetFile(ArchiveMapPath(c.theater), pf);
                it = cache.emplace(c.theater, std::move(pf)).first;
            }
            int oldBlocks = 0;
            for (const auto& a : it->second.anns)
                if (ParseTileSetId(a.second) == c.tileSet) ++oldBlocks;
            const int newBlocks = (int)c.members.size();
            if (oldBlocks == newBlocks) continue;
            char line[512];
            if (newBlocks == 0)
                sprintf_s(line, "· %s（id %d）：存档里 %d 块 → 0 块（这个类会从存档里被删掉）\n",
                          c.cn.c_str(), c.tileSet, oldBlocks);
            else
                sprintf_s(line, "· %s（id %d）：存档里 %d 块 → 写入 %d 块\n",
                          c.cn.c_str(), c.tileSet, oldBlocks, newBlocks);
            txt += line;
        }
        return txt;
    }

    bool ImportAllClasses(ImportAllOutcome& out, const std::set<int>* only = nullptr)
    {
        out = ImportAllOutcome{};
        if (g_classes.empty())
        {
            Log("import-all: no class staged");
            return false;
        }

        // 先清掉类里的死成员引用（被删掉的槽），否则类会被判“不完整”→ 旧内容不删 + 又追加一遍
        {
            const int pruned = PruneMissingMembers(only);
            if (pruned > 0) LogF("import-all: pruned %d missing member(s) before import", pruned);
        }

        struct TheaterCtx
        {
            int theater = 0;
            std::string path;
            PresetFile pf;
            OccSet occ;
        };
        std::map<int, TheaterCtx> ctxs;

        // 这个类能不能整块导进去？有成员没归档 / 找不到 / 没有地形格子 → 不能。
        // 这种情况绝不能先删旧内容，否则存档里就剩下更少的块（“导入不全”就是这么来的）。
        auto ClassFullyImportable = [&](const StageClass& c) -> bool
        {
            if (c.members.empty()) return false;
            const auto& all = TerrainClip::Slots();
            for (const auto& file : c.members)
            {
                const int idx = SlotIndexByFile(file);
                if (idx < 0) { LogF("import-all: %s not found -> class not importable", file.c_str()); return false; }
                const auto& s = all[(size_t)idx];
                // 临时块（未归档）其实是磁盘上真实存在的 .tcb，照样能导入 —— 不再整类拦掉

                std::vector<ImportCell> tmp;
                int a = 0, b = 0, cc = 0, dd = 0;
                if (!SlotCells(s, tmp, a, b, cc, dd) || tmp.empty())
                { LogF("import-all: %s has no cells -> class not importable", file.c_str()); return false; }
            }
            return true;
        };

        // 每个类能不能整类重写：算一次；覆盖阶段和写入阶段用同一份结论
        std::map<int, bool> importable;
        for (size_t ci = 0; ci < g_classes.size(); ++ci)
        {
            if (only && !only->count((int)ci)) continue;
            importable[(int)ci] = ClassFullyImportable(g_classes[ci]);
        }

        int totalSteps = 0;
        for (size_t ci = 0; ci < g_classes.size(); ++ci)
        {
            if (only && !only->count((int)ci)) continue;
            const int ds = g_classes[ci].dests ? g_classes[ci].dests : TheaterBit(g_classes[ci].theater);
            int cnt = 0;
            for (int k = 0; k < 6; ++k) if (ds & (1 << k)) ++cnt;
            totalSteps += cnt > 0 ? cnt : 1;
        }
        g_progDoneClasses = 0;
        TcProgressBegin("地形剪贴板 · 正在导入地形集", totalSteps > 0 ? totalSteps : 1);

        // ---- 覆盖第一遍：把选中类的 TileSet id 从「所有剧场」的存档里删掉 ----
        // 包括这次没勾选的目标地形：上次写了雪地、这次没勾雪地，雪地那份也要消失。
        for (int t = 0; t < 6; ++t)
        {
            const int theater = (int)(unsigned char)kDestTheaters[t];
            const std::string path = ArchiveMapPath(theater);
            if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            PresetFile pf;
            if (!LoadPresetFile(path, pf)) continue;
            int removedHere = 0;
            for (size_t ci = 0; ci < g_classes.size(); ++ci)
            {
                if (only && !only->count((int)ci)) continue;
                const int id = g_classes[ci].tileSet;
                if (id <= 0) continue;
                if (!importable[(int)ci])
                {
                    LogF("overwrite: class \"%s\" not fully importable -> keep old content in theater %c",
                         g_classes[ci].cn.c_str(), (char)theater);
                    continue;
                }
                removedHere += DropTileSet(pf, id);
            }
            // 只有真的删掉了东西才写回：没删到就不碰这个文件（同志要求，避免无谓重写）
            if (removedHere > 0)
            {
                out.overwritten += removedHere;
                LogF("overwrite: theater=%c removed %d old annotation(s)", (char)theater, removedHere);
                SavePresetFile(path, pf);
            }
        }

        const auto& slots = TerrainClip::Slots();
        for (size_t ci = 0; ci < g_classes.size(); ++ci)
        {
            if (only && !only->count((int)ci)) continue;      // 只导勾选的类
            auto& c = g_classes[ci];
            if (c.members.empty()) continue;
            if (!importable[(int)ci])
            {
                // 不能整类重写 → 保持存档旧内容；但绝不能再把现有成员追加一遍（会重复）
                LogF("import-all: class \"%s\" skipped (not fully importable; old content kept, nothing appended)",
                     c.cn.c_str());
                out.failed += (int)c.members.size();
                continue;
            }
            if (c.theater == 0)
            {
                const int idx = SlotIndexByFile(c.members[0]);
                if (idx >= 0) c.theater = slots[idx].theater;
            }
            // 目标剧场：没设置就只写自己那个；设置了就逐个写进去（跨剧场地形可能不通用）
            std::vector<int> dests;
            if (c.dests == 0)
            {
                dests.push_back(c.theater);
            }
            else
            {
                for (int di = 0; di < 6; ++di)
                    if (c.dests & (1 << di)) dests.push_back((int)(unsigned char)kDestTheaters[di]);
                if (dests.empty()) dests.push_back(c.theater);
            }

            for (int dest : dests)
            {
            {
                char ptxt[256];
                sprintf_s(ptxt, "类 \"%s\" -> %c   (%d 块)", c.cn.c_str(), (char)dest, (int)c.members.size());
                TcProgressSet(++g_progDoneClasses, ptxt);
            }
            auto it = ctxs.find(dest);
            if (it == ctxs.end())
            {
                TheaterCtx ctx;
                ctx.theater = dest;
                ctx.path = ArchiveMapPath(dest);
                LoadPresetFile(ctx.path, ctx.pf);
                out.purged += PurgeUnnamed(ctx.pf);
                for (const auto& e : ctx.pf.entries)
                    ctx.occ.insert(std::make_pair((int)e.X, (int)e.Y));
                // 2026-12-15：洞也算占用（同单类导入，避免新块排到旧洞上）
                for (const auto& h : ctx.pf.holes)
                    ctx.occ.insert(std::make_pair(h.second, h.first));
                it = ctxs.emplace(dest, std::move(ctx)).first;
            }
            TheaterCtx& ctx = it->second;

            const int ts = (c.tileSet > 0) ? c.tileSet : (std::max)(100003, ctx.pf.maxTileSet + 1);
            c.tileSet = ts;
            ctx.pf.maxTileSet = (std::max)(ctx.pf.maxTileSet, ts);

            if (dest != c.theater)
                LogF("import-all: class=\"%s\" writes into foreign theater %c (may look wrong)",
                     c.cn.c_str(), (char)dest);

            int blocks = 0;
            for (const auto& file : c.members)
            {
                const int idx = SlotIndexByFile(file);
                if (idx < 0) { LogF("import-all: slot file %s not found, skip", file.c_str()); ++out.failed; continue; }
                const auto& s = slots[idx];
                if (s.theater != c.theater)
                    LogF("import-all: %s is theater %c but class theater is %c — allowed (cross-theater)",
                         file.c_str(), (char)s.theater, (char)c.theater);
                // 未归档的临时块也照写（以前这里 skip，导致“导入没成功”）

                std::vector<ImportCell> cells;
                int fx0 = 0, fy0 = 0, fxs = 0, fys = 0;
                if (!SlotCells(s, cells, fx0, fy0, fxs, fys))
                {
                    LogF("import-all: %s has no terrain cells, skip", file.c_str());
                    ++out.failed;
                    continue;
                }
                int gx0 = 0, gy0 = 0;
                if (!FindFreeRect(ctx.occ, fys, fxs, gx0, gy0))
                {
                    LogF("import-all: no free rect for %s (%dx%d), skip", file.c_str(), fxs, fys);
                    ++out.failed;
                    continue;
                }
                AppendBlockCells(cells, fx0, fy0, fxs, fys, gx0, gy0, ctx.pf.entries, ctx.occ, ctx.pf.holes);

                const std::string cn = c.cn.empty() ? "No Name" : c.cn;
                const std::string en = c.en.empty() ? cn : c.en;
                ctx.pf.anns.emplace_back(ItoS(gy0 * 1000 + gx0),
                                         BuildAnnotation(fys, fxs, ts, cn, en, file));
                ++blocks;
                out.cells += (int)cells.size();
                LogF("import-all: class=\"%s\" TileSet=%d %s -> FX=%d FY=%d W=%d H=%d",
                     cn.c_str(), ts, file.c_str(), gy0, gx0, fxs, fys);

                {
                    CINI ini;
                    ini.ClearAndLoad(ImportLedgerPath(c.theater).c_str());
                    ini.AddOrGetSection("Blocks");
                    SYSTEMTIME st{};
                    GetLocalTime(&st);
                    char val[600];
                    sprintf_s(val, "%s|FX0=%d|FY0=%d|W=%d|H=%d|%04d%02d%02d-%02d%02d%02d|%s",
                              file.c_str(), gy0, gx0, fxs, fys,
                              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                              cn.c_str());
                    // 键不能只用 TileSet id：一个类里多块共用一个 id 会互相覆盖，所以带上块序号
                    const std::string ledgerKey = ItoS(ts) + "_" + ItoS(blocks);
                    ini.WriteString("Blocks", ledgerKey.c_str(), val);
                    ini.WriteToFile(ImportLedgerPath(c.theater).c_str());
                }
            }
            if (blocks > 0) { ++out.classes; out.blocks += blocks; }
            }   // for (int dest : dests)
        }

        bool ok = true;
        for (auto& it : ctxs)
        {
            if (!SavePresetFile(it.second.path, it.second.pf)) ok = false;
        }
        TcProgressEnd();
        SaveStage();
        LogF("import-all: classes=%d blocks=%d cells=%d purged=%d failed=%d",
             out.classes, out.blocks, out.cells, out.purged, out.failed);
        return ok && out.blocks > 0;
    }

    // 右键改名时，如果这个类已经导入过（tileSet>0），把存档注解里的名字一起改掉，
    // 否则地形集浏览器还显示旧名/No Name，看起来就是"改了名没用"。
    // 返回改写过注解的剧场文件数。
    int RewriteClassNamesInArchives(int ts, const std::string& cn, const std::string& en)
    {
        if (ts <= 0) return 0;
        const std::string realCn = cn.empty() ? "No Name" : cn;
        const std::string realEn = en.empty() ? realCn : en;
        int changedFiles = 0;
        for (int t = 0; t < 6; ++t)
        {
            const int theater = (int)(unsigned char)kDestTheaters[t];
            const std::string path = ArchiveMapPath(theater);
            if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            PresetFile pf;
            if (!LoadPresetFile(path, pf)) continue;
            bool any = false;
            for (auto& a : pf.anns)
            {
                if (ParseTileSetId(a.second) != ts) continue;
                int w = 0, h = 0, its = 0;
                ParseAnnotation(a.second, w, h, its);
                // 保留原来记的源槽文件名（TerrainClip=xxx）
                std::string src;
                const std::string mark = "\\nTerrainClip=";
                const size_t mp = a.second.find(mark);
                if (mp != std::string::npos)
                {
                    const size_t st = mp + mark.size();
                    const size_t ed = a.second.find(",END", st);
                    if (ed != std::string::npos) src = a.second.substr(st, ed - st);
                }
                a.second = BuildAnnotation(w, h, ts, realCn, realEn, src);
                any = true;
            }
            if (any && SavePresetFile(path, pf))
            {
                ++changedFiles;
                LogF("rename: rewrote names TileSet=%d in theater %c", ts, (char)theater);
            }
        }
        return changedFiles;
    }

    // ---------------- 缩略图 ----------------

    // 把源位图按比例缩到 96x96（不拉伸），超长条取中间一段再缩
    HBITMAP ScaleToThumb(HDC srcDC, HBITMAP srcBmp, int srcW, int srcH, std::vector<unsigned char>* rawOut)
    {
        if (!srcBmp || srcW <= 0 || srcH <= 0) return nullptr;

        int cropX = 0, cropY = 0, cropW = srcW, cropH = srcH;
        const double maxRatio = 3.0;
        if ((double)srcW / srcH > maxRatio)
        {
            cropW = (int)(srcH * maxRatio);
            cropX = (srcW - cropW) / 2;
        }
        else if ((double)srcH / srcW > maxRatio)
        {
            cropH = (int)(srcW * maxRatio);
            cropY = (srcH - cropH) / 2;
        }

        const int outW = 96, outH = 96;
        double scale = std::min((double)outW / cropW, (double)outH / cropH);
        int dstW = (int)(cropW * scale);
        int dstH = (int)(cropH * scale);
        if (dstW < 1) dstW = 1;
        if (dstH < 1) dstH = 1;

        HDC screen = GetDC(nullptr);
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = outW;
        bi.bmiHeader.biHeight = -outH;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP out = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (out)
        {
            HDC odc = CreateCompatibleDC(screen);
            HGDIOBJ oold = SelectObject(odc, out);
            RECT rc{ 0, 0, outW, outH };
            HBRUSH bg = CreateSolidBrush(RGB(24, 24, 28));
            FillRect(odc, &rc, bg);
            DeleteObject(bg);
            SetStretchBltMode(odc, HALFTONE);
            SetBrushOrgEx(odc, 0, 0, nullptr);
            StretchBlt(odc, (outW - dstW) / 2, (outH - dstH) / 2, dstW, dstH,
                       srcDC, cropX, cropY, cropW, cropH, SRCCOPY);
            if (rawOut && bits) rawOut->assign((unsigned char*)bits, (unsigned char*)bits + (size_t)outW * outH * 4);
            SelectObject(odc, oold);
            DeleteDC(odc);
        }
        ReleaseDC(nullptr, screen);
        return out;
    }

    // 复制那一刻直接截屏：用引擎自己的 MapCoord2ScreenCoord 把那块地形所在的
    // 屏幕矩形算出来，再把编辑器渲染出来的像素抓下来当缩略图。
    //
    // 坑：MapCoord2ScreenCoord 返回的是“整张地图平面坐标”（可能是上万的数），
    // 不是视图客户区坐标。要先用“鼠标位置”反推出视图偏移量再减掉。
    HBITMAP MakeScreenThumb(const MyClipboardData* data, int count,
                            int minX, int minY, int maxX, int maxY,
                            std::vector<unsigned char>* rawOut)
    {
        auto* view = CIsoView::GetInstance();
        if (!view || !view->m_hWnd) return nullptr;

        // --- 1) 求视图偏移：鼠标所在的 map coord -> 平面坐标，对比客户区坐标 ---
        int offX = 0, offY = 0;
        {
            POINT pt;
            if (!::GetCursorPos(&pt)) return nullptr;
            if (!::ScreenToClient(view->m_hWnd, &pt)) return nullptr;
            const CPoint cp(pt);
            const MapCoord mc = CIsoViewExt::GetExtension()->GetCurrentMapCoord(cp);
            int px = mc.X, py = mc.Y;
            CIsoView::MapCoord2ScreenCoord(px, py);
            offX = px - pt.x;
            offY = py - pt.y;
            LogF("thumb: offset=(%d,%d) from map(%d,%d) client(%d,%d) plane(%d,%d)",
                 offX, offY, mc.X, mc.Y, (int)pt.x, (int)pt.y, px, py);
        }

        // --- 2) 四角 -> 客户区矩形 ---
        const int xs[4] = { minX, maxX, minX, maxX };
        const int ys[4] = { minY, minY, maxY, maxY };
        int left = INT_MAX, top = INT_MAX, right = INT_MIN, bottom = INT_MIN;
        for (int i = 0; i < 4; ++i)
        {
            int px = xs[i], py = ys[i];
            CIsoView::MapCoord2ScreenCoord(px, py);
            const int cx = px - offX;
            const int cy = py - offY;
            if (cx < left) left = cx;
            if (cx > right) right = cx;
            if (cy < top) top = cy;
            if (cy > bottom) bottom = cy;
        }

        // 瓦片会往上“冒”出来，按最大高度往上扩一点
        int maxH = 0;
        for (int i = 0; i < count; ++i)
            if ((int)data[i].Height > maxH) maxH = (int)data[i].Height;
        top -= maxH * 15;
        // 四角用的只是“格子坐标”，瓦片本体是 60x30、以格点为中心铺开：
        // 1 格的块四个角会退化成同一个点（宽高=0），不加这一圈就只截到中间一小块。
        left -= 30; right += 30;
        top -= 15;  bottom += 15;
        left -= 12; top -= 12; right += 12; bottom += 12;

        // 太小的块（1、2 格）容易只拍到中间一小块：截屏范围最小按 3 格（180x90）算，居中扩
        {
            const int minW = 3 * 60;
            const int minH = 3 * 30;
            if (right - left < minW)
            {
                const int cx = (left + right) / 2;
                left = cx - minW / 2;
                right = left + minW;
            }
            if (bottom - top < minH)
            {
                const int cy = (top + bottom) / 2;
                top = cy - minH / 2;
                bottom = top + minH;
            }
        }

        RECT cr{};
        ::GetClientRect(view->m_hWnd, &cr);
        if (left < 0) left = 0;
        if (top < 0) top = 0;
        if (right > cr.right) right = cr.right;
        if (bottom > cr.bottom) bottom = cr.bottom;

        const int w = right - left;
        const int h = bottom - top;
        LogF("thumb: client rect=(%d,%d) %dx%d (client area %dx%d)",
             left, top, w, h, (int)cr.right, (int)cr.bottom);
        if (w < 8 || h < 8) return nullptr;

        // --- 3) 先试着从视图窗口自己的 DC 取图（不受 DPI 影响） ---
        HDC vdc = ::GetDC(view->m_hWnd);
        HBITMAP result = nullptr;
        if (vdc)
        {
            HBITMAP grab = CreateCompatibleBitmap(vdc, w, h);
            if (grab)
            {
                HDC gdc = CreateCompatibleDC(vdc);
                HGDIOBJ old = SelectObject(gdc, grab);
                if (BitBlt(gdc, 0, 0, w, h, vdc, left, top, SRCCOPY))
                {
                    // 判空：如果整块都是同一个颜色（多数情况是黑），就当失败
                    BITMAP bm{};
                    bool useful = false;
                    if (GetObject(grab, sizeof(bm), &bm) == sizeof(bm) && bm.bmBits)
                    {
                        const DWORD* p = (const DWORD*)bm.bmBits;
                        const DWORD first = p[0];
                        for (int i = 0; i < w * h; ++i)
                        {
                            if (p[i] != first) { useful = true; break; }
                        }
                    }
                    if (useful)
                        result = ScaleToThumb(gdc, grab, w, h, rawOut);
                }
                SelectObject(gdc, old);
                DeleteDC(gdc);
                DeleteObject(grab);
            }
            ::ReleaseDC(view->m_hWnd, vdc);
        }
        if (result)
        {
            LogF("thumb: grabbed from view DC ok");
            return result;
        }

        // --- 4) 退而求其次：从屏幕 DC 取（客户区 -> 屏幕坐标） ---
        POINT src{ left, top };
        if (!::ClientToScreen(view->m_hWnd, &src)) return nullptr;

        HDC screen = GetDC(nullptr);
        if (!screen) return nullptr;
        HBITMAP grab = CreateCompatibleBitmap(screen, w, h);
        if (grab)
        {
            HDC gdc = CreateCompatibleDC(screen);
            HGDIOBJ old = SelectObject(gdc, grab);
            if (BitBlt(gdc, 0, 0, w, h, screen, src.x, src.y, SRCCOPY))
                result = ScaleToThumb(gdc, grab, w, h, rawOut);
            SelectObject(gdc, old);
            DeleteDC(gdc);
            DeleteObject(grab);
        }
        ReleaseDC(nullptr, screen);

        LogF("thumb: screen grab at (%d,%d) %dx%d ok=%d", src.x, src.y, w, h, (int)(result != nullptr));
        return result;
    }

    // 用捕获到的载荷离线画一张等轴示意图（按高度着色），不依赖 DirectX。
    HBITMAP MakeThumb(const std::vector<unsigned char>& buf, int cells,
                      int minX, int minY, int maxX, int maxY,
                      std::vector<unsigned char>* rawOut)
    {
        const int TW = 16, TH = 8;   // 单格菱形宽高（然后统一缩放）
        const int span = std::max(1, (maxX - minX) + (maxY - minY)) + 2;
        const int canvasW = span * (TW / 2) + 8;
        const int canvasH = span * (TH / 2) + 40;

        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = canvasW;
        bi.bmiHeader.biHeight = -canvasH;   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HDC hScreen = GetDC(nullptr);
        HBITMAP hbm = CreateDIBSection(hScreen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!hbm) { ReleaseDC(nullptr, hScreen); return nullptr; }

        HDC dc = CreateCompatibleDC(hScreen);
        HGDIOBJ old = SelectObject(dc, hbm);
        RECT rc{ 0, 0, canvasW, canvasH };
        HBRUSH bg = CreateSolidBrush(RGB(28, 28, 32));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);

        const auto* data = (const MyClipboardData*)(buf.data() + 16);
        const int cx0 = (minX + maxX) / 2;
        const int cy0 = (minY + maxY) / 2;

        for (int i = 0; i < cells; ++i)
        {
            const int x = data[i].X - cx0;
            const int y = data[i].Y - cy0;
            const int sx = canvasW / 2 + (x - y) * (TW / 2);
            const int sy = canvasH / 2 + (x + y) * (TH / 2) - (int)data[i].Height * 2;

            // 高度 -> 亮度；瓦片索引 -> 色相微差
            const int h = std::clamp((int)data[i].Height, 0, 14);
            const int tile = (int)data[i].TileIndex;
            const int r = 40 + h * 12 + (tile * 7) % 24;
            const int gch = 60 + h * 11 + (tile * 13) % 24;
            const int b = 50 + h * 12 + (tile * 5) % 24;

            POINT pts[4] = {
                { sx,            sy - TH / 2 },
                { sx + TW / 2,   sy          },
                { sx,            sy + TH / 2 },
                { sx - TW / 2,   sy          }
            };
            HBRUSH fill = CreateSolidBrush(RGB(std::min(r,255), std::min(gch,255), std::min(b,255)));
            HGDIOBJ oldBr = SelectObject(dc, fill);
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(15, 15, 18));
            HGDIOBJ oldPen = SelectObject(dc, pen);
            Polygon(dc, pts, 4);
            SelectObject(dc, oldPen);
            SelectObject(dc, oldBr);
            DeleteObject(pen);
            DeleteObject(fill);
        }

        // 缩放到固定缩略图尺寸
        const int outW = 96, outH = 96;
        BITMAPINFO obi = {};
        obi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        obi.bmiHeader.biWidth = outW;
        obi.bmiHeader.biHeight = -outH;
        obi.bmiHeader.biPlanes = 1;
        obi.bmiHeader.biBitCount = 32;
        obi.bmiHeader.biCompression = BI_RGB;
        void* obits = nullptr;
        HBITMAP hOut = CreateDIBSection(hScreen, &obi, DIB_RGB_COLORS, &obits, nullptr, 0);
        if (hOut)
        {
            HDC odc = CreateCompatibleDC(hScreen);
            HGDIOBJ oold = SelectObject(odc, hOut);
            RECT orc{ 0, 0, outW, outH };
            HBRUSH obg = CreateSolidBrush(RGB(28, 28, 32));
            FillRect(odc, &orc, obg);
            DeleteObject(obg);
            SetStretchBltMode(odc, HALFTONE);
            StretchBlt(odc, 0, 0, outW, outH, dc, 0, 0, canvasW, canvasH, SRCCOPY);
            if (rawOut && obits) rawOut->assign((unsigned char*)obits, (unsigned char*)obits + (size_t)outW * outH * 4);
            SelectObject(odc, oold);
            DeleteDC(odc);
        }

        SelectObject(dc, old);
        DeleteDC(dc);
        ReleaseDC(nullptr, hScreen);
        DeleteObject(hbm);
        return hOut;
    }

    // ---------------- 窗口 ----------------

    void DrawSlotItem(LPDRAWITEMSTRUCT dis)
    {
        if (dis->itemID == (UINT)-1) return;
        const auto& slots = TerrainClip::Slots();
        if (dis->itemID >= g_visible.size()) return;
        const size_t real = g_visible[dis->itemID];
        if (real >= slots.size()) return;
        const auto& s = slots[real];
        const bool crossTheater = (CurrentTheaterId() != 0 && s.theater != (int)(unsigned char)CurrentTheaterId());

        const bool sel = (dis->itemState & ODS_SELECTED) != 0;
        HBRUSH bg = CreateSolidBrush(sel ? RGB(60, 90, 140) : RGB(45, 45, 50));
        FillRect(dis->hDC, &dis->rcItem, bg);
        DeleteObject(bg);

        int x = dis->rcItem.left + 6;
        if (s.thumb)
        {
            HDC mem = CreateCompatibleDC(dis->hDC);
            HGDIOBJ old = SelectObject(mem, s.thumb);
            BitBlt(dis->hDC, x, dis->rcItem.top + 4, 96, 96, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteDC(mem);
        }
        x += 104;

        // 状态标记：折叠 / 未归档（临时）可以同时存在
        char tags[48];
        tags[0] = 0;
        // 折叠功能已删（2026-11-21），老槽里残留的 folded 标记不再显示
        if (!s.archived) strcat_s(tags, "[临时] ");

        char line[256];
        sprintf_s(line, "#%d  %s%s  cells=%d\nbbox=(%d,%d)-(%d,%d)",
                  (int)real, tags,
                  s.theaterName.empty() ? "?" : s.theaterName.c_str(), s.cells,
                  s.minX, s.minY, s.maxX, s.maxY);

        // 跨剧场橙色 > 临时块偏黄 > 折叠压暗 > 正常
        COLORREF fg = crossTheater     ? RGB(255, 176, 96)
                    : !s.archived      ? RGB(240, 220, 120)
                    : s.folded         ? RGB(130, 130, 140)
                                       : RGB(235, 235, 240);

        SetBkMode(dis->hDC, TRANSPARENT);
        SetTextColor(dis->hDC, fg);
        RECT tr = dis->rcItem;
        tr.left = x; tr.right -= 6;
        DrawTextA(dis->hDC, line, -1, &tr, DT_LEFT | DT_TOP | DT_NOPREFIX);

        if (dis->itemState & ODS_FOCUS)
        {
            RECT fr = dis->rcItem;
            InflateRect(&fr, -1, -1);
            DrawFocusRect(dis->hDC, &fr);
        }
    }

    // 左键「取用」：把这一块设成跟随鼠标的预览粘贴（与以前单击一项的行为一致）
    void TakeSlotForPaste(int real)
    {
        const auto& slots = TerrainClip::Slots();
        if (real < 0 || (size_t)real >= slots.size()) return;

        // 跨剧场：允许，但先警告
        const int cur = (int)(unsigned char)CurrentTheaterId();
        if (cur != 0 && slots[real].theater != cur && !g_allowAllPaste)
        {
            char msg[512];
            sprintf_s(msg,
                      "注意：这个槽来自 %s（%d 格），当前地图剧场是 %s。\n\n"
                      "跨剧场地形直接贴很容易错乱，仍然粘贴吗？",
                      slots[real].theaterName.c_str(), slots[real].cells,
                      TheaterNameOf((char)cur));
            strcat_s(msg, "\n\n「允许全部」= 本次运行不再提醒（编辑器关掉为止）。");
            const int choice = TcAskThree("地形剪贴板 · 跨剧场警告", msg,
                                          "允许这一次", "允许全部", "取消");
            if (choice == 2)
            {
                g_allowAllPaste = true;
                Log("cross-theater: allow-all (paste) set for this session");
            }
            if (choice == 0)
            {
                LogF("paste cancelled by user (slot=%d theater=%s map=%s)",
                     real, slots[real].theaterName.c_str(), TheaterNameOf((char)cur));
                return;
            }
            LogF("paste allowed with warning (slot=%d theater=%s map=%s, all=%d)",
                 real, slots[real].theaterName.c_str(), TheaterNameOf((char)cur),
                 (int)g_allowAllPaste);
        }

        InterlockedExchange((volatile LONG*)&g_pendingPasteSlot, (LONG)real);
        InterlockedExchange((volatile LONG*)&g_pendingPaste, 1);
        LogF("slot %d taken for paste (queued)", real);
        ShowWindow(g_win, SW_HIDE);
    }

    // 「导入地形集」——窗口里那个按钮和 Ctrl+Space 走的是同一条路径
    void ImportSelectedSlot(bool fromHotkey)
    {
        const int i = (int)SendMessageA(g_list, LB_GETCURSEL, 0, 0);
        if (i < 0 || (size_t)i >= g_visible.size())
        {
            LogF("import: no selection (fromHotkey=%d)", (int)fromHotkey);
            if (fromHotkey)
            {
                ShowSlotWindow();            // 没选中先把窗口叫出来
                MessageBoxA(g_win,
                            "先在槽位列表里右键选中一个块（右键 = 只选中，不粘贴），\n"
                            "再按 Ctrl+Alt+T（或点「导入地形集」）把它导进地形集。",
                            "地形剪贴板 · 导入地形集", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            }
            else
            {
                MessageBoxA(g_win, "先在列表里选一个槽，再点导入。", "地形剪贴板 · 导入地形集",
                            MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            }
            return;
        }

        const size_t real = g_visible[i];
        const auto& slots = TerrainClip::Slots();
        if (real >= slots.size()) return;
        if (!slots[real].archived)
        {
            Log("import: slot is unarchived (temporary), refused");
            MessageBoxA(g_win,
                        "这个槽是临时块（已取消归档），不能进地图集。\n"
                        "先把它归档，或者重新截一块。",
                        "地形剪贴板 · 导入地形集", MB_OK | MB_ICONWARNING | MB_TOPMOST);
            return;
        }

        ImportOutcome out;
        std::string cn, en;
        if (ImportSlots(std::vector<size_t>{ real }, 0, cn, en, out))
        {
            char msg[512];
            sprintf_s(msg,
                      "已导入到地形集：\n"
                      "  TileSet = %d\n"
                      "  块数 = %d，格子 = %d，跳过 = %d\n"
                      "  顺手清掉的老无名块 = %d\n\n"
                      "文件：presets_%s_archive.map（原 presets_%s.map 未改动）\n"
                      "名字后面带 [TC] 的是这个功能导进去的；\n"
                      "几何都记在 TerrainClip\\import_%s.ini 的 [Blocks] 里，回滚要用它。",
                      out.tileSet, out.blocks, out.cells, out.skipped, out.purged,
                      TheaterSuffix(slots[real].theater), TheaterSuffix(slots[real].theater),
                      TheaterSuffix(slots[real].theater));
            MessageBoxA(g_win, msg, "地形剪贴板 · 导入地形集", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        }
        else
        {
            char msg[512];
            sprintf_s(msg,
                      "导入没有写进去（块数 0 或写文件失败）。\n\n"
                      "TileSet = %d，跳过 = %d。\n"
                      "细节见 Fa2sp.log 里的 [TerrainClip] import 行。",
                      out.tileSet, out.skipped);
            MessageBoxA(g_win, msg, "地形剪贴板 · 导入地形集", MB_OK | MB_ICONWARNING | MB_TOPMOST);
        }
    }

    // 导入窗口（多选方阵 + 合类 + 类预览 + 一次导入），代码单独放一个 .inc，避免主文件再膨胀
    #include "ClipImportWin.inc"

    LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        // 导入窗口有自己的窗口过程
        if (g_iwin && h == g_iwin)
            return ImportWndProc(h, m, w, l);
        if (m == WM_DRAWITEM)
        {
            DrawSlotItem((LPDRAWITEMSTRUCT)l);
            return TRUE;
        }
        // 删除所选（进 trash\，可撤回；支持右键攒的多选）
        if (m == WM_COMMAND && LOWORD(w) == 1005 && HIWORD(w) == BN_CLICKED)
        {
            std::vector<size_t> picked = SelectedSlotIndices();
            if (picked.empty())
            {
                Log("delete: no selection");
                MessageBoxA(g_win, "先在列表里选几项（右键可以一块块点着多选），再点删除。",
                            "地形剪贴板 · 删除", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
                return 0;
            }
            int okCount = 0, failCount = 0;
            // 从后往前删，下标不会乱
            for (auto it = picked.rbegin(); it != picked.rend(); ++it)
            {
                if (DeleteSlot(*it)) ++okCount; else ++failCount;
            }
            // 顺手从类里剔掉刚删掉的槽（否则类里挂着死成员，之后导入会判“不完整”）
            int prunedMembers = 0;
            for (auto& c : g_classes)
            {
                for (auto it = c.members.begin(); it != c.members.end();)
                {
                    if (SlotIndexByFile(*it) < 0) { it = c.members.erase(it); ++prunedMembers; }
                    else ++it;
                }
            }
            if (prunedMembers > 0)
            {
                SaveStage();
                LogF("delete: pruned %d dead member ref(s) from stage classes", prunedMembers);
            }
            RefreshSlotList();
            LogF("delete: %d slot(s) deleted, %d failed", okCount, failCount);
            if (failCount > 0)
                MessageBoxA(g_win,
                            "有槽删不掉：文件可能被占用，或这个槽还没落盘。\n"
                            "细节见 Fa2sp.log 里的 [TerrainClip] delete 行。",
                            "地形剪贴板 · 删除", MB_OK | MB_ICONWARNING | MB_TOPMOST);
            return 0;
        }
        if (m == WM_COMMAND && LOWORD(w) == 1006 && HIWORD(w) == BN_CLICKED)
        {
            const size_t before = g_undoStack.empty() ? (size_t)-1 : g_undoStack.back();
            if (UndoDelete())
            {
                RefreshSlotList();
                for (size_t k = 0; k < g_visible.size(); ++k)
                    if (g_visible[k] == before) { SendMessageA(g_list, LB_SETCURSEL, (WPARAM)k, 0); break; }
            }
            else
            {
                MessageBoxA(g_win, "没有可以撤回的删除操作。", "地形剪贴板 · 撤回",
                            MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            }
            return 0;
        }
        if (m == WM_COMMAND && LOWORD(w) == 1007 && HIWORD(w) == BN_CLICKED)
        {
            const size_t before = g_redoStack.empty() ? (size_t)-1 : g_redoStack.back();
            if (RedoDelete())
            {
                RefreshSlotList();
                for (size_t k = 0; k < g_visible.size(); ++k)
                    if (g_visible[k] == before) { SendMessageA(g_list, LB_SETCURSEL, (WPARAM)k, 0); break; }
            }
            else
            {
                MessageBoxA(g_win, "没有可以重做的删除操作。", "地形剪贴板 · 重做",
                            MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            }
            return 0;
        }
        if (m == WM_COMMAND && LOWORD(w) == 1009 && HIWORD(w) == BN_CLICKED)
        {
            // 归档 = 素材库成员资格。只有已归档的块能导入地图集；
            // 取消归档的块是临时的，下次启动会清进 trash\。
            std::vector<size_t> picked = SelectedSlotIndices();
            if (picked.empty())
            {
                Log("archive: no selection");
                MessageBoxA(g_win, "先在列表里选几项（右键可以多选），再点归档。", "地形剪贴板 · 归档",
                            MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
                return 0;
            }
            // 多选时按第一个的当前状态统一切换
            const size_t real = picked.front();
            const auto& slots = TerrainClip::Slots();
            if (real >= slots.size()) return 0;

            const bool want = !slots[real].archived;
            if (!want)
            {
                if (MessageBoxA(g_win,
                                "取消归档后这个地形块变成临时块：\n"
                                "· 不会导入地图集\n"
                                "· 下次打开编辑器时会被清进 trash\\（不是真删，能捞回来）\n\n"
                                "确定取消归档吗？",
                                "地形剪贴板 · 取消归档",
                                MB_OKCANCEL | MB_ICONWARNING | MB_TOPMOST) != IDOK)
                    return 0;
            }
            SetSlotArchivedFlag(real, want);
            RefreshSlotList();
            for (size_t k = 0; k < g_visible.size(); ++k)
                if (g_visible[k] == real) { SendMessageA(g_list, LB_SETCURSEL, (WPARAM)k, 0); break; }
            return 0;
        }
        // 导入地形集：把选中的槽写进 presets_<剧场>_archive.map（原 presets_*.map 不碰）
        // 按钮和 Ctrl+Space 走同一条路径：打开「导入地形集」多选窗口
        if (m == WM_COMMAND && LOWORD(w) == 1010 && HIWORD(w) == BN_CLICKED)
        {
            ShowImportWindow();
            return 0;
        }
        if (m == WM_COMMAND && LOWORD(w) == 1002 && HIWORD(w) == CBN_SELCHANGE)
        {
            g_filter = (int)SendMessageA(g_combo, CB_GETCURSEL, 0, 0);
            if (g_filter < 0) g_filter = 0;
            RefreshSlotList();
            return 0;
        }
        if (m == WM_COMMAND && LOWORD(w) == 1001 && HIWORD(w) == LBN_SELCHANGE)
        {
            // 左键单击（选中变化）= 直接取用这一块：发起跟随鼠标的预览粘贴。
            // 多选（给删除/归档用）时不取用，免得一次粘一堆。
            if (SendMessageA(g_list, LB_GETSELCOUNT, 0, 0) == 1)
            {
                const int i = (int)SendMessageA(g_list, LB_GETCURSEL, 0, 0);
                if (i >= 0 && (size_t)i < g_visible.size())
                    TakeSlotForPaste((int)g_visible[i]);
            }
            return 0;
        }
        // 左键点在「已经选中」的那一项上时不再有 LBN_SELCHANGE，靠这里补一次，
        // 保证「左键点一下就能拿起地形块」永远成立。
        if (m == WM_PARENTNOTIFY && LOWORD(w) == WM_LBUTTONDOWN && (HWND)l == g_list)
        {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(g_list, &pt);
            const LRESULT hit = SendMessageA(g_list, LB_ITEMFROMPOINT, 0, MAKELPARAM(pt.x, pt.y));
            if (!HIWORD(hit))
            {
                const int row = (int)LOWORD(hit);
                if ((int)SendMessageA(g_list, LB_GETCURSEL, 0, 0) == row && row >= 0
                    && (size_t)row < g_visible.size())
                    TakeSlotForPaste((int)g_visible[row]);
            }
            return 0;
        }
        // 右键点头部/列表项 = 只选中，不粘贴（拿来删、折叠、导入这些后续操作）
        if (m == WM_CONTEXTMENU && (HWND)w == g_list)
        {
            const short sx = (short)LOWORD(l);
            const short sy = (short)HIWORD(l);
            if (sx == -1 && sy == -1) return 0;          // 键盘 Shift+F10 之类，忽略
            POINT pt{ sx, sy };
            ScreenToClient(g_list, &pt);
            const LRESULT hit = SendMessageA(g_list, LB_ITEMFROMPOINT, 0, MAKELPARAM(pt.x, pt.y));
            if (HIWORD(hit))
            {
                Log("select: right-click on empty list area");
                return 0;
            }
            const int row = (int)LOWORD(hit);
            // 右键 = 点一下切换这一项的选中状态，可以连着点很多项攒多选
            const LRESULT was = SendMessageA(g_list, LB_GETSEL, (WPARAM)row, 0);
            SendMessageA(g_list, LB_SETSEL, (WPARAM)(was > 0 ? FALSE : TRUE), (LPARAM)row);
            SendMessageA(g_list, LB_SETCARETINDEX, (WPARAM)row, 0);
            LogF("select: right-click row=%d -> %s", row, was > 0 ? "unselected" : "selected");
            return 0;
        }
        if (m == WM_COMMAND && LOWORD(w) == 1001 && HIWORD(w) == LBN_DBLCLK)
            return 0;
        if (m == WM_CLOSE && h == g_win) { ShowWindow(g_win, SW_HIDE); return 0; }
        if (m == kHotkeySyncMsg)
        {
            UpdateHotkeyRegistration();
            return 0;
        }
        if (m == kOpenWindowMsg)
        {
            ShowSlotWindow();
            return 0;
        }
        if (m == WM_HOTKEY)
        {
            HandleHotkey((int)w);
            return 0;
        }
        return DefWindowProcA(h, m, w, l);
    }

    // 热键动作：原来写在 WM_HOTKEY 里，现在由前台轮询和 WM_HOTKEY 共用
    void HandleHotkey(int id)
    {
        if (id == HOTKEY_CAPTURE)
        {
            InterlockedExchange((volatile LONG*)&g_pendingCopy, 1);
            Log("hotkey copy (queued)");
        }
        else if (id == HOTKEY_WINDOW)
        {
            ShowSlotWindow();
        }
        else if (id == HOTKEY_PASTE)
        {
            InterlockedExchange((volatile LONG*)&g_pendingPasteSlot, -1);
            InterlockedExchange((volatile LONG*)&g_pendingPaste, 1);
            Log("hotkey paste (queued)");
        }
        else if (id == HOTKEY_IMPORT)
        {
            Log("hotkey import -> 打开导入地形集窗口");
            ShowImportWindow();
        }
    }

    // ---- 热键：前台注册 / 失焦注销（2026-12-03b）----
    bool ForegroundIsOurs()
    {
        HWND fg = GetForegroundWindow();
        if (!fg) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        return pid == GetCurrentProcessId();
    }

    const HotkeyDef* const kHotkeyDefs[4] = { &g_hkCapture, &g_hkPaste, &g_hkWindow, &g_hkImport };
    const int kHotkeyIds[4] = { HOTKEY_CAPTURE, HOTKEY_PASTE, HOTKEY_WINDOW, HOTKEY_IMPORT };

    void UnregisterAllHotkeys()
    {
        if (!g_hwnd) return;
        for (int i = 0; i < 4; ++i)
            UnregisterHotKey(g_hwnd, kHotkeyIds[i]);
    }

    // 只在插件线程调用（ThreadProc 初始化 / WndProc 收到 kHotkeySyncMsg / WinEvent 回调）
    void UpdateHotkeyRegistration()
    {
        if (g_dbgDisableHotkeys) return;
        if (!g_hwnd) return;
        // Global=1：常驻全局热键（ours 恒为真，注册一次后永不注销）
        const bool foreground = ForegroundIsOurs();
        const bool foregroundChanged = g_lastFgOurs.exchange(foreground) != foreground;
        // 按真实前台状态去重。全局注册失败时继续轮询，等前台归属变化再试。
        if (g_hotkeyRegistrationInitialized && !foregroundChanged) return;
        g_hotkeyRegistrationInitialized = true;

        if (!foreground && !g_hkGlobal)
        {
            if (g_hotkeysRegistered)
            {
                UnregisterAllHotkeys();
                g_hotkeysRegistered = false;
                Log("hotkeys: editor is not foreground -> all hotkeys released back to the system");
            }
            return;
        }

        if (g_hotkeysRegistered) return;

        bool all = true;
        for (int i = 0; i < 4; ++i)
        {
            const UINT mods = kHotkeyDefs[i]->mods | MOD_NOREPEAT;
            if (!RegisterHotKey(g_hwnd, kHotkeyIds[i], mods, kHotkeyDefs[i]->vk))
            {
                all = false;
                LogF("hotkeys: RegisterHotKey failed id=0x%X vk=%d (taken by another app?)",
                     kHotkeyIds[i], (int)kHotkeyDefs[i]->vk);
            }
        }
        if (!all)
        {
            // 不能一半注册一半轮询：那样同一个键会走两条路、动作放两次
            UnregisterAllHotkeys();
            g_hotkeysRegistered = false;
            Log("hotkeys: registration incomplete -> polling fallback stays in charge");
            return;
        }
        g_hotkeysRegistered = true;
        if (g_hkGlobal)
            Log("hotkeys: registered GLOBALLY (always active, editor may be in background)");
        else
            Log("hotkeys: registered while the editor is foreground (released as soon as it is not)");
    }

    void CALLBACK ForegroundWinEvent(HWINEVENTHOOK, DWORD ev, HWND, LONG, LONG, DWORD, DWORD)
    {
        if (ev == EVENT_SYSTEM_FOREGROUND)
            UpdateHotkeyRegistration();
    }

    // 兜底轮询：只在「注册没成功」时才真正驱动动作；
    // 不管注册与否，都负责发现前台归属变了并喊插件线程重算（WinEvent 漏了就靠这条）。
    void PollHotkeys()
    {
        if (g_dbgDisableHotkeys) return;
        const bool ours = ForegroundIsOurs();
        if (ours != g_lastFgOurs && g_hwnd)
            PostMessageA(g_hwnd, kHotkeySyncMsg, 0, 0);
        if (g_hotkeysRegistered) return;

        const HotkeyDef* defs[4] = { &g_hkCapture, &g_hkPaste, &g_hkWindow, &g_hkImport };
        const int ids[4] = { HOTKEY_CAPTURE, HOTKEY_PASTE, HOTKEY_WINDOW, HOTKEY_IMPORT };

        for (int i = 0; i < 4; ++i)
        {
            const UINT m = defs[i]->mods;
            const bool modsOk =
                (((m & MOD_CONTROL) == 0) || (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) &&
                (((m & MOD_ALT)     == 0) || (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0) &&
                (((m & MOD_SHIFT)   == 0) || (GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0) &&
                (((m & MOD_WIN)     == 0) ||
                 ((GetAsyncKeyState(VK_LWIN) & 0x8000) != 0) || ((GetAsyncKeyState(VK_RWIN) & 0x8000) != 0));

            const bool down = modsOk && (GetAsyncKeyState((int)defs[i]->vk) & 0x8000) != 0;
            const bool pressed = down && !g_prevDown[i];
            g_prevDown[i] = down;

            if (pressed && (ours || g_hkGlobal))
                HandleHotkey(ids[i]);
        }
    }

    // ============================================================
    // IME diagnostics (temporary; remove once the root cause is known)
    // Logs: focused window + IME context state, and WM_IME_* arrivals.
    // ============================================================
    constexpr int IME_DIAG_INTERVAL_MS = 2000;
    bool  g_imeDiagEnabled = true;
    DWORD g_imeDiagLast = 0;
    LONG  g_imeSetContextSeen = 0;
    LONG  g_imeKeyDownSeen = 0;
    LONG  g_imeSysKeyDownSeen = 0;
    LONG  g_imeCharSeen = 0;
    HHOOK g_imeMsgHook = nullptr;
    HHOOK g_getMsgHook = nullptr;

    const char* ImeClassNameOf(HWND h)
    {
        static char buf[128];
        buf[0] = 0;
        if (h) GetClassNameA(h, buf, (int)sizeof(buf));
        return buf;
    }

    LRESULT CALLBACK ImeDiagMsgHook(int code, WPARAM wParam, LPARAM lParam)
    {
        if (code >= 0 && g_imeDiagEnabled)
        {
            const CWPSTRUCT* c = (const CWPSTRUCT*)lParam;
            switch (c->message)
            {
            case WM_IME_SETCONTEXT:
                if (InterlockedIncrement(&g_imeSetContextSeen) <= 10)
                    LogF("[IME] WM_IME_SETCONTEXT hwnd=%p (%s) w=%d",
                         c->hwnd, ImeClassNameOf(c->hwnd), (int)c->wParam);
                break;
            case WM_IME_STARTCOMPOSITION:
                LogF("[IME] WM_IME_STARTCOMPOSITION hwnd=%p (%s)",
                     c->hwnd, ImeClassNameOf(c->hwnd));
                break;
            case WM_IME_COMPOSITION:
                LogF("[IME] WM_IME_COMPOSITION hwnd=%p (%s) flags=%08X",
                     c->hwnd, ImeClassNameOf(c->hwnd), (unsigned)c->lParam);
                break;
            case WM_IME_CHAR:
                LogF("[IME] WM_IME_CHAR hwnd=%p (%s) ch=%04X",
                     c->hwnd, ImeClassNameOf(c->hwnd), (unsigned)c->wParam);
                break;
            case WM_INPUTLANGCHANGE:
                LogF("[IME] WM_INPUTLANGCHANGE hwnd=%p (%s)",
                     c->hwnd, ImeClassNameOf(c->hwnd));
                break;
            case WM_KEYDOWN:
                if (InterlockedIncrement(&g_imeKeyDownSeen) <= 30)
                    LogF("[IME] WM_KEYDOWN hwnd=%p (%s) vk=%02X",
                         c->hwnd, ImeClassNameOf(c->hwnd), (unsigned)c->wParam);
                break;
            case WM_SYSKEYDOWN:
                if (InterlockedIncrement(&g_imeSysKeyDownSeen) <= 30)
                    LogF("[IME] WM_SYSKEYDOWN hwnd=%p (%s) vk=%02X",
                         c->hwnd, ImeClassNameOf(c->hwnd), (unsigned)c->wParam);
                break;
            case WM_CHAR:
                if (InterlockedIncrement(&g_imeCharSeen) <= 30)
                    LogF("[IME] WM_CHAR hwnd=%p (%s) ch=%04X",
                         c->hwnd, ImeClassNameOf(c->hwnd), (unsigned)c->wParam);
                break;
            default:
                break;
            }
        }
        return CallNextHookEx(g_imeMsgHook, code, wParam, lParam);
    }

    // WH_GETMESSAGE: sees POSTED messages (keyboard input is posted, not sent)
    LRESULT CALLBACK ImeGetMsgHook(int code, WPARAM wParam, LPARAM lParam)
    {
        if (code == PM_REMOVE && g_imeDiagEnabled)
        {
            const MSG* msg = (const MSG*)lParam;
            switch (msg->message)
            {
            case WM_KEYDOWN:
                if (InterlockedIncrement(&g_imeKeyDownSeen) <= 60)
                    LogF("[IME] posted WM_KEYDOWN hwnd=%p (%s) vk=%02X",
                         msg->hwnd, ImeClassNameOf(msg->hwnd), (unsigned)msg->wParam);
                break;
            case WM_CHAR:
                if (InterlockedIncrement(&g_imeCharSeen) <= 60)
                    LogF("[IME] posted WM_CHAR hwnd=%p (%s) ch=%04X",
                         msg->hwnd, ImeClassNameOf(msg->hwnd), (unsigned)msg->wParam);
                break;
            case WM_SYSKEYDOWN:
                if (InterlockedIncrement(&g_imeSysKeyDownSeen) <= 60)
                    LogF("[IME] posted WM_SYSKEYDOWN hwnd=%p (%s) vk=%02X",
                         msg->hwnd, ImeClassNameOf(msg->hwnd), (unsigned)msg->wParam);
                break;
            case WM_IME_STARTCOMPOSITION:
            case WM_IME_COMPOSITION:
                LogF("[IME] posted IME msg=%04X hwnd=%p (%s)",
                     (unsigned)msg->message, msg->hwnd, ImeClassNameOf(msg->hwnd));
                break;
            default:
                break;
            }
        }
        return CallNextHookEx(g_getMsgHook, code, wParam, lParam);
    }

    void ImeDiagTick()
    {
        if (!g_imeDiagEnabled) return;
        const DWORD now = GetTickCount();
        if (now - g_imeDiagLast < (DWORD)IME_DIAG_INTERVAL_MS) return;
        g_imeDiagLast = now;

        HWND focus = GetFocus();
        HWND fg = GetForegroundWindow();
        const HKL lay = GetKeyboardLayout(0);
        LogF("[IME] tick focus=%p (%s) fg=%p (%s) layout=%04X imm32=%d msctf=%d",
             focus, ImeClassNameOf(focus), fg, ImeClassNameOf(fg),
             (unsigned)((UINT_PTR)lay & 0xFFFF),
             GetModuleHandleA("imm32.dll") ? 1 : 0,
             GetModuleHandleA("msctf.dll") ? 1 : 0);

        if (focus)
        {
            char cls[128];
            cls[0] = 0;
            GetClassNameA(focus, cls, (int)sizeof(cls));
            if (lstrcmpiA(cls, "Edit") == 0)
            {
                char buf[256];
                buf[0] = 0;
                SendMessageA(focus, WM_GETTEXT, (WPARAM)sizeof(buf), (LPARAM)buf);
                LogF("[IME] tick focus edit textlen=%d", (int)lstrlenA(buf));
            }
        }
    }

    void CALLBACK MainTimerProc(HWND, UINT, UINT_PTR, DWORD)
    {
        PollHotkeys();
        ImeDiagTick();

        // 1) 复制热键：进入复制模式 + 等剪贴板变化自动存槽
        if (InterlockedExchange((volatile LONG*)&g_pendingCopy, 0))
        {
            TerrainClip::BeginCopyAndAutoCapture();
        }

        if (InterlockedCompareExchange((volatile LONG*)&g_autoCapture, 0, 0) == 2)
        {
            // 等待中：检查剪贴板是否发生变化
            const DWORD seq = GetClipboardSequenceNumber();
            if (seq != g_autoCaptureBaseline)
            {
                InterlockedExchange((volatile LONG*)&g_autoCapture, 0);
                const int idx = TerrainClip::CaptureFromSelection();
                LogF("auto-capture after copy -> slot=%d", idx);
            }
            else if (GetTickCount() - g_autoCaptureStart > 60000)
            {
                InterlockedExchange((volatile LONG*)&g_autoCapture, 0);
                Log("auto-capture timeout (60s), cancelled");
                ShowToast(false, "复制超时：60 秒内没等到剪贴板变化，已取消");
            }
        }

        // 2) 粘贴
        if (InterlockedExchange((volatile LONG*)&g_pendingPaste, 0))
        {
            const int forced = (int)InterlockedExchange((volatile LONG*)&g_pendingPasteSlot, -1);
            // Alt+V 贴「最后一个槽」：跳过已折叠的，避免贴到你折叠掉的旧东西
            const int target = (forced >= 0) ? forced : LastActiveSlot();
            if (target < 0)
                Log("paste: no active slot");
            else
            {
                const auto& slots = TerrainClip::Slots();
                if (target < (int)slots.size())
                {
                    const int cur = (int)(unsigned char)CurrentTheaterId();
                    if (cur != 0 && slots[target].theater != cur)
                        LogF("warning: pasting cross-theater slot=%d (%s) into map %s",
                             target, slots[target].theaterName.c_str(), TheaterNameOf((char)cur));
                }
                LogF(TerrainClip::ArmPaste(target) ? "paste armed slot=%d" : "paste arm failed slot=%d", target);
            }
        }
    }

    DWORD WINAPI ThreadProc(void*)
    {
        // 2026-12-03c（关键根因）：这个线程原来完全没做 COM 初始化。
        // 微软拼音这类**纯 TSF** 输入法要靠线程自己的 TSF 环境才能组合文字：没有 COM/TSF，
        // 输入法只能把按键吃掉 —— 表现就是「拼音打不进去、没有候选窗、一个字都上不来」。
        // 编辑器自己的对话框（例如「全局搜索」#302）跑在主线程，MFC 早就初始化过 COM，所以那边能打中文。
        // 这里补上，插件线程自己的窗口（命名框/改名框）才有 TSF。
        const HRESULT hrCom = OleInitialize(nullptr);
        LogF("thread: OleInitialize -> 0x%08X (0/S_FALSE=ok, 0x80010106=wrong apartment)",
             (unsigned)hrCom);

        WNDCLASSA wc{};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = (HINSTANCE)GetModuleHandleA(nullptr);
        wc.lpszClassName = kClass;
        RegisterClassA(&wc);

        // 导入窗口里的自绘子窗口（方阵 / 类列表 / 预览 / 命名窗）共用这个类
        WNDCLASSA wcChild{};
        wcChild.lpfnWndProc = ChildProc;
        wcChild.hInstance = wc.hInstance;
        wcChild.lpszClassName = kChildClass;
        wcChild.hCursor = LoadCursorA(nullptr, IDC_ARROW);
        RegisterClassA(&wcChild);

        g_hwnd = CreateWindowExA(0, kClass, "FA2TerrainClip", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, wc.hInstance, nullptr);

        LoadHotkeyConfig();
        Log("TerrainClip build 2026-12-03b: hotkeys register-on-foreground (no global grab, no missed keys) + dialog fixes");
        LogF("hotkeys: config capture=mods%d/vk%d paste=mods%d/vk%d window=mods%d/vk%d import=mods%d/vk%d",
             (int)g_hkCapture.mods, (int)g_hkCapture.vk,
             (int)g_hkPaste.mods, (int)g_hkPaste.vk,
             (int)g_hkWindow.mods, (int)g_hkWindow.vk,
             (int)g_hkImport.mods, (int)g_hkImport.vk);

        // 2026-12-03b：前台变化用 WinEvent 钩子立刻响应；30ms 计时器只做兜底。
        if (g_dbgDisableHotkeys)
        {
            Log("debug: hotkey registration/polling disabled by ini");
        }
        else
        {
            UpdateHotkeyRegistration();
            if (g_dbgDisableWinEvent)
            {
                Log("debug: foreground WinEvent hook disabled by ini (30ms timer fallback only)");
            }
            else
            {
                g_fgHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                           ForegroundWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT);
                Log(g_fgHook ? "hotkeys: foreground-change hook installed"
                             : "hotkeys: SetWinEventHook failed -> 30ms timer fallback only");
            }
        }

        MSG msg;
        while (!g_stopping && GetMessageA(&msg, nullptr, 0, 0))
        {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }

        if (g_fgHook) { UnhookWinEvent(g_fgHook); g_fgHook = nullptr; }
        UnregisterAllHotkeys();
        g_hotkeysRegistered = false;
        if (SUCCEEDED(hrCom)) OleUninitialize();
        if (g_hwnd) { DestroyWindow(g_hwnd); g_hwnd = nullptr; }
        return 0;
    }

    // 列表里当前选中的所有槽（真实下标，升序）。右键可以一块块点着攒多选。
    std::vector<size_t> SelectedSlotIndices()
    {
        std::vector<size_t> out;
        if (!g_list) return out;
        const int n = (int)SendMessageA(g_list, LB_GETCOUNT, 0, 0);
        for (int i = 0; i < n; ++i)
        {
            if (SendMessageA(g_list, LB_GETSEL, (WPARAM)i, 0) <= 0) continue;
            if ((size_t)i >= g_visible.size()) continue;
            out.push_back(g_visible[i]);
        }
        return out;
    }

    void RefreshSlotList()
    {
        if (!g_list) return;
        SendMessageA(g_list, LB_RESETCONTENT, 0, 0);
        g_visible.clear();
        const auto& slots = TerrainClip::Slots();

        char want = 0;
        // 0 = 当前地图，1 = 全部剧场，2.. = 具体剧场
        if (g_filter == 0)      want = CurrentTheaterId();
        else if (g_filter != 1) want = FilterTheaterId(g_filter);

        for (size_t i = 0; i < slots.size(); ++i)
        {
            const auto& s = slots[i];
            if (s.deleted) continue;                       // 删掉的（可撤回）不列出来
                if (g_filter != 1 && want != 0 && s.theater != (int)(unsigned char)want)
                continue;
            char line[320];
            sprintf_s(line, "#%d  %s  cells=%d", (int)i,
                      s.theaterName.empty() ? "?" : s.theaterName.c_str(), s.cells);
            SendMessageA(g_list, LB_ADDSTRING, 0, (LPARAM)line);
            g_visible.push_back(i);
        }

        if (g_visible.empty())
            SendMessageA(g_list, LB_ADDSTRING, 0, (LPARAM)"  (该剧场暂无槽位)");

        LogF("slot list refreshed: filter=%d theater=%c visible=%d/%d (undo=%d redo=%d)",
             g_filter, want ? want : '-',
             (int)g_visible.size(), (int)slots.size(),
             (int)g_undoStack.size(), (int)g_redoStack.size());
    }

    void ShowSlotWindow()
    {
        if (!g_win)
        {
            g_win = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kClass, "FA2 Terrain Clipboard",
                                    WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME,
                                    180, 120, 640, 380, nullptr, nullptr,
                                    (HINSTANCE)GetModuleHandleA(nullptr), nullptr);
            g_smallFont = CreateFontA(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, GB2312_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                                      DEFAULT_PITCH | FF_SWISS, "宋体");
            g_combo = CreateWindowExA(0, "COMBOBOX", nullptr,
                                      WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                      518, 6, 98, 200, g_win, (HMENU)1002,
                                      (HINSTANCE)GetModuleHandleA(nullptr), nullptr);
            {
                const char* items[] = { "当前地图", "全部剧场",
                                        "TEMPERATE", "SNOW", "URBAN", "NEWURBAN", "LUNAR", "DESERT" };
                for (int k = 0; k < (int)(sizeof(items) / sizeof(items[0])); ++k)
                    SendMessageA(g_combo, CB_ADDSTRING, 0, (LPARAM)items[k]);
                SendMessageA(g_combo, CB_SETCURSEL, g_filter, 0);
                if (g_smallFont) SendMessageA(g_combo, WM_SETFONT, (WPARAM)g_smallFont, TRUE);
            }

            // 一行按钮，从左到右等间距排开，互不重叠（窗口客户区约 984 宽）
            struct BtnDef { const char* text; int x, w; int id; };
            const BtnDef btns[] = {
                { "删除所选",         8,  96, 1005 },
                { "撤回",           112,  58, 1006 },
                { "重做",           178,  58, 1007 },
                { "归档/取消归档",  244, 132, 1009 },
                { "导入地形集",     384, 120, 1010 },
            };
            for (const auto& b : btns)
            {
                HWND hb = CreateWindowExA(0, "BUTTON", b.text,
                                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                b.x, 8, b.w, 24, g_win, (HMENU)(INT_PTR)b.id,
                                (HINSTANCE)GetModuleHandleA(nullptr), nullptr);
                if (hb) SendMessageA(hb, WM_SETFONT, (WPARAM)g_smallFont, TRUE);
            }

            g_list = CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", nullptr,
                                     WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT
                                     | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_EXTENDEDSEL,
                                     8, 40, 624, 262, g_win, (HMENU)1001,
                                     (HINSTANCE)GetModuleHandleA(nullptr), nullptr);
            SendMessageA(g_list, LB_SETITEMHEIGHT, 0, 104);
            CreateWindowA("STATIC",
                          "左键单击一项 = 直接取用（跟随鼠标预览粘贴） | 右键点多项 = 多选（再点一下取消）\n"
                          "Ctrl+Alt+T = 导入地形集（与「导入地形集」按钮同一个动作） | Alt+C 复制并默认归档\n"
                          "橙色=跨剧场 | 黄字=临时(未归档，下次启动清进 trash\\)",
                          WS_CHILD | WS_VISIBLE, 8, 308, 624, 44, g_win, nullptr,
                          (HINSTANCE)GetModuleHandleA(nullptr), nullptr);
        }
        RefreshSlotList();
        ShowWindow(g_win, SW_SHOWNOACTIVATE);
        SetWindowPos(g_win, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        // 2026-12-14：主窗口最小化/在屏幕外时，第一次 ShowWindow 可能被系统忽略（实测窗口建出来了但不可见）。
        // 这里补一次硬显示，保证第一次按热键就能看到窗口。
        if (!IsWindowVisible(g_win))
        {
            ShowWindow(g_win, SW_SHOWNORMAL);
            SetWindowPos(g_win, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            LogF("slot window: first show missed -> retried, visible=%d", (int)IsWindowVisible(g_win));
        }
    }
}

bool TerrainClip::AddMenuButton(HMENU menu)
{
    if (!menu || GetMenuState(menu, MenuCommand, MF_BYCOMMAND) != UINT(-1))
        return false;

    return AppendMenuW(menu, MF_STRING, MenuCommand, L"\u5730\u5F62\u526A\u8D34\u677F") != FALSE;
}

void TerrainClip::OpenWindow()
{
    if (const HWND window = g_hwnd.load())
        PostMessageW(window, kOpenWindowMsg, 0, 0);
}

const std::vector<TerrainClip::Slot>& TerrainClip::Slots() { return g_slots; }

bool TerrainClip::Init()
{
    if (g_thread) return true;

    // ---- 调试开关（TerrainClip.ini [Debug]，仅用于二分定位，正式版可删）----
    auto dbgInt = [](const char* key, int def)->int {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        char* slash = strrchr(path, '\\');
        if (slash) *(slash + 1) = 0;
        strcat_s(path, "TerrainClip.ini");
        return (int)GetPrivateProfileIntA("Debug", key, def, path);
    };
    const bool disableAll     = dbgInt("DisableAll", 0) != 0;
    const bool disableThread  = disableAll || dbgInt("DisableThread", 0) != 0;
    const bool disableTimer   = disableAll || dbgInt("DisableTimer", 0) != 0;
    const bool disableSlots   = disableAll || dbgInt("DisableSlots", 0) != 0;
    const bool disableHotkeys = disableAll || dbgInt("DisableHotkeys", 0) != 0;
    const bool disableWinEv   = disableAll || dbgInt("DisableWinEvent", 0) != 0;
    const bool enableDiag     = !disableAll && dbgInt("EnableDiag", 0) != 0;
    g_dbgDisableHotkeys = disableHotkeys;
    g_dbgDisableWinEvent = disableWinEv;
    g_imeDiagEnabled = enableDiag;
    LogF("debug switches: all=%d thread=%d timer=%d slots=%d hotkeys=%d winevent=%d diag=%d",
         disableAll, disableThread, disableTimer, disableSlots, disableHotkeys, disableWinEv, enableDiag);
    if (disableAll)
    {
        Log("debug: plugin fully disabled by ini");
        return true;
    }

    g_stopping = false;
    if (!disableThread)
        g_thread = CreateThread(nullptr, 0, ThreadProc, nullptr, 0, &g_threadId);

    if (!disableTimer)
    {
        if (SetTimer(nullptr, MAIN_TIMER_ID, MAIN_TIMER_MS, (TIMERPROC)MainTimerProc))
            Log("main-thread timer installed");
        else
            Log("main-thread timer FAILED");
    }

    if (enableDiag && !g_imeMsgHook)
    {
        g_imeMsgHook = SetWindowsHookExA(WH_CALLWNDPROC, (HOOKPROC)ImeDiagMsgHook, nullptr, GetCurrentThreadId());
        LogF("ime diag: message hook=%p", (void*)g_imeMsgHook);
    }
    if (enableDiag && !g_getMsgHook)
    {
        g_getMsgHook = SetWindowsHookExA(WH_GETMESSAGE, (HOOKPROC)ImeGetMsgHook, nullptr, GetCurrentThreadId());
        LogF("ime diag: getmessage hook=%p", (void*)g_getMsgHook);
    }

    // 读回上次存的（也包含别人发给你的 .tcb）
    if (!disableSlots)
        LoadSlotsFromDisk();

    return true;
}

void TerrainClip::Shutdown()
{
    KillTimer(nullptr, MAIN_TIMER_ID);
    if (g_imeMsgHook) { UnhookWindowsHookEx(g_imeMsgHook); g_imeMsgHook = nullptr; }
    if (g_getMsgHook) { UnhookWindowsHookEx(g_getMsgHook); g_getMsgHook = nullptr; }
    if (!g_thread) return;
    g_stopping = true;
    if (g_threadId) PostThreadMessageA(g_threadId, WM_QUIT, 0, 0);
    WaitForSingleObject(g_thread, 1500);
    CloseHandle(g_thread);
    g_thread = nullptr;
}

void TerrainClip::Clear()
{
    for (auto& s : g_slots) if (s.thumb) { DeleteObject(s.thumb); s.thumb = nullptr; }
    g_slots.clear();
}

bool TerrainClip::ReadClipboardPayload(std::vector<unsigned char>& out, int& theater, int& cells,
                                       int& minX, int& minY, int& maxX, int& maxY, int& dominantTile)
{
    out.clear();
    if (!CFinalSunApp::Instance->ClipboardFormat) return false;

    if (!OpenClipboard(CFinalSunApp::Instance->m_pMainWnd->m_hWnd)) return false;
    bool ok = false;
    if (HANDLE h = GetClipboardData(CFinalSunApp::Instance->ClipboardFormat))
    {
        if (const void* p = GlobalLock(h))
        {
            const SIZE_T size = GlobalSize(h);
            if (size >= 16)
            {
                auto* bytes = (const unsigned char*)p;
                const int flag = *(const int*)(bytes + 0);
                if (flag == 0)
                {
                    const int length = *(const int*)(bytes + 4);
                    theater = *(const int*)(bytes + 8);
                    if (length > 0 && 16 + (size_t)length * sizeof(MyClipboardData) <= size)
                    {
                        out.assign(bytes, bytes + size);
                        cells = length;
                        const auto* data = (const MyClipboardData*)(bytes + 16);
                        minX = minY = 0x7FFFFFFF; maxX = maxY = -0x7FFFFFFF;
                        for (int i = 0; i < length; ++i)
                        {
                            const int x = data[i].X, y = data[i].Y;
                            if (x < minX) minX = x;
                            if (y < minY) minY = y;
                            if (x > maxX) maxX = x;
                            if (y > maxY) maxY = y;
                        }
                        dominantTile = data[0].TileIndex;
                        ok = true;
                    }
                }
            }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return ok;
}

bool TerrainClip::WriteClipboardPayload(const std::vector<unsigned char>& buf)
{
    if (!CFinalSunApp::Instance->ClipboardFormat || buf.empty()) return false;

    HANDLE hMem = GlobalAlloc(GMEM_MOVEABLE, buf.size());
    if (!hMem) return false;
    if (void* p = GlobalLock(hMem))
    {
        std::memcpy(p, buf.data(), buf.size());
        GlobalUnlock(hMem);
    }
    else { GlobalFree(hMem); return false; }

    if (!OpenClipboard(CFinalSunApp::Instance->m_pMainWnd->m_hWnd)) { GlobalFree(hMem); return false; }
    EmptyClipboard();
    bool ok = SetClipboardData(CFinalSunApp::Instance->ClipboardFormat, hMem) != nullptr;
    CloseClipboard();
    if (!ok) GlobalFree(hMem);
    return ok;
}

bool TerrainClip::CursorCell(int& cx, int& cy)
{
    auto* view = CIsoView::GetInstance();
    if (!view) return false;

    POINT pt;
    if (!GetCursorPos(&pt)) return false;
    if (!ScreenToClient(view->m_hWnd, &pt)) return false;

    const CPoint p(pt);
    const MapCoord coord = CIsoViewExt::GetExtension()->GetCurrentMapCoord(p);
    cx = coord.X;
    cy = coord.Y;
    return true;
}

void TerrainClip::BeginCopyAndAutoCapture()
{
    // 有 FA2sp 多选时直接复制 + 立刻存槽
    if (!MultiSelection::SelectedCoords.empty())
    {
        Log("copy: from MultiSelection");
        CopyPaste::Copy(MultiSelection::SelectedCoords);
        const int idx = CaptureFromSelection();
        LogF("copy+capture done slot=%d", idx);
        return;
    }

    // 否则触发编辑器自己的"复制"菜单命令（40171），等用户拖框完成
    auto* dlg = CFinalSunDlg::Instance.get();
    if (dlg && dlg->m_hWnd)
    {
        g_autoCaptureBaseline = GetClipboardSequenceNumber();
        g_autoCaptureStart = GetTickCount();
        InterlockedExchange((volatile LONG*)&g_autoCapture, 2);
        ::PostMessage(dlg->m_hWnd, WM_COMMAND, (WPARAM)40171, 0);
        Log("copy: armed editor copy command (40171), waiting for clipboard change");
    }
    else
    {
        Log("copy: no main dialog");
    }
}

int TerrainClip::CaptureFromSelection()
{
    Slot slot;
    if (!ReadClipboardPayload(slot.buf, slot.theater, slot.cells,
                              slot.minX, slot.minY, slot.maxX, slot.maxY, slot.dominantTile))
    {
        Log("capture: clipboard payload not recognised");
        ShowToast(false, "没抓到地形块：剪贴板里没有地形数据（框选处可能没有地形）");
        return -1;
    }

    slot.name = "slot " + std::to_string((int)g_slots.size() + 1);
    slot.theaterName = TheaterNameOf((char)slot.theater);

    // 自动分类：全部从载荷算，不需要人选
    {
        const auto* data = (const MyClipboardData*)(slot.buf.data() + 16);
        int lo = 99, hi = -1;
        for (int i = 0; i < slot.cells; ++i)
        {
            const int hh = (int)data[i].Height;
            if (hh < lo) lo = hh;
            if (hh > hi) hi = hh;
        }
        slot.minHeight = (hi < 0) ? 0 : lo;
        slot.maxHeight = (hi < 0) ? 0 : hi;
        slot.sameHeight = (slot.minHeight == slot.maxHeight);
        const int mask = *(const int*)(slot.buf.data() + 12);
        // 高度只记录，不参与分类/筛选（同志 2026-11-15 03:57 定：
        // 三四格高的块之后也可能贴到一两格高的地方，高度暂时不管）
        slot.category = "block";
        if (mask != 0) slot.category += "+obj";
        LogF("auto-tag: theater=%s category=%s mask=%d (h=%d..%d 仅记录)",
             slot.theaterName.c_str(), slot.category.c_str(), mask,
             slot.minHeight, slot.maxHeight);
    }

    // 优先用“复制那一刻编辑器自己渲染的画面”做缩略图；截不到再退回示意图
    slot.thumb = MakeScreenThumb((const MyClipboardData*)(slot.buf.data() + 16), slot.cells,
                                 slot.minX, slot.minY, slot.maxX, slot.maxY, &slot.thumbRaw);
    if (!slot.thumb)
    {
        Log("thumb: screen grab failed, falling back to schematic");
        slot.thumb = MakeThumb(slot.buf, slot.cells, slot.minX, slot.minY, slot.maxX, slot.maxY,
                               &slot.thumbRaw);
    }

    LogF("captured cells=%d theater=%d bbox=(%d,%d)-(%d,%d) thumb=%d",
          slot.cells, slot.theater, slot.minX, slot.minY, slot.maxX, slot.maxY, (int)(slot.thumb != nullptr));

    const bool saved = SaveSlotToDisk(slot);
    LogF("persist: %s", saved ? "ok" : "failed");

    const int slotNo = (int)g_slots.size() + 1;   // 对用户显示的槽号（1 起）
    {
        char toast[256];
        sprintf_s(toast, "已复制 %dx%d 地形块（%d 格，高度 %d..%d）→ 槽 #%d%s",
                  slot.maxX - slot.minX + 1, slot.maxY - slot.minY + 1, slot.cells,
                  slot.minHeight, slot.maxHeight, slotNo,
                  saved ? " 已存盘" : "，但存盘失败");
        ShowToast(saved, toast);
    }

    g_slots.push_back(std::move(slot));
    return (int)g_slots.size() - 1;
}

bool TerrainClip::ArmPaste(int index)
{
    if (index < 0 || index >= (int)g_slots.size()) return false;
    const auto& slot = g_slots[index];
    if (slot.buf.empty()) return false;

    if (!WriteClipboardPayload(slot.buf))
    {
        Log("arm: write clipboard failed");
        return false;
    }

    // 走编辑器自己的"粘贴"命令（40173），交给原生 paste 流程做预览+点击落地
    auto* dlg = CFinalSunDlg::Instance.get();
    if (!dlg || !dlg->m_hWnd)
    {
        Log("arm: no main dialog");
        return false;
    }
    ::PostMessage(dlg->m_hWnd, WM_COMMAND, (WPARAM)40173, 0);

    LogF("arm: slot=%d cells=%d bbox=(%d,%d)-(%d,%d)",
          index, slot.cells, slot.minX, slot.minY, slot.maxX, slot.maxY);
    return true;
}

bool TerrainClip::PasteSlot(int index)
{
    int x = 0, y = 0;
    if (!CursorCell(x, y)) return false;
    return PasteSlotAt(index, x, y);
}

bool TerrainClip::PasteSlotAt(int index, int x, int y)
{
    if (index < 0 || index >= (int)g_slots.size()) return false;
    const auto& slot = g_slots[index];
    if (slot.buf.empty()) return false;

    // 落点必须在图内：CursorCell 在鼠标移出地图时会给出越界坐标
    if (!CMapDataExt::IsCoordInFullMap(x, y))
    {
        LogF("paste: origin (%d,%d) out of map, aborted", x, y);
        return false;
    }

    if (!WriteClipboardPayload(slot.buf)) return false;

    // 基准高度取光标所在格（原生粘贴就是这么算的），写 0 会把整块压到海平面
    char baseHeight = 0;
    if (const CellData* pCell = CMapDataExt::TryGetCellAt(x, y))
        baseHeight = (char)pCell->Height;

    CMapData::Instance->Paste(x, y, baseHeight);
    CMapDataExt::RecordingPreviewHistory = true;

    if (auto* view = CIsoView::GetInstance())
        if (view->m_hWnd) ::RedrawWindow(view->m_hWnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);

    LogF("pasted(immediate) slot=%d at (%d,%d) cells=%d", index, x, y, slot.cells);
    return true;
}
