    // =====================================================================
    //  通用三按钮提示框：允许 / 允许全部 / 取消
    //  MessageBox 只有标准按钮组，凑不出「允许全部」，所以自己画一个。
    //  返回值：1 = 第一个按钮（允许），2 = 第二个（允许全部），0 = 取消/关闭
    // =====================================================================
    namespace
    {
        struct TcPromptState
        {
            int result = 0;
            bool done = false;
            const char* text = nullptr;
        };

        LRESULT CALLBACK TcPromptProc(HWND h, UINT m, WPARAM w, LPARAM l)
        {
            TcPromptState* st = (TcPromptState*)GetPropA(h, "tc_prompt");
            switch (m)
            {
            case WM_ERASEBKGND:
            {
                RECT rc{};
                GetClientRect(h, &rc);
                HBRUSH b = CreateSolidBrush(RGB(40, 40, 46));
                FillRect((HDC)w, &rc, b);
                DeleteObject(b);
                return 1;
            }
            case WM_PAINT:
            {
                PAINTSTRUCT ps{};
                HDC dc = BeginPaint(h, &ps);
                RECT rc{};
                GetClientRect(h, &rc);
                rc.left += 16;
                rc.top += 14;
                rc.right -= 16;
                rc.bottom -= 56;
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(232, 232, 238));
                DrawTextA(dc, st && st->text ? st->text : "", -1, &rc,
                          DT_LEFT | DT_TOP | DT_WORDBREAK);
                EndPaint(h, &ps);
                return 0;
            }
            case WM_COMMAND:
            {
                if (!st) return 0;
                const int id = LOWORD(w);
                if (id == 1 || id == 2) { st->result = id; st->done = true; return 0; }
                if (id == 3 || id == IDCANCEL) { st->result = 0; st->done = true; return 0; }
                return 0;
            }
            case WM_CLOSE:
                if (st) { st->result = 0; st->done = true; }
                return 0;
            }
            return DefWindowProcA(h, m, w, l);
        }

        int TcAskThree(const char* title, const char* text,
                       const char* b1, const char* b2, const char* b3)
        {
            static bool s_registered = false;
            const char* kClass = "FA2TcPromptWnd";
            HINSTANCE hi = (HINSTANCE)GetModuleHandleA(nullptr);
            if (!s_registered)
            {
                WNDCLASSA wc{};
                wc.lpfnWndProc = TcPromptProc;
                wc.hInstance = hi;
                wc.lpszClassName = kClass;
                wc.hCursor = LoadCursorA(nullptr, (LPCSTR)IDC_ARROW);
                wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
                RegisterClassA(&wc);
                s_registered = true;
            }

            // 字体按字数粗估窗口大小（变量名躲开 windows 头里的宏）
            int nLines = 1, nPos = 0, nWidest = 0;
            for (const char* pp = text; pp && *pp; ++pp)
            {
                if (*pp == '\n') { nLines++; if (nPos > nWidest) nWidest = nPos; nPos = 0; }
                else ++nPos;
            }
            if (nPos > nWidest) nWidest = nPos;
            int w = (std::min)(760, (std::max)(440, nWidest * 8 + 40));
            int h = (std::min)(520, (std::max)(190, nLines * 22 + 120));

            TcPromptState st;
            st.text = text;

            RECT owner{};
            if (g_win) GetWindowRect(g_win, &owner);
            else { owner.left = 200; owner.top = 200; }
            const int x = owner.left + 40;
            const int y = owner.top + 60;

            // 窗口尺寸要按“客户区 + 标题栏/边框”算，否则按钮会被压在客户区外面（同志说看不见）
            const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
            RECT want{ 0, 0, w, h };
            AdjustWindowRectEx(&want, style, FALSE, WS_EX_DLGMODALFRAME | WS_EX_TOPMOST);
            const int winW = want.right - want.left;
            const int winH = want.bottom - want.top;

            HWND dlg = CreateWindowExA(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, kClass, title,
                                       style, x, y, winW, winH, g_win, nullptr, hi, nullptr);
            if (!dlg) return 0;
            SetPropA(dlg, "tc_prompt", &st);

            RECT cr{};
            GetClientRect(dlg, &cr);
            const int btnY = (std::max)(100, (int)cr.bottom - 42);
            const int inner = (int)cr.right - 32;
            const int bw = (std::max)(70, (inner - 16) / 3);
            const struct { const char* t; int id; } bs[3] = {
                { b1, 1 }, { b2, 2 }, { b3, 3 }
            };
            for (int k = 0; k < 3; ++k)
                CreateWindowExA(0, "BUTTON", bs[k].t, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                16 + k * (bw + 8), btnY, bw, 30, dlg,
                                (HMENU)(INT_PTR)bs[k].id, hi, nullptr);

            if (g_win) EnableWindow(g_win, FALSE);
            ShowWindow(dlg, SW_SHOW);
            SetFocus(dlg);

            MSG msg;
            while (!st.done && GetMessageA(&msg, nullptr, 0, 0) > 0)
            {
                if (!IsDialogMessageA(dlg, &msg))
                {
                    TranslateMessage(&msg);
                    DispatchMessageA(&msg);
                }
            }
            if (g_win) EnableWindow(g_win, TRUE);
            DestroyWindow(dlg);
            RemovePropA(dlg, "tc_prompt");
            return st.result;
        }
    }

    // =====================================================================
    //  简易进度条（导入时用）：自己的小窗口 + 自绘进度 + 文字
    //  调用方负责 Begin/Set/End，Set 里会 Pump 消息所以窗口不会假死。
    // =====================================================================
    namespace
    {
        HWND  g_progWnd = nullptr;
        int   g_progStep = 0, g_progTotal = 1;
        char  g_progText[512] = { 0 };

        LRESULT CALLBACK TcProgressProc(HWND h, UINT m, WPARAM w, LPARAM l)
        {
            if (m == WM_ERASEBKGND)
            {
                RECT rc{}; GetClientRect(h, &rc);
                HBRUSH b = CreateSolidBrush(RGB(40, 40, 46));
                FillRect((HDC)w, &rc, b); DeleteObject(b);
                return 1;
            }
            if (m == WM_PAINT)
            {
                PAINTSTRUCT ps{};
                HDC dc = BeginPaint(h, &ps);
                RECT rc{}; GetClientRect(h, &rc);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(232, 232, 238));
                RECT tr{ 14, 10, rc.right - 14, 34 };
                DrawTextA(dc, g_progText, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                // 进度槽
                RECT bar{ 14, 40, rc.right - 14, 62 };
                HBRUSH bg = CreateSolidBrush(RGB(64, 64, 72));
                FillRect(dc, &bar, bg); DeleteObject(bg);
                const int total = g_progTotal > 0 ? g_progTotal : 1;
                int fill = (bar.right - bar.left) * g_progStep / total;
                if (fill < 0) fill = 0;
                if (fill > bar.right - bar.left) fill = bar.right - bar.left;
                RECT fg{ bar.left, bar.top, bar.left + fill, bar.bottom };
                HBRUSH fb = CreateSolidBrush(RGB(90, 160, 220));
                FillRect(dc, &fg, fb); DeleteObject(fb);
                FrameRect(dc, &bar, (HBRUSH)GetStockObject(GRAY_BRUSH));
                EndPaint(h, &ps);
                return 0;
            }
            return DefWindowProcA(h, m, w, l);
        }

        void TcProgressBegin(const char* title, int total)
        {
            static bool registered = false;
            const char* kClass = "FA2TcProgressWnd";
            HINSTANCE hi = (HINSTANCE)GetModuleHandleA(nullptr);
            if (!registered)
            {
                WNDCLASSA wc{};
                wc.lpfnWndProc = TcProgressProc;
                wc.hInstance = hi;
                wc.lpszClassName = kClass;
                wc.hCursor = LoadCursorA(nullptr, (LPCSTR)IDC_ARROW);
                RegisterClassA(&wc);
                registered = true;
            }
            g_progStep = 0;
            g_progTotal = total > 0 ? total : 1;
            sprintf_s(g_progText, "preparing...");
            if (g_progWnd) return;
            RECT owner{};
            if (g_win) GetWindowRect(g_win, &owner);
            else { owner.left = 200; owner.top = 200; }
            g_progWnd = CreateWindowExA(WS_EX_TOPMOST, kClass, title,
                                        WS_POPUP | WS_BORDER, owner.left + 120, owner.top + 120,
                                        440, 78, nullptr, nullptr, hi, nullptr);
            if (g_progWnd) { ShowWindow(g_progWnd, SW_SHOWNOACTIVATE); UpdateWindow(g_progWnd); }
        }

        void TcProgressSet(int step, const char* text)
        {
            g_progStep = step;
            if (text) sprintf_s(g_progText, "%s", text);
            if (!g_progWnd) return;
            InvalidateRect(g_progWnd, nullptr, TRUE);
            UpdateWindow(g_progWnd);
            MSG msg;
            while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        }

        void TcProgressEnd()
        {
            if (g_progWnd) { DestroyWindow(g_progWnd); g_progWnd = nullptr; }
        }
    }
