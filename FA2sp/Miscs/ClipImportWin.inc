    // =====================================================================
    //  导入地形集：多选方阵 + 合类 + 类预览 + 一次导入
    //  ---------------------------------------------------------------------
    //  同志 2026-11-21 04:5x 的设计：
    //    · 块按方阵排布，能框选、或右键一个个点着选
    //    · 对选中的块：① 删除（进 trash\，撤回/重做管分类，删除就是真删）② 合类（弹命名窗口）
    //    · 窗口按钮：删除 / 合类 / 撤回 / 重做 / 导入 / 加入类 / 从类剔除 / 重建存档 / 刷新列表
    //    · 下方是「已有的类」：点某类 → 右边小窗预览这个类里的块；
    //      可以把选中块加进类、或从类里剔掉；类旁边有 ×，点它问一句要不要删这个类
    //    · 按「导入」才真正落盘（前面的分类只是预处理），所以回滚 = 分类阶段的撤回/重做
    // =====================================================================

    // 在 CTileSetBrowserView/Hooks.cpp 里实现（C 链接）：只重建地形集下拉里的自定义条目
    extern "C" int TileSetRefresh_Reload();
    extern "C" void TileSetRefresh_Select(int id);
    void SyncDestChecks();   // 目标地形复选框状态同步（定义在下面）

    const char* kChildClass = "FA2TCChild";

    enum ChildRole { ROLE_GRID = 1, ROLE_CLASS = 2, ROLE_PREVIEW = 3, ROLE_NAMEDLG = 4 };

    HWND g_iwin = nullptr;
    HWND g_grid = nullptr;
    HWND g_clsList = nullptr;
    HWND g_preview = nullptr;
    // ---- 类预览窗（右边那个小窗）：滚动 + 多选 + 撤回/重做 + 排序 ----
    int  g_prevScroll = 0;                 // 横向滚动像素
    std::set<int> g_prevSel;               // 选中的成员下标
    struct PrevSnap { int cls; std::vector<std::string> members; };
    std::vector<PrevSnap> g_prevUndo, g_prevRedo;
    HWND g_iCombo = nullptr;

    std::vector<size_t> g_gridSlots;     // 方阵里显示的槽（按索引顺序）
    std::set<size_t>    g_sel;           // 已选中的槽（真实槽号）
    int   g_selClass = -1;            // 当前类（预览/目标地形用）
    std::set<int> g_selClasses;        // 勾选的类（导入只看这些）
    int   g_gridScroll = 0;
    bool  g_showHidden = false;
    bool  g_banding = false;
    POINT g_bandStart{};
    RECT  g_bandRect{};

    // 拖拽（把块从方阵拖到某个类上 = 加入这个类；把预览里的块拖到别的类 = 搬过去；拖回方阵 = 从类里踢出去）
    int   g_classScroll = 0;        // 类列表滚动像素
    int   g_dragFrom = 0;           // 0 没有拖拽 / 1 从方阵 / 2 从类预览
    int   g_dragFromClass = -1;     // 从预览拖时，源类下标
    std::vector<std::string> g_dragFiles;   // 拖着的块（文件名）
    POINT g_dragPos{};              // 当前拖到的客户端坐标（相对源窗口）
    int   g_dropRow = -1;           // 高亮的目标类行

    const int CELL_W = 108;
    const int CELL_H = 116;
    const int CELL_PAD = 6;

    struct NameDlgState
    {
        std::string cn, en;
        bool ok = false;
    };

    void RefreshGrid();
    void RefreshClassList();
    void RefreshPreview();
    void ShowImportWindow();
    bool AskClassName(std::string& cn, std::string& en);

    // 画一个块（缩略图 + 剧场/格数 + 文件名尾）
    void DrawBlockCell(HDC dc, const RECT& rc, const TerrainClip::Slot& s, bool selected, bool dimmed)
    {
        RECT r = rc;
        InflateRect(&r, -2, -2);

        HBRUSH back = CreateSolidBrush(selected ? RGB(38, 60, 92) : RGB(32, 32, 36));
        FillRect(dc, &r, back);
        DeleteObject(back);

        // 剧场描边色：一眼能分出这个块是哪个剧场的（混合剧场时特别有用）
        COLORREF tcol = RGB(120, 120, 120);
        switch (s.theater)
        {
        case 'T': tcol = RGB(120, 200, 120); break;   // 温带 绿
        case 'A': tcol = RGB(140, 200, 255); break;   // 雪地 蓝
        case 'U': tcol = RGB(220, 180, 120); break;   // 城市 橙
        case 'N': tcol = RGB(200, 150, 230); break;   // 新城市 紫
        case 'L': tcol = RGB(230, 230, 140); break;   // 月球 黄
        case 'D': tcol = RGB(230, 170, 140); break;   // 沙漠 沙
        default:  break;
        }
        HBRUSH fb = CreateSolidBrush(tcol);
        FrameRect(dc, &r, fb);
        DeleteObject(fb);

        const int tw = 88, th = 88;
        if (s.thumb)
        {
            HDC mdc = CreateCompatibleDC(dc);
            HGDIOBJ old = SelectObject(mdc, s.thumb);
            SetStretchBltMode(dc, HALFTONE);
            const int dx = r.left + (r.right - r.left - tw) / 2;
            StretchBlt(dc, dx, r.top + 4, tw, th, mdc, 0, 0, 96, 96, SRCCOPY);
            SelectObject(mdc, old);
            DeleteDC(mdc);
        }

        char line[160];
        sprintf_s(line, "[%s] %s %d cells",
                  s.theater ? std::string(1, (char)s.theater).c_str() : "?",
                  s.theaterName.empty() ? "?" : s.theaterName.c_str(), s.cells);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, dimmed ? RGB(120, 120, 120) : RGB(225, 225, 225));
        RECT rt{ r.left, r.top + th + 6, r.right, r.top + th + 24 };
        DrawTextA(dc, line, -1, &rt, DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        const std::string name = FileNameOf(s.filePath);
        SetTextColor(dc, dimmed ? RGB(100, 100, 100) : RGB(170, 170, 170));
        RECT rt2{ r.left + 2, rt.bottom, r.right - 2, rt.bottom + 18 };
        DrawTextA(dc, name.c_str(), -1, &rt2, DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        if (selected)
        {
            HPEN pen = CreatePen(PS_SOLID, 2, RGB(90, 170, 255));
            HGDIOBJ oldPen = SelectObject(dc, pen);
            HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, r.left, r.top, r.right, r.bottom);
            SelectObject(dc, oldBr);
            SelectObject(dc, oldPen);
            DeleteObject(pen);
        }
    }

    int GridColumnCount(const RECT& client)
    {
        const int usable = (client.right - client.left) - CELL_PAD;
        int cols = usable / CELL_W;
        if (cols < 1) cols = 1;
        return cols;
    }

    RECT GridCellRect(int index, int cols)
    {
        const int row = index / cols;
        const int col = index % cols;
        RECT r{};
        r.left = CELL_PAD + col * CELL_W;
        r.top = CELL_PAD + row * CELL_H - g_gridScroll;
        r.right = r.left + CELL_W;
        r.bottom = r.top + CELL_H;
        return r;
    }

    int GridRows(int cols)
    {
        if (cols < 1) return 0;
        return ((int)g_gridSlots.size() + cols - 1) / cols;
    }

    void PaintGrid(HWND hwnd, HDC dc)
    {
        RECT client{};
        GetClientRect(hwnd, &client);
        if (g_gridSlots.empty())
        {
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(150, 150, 150));
            RECT rt = client;
            DrawTextA(dc, "（这个筛选下没有块：换个剧场，或勾上「显示已隐藏」）", -1, &rt,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return;
        }
        const int cols = GridColumnCount(client);
        const auto& slots = TerrainClip::Slots();
        for (size_t i = 0; i < g_gridSlots.size(); ++i)
        {
            RECT rc = GridCellRect((int)i, cols);
            if (rc.bottom < 0 || rc.top > client.bottom) continue;
            const size_t idx = g_gridSlots[i];
            if (idx >= slots.size()) continue;
            DrawBlockCell(dc, rc, slots[idx], g_sel.count(idx) != 0, false);
        }
        if (g_banding)
        {
            HPEN pen = CreatePen(PS_DOT, 1, RGB(120, 200, 255));
            HGDIOBJ oldPen = SelectObject(dc, pen);
            HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, g_bandRect.left, g_bandRect.top, g_bandRect.right, g_bandRect.bottom);
            SelectObject(dc, oldBr);
            SelectObject(dc, oldPen);
            DeleteObject(pen);
        }
    }

    const int CLASS_ROW_H = 26;

    int ClassRowAt(POINT clientPt)
    {
        const int row = (clientPt.y + g_classScroll) / CLASS_ROW_H;
        if (row < 0 || (size_t)row >= g_classes.size()) return -1;
        return row;
    }

    void ClassScrollClamp(HWND hwnd)
    {
        RECT client{};
        GetClientRect(hwnd, &client);
        const int total = (int)g_classes.size() * CLASS_ROW_H;
        const int maxScroll = (std::max)(0, total - (int)(client.bottom - client.top));
        if (g_classScroll > maxScroll) g_classScroll = maxScroll;
        if (g_classScroll < 0) g_classScroll = 0;
    }

    void PaintClassList(HWND hwnd, HDC dc)
    {
        RECT client{};
        GetClientRect(hwnd, &client);
        SetBkMode(dc, TRANSPARENT);
        if (g_classes.empty())
        {
            SetTextColor(dc, RGB(150, 150, 150));
            RECT rt = client;
            DrawTextA(dc, "（还没有类：在方阵里选几块，然后点「合类」起名）", -1, &rt,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return;
        }
        for (size_t i = 0; i < g_classes.size(); ++i)
        {
            const auto& c = g_classes[i];
            RECT row{ 0, (int)i * CLASS_ROW_H - g_classScroll, client.right,
                      (int)(i + 1) * CLASS_ROW_H - g_classScroll };
            if (row.bottom < 0) continue;
            if (row.top > client.bottom) break;
            if (g_selClasses.count((int)i))        // 只认选中的集合，取消后立刻不高亮
            {
                HBRUSH b = CreateSolidBrush(RGB(38, 60, 92));
                FillRect(dc, &row, b);
                DeleteObject(b);
            }
            if ((int)i == g_selClass)
            {
                // 蓝点 = “右边预览窗正在看这个类”（多选时只有最新点的那个有点）
                HBRUSH eye = CreateSolidBrush(RGB(120, 200, 255));
                HGDIOBJ oldBr = SelectObject(dc, eye);
                Ellipse(dc, 5, row.top + 9, 15, row.top + 19);
                SelectObject(dc, oldBr);
                DeleteObject(eye);
            }
            if ((int)i == g_dropRow)
            {
                HBRUSH b = CreateSolidBrush(RGB(52, 86, 52));     // 拖拽时高亮落点
                FillRect(dc, &row, b);
                DeleteObject(b);
            }
            std::string label = c.cn.empty() ? "No Name" : c.cn;
            if (!c.en.empty() && c.en != c.cn) { label += "  /  "; label += c.en; }
            label += "   (";
            label += ItoS((int)c.members.size());
            label += " blocks";
            if (c.tileSet > 0) { label += ", id "; label += ItoS(c.tileSet); }
            label += ")";
            RECT rt{ row.left + 6, row.top, row.right - 26, row.bottom };
            SetTextColor(dc, RGB(230, 230, 230));
            DrawTextA(dc, label.c_str(), -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            RECT xr{ row.right - 22, row.top + 4, row.right - 6, row.bottom - 4 };
            SetTextColor(dc, RGB(225, 120, 120));
            DrawTextA(dc, "x", -1, &xr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }

    // ---- 用真正的对话框模板命名：这样输入法（IME）由系统处理，能打中文 ----
    struct AskCtx { std::string cn, en; bool ok = false; };

    static void DlgWriteStr(BYTE*& p, const wchar_t* s)
    {
        const int n = (int)wcslen(s) + 1;
        memcpy(p, s, n * sizeof(wchar_t));
        p += n * sizeof(wchar_t);
    }

    static void DlgAlign(BYTE*& p, const BYTE* base)
    {
        const INT_PTR off = p - base;
        if (off % 4) p += 4 - (off % 4);
    }

    static INT_PTR CALLBACK AskProc(HWND dlg, UINT m, WPARAM w, LPARAM l)
    {
        AskCtx* ctx = (AskCtx*)GetWindowLongPtrA(dlg, GWLP_USERDATA);
        if (m == WM_INITDIALOG)
        {
            SetWindowLongPtrA(dlg, GWLP_USERDATA, l);
            return TRUE;
        }
        if (m == WM_COMMAND && LOWORD(w) == IDOK)
        {
            wchar_t buf[512];
            if (ctx && GetDlgItem(dlg, 3001)) { GetDlgItemTextW(dlg, 3001, buf, 512);
                char a[1024]; WideCharToMultiByte(CP_ACP, 0, buf, -1, a, sizeof(a), nullptr, nullptr); ctx->cn = a; }
            if (ctx && GetDlgItem(dlg, 3002)) { GetDlgItemTextW(dlg, 3002, buf, 512);
                char a[1024]; WideCharToMultiByte(CP_ACP, 0, buf, -1, a, sizeof(a), nullptr, nullptr); ctx->en = a; }
            if (ctx) ctx->ok = true;
            EndDialog(dlg, 1);
            return TRUE;
        }
        if (m == WM_COMMAND && (LOWORD(w) == IDCANCEL || LOWORD(w) == 2))
        {
            EndDialog(dlg, 0);
            return TRUE;
        }
        return FALSE;
    }

    // ---- 资源里的真对话框（#32770）：系统原生处理 IME，能打中文 ----
    // 从剪贴板取文本塞进输入框：绕开 Ctrl+V（宿主/输入法可能吃掉按键），也给诊断留证据
    static void PasteClipboardTo(HWND dlg, int editId)
    {
        if (!OpenClipboard(dlg)) { Log("namerc: OpenClipboard failed"); return; }
        UINT fmt = 0; std::string have;
        while ((fmt = EnumClipboardFormats(fmt)) != 0) { have += ItoS((int)fmt); have += ","; }
        bool done = false;
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
        {
            if (const wchar_t* src = (const wchar_t*)GlobalLock(h))
            {
                char a[2048] = { 0 };
                WideCharToMultiByte(CP_ACP, 0, src, -1, a, sizeof(a), nullptr, nullptr);
                SetDlgItemTextA(dlg, editId, a);
                GlobalUnlock(h);
                done = true;
                LogF("namerc: pasted CF_UNICODETEXT -> edit %d (%d bytes)", editId, (int)strlen(a));
            }
        }
        if (!done)
        {
            if (HANDLE h = GetClipboardData(CF_TEXT))
            {
                if (const char* src = (const char*)GlobalLock(h))
                {
                    SetDlgItemTextA(dlg, editId, src);
                    GlobalUnlock(h);
                    done = true;
                    LogF("namerc: pasted CF_TEXT -> edit %d", editId);
                }
            }
        }
        CloseClipboard();
        LogF("namerc: clipboard formats = [%s] pasted=%d", have.c_str(), (int)done);
        if (!done)
            MessageBoxA(dlg, "剪贴板里没有文本（格式列表见 Fa2sp.log 的 namerc 行）。\n\n"
                             "对策：在记事本里 Ctrl+A 再 Ctrl+C 复制一次，然后马上点这个按钮。",
                        "地形剪贴板 · 粘贴", MB_OK | MB_ICONINFORMATION);
    }

    static INT_PTR CALLBACK NameRcProc(HWND dlg, UINT m, WPARAM w, LPARAM l)
    {
        if (m == WM_INITDIALOG)
        {
            // 2026-12-14 修：这里原来少了这一步 —— lParam 是 AskClassNameRc 传进来的
            // char* outs[2] 指针，不存进窗口数据的话，IDOK 里 GetWindowLongPtrA 拿到 NULL，
            // 名字读得到（日志里能看到）但传不回去，调用方永远收到空串 → 类名变 No Name。
            // 用 DWLP_USER（对话框专用的用户数据槽），IDOK 里也用 DWLP_USER 读。
            SetWindowLongPtrA(dlg, DWLP_USER, l);
            // 打开时就把剪贴板有哪些格式记下来，用来看"文字到底还在不在"
            UINT fmt = 0; std::string have;
            if (OpenClipboard(dlg))
            {
                while ((fmt = EnumClipboardFormats(fmt)) != 0) { have += ItoS((int)fmt); have += ","; }
                CloseClipboard();
            }
            LogF("namerc: init, clipboard formats = [%s] (1=TEXT 13=UNICODETEXT 49161=FINAL*)", have.c_str());

            // 输入法：这是真正的资源对话框（12000，带 DS_SETFONT），系统本来就会给里面的 EDIT
            // 挂 IME 上下文。2026-12-14：故意不再调用任何 Imm* API —— 让整个进程保持
            // "没碰过 IMM32" 的状态，交给系统 TSF/CUAS 兼容层处理。
            if (HWND he = GetDlgItem(dlg, 3001))
                SetFocus(he);
            Log("namerc: init done, focus -> 3001 (no extra IME context created)");
            return FALSE;   // FALSE = 系统继续默认初始化（焦点/子类化交给系统）
        }
        if (m == WM_COMMAND && LOWORD(w) == 3005) { PasteClipboardTo(dlg, 3001); return TRUE; }
        if (m == WM_COMMAND && LOWORD(w) == 3006) { PasteClipboardTo(dlg, 3002); return TRUE; }
        if (m == WM_COMMAND && LOWORD(w) == IDOK)
        {
            char** out = (char**)GetWindowLongPtrA(dlg, DWLP_USER);
            char a[512] = { 0 };
            char b[512] = { 0 };
            if (GetDlgItem(dlg, 3001)) GetDlgItemTextA(dlg, 3001, a, sizeof(a));
            if (GetDlgItem(dlg, 3002)) GetDlgItemTextA(dlg, 3002, b, sizeof(b));
            // 2026-12-14：两个名字都空时不要"悄悄变成 No Name"。
            // 这个编辑器里输入法经常打不进字（TSF 不往这个 32 位进程送组合消息），
            // 用户以为输入了、其实框里是空的，一按确定就变成 No Name（同志今天踩的就是这个）。
            // 这里明确提示 + 引导用输入框右边的 Paste 按钮从剪贴板粘贴。
            if (a[0] == 0 && b[0] == 0)
            {
                const int choice = MessageBoxA(dlg,
                    "中文名和英文名都还是空的。\n\n"
                    "如果你刚才打了字却没看到——这个编辑器里输入法常常打不进字，\n"
                    "请点输入框右边的「Paste」按钮，从剪贴板把名字粘进去。\n\n"
                    "仍然用 No Name 吗？\n  「是」= 就用 No Name\n  「否」= 回去重新填",
                    "地形剪贴板 · 名字是空的", MB_YESNO | MB_ICONWARNING);
                if (choice != IDYES)
                {
                    if (HWND he = GetDlgItem(dlg, 3001)) SetFocus(he);
                    return TRUE;   // 不关窗口，回去填
                }
            }
            if (out)
            {
                out[0] = _strdup(a);
                out[1] = _strdup(b);
            }
            LogF("namerc: IDOK cn=\"%s\" en=\"%s\"", a, b);
            EndDialog(dlg, 1);
            return TRUE;
        }
        if (m == WM_COMMAND && (LOWORD(w) == IDCANCEL || LOWORD(w) == 2))
        {
            EndDialog(dlg, 0);
            return TRUE;
        }
        return FALSE;
    }

    bool AskClassNameRc(std::string& cn, std::string& en)
    {
        char* outs[2] = { nullptr, nullptr };
        // 资源 id 12000；模板由编译器生成，不会有格式问题
        // 资源在 FA2sp.dll 里，不在宿主 exe 里 —— 必须用本模块的句柄，否则找不到对话框（返回 -1）
        HINSTANCE hSelf = GetModuleHandleA("FA2sp.dll");
        if (!hSelf) hSelf = (HINSTANCE)GetModuleHandleA(nullptr);
        const INT_PTR r = DialogBoxParamA(hSelf, MAKEINTRESOURCEA(12000), g_iwin, NameRcProc, (LPARAM)outs);
        LogF("namerc: DialogBoxParamA -> r=%d", (int)r);
        if (r == -1)
        {
            // 只有「资源找不到 / 模板被拒」才退回老的自绘窗口（兜底）
            Log("namerc: resource dialog unavailable -> falling back to the old custom window");
            free(outs[0]); free(outs[1]);
            return AskClassName(cn, en);
        }
        // 用户按「取消」= 就是取消，绝对不能再弹第二个窗口
        if (r != 1) { free(outs[0]); free(outs[1]); return false; }
        cn = outs[0] ? outs[0] : "";
        en = outs[1] ? outs[1] : "";
        LogF("namerc: read back cn=\"%s\" en=\"%s\"", cn.c_str(), en.c_str());
        free(outs[0]); free(outs[1]);
        return true;
    }

    bool AskClassNamesDialog(std::string& cn, std::string& en)
    {
        // 内存里的对话框模板（DLU）：两个标签 + 两个输入框 + 确定/取消
        // 模板必须是 4 字节对齐的内存：用 DWORD 数组当底座，否则系统会拒绝（返回 -1）
        static DWORD tplBuf[1024];
        BYTE* tpl = (BYTE*)tplBuf;
        memset(tpl, 0, sizeof(tplBuf));
        BYTE* p = tpl;
        DLGTEMPLATE* dt = (DLGTEMPLATE*)p;
        dt->style = DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_CENTER;
        dt->dwExtendedStyle = 0;
        dt->cdit = 6;
        dt->x = 0; dt->y = 0; dt->cx = 300; dt->cy = 104;
        p += sizeof(DLGTEMPLATE);
        *(WORD*)p = 0; p += sizeof(WORD);           // no menu
        *(WORD*)p = 0; p += sizeof(WORD);           // default class
        *(WORD*)p = 0; p += sizeof(WORD);           // no title
        DlgAlign(p, tpl);

        struct ItemDef { DWORD style; short x, y, cx, cy; WORD id; WORD cls; const wchar_t* text; };
        const ItemDef items[6] = {
            { WS_CHILD | WS_VISIBLE | SS_LEFT,       8,  10, 60, 12, 3000, 0x0082, L"中文名：" },
            { WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 70,  8, 220, 14, 3001, 0x0081, L"" },
            { WS_CHILD | WS_VISIBLE | SS_LEFT,       8,  36, 60, 12, 3003, 0x0082, L"English:" },
            { WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 70, 34, 220, 14, 3002, 0x0081, L"" },
            { WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,     130, 76, 60, 16, IDOK,   0x0080, L"OK" },
            { WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,     200, 76, 60, 16, IDCANCEL, 0x0080, L"Cancel" },
        };
        for (const auto& it : items)
        {
            DLGITEMTEMPLATE* di = (DLGITEMTEMPLATE*)p;
            di->style = it.style;
            di->dwExtendedStyle = 0;
            di->x = it.x; di->y = it.y; di->cx = it.cx; di->cy = it.cy;
            di->id = it.id;
            p += sizeof(DLGITEMTEMPLATE);
            *(WORD*)p = it.cls; p += sizeof(WORD);
            DlgWriteStr(p, it.text);
            DlgAlign(p, tpl);
            *(WORD*)p = 0; p += sizeof(WORD);       // no creation data
            DlgAlign(p, tpl);
        }

        AskCtx ctx;
        const INT_PTR r = DialogBoxIndirectParamW((HINSTANCE)GetModuleHandleA(nullptr),
                                                  (LPDLGTEMPLATEW)tpl, g_iwin, AskProc, (LPARAM)&ctx);
        LogF("askdlg: DialogBoxIndirectParamW -> r=%d ok=%d", (int)r, (int)ctx.ok);
        if (r == -1)
        {
            // 模板被系统拒绝（-1）：退回旧的自绘窗口，至少能起名
            Log("askdlg: template rejected, falling back to custom window");
            return AskClassName(cn, en);
        }
        if (r != 1 || !ctx.ok) return false;
        cn = ctx.cn;
        en = ctx.en;
        return true;
    }

    void PrevScrollClamp(HWND h)
    {
        RECT client{};
        GetClientRect(h, &client);
        int total = 0;
        if (g_selClass >= 0 && (size_t)g_selClass < g_classes.size())
            total = (int)g_classes[(size_t)g_selClass].members.size();
        const int content = total * CELL_W + CELL_PAD * 2;
        const int maxScroll = (content - (int)client.right) > 0 ? (content - (int)client.right) : 0;
        if (g_prevScroll < 0) g_prevScroll = 0;
        if (g_prevScroll > maxScroll) g_prevScroll = maxScroll;
    }

    void PrevPushUndo()
    {
        if (g_selClass < 0 || (size_t)g_selClass >= g_classes.size()) return;
        g_prevUndo.push_back(PrevSnap{ g_selClass, g_classes[(size_t)g_selClass].members });
        if (g_prevUndo.size() > 64) g_prevUndo.erase(g_prevUndo.begin());
        g_prevRedo.clear();
    }

    void PrevApplySnap(const PrevSnap& s)
    {
        if (s.cls < 0 || (size_t)s.cls >= g_classes.size()) return;
        g_classes[(size_t)s.cls].members = s.members;
        g_prevSel.clear();
        g_selClass = s.cls;
        SaveStage();
        RefreshClassList();
        if (g_preview) InvalidateRect(g_preview, nullptr, TRUE);
    }

    void PrevUndo()
    {
        if (g_prevUndo.empty()) { MessageBoxA(g_iwin, "没有可以撤回的操作。", "类预览 · 撤回", MB_OK | MB_TOPMOST); return; }
        PrevSnap back = g_prevUndo.back();
        g_prevUndo.pop_back();
        if (g_selClass >= 0 && (size_t)g_selClass < g_classes.size())
            g_prevRedo.push_back(PrevSnap{ g_selClass, g_classes[(size_t)g_selClass].members });
        PrevApplySnap(back);
        LogF("prev: undo -> class %d now %d member(s)", back.cls, (int)back.members.size());
    }

    void PrevRedo()
    {
        if (g_prevRedo.empty()) { MessageBoxA(g_iwin, "没有可以重做的操作。", "类预览 · 重做", MB_OK | MB_TOPMOST); return; }
        PrevSnap fwd = g_prevRedo.back();
        g_prevRedo.pop_back();
        if (g_selClass >= 0 && (size_t)g_selClass < g_classes.size())
            g_prevUndo.push_back(PrevSnap{ g_selClass, g_classes[(size_t)g_selClass].members });
        PrevApplySnap(fwd);
        LogF("prev: redo -> class %d now %d member(s)", fwd.cls, (int)fwd.members.size());
    }

    // 选中的块和相邻的“没选中”的块换位置（← / →，可以连点 = 冒泡）
    void PrevShift(int dir)          // dir = -1 向左, +1 向右
    {
        if (g_selClass < 0 || (size_t)g_selClass >= g_classes.size()) return;
        if (g_prevSel.empty()) { MessageBoxA(g_iwin, "先在右边小窗里点选要移动的块。", "类预览 · 排序", MB_OK | MB_TOPMOST); return; }
        auto& mem = g_classes[(size_t)g_selClass].members;
        const int n = (int)mem.size();
        std::set<int> sel = g_prevSel;
        bool changed = false;
        PrevPushUndo();
        if (dir < 0)
        {
            for (int i = 0; i < n; ++i)
            {
                if (!sel.count(i) || i == 0) continue;
                if (sel.count(i - 1)) continue;                  // 相邻的也被选中就一起走，不换
                std::swap(mem[(size_t)i], mem[(size_t)i - 1]);
                sel.erase(i); sel.insert(i - 1);
                changed = true;
            }
        }
        else
        {
            for (int i = n - 1; i >= 0; --i)
            {
                if (!sel.count(i) || i == n - 1) continue;
                if (sel.count(i + 1)) continue;
                std::swap(mem[(size_t)i], mem[(size_t)i + 1]);
                sel.erase(i); sel.insert(i + 1);
                changed = true;
            }
        }
        if (!changed) { g_prevUndo.pop_back(); return; }
        g_prevSel = sel;
        SaveStage();
        if (g_preview) InvalidateRect(g_preview, nullptr, TRUE);
        LogF("prev: shift %s, selection now %d block(s)", dir < 0 ? "left" : "right", (int)g_prevSel.size());
    }

    // 点「删除」才真的把选中的块从这个类里剔掉（文件不动）
    void PrevDeleteSelected()
    {
        if (g_selClass < 0 || (size_t)g_selClass >= g_classes.size()) return;
        if (g_prevSel.empty()) { MessageBoxA(g_iwin, "先在右边小窗里点选要删的块。", "类预览 · 删除", MB_OK | MB_TOPMOST); return; }
        PrevPushUndo();
        auto& mem = g_classes[(size_t)g_selClass].members;
        std::vector<std::string> keep;
        int removed = 0;
        for (size_t i = 0; i < mem.size(); ++i)
        {
            if (g_prevSel.count((int)i)) { ++removed; continue; }
            keep.push_back(mem[i]);
        }
        mem.swap(keep);
        g_prevSel.clear();
        SaveStage();
        RefreshClassList();
        if (g_preview) InvalidateRect(g_preview, nullptr, TRUE);
        LogF("prev: deleted %d block(s) from class %d, %d left", removed, g_selClass, (int)mem.size());
    }

    void PaintPreview(HWND hwnd, HDC dc)
    {
        RECT client{};
        GetClientRect(hwnd, &client);
        SetBkMode(dc, TRANSPARENT);
        if (g_selClasses.size() > 1)
        {
            // 同志定的规则：多选状态下不显示任何一个类的地形块，单选才显示
            SetTextColor(dc, RGB(170, 170, 180));
            RECT rt = client;
            char txt[128];
            sprintf_s(txt, "（已选 %d 个类：多选时不显示地形块，只选一个类才显示）", (int)g_selClasses.size());
            DrawTextA(dc, txt, -1, &rt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return;
        }
        if (g_selClass < 0 || (size_t)g_selClass >= g_classes.size())
        {
            SetTextColor(dc, RGB(150, 150, 150));
            RECT rt = client;
            DrawTextA(dc, "（在左边点一个类，这里显示这个类里有哪几块）", -1, &rt,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return;
        }
        const auto& c = g_classes[g_selClass];
        if (c.members.empty())
        {
            SetTextColor(dc, RGB(150, 150, 150));
            RECT rt = client;
            DrawTextA(dc, "（这个类还是空的）", -1, &rt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            return;
        }
        const auto& slots = TerrainClip::Slots();
        // 单排横向排列 + 横向滚动：这样「←」「→」就是直观的前后移动（冒泡排序）
        for (size_t i = 0; i < c.members.size(); ++i)
        {
            RECT rc{};
            rc.left = CELL_PAD + (int)i * CELL_W - g_prevScroll;
            rc.top = CELL_PAD;
            rc.right = rc.left + CELL_W;
            rc.bottom = rc.top + CELL_H;
            if (rc.right < 0 || rc.left > client.right) continue;      // 不在可视范围就不画
            if (g_prevSel.count((int)i))
            {
                HBRUSH bgsel = CreateSolidBrush(RGB(48, 78, 116));
                FillRect(dc, &rc, bgsel);
                DeleteObject(bgsel);
                HBRUSH fr = CreateSolidBrush(RGB(120, 190, 255));
                FrameRect(dc, &rc, fr);
                DeleteObject(fr);
            }
            const int idx = SlotIndexByFile(c.members[i]);
            if (idx < 0)
            {
                SetTextColor(dc, RGB(210, 140, 140));
                RECT rt{ rc.left, rc.top, rc.right, rc.bottom };
                DrawTextA(dc, "(file missing)", -1, &rt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                continue;
            }
            DrawBlockCell(dc, rc, slots[(size_t)idx], false, false);
        }
    }

    int GridHitTest(HWND hwnd, POINT pt)
    {
        RECT client{};
        GetClientRect(hwnd, &client);
        const int cols = GridColumnCount(client);
        if (cols < 1) return -1;
        const int col = (pt.x - CELL_PAD) / CELL_W;
        const int row = (pt.y + g_gridScroll - CELL_PAD) / CELL_H;
        if (col < 0 || col >= cols || row < 0) return -1;
        const int index = row * cols + col;
        if (index < 0 || (size_t)index >= g_gridSlots.size()) return -1;
        return index;
    }

    void GridClampScroll(HWND hwnd)
    {
        RECT client{};
        GetClientRect(hwnd, &client);
        const int cols = GridColumnCount(client);
        const int total = GridRows(cols) * CELL_H + CELL_PAD * 2;
        const int maxScroll = (std::max)(0, total - (int)(client.bottom - client.top));
        if (g_gridScroll > maxScroll) g_gridScroll = maxScroll;
        if (g_gridScroll < 0) g_gridScroll = 0;
    }

    void RefreshGrid()
    {
        if (!g_grid) return;
        g_gridSlots.clear();
        const auto& slots = TerrainClip::Slots();
        char want = 0;
        if (g_filter == 0)      want = CurrentTheaterId();
        else if (g_filter != 1) want = FilterTheaterId(g_filter);

        for (size_t i = 0; i < slots.size(); ++i)
        {
            const auto& s = slots[i];
            if (s.deleted) continue;
            // 隐藏功能已删（2026-11-21）：老 stage.ini 里残留的 H 行不再参与过滤，块一律显示
            if (g_filter != 1 && want != 0 && s.theater != (int)(unsigned char)want) continue;
            g_gridSlots.push_back(i);
        }
        for (auto it = g_sel.begin(); it != g_sel.end(); )
        {
            bool still = false;
            for (size_t idx : g_gridSlots) if (idx == *it) { still = true; break; }
            if (!still) it = g_sel.erase(it); else ++it;
        }
        GridClampScroll(g_grid);
        InvalidateRect(g_grid, nullptr, TRUE);
        LogF("importwin: grid=%d block(s), selected=%d, classes=%d, hidden=%d",
             (int)g_gridSlots.size(), (int)g_sel.size(), (int)g_classes.size(), (int)g_hiddenSlots.size());
    }

    void RefreshClassList()
    {
        if (g_clsList)
        {
            ClassScrollClamp(g_clsList);
            InvalidateRect(g_clsList, nullptr, TRUE);
        }
        RefreshPreview();
    }

    void RefreshPreview()
    {
        if (g_preview) InvalidateRect(g_preview, nullptr, TRUE);
    }

    // ---------------- 命名窗口 ----------------

    LRESULT CALLBACK ChildProc(HWND h, UINT m, WPARAM w, LPARAM l);

    bool AskClassName(std::string& cn, std::string& en)
    {
        NameDlgState st;
        st.cn = cn;
        st.en = en;

        const HINSTANCE hi = (HINSTANCE)GetModuleHandleA(nullptr);
        HWND dlg = CreateWindowExA(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, kChildClass,
                                   "地形剪贴板 · 给这个类起个名字",
                                   WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                                   CW_USEDEFAULT, CW_USEDEFAULT, 480, 210,
                                   g_iwin, nullptr, hi, nullptr);
        if (!dlg) return false;

        CreateWindowExA(0, "STATIC", "中文名（不填就是 No Name）：", WS_CHILD | WS_VISIBLE,
                        14, 12, 300, 20, dlg, nullptr, hi, nullptr);
        HWND e1 = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", st.cn.c_str(),
                                  WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                  14, 34, 448, 26, dlg, (HMENU)3001, hi, nullptr);
        CreateWindowExA(0, "STATIC", "英文名（留空就跟着中文名走）：", WS_CHILD | WS_VISIBLE,
                        14, 68, 300, 20, dlg, nullptr, hi, nullptr);
        HWND e2 = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", st.en.c_str(),
                                  WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                  14, 90, 448, 26, dlg, (HMENU)3002, hi, nullptr);
        CreateWindowExA(0, "BUTTON", "确定", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                        282, 132, 84, 30, dlg, (HMENU)IDOK, hi, nullptr);
        CreateWindowExA(0, "BUTTON", "取消", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                        378, 132, 84, 30, dlg, (HMENU)IDCANCEL, hi, nullptr);

        SetWindowLongPtrA(dlg, GWLP_USERDATA, ROLE_NAMEDLG);
    // 2026-12-14：不再调用 Imm*（理由同上：整进程不碰 IMM32，交给 TSF/CUAS）。
        SetPropA(dlg, "tc_namedlg_state", (HANDLE)&st);

        if (g_iwin) EnableWindow(g_iwin, FALSE);
        ShowWindow(dlg, SW_SHOW);
        SetForegroundWindow(dlg);
        SetFocus(e1);
        (void)e2;

        MSG msg;
        while (IsWindow(dlg) && GetMessageA(&msg, nullptr, 0, 0))
        {
            if (msg.message == WM_QUIT) break;
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (g_iwin) { EnableWindow(g_iwin, TRUE); SetForegroundWindow(g_iwin); }

        if (st.ok) { cn = st.cn; en = st.en; }
        LogF("stage: naming %s (cn=\"%s\" en=\"%s\")", st.ok ? "ok" : "cancelled", cn.c_str(), en.c_str());
        return st.ok;
    }

    // ---------------- 各类操作 ----------------

    void CreateClassFromSelection()
    {
        if (g_sel.empty())
        {
            MessageBoxA(g_iwin, "先在方阵里选几个块（左键框选，或者右键一个个点），再点「合类」。",
                        "地形剪贴板 · 合类", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            return;
        }
        const auto& slots = TerrainClip::Slots();
        int theater = 0;
        for (size_t idx : g_sel)
        {
            if (idx >= slots.size()) continue;
            if (theater == 0) theater = slots[idx].theater;
            else if (theater != slots[idx].theater)
            {
                MessageBoxA(g_iwin,
                            "一个类里只能放同一个剧场的地形块。\n"
                            "请按剧场分开合类（地形集本来就是按剧场分文件的）。",
                            "地形剪贴板 · 合类", MB_OK | MB_ICONWARNING | MB_TOPMOST);
                return;
            }
        }

        std::string cn, en;
        // 只用真资源对话框（IME 由系统处理）；资源缺失时 AskClassNameRc 内部会退回老窗口。
        // 2026-12-03 修：这里原来是 `if (!AskClassNameRc(..) && !AskClassName(..))`，
        // 于是「取消」会被当成失败、再弹一次老的自绘窗口（实测两个窗口同时挂在屏幕上）。
        if (!AskClassNameRc(cn, en)) return;
        if (cn.empty() && en.empty()) cn = "No Name";
        else if (cn.empty()) cn = en;
        else if (en.empty()) en = cn;

        PushStageUndo();
        StageClass c;
        c.cn = cn;
        c.en = en;
        c.theater = theater;
        for (size_t idx : g_sel)
            if (idx < slots.size()) c.members.push_back(FileNameOf(slots[idx].filePath));
        g_classes.push_back(std::move(c));
        g_selClass = (int)g_classes.size() - 1;
        g_selClasses.clear();
        g_selClasses.insert(g_selClass);
        SaveStage();
        LogF("stage: class \"%s\" created with %d block(s)", cn.c_str(), (int)g_classes.back().members.size());
        RefreshClassList();
        RefreshGrid();
    }

    void DeleteClassAt(int index)
    {
        if (index < 0 || (size_t)index >= g_classes.size()) return;
        char msg[512];
        sprintf_s(msg, "确定要删掉这个类吗？\n\n  %s（%d 块）\n\n只删预处理里的分类，已经导进地形集的内容不动。",
                  g_classes[index].cn.empty() ? "No Name" : g_classes[index].cn.c_str(),
                  (int)g_classes[index].members.size());
        if (MessageBoxA(g_iwin, msg, "地形剪贴板 · 删类",
                        MB_OKCANCEL | MB_ICONQUESTION | MB_TOPMOST) != IDOK)
            return;
        PushStageUndo();
        // 这个类导进过地形板的话，把存档里的实例和台账序列一起删掉（同志 2026-11-22 要求）
        const int tsId = g_classes[(size_t)index].tileSet;
        if (tsId > 0)
        {
            char q2[512];
            sprintf_s(q2, "这个类已经导入过地形板（id %d）。\n\n"
                      "删除类会把它在地形板里的那套实例、以及导入台账里的序列一起删掉。\n确认删除吗？", tsId);
            if (MessageBoxA(g_iwin, q2, "地形剪贴板 · 删除类",
                            MB_OKCANCEL | MB_ICONWARNING | MB_TOPMOST) != IDOK)
                return;
            const int purged = PurgeClassEverywhere(tsId);
            LogF("class delete: id=%d purged %d annotation(s)", tsId, purged);
            // 删完让地形集列表跟着刷新
            TileSetRefresh_Select(0);
            TileSetRefresh_Reload();
        }
        g_classes.erase(g_classes.begin() + index);
        if (g_selClass == index) g_selClass = -1;
        else if (g_selClass > index) --g_selClass;
        {
            std::set<int> fixed;
            for (int k : g_selClasses) { if (k < index) fixed.insert(k); else if (k > index) fixed.insert(k - 1); }
            g_selClasses.swap(fixed);
        }
        // 刚删掉的类如果正是预览在看的，预览跟到剩下的选中类（一个都没选就回提示文字）
        if (!g_selClasses.count(g_selClass))
            g_selClass = g_selClasses.empty() ? -1 : *g_selClasses.begin();
        SaveStage();
        LogF("stage: class %d deleted", index);
        RefreshClassList();
        RefreshGrid();
    }

    void AddSelectionToClass()
    {
        if (g_selClass < 0 || (size_t)g_selClass >= g_classes.size())
        {
            MessageBoxA(g_iwin, "先在下面的类列表里点一个类。", "地形剪贴板 · 加入类",
                        MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            return;
        }
        if (g_sel.empty())
        {
            MessageBoxA(g_iwin, "先在方阵里选块。", "地形剪贴板 · 加入类",
                        MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            return;
        }
        auto& c = g_classes[g_selClass];
        const auto& slots = TerrainClip::Slots();
        // 跨剧场提醒（不阻止）：这个类里已经有别的剧场的地形块时先问一句
        {
            std::string foreign;
            for (size_t idx : g_sel)
            {
                if (idx >= slots.size()) continue;
                if (c.theater != 0 && slots[idx].theater != c.theater
                    && foreign.find(slots[idx].theaterName) == std::string::npos)
                {
                    if (!foreign.empty()) foreign += "、";
                    foreign += slots[idx].theaterName;
                }
            }
            if (!foreign.empty())
            {
                char q[512];
                sprintf_s(q, "这个类是 %s 的，但你选了 %s 的块。\n\n"
                          "混在一起导入时，那些地形在对方剧场里可能不存在或长得不一样。\n"
                          "仍然加进去吗？",
                          TheaterNameOf((char)c.theater), foreign.c_str());
                if (MessageBoxA(g_iwin, q, "地形剪贴板 · 跨剧场", MB_YESNO | MB_ICONWARNING | MB_TOPMOST) != IDYES)
                {
                    Log("stage: add-to-class cancelled at cross-theater prompt");
                    return;
                }
                LogF("stage: adding foreign blocks (%s) into class %d", foreign.c_str(), g_selClass);
            }
        }
        PushStageUndo();
        int added = 0;
        for (size_t idx : g_sel)
        {
            if (idx >= slots.size()) continue;
            if (c.theater == 0) c.theater = slots[idx].theater;
            const std::string f = FileNameOf(slots[idx].filePath);
            if (std::find(c.members.begin(), c.members.end(), f) != c.members.end()) continue;
            c.members.push_back(f);
            ++added;
        }
        SaveStage();
        LogF("stage: added %d block(s) into class %d（最新点击的那个）", added, g_selClass);
        // 注意：故意不清 g_sel —— 清掉的话第二次点「加入类」会像“只执行一次”
        if (added == 0)
            MessageBoxA(g_iwin, "这些块本来就在这个类里，或者剧场不匹配。", "地形剪贴板 · 加入类",
                        MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        RefreshClassList();
    }

    void RemoveSelectionFromClass()
    {
        if (g_selClass < 0 || (size_t)g_selClass >= g_classes.size()) return;
        auto& c = g_classes[g_selClass];
        const auto& slots = TerrainClip::Slots();
        PushStageUndo();
        int removed = 0;
        for (size_t idx : g_sel)
        {
            if (idx >= slots.size()) continue;
            const std::string f = FileNameOf(slots[idx].filePath);
            for (auto it = c.members.begin(); it != c.members.end(); ++it)
                if (*it == f) { c.members.erase(it); ++removed; break; }
        }
        SaveStage();
        LogF("stage: removed %d block(s) from class %d", removed, g_selClass);
        RefreshClassList();
    }

    void DragReset()
    {
        g_dragFrom = 0;
        g_dragFromClass = -1;
        g_dragFiles.clear();
        g_dropRow = -1;
    }

    // 开始拖：source 1 = 从方阵拖（拖当前选中的那批），2 = 从类预览拖（拖鼠标下那一块）
    bool DragBegin(int source, POINT clientPt)
    {
        DragReset();
        const auto& slots = TerrainClip::Slots();
        if (source == 1)
        {
            if (g_sel.empty()) return false;
            for (size_t idx : g_sel)
                if (idx < slots.size()) g_dragFiles.push_back(FileNameOf(slots[idx].filePath));
            g_dragFrom = 1;
        }
        else
        {
            if (!g_preview) return false;
            if (g_selClass < 0 || (size_t)g_selClass >= g_classes.size()) return false;
            const auto& c = g_classes[g_selClass];
            RECT client{};
            GetClientRect(g_preview, &client);
            const int col = (clientPt.x + g_prevScroll - CELL_PAD) / CELL_W;
            const int row = (clientPt.y - CELL_PAD) / CELL_H;
            if (col < 0 || row < 0 || row > 0) return false;
            const size_t i = (size_t)col;
            if (i >= c.members.size()) return false;
            g_dragFiles.push_back(c.members[i]);
            g_dragFromClass = g_selClass;
            g_dragFrom = 2;
        }
        return !g_dragFiles.empty();
    }

    void DragUpdate(HWND src, POINT clientPt)
    {
        g_dragPos = clientPt;
        g_dropRow = -1;
        if (g_clsList)
        {
            POINT screen = clientPt;
            ClientToScreen(src, &screen);
            if (WindowFromPoint(screen) == g_clsList)
            {
                POINT inList = screen;
                ScreenToClient(g_clsList, &inList);
                g_dropRow = ClassRowAt(inList);
            }
            InvalidateRect(g_clsList, nullptr, TRUE);
        }
    }

    int AddFilesToClass(int row, const std::vector<std::string>& files)
    {
        if (row < 0 || (size_t)row >= g_classes.size()) return 0;
        const auto& slots = TerrainClip::Slots();
        auto& dst = g_classes[row];
        int added = 0;
        for (const auto& f : files)
        {
            const int idx = SlotIndexByFile(f);
            if (idx < 0) continue;
            if (dst.theater == 0 || dst.members.empty()) dst.theater = slots[(size_t)idx].theater;
            // 跨剧场不再拦（同志 2026-11-22 要求放开），只在外面提示一次
            if (std::find(dst.members.begin(), dst.members.end(), f) != dst.members.end()) continue;
            dst.members.push_back(f);
            ++added;
        }
        return added;
    }

    int RemoveFilesFromClass(int row, const std::vector<std::string>& files)
    {
        if (row < 0 || (size_t)row >= g_classes.size()) return 0;
        auto& c = g_classes[row];
        int removed = 0;
        for (const auto& f : files)
            for (auto it = c.members.begin(); it != c.members.end(); ++it)
                if (*it == f) { c.members.erase(it); ++removed; break; }
        return removed;
    }

    // 松手：落到某个类行 → 加进那个类；从预览拖出来又丢回方阵/预览 → 从源类剔除
    void DragDrop(HWND src, POINT clientPt)
    {
        if (g_dragFrom == 0) return;
        POINT screen = clientPt;
        ClientToScreen(src, &screen);
        const HWND target = WindowFromPoint(screen);

        int row = -1;
        if (target == g_clsList)
        {
            POINT inList = screen;
            ScreenToClient(g_clsList, &inList);
            row = ClassRowAt(inList);
        }

        const int from = g_dragFrom;
        const int fromClass = g_dragFromClass;
        const std::vector<std::string> files = g_dragFiles;
        DragReset();

        if (row >= 0 && (size_t)row < g_classes.size())
        {
            PushStageUndo();
            const int added = AddFilesToClass(row, files);
            int movedOut = 0;
            if (from == 2 && fromClass >= 0 && fromClass != row)
                movedOut = RemoveFilesFromClass(fromClass, files);
            SaveStage();
            LogF("drag: %d file(s) -> class %d (added %d, moved out %d)",
                 (int)files.size(), row, added, movedOut);
            g_selClass = row;
            g_selClasses.clear();
            g_selClasses.insert(row);
        }
        else if (from == 2 && fromClass >= 0 && (target == g_grid || target == g_preview))
        {
            PushStageUndo();
            const int removed = RemoveFilesFromClass(fromClass, files);
            SaveStage();
            LogF("drag: removed %d file(s) from class %d (dropped back)", removed, fromClass);
        }
        else
        {
            Log("drag: dropped nowhere, nothing changed");
        }
        RefreshClassList();
    }

    // 「删除」：把选中的块从剪贴板里删掉（.tcb 进 TerrainClip\trash\，和槽位窗口的「删除所选」同一条路径）。
    // 以前这里是「视图隐藏」，但分类阶段已经有撤回/重做，隐藏没意义了（同志 2026-11-21 要求改成删除）。
    void DeleteSelection()
    {
        if (g_sel.empty())
        {
            MessageBoxA(g_iwin, "先在方阵里选出要删除的块。", "地形剪贴板 · 删除",
                        MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            return;
        }
        std::vector<size_t> picked(g_sel.begin(), g_sel.end());
        std::sort(picked.begin(), picked.end());
        int ok = 0, failed = 0;
        for (auto it = picked.rbegin(); it != picked.rend(); ++it)   // 从后往前删，下标不会乱
        {
            if (DeleteSlot(*it)) ++ok; else ++failed;
        }
        // 删掉的块如果还在某些类里，顺手从类里剔掉，免得类里挂着不存在的成员
        for (auto& c : g_classes)
        {
            for (auto it = c.members.begin(); it != c.members.end();)
            {
                if (SlotIndexByFile(*it) < 0) it = c.members.erase(it); else ++it;
            }
        }
        SaveStage();
        g_sel.clear();
        LogF("importwin: deleted %d block(s), %d failed", ok, failed);
        RefreshGrid();
        RefreshClassList();
        char msg[256];
        sprintf_s(msg, "已删除 %d 个地形块（文件移进 TerrainClip\\trash\\）。", ok);
        MessageBoxA(g_iwin, msg, "地形剪贴板 · 删除",
                    (failed ? MB_OK | MB_ICONWARNING : MB_OK | MB_ICONINFORMATION) | MB_TOPMOST);
    }

    void DoImportAll()
    {
        if (!g_allowAllImport)
        {
            std::string foreign;
            for (const auto& c : g_classes)
            {
                const int dests = c.dests ? c.dests : TheaterBit(c.theater);
                for (int k = 0; k < 6; ++k)
                {
                    if (!(dests & (1 << k))) continue;
                    if ((int)(unsigned char)kDestTheaters[k] == c.theater) continue;
                    if (foreign.find(kDestNames[k]) != std::string::npos) continue;
                    if (!foreign.empty()) foreign += "、";
                    foreign += kDestNames[k];
                }
            }
            if (!foreign.empty())
            {
                char msg[768];
                sprintf_s(msg,
                          "有类要写进别的剧场：%s\n\n"
                          "跨剧场地形块直接搬过去，有些地形在那个剧场里可能不存在或者长得不一样，\n"
                          "贴到地图上会显得怪。仍然导入吗？\n\n"
                          "「允许全部」= 本次运行（编辑器关掉为止）不再提醒跨剧场。",
                          foreign.c_str());
                const int choice = TcAskThree("地形剪贴板 · 跨剧场导入", msg,
                                              "允许这一次", "允许全部", "取消");
                if (choice == 2)
                {
                    g_allowAllImport = true;
                    Log("cross-theater: allow-all (import) set for this session");
                }
                if (choice == 0)
                {
                    Log("import-all: cancelled by cross-theater prompt");
                    return;
                }
            }
        }
        if (g_classes.empty())
        {
            MessageBoxA(g_iwin, "还没有分好的类。先选块 → 合类 → 起名，最后再按「导入」。",
                        "地形剪贴板 · 导入", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            return;
        }
        std::set<int> picked = g_selClasses;
        if (picked.empty() && g_selClass >= 0) picked.insert(g_selClass);
        if (picked.empty())
        {
            MessageBoxA(g_iwin, "先在下面把要导入的类点成蓝色（可多选），再按导入。",
                        "地形剪贴板 · 导入", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            return;
        }
        // 导入前先把类里“文件已经不在了”的死成员清掉：
        // 否则类会被判“不完整” → 旧内容保留 + 现有成员又被追加一遍 → 重复导入（2026-12-14 实测）
        {
            const int pruned = PruneMissingMembers(&picked);
            if (pruned > 0) LogF("import-all: pruned %d missing member(s) before import", pruned);
        }
        // 检测到对已有的类有删改（块数变了，或者被清空成 0）→ 多弹一个确认
        {
            const std::string diff = DescribeClassOverwrite(picked);
            if (!diff.empty())
            {
                std::string msg = "下面这些类和存档里现有的内容不一样，导入会覆盖它们：\n\n";
                msg += diff;
                msg += "\n继续吗？（覆盖后旧的那份就没了）";
                if (MessageBoxA(g_iwin, msg.c_str(), "地形剪贴板 · 覆盖确认",
                                MB_OKCANCEL | MB_ICONWARNING | MB_TOPMOST) != IDOK)
                {
                    Log("import-all: cancelled at overwrite confirmation");
                    return;
                }
            }
        }
        ImportAllOutcome out;
        const bool importOk = ImportAllClasses(out, &picked);
        // 先把地形集列表刷一遍，再弹结果：不然弹完“导入成功”列表还是旧的，很假（同志要求）
        {
            // 先把下拉选中到刚导入的类，再刷新（刷新里会选中并重画）
            int wantId = 0;
            for (int ci : picked)
                if (ci >= 0 && (size_t)ci < g_classes.size() && g_classes[(size_t)ci].tileSet > 0)
                { wantId = g_classes[(size_t)ci].tileSet; break; }
            if (wantId > 0) TileSetRefresh_Select(wantId);
            const int comboNow = TileSetRefresh_Reload();
            LogF("import-all: list refreshed after import -> %d custom item(s), want select %d", comboNow, wantId);
            if (comboNow < 0)
                MessageBoxA(g_iwin, "导入写完了，但地形集列表没刷新成功（地形集浏览器没打开？）。\n点「刷新列表」再试一次。",
                            "地形剪贴板 · 导入", MB_OK | MB_ICONWARNING | MB_TOPMOST);
        }
        const bool wroteAny = out.blocks > 0;
        const bool allClean = importOk && out.failed == 0;
        if (allClean)
        {
            char msg[640];
            sprintf_s(msg,
                      "已按类导入：\n"
                      "  类 = %d，块 = %d，格子 = %d\n"
                      "  清掉的老无名块 = %d\n\n"
                      "类名就是地形集浏览器里显示的名字（没填就是 No Name）。\n"
                      "几何记在 TerrainClip\\import_<剧场>.ini 的 [Blocks] 里。",
                      out.classes, out.blocks, out.cells, out.purged);
            MessageBoxA(g_iwin, msg, "地形剪贴板 · 导入成功", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        }
        else if (wroteAny)
        {
            // 2026-12-13：原来只要写进去过一块就按“成功”弹，跳过的块被藏在成功文案里，
            // 看起来就是“失败了还说成功”。现在拆成三态：全部成功 / 部分导入 / 失败。
            char msg[768];
            sprintf_s(msg,
                      "只导进去了一部分（有块被跳过）：\n"
                      "  写入：类 = %d，块 = %d，格子 = %d\n"
                      "  跳过/失败：块 = %d\n\n"
                      "跳过的块没写进地形集（常见原因：块已被删、没有地形格子、存档里没空位）。\n"
                      "原因逐条记在 Fa2sp.log 的 [TerrainClip] import-all 里。\n"
                      "处理完再按一次「导入」或「重建存档」。",
                      out.classes, out.blocks, out.cells, out.failed);
            MessageBoxA(g_iwin, msg, "地形剪贴板 · 部分导入（有块没进去）",
                        MB_OK | MB_ICONWARNING | MB_TOPMOST);
        }
        else
        {
            char msg[768];
            sprintf_s(msg,
                      "导入失败：一块都没写进去。\n\n"
                      "  涉及类 = %d，跳过/失败 块 = %d，清掉的老无名块 = %d\n\n"
                      "常见原因：成员块找不到、块没有地形格子、存档里没空位，或写文件失败。\n"
                      "细节见 Fa2sp.log 里的 [TerrainClip] import-all 行。",
                      out.classes, out.failed, out.purged);
            MessageBoxA(g_iwin, msg, "地形剪贴板 · 导入失败",
                        MB_OK | MB_ICONERROR | MB_TOPMOST);
        }
        RefreshClassList();
    }

    // 「重建存档」：分类是唯一真相 —— 把涉及剧场的 _archive.map 删掉，按当前类从零重写。
    // 这样「导入后改了类」也能一次性对齐（旧的 id 全作废，按类顺序从 100003 重新分）。
    void RebuildArchives()
    {
        if (g_classes.empty())
        {
            MessageBoxA(g_iwin, "还没有分好的类，没什么可重建的。", "地形剪贴板 · 重建存档",
                        MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            return;
        }

        std::set<int> theaters;
        for (const auto& c : g_classes)
            if (c.theater != 0) theaters.insert(c.theater);
        if (theaters.empty())
        {
            MessageBoxA(g_iwin, "这些类都还没绑定剧场（成员是空的？），先往类里加块。",
                        "地形剪贴板 · 重建存档", MB_OK | MB_ICONWARNING | MB_TOPMOST);
            return;
        }

        std::string list;
        for (int th : theaters)
        {
            if (!list.empty()) list += "、";
            list += TheaterNameOf((char)th);
        }

        char msg[640];
        sprintf_s(msg,
                  "重建会用当前的类**整个重写**下面这些地形集文件：\n\n  %s\n\n"
                  "· 里面原有的自定义块（含以前导进去的、以及手工加的都算）会被清掉\n"
                  "· TileSet id 按类的顺序从 100003 重新分配\n"
                  "· 原 presets_<剧场>.map 不动\n\n确定重建吗？",
                  list.c_str());
        if (MessageBoxA(g_iwin, msg, "地形剪贴板 · 重建存档",
                        MB_OKCANCEL | MB_ICONWARNING | MB_TOPMOST) != IDOK)
            return;

        PushStageUndo();
        for (int th : theaters)
        {
            const std::string arc = ArchiveMapPath(th);
            if (DeleteFileA(arc.c_str()))
                LogF("rebuild: deleted %s", arc.c_str());
            else
                LogF("rebuild: delete %s (err=%lu, 可能本来就没有)", arc.c_str(), GetLastError());
            const std::string ledger = ImportLedgerPath(th);
            DeleteFileA(ledger.c_str());
        }
        for (auto& c : g_classes) c.tileSet = 0;      // id 全部重分

        ImportAllOutcome out;
        const bool ok = ImportAllClasses(out);
        char done[640];
        sprintf_s(done,
                  ok ? "重建完成：\n  类 = %d，块 = %d，格子 = %d\n  清掉的老无名块 = %d，跳过 = %d\n\n"
                       "现在地形集里的内容 = 你左边的类，一一对应。"
                     : "重建没成功（块数 0 或写文件失败）。\n\n  类 = %d，块 = %d，跳过 = %d\n"
                       "细节见 Fa2sp.log 里的 [TerrainClip] import-all 行。",
                  out.classes, out.blocks, out.cells, out.purged, out.failed);
        MessageBoxA(g_iwin, done, "地形剪贴板 · 重建存档",
                    ok ? (MB_OK | MB_ICONINFORMATION | MB_TOPMOST) : (MB_OK | MB_ICONWARNING | MB_TOPMOST));
        RefreshClassList();
    }

    // ---------------- 子窗口过程（方阵 / 类列表 / 预览 / 命名窗） ----------------

    LRESULT CALLBACK ChildProc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        const LONG_PTR role = GetWindowLongPtrA(h, GWLP_USERDATA);

        if (role == ROLE_NAMEDLG)
        {
            NameDlgState* st = (NameDlgState*)GetPropA(h, "tc_namedlg_state");
            if (m == WM_COMMAND && st)
            {
                const int id = LOWORD(w);
                if (id == IDOK)
                {
                    char buf[256];
                    GetWindowTextA(GetDlgItem(h, 3001), buf, sizeof(buf)); st->cn = buf;
                    GetWindowTextA(GetDlgItem(h, 3002), buf, sizeof(buf)); st->en = buf;
                    st->ok = true;
                    DestroyWindow(h);
                    return 0;
                }
                if (id == IDCANCEL) { st->ok = false; DestroyWindow(h); return 0; }
            }
            if (m == WM_CLOSE) { if (st) st->ok = false; DestroyWindow(h); return 0; }
            if (m == WM_DESTROY) RemovePropA(h, "tc_namedlg_state");
            return DefWindowProcA(h, m, w, l);
        }

        if (m == WM_ERASEBKGND)
        {
            RECT rc{};
            GetClientRect(h, &rc);
            HBRUSH b = CreateSolidBrush(RGB(28, 28, 32));
            FillRect((HDC)w, &rc, b);
            DeleteObject(b);
            return 1;
        }

        if (m == WM_PAINT)
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            if (role == ROLE_GRID) PaintGrid(h, dc);
            else if (role == ROLE_CLASS) PaintClassList(h, dc);
            else if (role == ROLE_PREVIEW) PaintPreview(h, dc);
            EndPaint(h, &ps);
            return 0;
        }

        if (role == ROLE_GRID)
        {
            if (m == WM_MOUSEWHEEL)
            {
                const int delta = (short)HIWORD(w);
                g_gridScroll -= delta * CELL_H / WHEEL_DELTA;
                GridClampScroll(h);
                InvalidateRect(h, nullptr, TRUE);
                return 0;
            }
            if (m == WM_LBUTTONDOWN)
            {
                POINT pt{ (short)LOWORD(l), (short)HIWORD(l) };
                SetCapture(h);
                g_bandStart = pt;
                g_bandRect = { pt.x, pt.y, pt.x, pt.y };
                const int hit = GridHitTest(h, pt);
                // 按在「已经选中的块」上 = 可能要拖去某个类，不是框选
                if (hit >= 0 && g_sel.count(g_gridSlots[(size_t)hit]))
                    DragBegin(1, pt);
                else
                    g_banding = true;
                return 0;
            }
            if (m == WM_MOUSEMOVE && g_dragFrom == 1)
            {
                DragUpdate(h, POINT{ (short)LOWORD(l), (short)HIWORD(l) });
                return 0;
            }
            if (m == WM_MOUSEMOVE && g_banding)
            {
                POINT pt{ (short)LOWORD(l), (short)HIWORD(l) };
                g_bandRect.left = (std::min)(g_bandStart.x, pt.x);
                g_bandRect.top = (std::min)(g_bandStart.y, pt.y);
                g_bandRect.right = (std::max)(g_bandStart.x, pt.x);
                g_bandRect.bottom = (std::max)(g_bandStart.y, pt.y);
                InvalidateRect(h, nullptr, TRUE);
                return 0;
            }
            if (m == WM_LBUTTONUP)
            {
                ReleaseCapture();
                const POINT upPt{ (short)LOWORD(l), (short)HIWORD(l) };
                if (g_dragFrom == 1)
                {
                    g_banding = false;
                    // 只在原地按了一下（没挪动、指针还在方阵里）= 取消选中这一块，不是拖拽
                    const int ddx = upPt.x - g_bandStart.x;
                    const int ddy = upPt.y - g_bandStart.y;
                    POINT screen = upPt;
                    ClientToScreen(h, &screen);
                    if (WindowFromPoint(screen) == h && (ddx * ddx + ddy * ddy) < 25)
                    {
                        const int hit = GridHitTest(h, upPt);
                        if (hit >= 0)
                        {
                            const size_t idx = g_gridSlots[(size_t)hit];
                            g_sel.erase(idx);
                            LogF("importwin: click-deselect slot=%d -> selection=%d",
                                 (int)idx, (int)g_sel.size());
                        }
                        DragReset();
                    }
                    else
                    {
                        DragDrop(h, upPt);
                    }
                    InvalidateRect(h, nullptr, TRUE);
                    return 0;
                }
                g_banding = false;
                const bool isClick = (g_bandRect.right - g_bandRect.left < 5)
                                && (g_bandRect.bottom - g_bandRect.top < 5);
                RECT client{};
                GetClientRect(h, &client);
                const int cols = GridColumnCount(client);
                if (isClick)
                {
                    const int index = GridHitTest(h, g_bandStart);
                    if (index >= 0)
                    {
                        const size_t idx = g_gridSlots[(size_t)index];
                        if (g_sel.count(idx)) g_sel.erase(idx); else g_sel.insert(idx);
                    }
                }
                else
                {
                    for (size_t i = 0; i < g_gridSlots.size(); ++i)
                    {
                        RECT rc = GridCellRect((int)i, cols);
                        RECT is{};
                        if (IntersectRect(&is, &rc, &g_bandRect)) g_sel.insert(g_gridSlots[i]);
                    }
                }
                InvalidateRect(h, nullptr, TRUE);
                LogF("importwin: selection=%d (band=%d)", (int)g_sel.size(), isClick ? 0 : 1);
                return 0;
            }
            if (m == WM_RBUTTONUP)
            {
                POINT pt{ (short)LOWORD(l), (short)HIWORD(l) };
                const int index = GridHitTest(h, pt);
                if (index >= 0)
                {
                    const size_t idx = g_gridSlots[(size_t)index];
                    if (g_sel.count(idx)) g_sel.erase(idx); else g_sel.insert(idx);
                    InvalidateRect(h, nullptr, TRUE);
                    LogF("importwin: right-click toggle -> selection=%d", (int)g_sel.size());
                }
                return 0;
            }
            return DefWindowProcA(h, m, w, l);
        }

        if (role == ROLE_CLASS)
        {
            if (m == WM_MOUSEWHEEL)
            {
                const int delta = (short)HIWORD(w);
                g_classScroll -= delta * CLASS_ROW_H / WHEEL_DELTA;
                ClassScrollClamp(h);
                InvalidateRect(h, nullptr, TRUE);
                return 0;
            }
            if (m == WM_RBUTTONUP || m == WM_CONTEXTMENU)
            {
                POINT pt{ (short)LOWORD(l), (short)HIWORD(l) };
                if (m == WM_CONTEXTMENU) ScreenToClient(h, &pt);
                const int row = ClassRowAt(pt);
                if (row >= 0 && (size_t)row < g_classes.size())
                {
                    std::string cn = g_classes[(size_t)row].cn;
                    std::string en = g_classes[(size_t)row].en;
                    if (AskClassNameRc(cn, en))
                    {
                        g_classes[(size_t)row].cn = cn.empty() ? "No Name" : cn;
                        g_classes[(size_t)row].en = en.empty() ? g_classes[(size_t)row].cn : en;
                        SaveStage();
                        RefreshClassList();
                        if (g_preview) InvalidateRect(g_preview, nullptr, TRUE);
                        LogF("class %d renamed -> %s / %s", row,
                             g_classes[(size_t)row].cn.c_str(), g_classes[(size_t)row].en.c_str());
                        // 2026-12-14：已经导入过的类，改完名要把 archive 注解里的名字也改掉，
                        // 否则地形集浏览器里仍然显示旧名/No Name（同志今天报的就是这个现象）。
                        const int tsId = g_classes[(size_t)row].tileSet;
                        if (tsId > 0)
                        {
                            const int n = RewriteClassNamesInArchives(
                                tsId, g_classes[(size_t)row].cn, g_classes[(size_t)row].en);
                            LogF("class %d rename: rewrote %d archive file(s) for TileSet=%d", row, n, tsId);
                            if (n > 0)
                            {
                                TileSetRefresh_Select(tsId);
                                TileSetRefresh_Reload();
                            }
                        }
                    }
                }
                return 0;
            }
            if (m == WM_LBUTTONDOWN)
            {
                POINT pt{ (short)LOWORD(l), (short)HIWORD(l) };
                RECT client{};
                GetClientRect(h, &client);
                const int row = ClassRowAt(pt);
                if (row < 0) return 0;
                if (pt.x >= client.right - 24)
                {
                    DeleteClassAt(row);
                    return 0;
                }
                // 2026-12-15 修：以前不管选中/取消都 g_selClass=row，于是「多选→点掉其中一个」后，
                // 高亮的是剩下的类、右边预览却还停在被点掉的那个类上（同志报的“点了六神签名显示
                // 停车场切片”= 多选 5+6 后点掉 5：高亮 6 六神签名、预览还是 5 停车场切片）。
                // 规则：选中某个类=预览跟它走；取消后=预览跟着剩下的选中类走；全取消=回到提示文字。
                if (g_selClasses.count(row))
                {
                    g_selClasses.erase(row);
                    if (!g_selClasses.count(g_selClass))
                        g_selClass = g_selClasses.empty() ? -1 : *g_selClasses.begin();
                }
                else
                {
                    g_selClasses.insert(row);
                    g_selClass = row;
                }
                LogF("importwin: class %d %s (%d selected; active=%d)", row,
                     g_selClasses.count(row) ? "selected" : "unselected",
                     (int)g_selClasses.size(), g_selClass);
                RefreshClassList();
                g_prevScroll = 0;          // 换类就把横向滚动归零，否则可能滚到空白处看着像“没块”
                g_prevSel.clear();
                if (g_preview) InvalidateRect(g_preview, nullptr, TRUE);
                // 目标地形和“选了哪些类”是两件独立的事：选中/取消类时不动复选框
                return 0;
            }
            return DefWindowProcA(h, m, w, l);
        }

        if (role == ROLE_PREVIEW)
        {
            if (m == WM_MOUSEWHEEL)
            {
                const int delta = (short)HIWORD(w);
                g_prevScroll -= delta * CELL_W / WHEEL_DELTA;
                PrevScrollClamp(h);
                InvalidateRect(h, nullptr, TRUE);
                return 0;
            }
            if (m == WM_LBUTTONDOWN)
            {
                const POINT pt{ (short)LOWORD(l), (short)HIWORD(l) };
                // 点一下选中、再点一下取消（和方阵里的块一个手感）
                if (g_selClass >= 0 && (size_t)g_selClass < g_classes.size())
                {
                    const auto& mem = g_classes[(size_t)g_selClass].members;
                    const int col = (pt.x + g_prevScroll - CELL_PAD) / CELL_W;
                    const int row = (pt.y - CELL_PAD) / CELL_H;
                    if (col >= 0 && row == 0 && (size_t)col < mem.size())
                    {
                        if (g_prevSel.count(col)) g_prevSel.erase(col); else g_prevSel.insert(col);
                        LogF("prev: block %d %s (%d selected)", col,
                             g_prevSel.count(col) ? "selected" : "unselected", (int)g_prevSel.size());
                        InvalidateRect(h, nullptr, TRUE);
                        return 0;
                    }
                }
                if (DragBegin(2, pt)) SetCapture(h);
                return 0;
            }
            if (m == WM_MOUSEMOVE && g_dragFrom == 2)
            {
                DragUpdate(h, POINT{ (short)LOWORD(l), (short)HIWORD(l) });
                return 0;
            }
            if (m == WM_LBUTTONUP && g_dragFrom == 2)
            {
                ReleaseCapture();
                DragDrop(h, POINT{ (short)LOWORD(l), (short)HIWORD(l) });
                InvalidateRect(h, nullptr, TRUE);
                return 0;
            }
            return DefWindowProcA(h, m, w, l);
        }

        return DefWindowProcA(h, m, w, l);
    }

    // ---------------- 导入窗口本体 ----------------

    // 把当前类的目标地形勾选状态刷到那六个复选框上
    void SyncDestChecks()
    {
        if (!g_iwin) return;
        // 只有“所有已选中的类都带这一位”才显示勾上，否则空着（半选状态用空表示）
        int dests = 0;
        bool first = true;
        for (int ci : g_selClasses)
        {
            if (ci < 0 || (size_t)ci >= g_classes.size()) continue;
            int d = g_classes[(size_t)ci].dests;
            if (d == 0) d = TheaterBit(g_classes[(size_t)ci].theater);
            dests = first ? d : (dests & d);
            first = false;
        }
        for (int k = 0; k < 6; ++k)
            if (HWND hb = GetDlgItem(g_iwin, 2200 + k))
                SendMessageA(hb, BM_SETCHECK, (dests & (1 << k)) ? BST_CHECKED : BST_UNCHECKED, 0);
    }

    void LayoutImportWindow(HWND h)
    {
        RECT client{};
        GetClientRect(h, &client);
        const int W = client.right - client.left;
        const int H = client.bottom - client.top;
        const int bottomH = 240;      // 类列表 / 类预览这一条整体加高（预览里是单排滚动条）
        if (g_grid)
            SetWindowPos(g_grid, nullptr, 10, 44, W - 20, (std::max)(120, (int)(H - 44 - bottomH - 52)), SWP_NOZORDER);
        for (int k = 0; k < 6; ++k)
        {
            if (HWND hb = GetDlgItem(h, 2200 + k))
                SetWindowPos(hb, nullptr, 12 + k * 92, H - bottomH - 6 + 2, 90, 20, SWP_NOZORDER);
        }
        if (g_clsList)
            SetWindowPos(g_clsList, nullptr, 10, H - bottomH - 6 + 24, (W - 20) / 2 - 5, bottomH - 30, SWP_NOZORDER);
        {
            int bx = 15 + (W - 20) / 2;
            const int by = H - bottomH - 6 + 2;
            const int ids[5] = { 2300, 2301, 2302, 2303, 2304 };
            for (int k = 0; k < 5; ++k)
            {
                if (HWND hb = GetDlgItem(h, ids[k]))
                    SetWindowPos(hb, nullptr, bx + k * 60, by, 56, 22, SWP_NOZORDER);
            }
            // 「导入」单独贴在类视图上方右侧，和左边那排（视图操作）隔开一段
            if (HWND hb = GetDlgItem(h, 2005))
                SetWindowPos(hb, nullptr, bx + 5 * 60 + 28, by, 104, 22, SWP_NOZORDER);
        }
        if (g_preview)
            SetWindowPos(g_preview, nullptr, 15 + (W - 20) / 2, H - bottomH - 6 + 24, (W - 20) / 2 - 5, bottomH - 30, SWP_NOZORDER);
    }

    LRESULT CALLBACK ImportWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        if (m == WM_COMMAND)
        {
            const int id = LOWORD(w);
            if (id == 2001) { DeleteSelection(); return 0; }
            if (id == 2002) { CreateClassFromSelection(); return 0; }
            if (id == 2003) { if (StageUndo()) { RefreshGrid(); RefreshClassList(); } return 0; }
            if (id == 2004) { if (StageRedo()) { RefreshGrid(); RefreshClassList(); } return 0; }
            if (id == 2005) { DoImportAll(); return 0; }
            if (id == 2006) { AddSelectionToClass(); return 0; }
            if (id == 2007) { RemoveSelectionFromClass(); return 0; }
            if (id == 2008) { RebuildArchives(); return 0; }
            if (id >= 2200 && id <= 2205 && HIWORD(w) == BN_CLICKED)
            {
                if (g_selClasses.empty())
                {
                    MessageBoxA(g_iwin, "先把要导入的类点成蓝色（可多选），再勾目标地形。",
                                "地形剪贴板 · 目标地形", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
                    return 0;
                }
                const int bit = 1 << (id - 2200);
                for (int ci : g_selClasses)
                {
                    if (ci < 0 || (size_t)ci >= g_classes.size()) continue;
                    auto& c = g_classes[(size_t)ci];
                    if (c.dests == 0) c.dests = TheaterBit(c.theater);   // 先把它自己的剧场补上
                    c.dests ^= bit;
                    if (c.dests == 0) c.dests = TheaterBit(c.theater);   // 不允许一个都不选
                    LogF("class \"%s\": dests -> 0x%X", c.cn.c_str(), c.dests);
                }
                SaveStage();
                RefreshClassList();
                g_prevScroll = 0;          // 换类就把横向滚动归零，否则可能滚到空白处看着像“没块”
                g_prevSel.clear();
                if (g_preview) InvalidateRect(g_preview, nullptr, TRUE);
                // 目标地形和“选了哪些类”是两件独立的事：选中/取消类时不动复选框       // 只有点复选框时才回读，改的是这一批类
                return 0;
            }
            if (id >= 2300 && id <= 2304 && HIWORD(w) == BN_CLICKED)
            {
                if (id == 2300) PrevShift(-1);
                else if (id == 2301) PrevShift(+1);
                else if (id == 2302) PrevDeleteSelected();
                else if (id == 2303) PrevUndo();
                else PrevRedo();
                return 0;
            }
            if (id == 2009)
            {
                // 刷新“导入窗口 ↔ 地形剪贴板”：重新扫一遍 TerrainClip\\slots，把新拍的块加进来、
                // 把删掉的块从类里剔掉（不动地形集，也不动地图）
                const int before = (int)TerrainClip::Slots().size();
                // 注意：不能调 LoadSlotsFromDisk —— 它是“追加”，会把已有的块再加一遍
                int pruned = 0;
                for (auto& c : g_classes)
                {
                    for (auto it = c.members.begin(); it != c.members.end();)
                    {
                        if (SlotIndexByFile(*it) < 0) { it = c.members.erase(it); ++pruned; }
                        else ++it;
                    }
                }
                if (pruned > 0) SaveStage();
                g_sel.clear();
                g_prevSel.clear();
                RefreshGrid();
                RefreshClassList();
                if (g_preview) InvalidateRect(g_preview, nullptr, TRUE);
                char msg[360];
                sprintf_s(msg, "已刷新导入窗口：地形块 %d 个，%d 个类（清掉 %d 个已不存在的成员）\n\n地图和地形集都没动。",
                          (int)TerrainClip::Slots().size(), (int)g_classes.size(), pruned);
                LogF("importwin: refresh window vs clipboard: %d slot(s), pruned %d member(s)", before, pruned);
                MessageBoxA(g_iwin, msg, "地形剪贴板 · 刷新", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
                return 0;
            }
            if (id == 2104 && HIWORD(w) == BN_CLICKED)   // 已移除的旧控件，保留分支防止旧消息乱跑
            {
                g_showHidden = SendMessageA((HWND)l, BM_GETCHECK, 0, 0) == BST_CHECKED;
                RefreshGrid();
                return 0;
            }
            if (id == 2103 && HIWORD(w) == CBN_SELCHANGE)
            {
                g_filter = (int)SendMessageA(g_iCombo, CB_GETCURSEL, 0, 0);
                if (g_filter < 0) g_filter = 0;
                RefreshGrid();
                return 0;
            }
        }
        if (m == WM_CLOSE) { ShowWindow(h, SW_HIDE); return 0; }
        if (m == WM_SIZE) { LayoutImportWindow(h); return 0; }
        return DefWindowProcA(h, m, w, l);
    }

    void ShowImportWindow()
    {
        const HINSTANCE hi = (HINSTANCE)GetModuleHandleA(nullptr);
        if (!g_iwin)
        {
            // 不要 WS_EX_TOPMOST：这个窗口盖在最前面的时候，编辑器自己的模态对话框
            // （文件>新建 的向导、另存为 等）会开不出来（2026-11-21 模拟实验踩到）
            g_iwin = CreateWindowExA(WS_EX_TOOLWINDOW, kClass, "FA2 Terrain Import",
                                     WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME,
                                     120, 60, 1160, 880, nullptr, nullptr, hi, nullptr);
            if (!g_iwin) { Log("importwin: create failed"); return; }

            g_iCombo = CreateWindowExA(0, "COMBOBOX", nullptr,
                                       WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                       10, 11, 140, 220, g_iwin, (HMENU)2103, hi, nullptr);
            {
                const char* items[] = { "当前地图", "全部剧场",
                                        "TEMPERATE", "SNOW", "URBAN", "NEWURBAN", "LUNAR", "DESERT" };
                for (int k = 0; k < (int)(sizeof(items) / sizeof(items[0])); ++k)
                    SendMessageA(g_iCombo, CB_ADDSTRING, 0, (LPARAM)items[k]);
                SendMessageA(g_iCombo, CB_SETCURSEL, g_filter, 0);
            }
            struct BtnDef { const char* text; int x, w; int id; };
            const BtnDef btns[] = {
                { "删除",      274,  92, 2001 },
                { "合类",      372,  72, 2002 },
                { "撤回",      450,  68, 2003 },
                { "重做",      524,  68, 2004 },
                // 「导入」单独挪到右上角（同志要求）
                // 「导入」不在这行了：挪到类视图上方，和这些按钮分开（见 LayoutImportWindow）
                { "加入类",    680,  84, 2006 },
                { "从类剔除",  770,  96, 2007 },
                { "重建存档",  872, 104, 2008 },
                { "刷新列表",  984,  90, 2009 },
            };
            for (const auto& b : btns)
                CreateWindowExA(0, "BUTTON", b.text, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                b.x, 8, b.w, 28, g_iwin, (HMENU)(INT_PTR)b.id, hi, nullptr);

            // 「导入」单独建一个（位置由 LayoutImportWindow 放到类视图上方）
            CreateWindowExA(0, "BUTTON", "导入", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                            0, 8, 104, 22, g_iwin, (HMENU)2005, hi, nullptr);

            CreateWindowA("STATIC",
                          "方阵：左键框选 / 单击切换，右键逐个点选 → 「合类」起名（留空 = No Name）→ 「导入」一次性写盘\n"
                          "拖拽：把选中的块拖到下面的类行 = 加进那个类；把预览里的块拖到别的类 = 搬过去；拖回方阵 = 从类里踢出\n"
                          "下方：点类看预览；类右侧 x = 删类（会问一句）；撤回/重做管的就是分类这一步（等于回滚）\n"
                          "「导入」是增量加进去；「重建存档」= 按当前类整个重写（改完类用它对齐，id 从 100003 重排）",
                          WS_CHILD | WS_VISIBLE, 10, 40, 1120, 46, g_iwin, nullptr, hi, nullptr);

            g_grid = CreateWindowExA(WS_EX_CLIENTEDGE, kChildClass, nullptr,
                                     WS_CHILD | WS_VISIBLE, 10, 78, 1120, 520, g_iwin, (HMENU)2100, hi, nullptr);
            SetWindowLongPtrA(g_grid, GWLP_USERDATA, ROLE_GRID);

            // 「目标地形」：这个类要写进哪些剧场（可多选）。放在类列表上方一行。
            // 类预览窗的按钮：向左 / 向右 / 删除 / 撤回 / 重做（都是针对右边小窗里选中的块）
            {
                struct PDef { const char* text; int id; };
                const PDef pdefs[] = { { "←", 2300 }, { "→", 2301 }, { "删除", 2302 },
                                       { "撤回", 2303 }, { "重做", 2304 } };
                for (const auto& p : pdefs)
                    CreateWindowExA(0, "BUTTON", p.text, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                    0, 0, 56, 22, g_iwin, (HMENU)(INT_PTR)p.id, hi, nullptr);
            }

            for (int k = 0; k < 6; ++k)
            {
                CreateWindowExA(0, "BUTTON", kDestNames[k], WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                lround(k * 92) + 0, 0, 90, 20, g_iwin,
                                (HMENU)(INT_PTR)(2200 + k), hi, nullptr);
            }

            g_clsList = CreateWindowExA(WS_EX_CLIENTEDGE, kChildClass, nullptr,
                                        WS_CHILD | WS_VISIBLE, 10, 660, 550, 150, g_iwin, (HMENU)2101, hi, nullptr);
            SetWindowLongPtrA(g_clsList, GWLP_USERDATA, ROLE_CLASS);

            g_preview = CreateWindowExA(WS_EX_CLIENTEDGE, kChildClass, nullptr,
                                        WS_CHILD | WS_VISIBLE, 570, 660, 550, 150, g_iwin, (HMENU)2102, hi, nullptr);
            SetWindowLongPtrA(g_preview, GWLP_USERDATA, ROLE_PREVIEW);
        }

        LoadStage();
        // 2026-12-15：每次打开导入窗都从“没选类”开始（以前保留上次的类选择，打开后点一个类
        // 会变成加选，用户以为在单选、预览却是另一回事）。预览的撤回/滚动也一并归零。
        g_selClass = -1;
        g_selClasses.clear();
        g_prevSel.clear();
        g_prevUndo.clear();
        g_prevRedo.clear();
        g_prevScroll = 0;
        g_classScroll = 0;
        RefreshGrid();
        RefreshClassList();
        ShowWindow(g_iwin, SW_SHOWNOACTIVATE);
        SetWindowPos(g_iwin, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        PostMessageA(g_iwin, WM_SIZE, 0, 0);
        Log("importwin: shown");
    }
