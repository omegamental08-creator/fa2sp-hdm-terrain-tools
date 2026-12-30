#include "GlobalEditor.h"
#include "EditorTrace.h"
#include "MultiSelection.h"
#include <sstream>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>
#include <map>
#include <set>
#include <optional>
#include <random>
#include <windowsx.h>
#include <commdlg.h>
#include <string>
#include <CMapData.h>
#include <CFinalSunApp.h>
#include <fstream>
#include <filesystem>
#include <CINI.h>

#include "../FA2sp.h"
#include "../Logger.h"
#include "../Ext/CMapData/Body.h"
#include "../Ext/CFinalSunDlg/Body.h"

namespace
{
    constexpr wchar_t WindowClass[] = L"FA2sp.GlobalEditor";
    HWND window = nullptr;
    BITMAPINFO bitmap{};
    std::vector<BYTE> pixels;
    double zoom = 1.0;
    double panX = 0.0;
    double panY = 0.0;
    POINT dragPoint{};
    POINT panStart{};
    HDC previewBuffer = nullptr;
    HBITMAP previewBitmap = nullptr;
    SIZE previewBufferSize{};

    void ReleasePreviewBuffer()
    {
        if (previewBuffer) DeleteDC(previewBuffer);
        if (previewBitmap) DeleteObject(previewBitmap);
        previewBuffer = nullptr;
        previewBitmap = nullptr;
        previewBufferSize = {};
    }

    bool rightPressed = false;
    bool rightDragging = false;
    enum Tool { Brush = 100, Line, Polyline, Spray, Eraser, Undo, Redo, Clear, Import };
    constexpr int TerrainGroup = 120;
    int terrainKey = -1;
    constexpr int PickColor = 121;
    constexpr int DefaultColor = 122;
    using V = CViewObjectsExt;

    bool IsRoad(int type)
    {
        return type == V::DirtRoad || type == V::CityDirtRoad || type == V::Highway;
    }

    bool IsShore(int type)
    {
        return type==V::Shore || type==V::PaveShore || type==V::SpecialPaveShore;
    }

    const ConnectedTileSet* GroupAt(int key)
    {
        const auto item = V::TreeView_ConnectedTileMap.find(key);
        if (item == V::TreeView_ConnectedTileMap.end() || item->second.Index < 0 ||
            item->second.Index >= int(V::ConnectedTileSets.size()))
            return nullptr;
        return &V::ConnectedTileSets[item->second.Index];
    }

    std::map<int, COLORREF> colors;
    std::string paletteFile;

    COLORREF PreviewColor(int key)
    {
        const auto it = colors.find(key);
        return it == colors.end() ? RGB(255, 206, 85) : it->second;
    }

    COLORREF DefaultInk(const ConnectedTileSet& group)
    {
        if (group.Type == V::Highway)
            return RGB(251, 118, 147);
        if (group.Type == V::CityDirtRoad)
            return RGB(143, 213, 255);
        if (group.Type == V::DirtRoad)
            return RGB(222, 160, 88);
        if (group.WaterCliff || IsShore(group.Type))
            return RGB(78, 223, 241);
        if (group.Type == V::IceCliff)
            return RGB(207, 231, 255);
        if (group.Type == V::CityCliff)
            return RGB(252, 145, 99);
        return RGB(255, 206, 85);
    }

    void ChangeInk(HWND hwnd, bool reset)
    {
        const auto* group = GroupAt(terrainKey);
        if (!group)
            return;
        static COLORREF custom[16]{};
        CHOOSECOLORW choice{};
        choice.lStructSize = sizeof(choice);
        choice.hwndOwner = hwnd;
        choice.rgbResult = PreviewColor(terrainKey);
        choice.lpCustColors = custom;
        choice.Flags = CC_FULLOPEN | CC_RGBINIT;
        if (!reset && !ChooseColorW(&choice))
            return;
        const char* section = group->SetName;
        const std::string value = std::to_string(choice.rgbResult);
        if (!WritePrivateProfileStringA("Colors", section, reset ? nullptr : value.c_str(), paletteFile.c_str()))
        {
            SetWindowTextW(hwnd,L"全局编辑器 [P14] - 预览配色无法保存");
            return;
        }
        for (auto& [key, color] : colors)
        {
            const auto* other = GroupAt(key);
            if (other && other->SetName == group->SetName)
                color = reset ? DefaultInk(*group) : choice.rgbResult;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        InvalidateRect(GetDlgItem(hwnd, PickColor), nullptr, TRUE);
    }
    unsigned strokeId = 0;
    unsigned sequence = 0;

    void PopulateGroups(HWND hwnd)
    {
        using V = CViewObjectsExt;
        char executable[MAX_PATH]{};
        GetModuleFileNameA(nullptr, executable, MAX_PATH);
        paletteFile = executable;
        paletteFile.resize(paletteFile.find_last_of("\\") + 1);
        paletteFile += "GlobalEditor.ini";
        colors.clear();
        HWND caption=CreateWindowW(L"STATIC",L"地形框",WS_CHILD|WS_VISIBLE|SS_CENTER|SS_CENTERIMAGE,
            730,7,52,25,hwnd,nullptr,nullptr,nullptr);
        SendMessageW(caption,WM_SETFONT,reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),TRUE);
        HWND list = CreateWindowW(L"COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | WS_VSCROLL |
            CBS_DROPDOWNLIST, 785, 7, 212, 400, hwnd, reinterpret_cast<HMENU>(TerrainGroup), nullptr, nullptr);
        SendMessageW(list, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
        const auto flat = SendMessageW(list, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"单格采样 / 试画"));
        SendMessageW(list, CB_SETITEMDATA, flat, -1);
        std::map<int, int> keys;
        for (const auto& [key, info] : V::TreeView_ConnectedTileMap)
            if (key >= 0 && key < 9000 && info.Index >= 0 && info.Index < int(V::ConnectedTileSets.size()))
                keys[key] = info.Index;
        std::set<int> listed;
        for (const auto& [key, index] : keys)
        {
            const auto& set = V::ConnectedTileSets[index];
            if (!set.Allowed || (!IsRoad(set.Type) && !IsShore(set.Type) && (set.Type < V::Cliff || set.Type > V::IceCliff)) || set.ConnectedTile.empty())
                continue;
            const char* name = set.Name;
            wchar_t label[256]{};
            MultiByteToWideChar(CP_ACP, 0, name, -1, label, 220);
            colors[key] = GetPrivateProfileIntA("Colors", set.SetName, DefaultInk(set), paletteFile.c_str()) & 0xFFFFFF;
            if(!listed.insert(index).second) continue;
            if(IsShore(set.Type)) wcscat_s(label,L" · 海区");
            else if(IsRoad(set.Type)) wcscat_s(label,L" · 道路");
            else wcscat_s(label,set.WaterCliff?L" · 水边":L" · 陆地");
            const auto id = SendMessageW(list, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
            if (id >= 0)
                SendMessageW(list, CB_SETITEMDATA, id, key);
        }
        int row = 0;
        const int count = int(SendMessageW(list, CB_GETCOUNT, 0, 0));
        for (int i = 1; i < count; ++i)
            if (int(SendMessageW(list, CB_GETITEMDATA, i, 0)) == terrainKey)
                row = i;
        if (row == 0)
            terrainKey = -1;
        SendMessageW(list, CB_SETCURSEL, row, 0);
        CreateWindowW(L"BUTTON", L"颜色", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
            1001, 7, 68, 26, hwnd, reinterpret_cast<HMENU>(PickColor), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"恢复默认色", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            1074, 7, 92, 26, hwnd, reinterpret_cast<HMENU>(DefaultColor), nullptr, nullptr);
        Logger::Raw("[GlobalEditor] Connected terrain selector populated.\n");
    }

    struct Mark
    {
        int tool;
        int tile;
        int group;
        unsigned stroke;
        unsigned order;
    };
    using Cell = std::pair<int, int>;
    struct InkPoint
    {
        double x, y; // unrounded coordinates on the preview bitmap
        Cell cell;
    };
    constexpr int ReverseMode = 126;
    constexpr int Pull = 127;
    struct RopePoint { double x, y; bool pinned = false; };
    struct Rope
    {
        std::vector<RopePoint> points;
        bool closed = false;
    };
    struct PullGesture
    {
        unsigned id;
        Mark mark;
        Rope rope;
        size_t grabbed;
        RopePoint anchor;
        bool rigid;
        bool moved = false;
        std::optional<std::pair<Cell,Cell>> ramp;
        std::vector<unsigned> originals;
    };
    std::optional<PullGesture> pulling;
    struct Port
    {
        Cell point;
        int direction;
        std::optional<RopePoint> snap;
    };
    struct SourcePiece
    {
        int key;
        int tile;
        Port a, b;
        std::vector<int> cells;
    };
    bool reverseMode = false;
    std::vector<SourcePiece> originals;
    std::map<int, unsigned> pieceAt;

    constexpr int PaintMode=161, RiseEdit=162, LoadArea=163, RiseLabel=164;
    int paintMode=0;
    bool colorless=false;
    constexpr int NoColor=165;
    using Mask=std::set<Cell>;
    constexpr int cardinal[][2]={{1,0},{-1,0},{0,1},{0,-1}};
    Mask Enclose(const Mask& wall)
    {
        if (wall.size()<4) return {};
        int l=INT_MAX,r=0,t=INT_MAX,b=0;
        for(auto [x,y]:wall){
            l=std::min(l,x-1);r=std::max(r,x+1);
            t=std::min(t,y-1);b=std::max(b,y+1);
        }
        const int w=r-l+1;
        std::vector<unsigned char> state(w*(b-t+1));
        auto at=[&](int x,int y)->auto& {return state[(y-t)*w+x-l];};
        for(auto [x,y]:wall) at(x,y)=1;
        std::vector<Cell> queue{{l,t}};
        at(l,t)=2;
        for(size_t i=0;i<queue.size();++i){
            auto [x,y]=queue[i];
            for(auto [dx,dy]:cardinal){
                int a=x+dx,c=y+dy;
                if(a>=l && a<=r && c>=t && c<=b && !at(a,c)){
                    at(a,c)=2; queue.emplace_back(a,c);
                }
            }
        }
        Mask result;
        for(int x=l+1;x<r;++x)
            for(int y=t+1;y<b;++y)
                if(at(x,y)!=2) result.emplace(x,y);
        if(result.size()==wall.size()) return {};
        return result;
    }

    bool forceShoulders=true;
    constexpr int ForceShoulders=173;
    constexpr int MouthTool=170, RepairTool=171, RangeButton=172;
    struct MouthIntent {int axis=0,sign=1,depth=4,flex=3,choice=0;};
    std::optional<Cell> mouthStart;
    Cell mouthEnd{},cursorCell{};
    bool aiming=false;
    int reach=4,variantNo=0,repairSize=5;
    struct Draft : std::map<Cell, Mark>
    {
        std::map<unsigned,Mask> regions;
        std::set<unsigned> exterior;
        std::map<unsigned,int> regionKeys;
        std::map<Cell,MouthIntent> intents;
        Mask gaps; // Empty sections of the contour survive subsequent brush strokes.
        std::map<unsigned,Rope> ropes;
        std::map<std::pair<Cell,Cell>,Rope> rampRopes;
        std::map<unsigned,Rope> originalPins;
        std::set<unsigned> closedLines;
        std::set<unsigned> erasedPieces;
        std::set<unsigned> movedPieces;
        std::vector<std::pair<Cell, Cell>> ramps;
        std::map<unsigned,std::vector<InkPoint>> ink;
        std::map<unsigned, int> highSide; // sign of cross(tangent, upper - start) in native cells

    };
    int tool = Brush;
    Draft draft;
    Mask Outside(const Mask& inside,const Mask& wall)
    {
        auto& map=CMapData::Instance();
        Mask result=wall;
        for(int x=0;x<map.MapWidthPlusHeight;++x)
            for(int y=0;y<map.MapWidthPlusHeight;++y)
                if(map.IsCoordInMap(x,y) && !inside.contains({x,y})) result.emplace(x,y);
        return result;
    }
    void CommitGeometry(Draft& next)
    {
        if(colorless && (tool==Line || tool==Polyline || tool==Spray)){
            Mask cut;
            for(auto& [c,m]:next) if(m.stroke==strokeId) cut.insert(c);
            if(tool!=Spray){
                if(!next.closedLines.contains(strokeId)) return;
                cut=Enclose(cut);
            }
            next=draft;
            for(auto c:cut){
                next.erase(c);
                next.gaps.erase(c);
                for(auto& [id,area]:next.regions) area.erase(c);
            }
            for(auto& [id,area]:next.regions){
                if(area.empty()) continue;
                const bool cutRegion=std::any_of(cut.begin(),cut.end(),[&](Cell c){return draft.regions.at(id).contains(c);});
                if(!cutRegion) continue;
                // A cut can remove every original line sample while leaving
                // part of the interior intact. Keep that remainder editable.
                int key=next.regionKeys.contains(id)?next.regionKeys.at(id):-1;
                unsigned order=0;
                for(auto c:area) next.try_emplace(c,Mark{Spray,-1,key,id,order++});
                area.clear();
                next.ink.erase(id);next.ropes.erase(id);next.closedLines.erase(id);
                next.regionKeys.erase(id);
                for(auto& [c,m]:next) if(m.stroke==id) m.tool=Spray;
            }
            std::erase_if(next.regions,[](const auto& e){return e.second.empty();});
            std::erase_if(next.ramps,[&](const auto& e){return cut.contains(e.first)||cut.contains(e.second);});
            draft=std::move(next);
            return;
        }
        // Erasing a wall does not erase its footprint.
        if(tool!=Eraser){
            std::map<unsigned,Mask> walls;
            for(const auto& [c,m]:next){
                if(m.tool==Spray || !next.closedLines.contains(m.stroke)) continue;
                auto group=GroupAt(m.group);
                if(!group || !IsRoad(group->Type)) walls[m.stroke].insert(c);
            }
            for(auto& [id,wall]:walls){
                if(next.regions.contains(id) && tool!=Pull) continue;
                auto area=Enclose(wall);
                if(!area.empty()){
                    next.regions[id]=next.exterior.contains(id)?Outside(area,wall):std::move(area);
                    next.regionKeys[id]=next.at(*wall.begin()).group;
                }
            }
        }
        draft=std::move(next);
    }
    Mask AreaOf(const Draft& d)
    {
        Mask a;
        for(const auto& [id,region]:d.regions) a.insert(region.begin(),region.end());
        for(const auto& [c,m]:d) if(m.tool==Spray) a.insert(c);
        return a;
    }
    using ColorField=std::map<Cell,int>;
    ColorField RegionField(const Draft& d)
    {
        ColorField field;
        for(const auto& [id,cells]:d.regions){
            const auto key=d.regionKeys.find(id);
            for(auto c:cells) field[c]=key==d.regionKeys.end() ? -1 : key->second;
        }
        for(const auto& [c,m]:d)
            if(m.tool==Spray) field[c]=m.group;
        return field;
    }

    bool InRegion(const Draft& d,Cell c)
    {
        auto m=d.find(c);
        if(m!=d.end() && m->second.tool==Spray) return true;
        for(const auto& [id,cells]:d.regions)
            if(cells.contains(c)) return true;
        return false;
    }

    std::optional<Cell> pickedEndpoint;
    int sprayDensity=100, spraySize=5, wheelSteps=0;
    constexpr int SizeEdit=166,SizeLabel=167;
    std::optional<POINT> sprayMouse;
    bool trackingSpray=false;
    constexpr int ToolOptions=140, DensityEdit=150, OptionsLabel=151;
    struct DirectionPick
    {
        Cell first;
        Cell next;
        unsigned stroke;
        bool submit;
        bool closed=false;
    };
    std::optional<DirectionPick> directionPick;
    POINT arrowCursor{};

    bool NeedsDirection(const Draft& marks, unsigned id, bool submit)
    {
        if(marks.regions.contains(id)){
            auto g=GroupAt(marks.regionKeys.at(id));
            if(colorless || paintMode || !g || (g->Type!=V::Cliff && g->Type!=V::CityCliff && !IsShore(g->Type))) return false;
            auto it=marks.ink.find(id);
            if(it==marks.ink.end() || it->second.empty()) return false;
            Cell anchor=it->second.front().cell;
            directionPick=DirectionPick{anchor,anchor,id,false,true};
            GetCursorPos(&arrowCursor);ScreenToClient(window,&arrowCursor);
            SetWindowTextW(window,L"全局编辑器 [P14] - 白箭头选择填充侧，左键点圈内或圈外，右键保留圈内");
            InvalidateRect(window,nullptr,FALSE);
            return true;
        }
        if (marks.highSide.contains(id))
            return false;
        std::map<unsigned, Cell> ordered;
        for (const auto& [cell, m] : marks)
            if (m.stroke == id && m.group >= 0)
                ordered[m.order] = cell;
        if (ordered.size() < 2)
            return false;
        const Cell first = ordered.begin()->second;
        const Cell end = ordered.rbegin()->second;
        if (ordered.size() > 7 && std::abs(first.first - end.first) <= 1 &&
            std::abs(first.second - end.second) <= 1)
            return false;
        Cell second = end;
        for (const auto& [order, cell] : ordered)
            if (std::hypot(double(cell.first - first.first),double(cell.second - first.second)) >= 3.0)
            {
                second = cell;
                break;
            }
        directionPick = DirectionPick{first,second,id,submit};
        GetCursorPos(&arrowCursor);
        ScreenToClient(window,&arrowCursor);
        SetWindowTextW(window,L"全局编辑器 [P14] - 点击崖线一侧指定高地，右键收笔");
        InvalidateRect(window,nullptr,FALSE);
        return true;
    }

    std::optional<Draft> pending;
    std::vector<Draft> undo;
    std::vector<Draft> redo;
    std::optional<POINT> start;
    std::optional<POINT> last;
    constexpr int Idle = -1;

    int sampledTile = -1;
    constexpr int FillPlateau = 123;
    constexpr int ClearWarnings = 124;
    constexpr int DiamondMode = 125;
    bool diamond = false;
    std::optional<POINT> guide;
    std::optional<POINT> guideMouse;
    int rayX = 0, rayY = 0;
    constexpr int ToolbarHeight = 40;

    void UpdateButtons(HWND hwnd)
    {
        CheckDlgButton(hwnd,Pull,tool==Pull ? BST_CHECKED : BST_UNCHECKED);
        EnableWindow(GetDlgItem(hwnd, DiamondMode),tool==Polyline);
        EnableWindow(GetDlgItem(hwnd, PickColor), terrainKey >= 0);
        EnableWindow(GetDlgItem(hwnd, DefaultColor), terrainKey >= 0);
        EnableWindow(GetDlgItem(hwnd, Undo), !undo.empty());
        EnableWindow(GetDlgItem(hwnd, Redo), !redo.empty());
        EnableWindow(GetDlgItem(hwnd, Clear), !draft.regions.empty() || !draft.empty() || !draft.erasedPieces.empty());
        EnableWindow(GetDlgItem(hwnd, Import), !draft.empty() || !draft.erasedPieces.empty());
        for (int id=Brush; id<=Eraser; ++id)
            CheckDlgButton(hwnd,id,id==tool ? BST_CHECKED : BST_UNCHECKED);
    }

    struct ImportMark
    {
        Cell cell;
        std::wstring reason;
    };
    std::vector<ImportMark> flags;
    std::wstring status;
    std::string unnamed;
    std::filesystem::path markPath;

    void Status(HWND hwnd, std::wstring text)
    {
        EditorTrace::Log(L"状态 %ls",text.c_str());
        status=std::move(text);
        InvalidateRect(hwnd,nullptr,FALSE);
    }

    void StoreMarks()
    {
        if (markPath.empty())
            return;
        const auto temp = markPath.wstring()+L".new";
        std::ofstream bytes(std::filesystem::path(temp),std::ios::binary|std::ios::trunc);
        for (const auto& flag : flags)
        {
            const auto [x,y] = flag.cell;
            const unsigned n = unsigned(flag.reason.size());
            bytes.write(reinterpret_cast<const char*>(&x),sizeof(x));
            bytes.write(reinterpret_cast<const char*>(&y),sizeof(y));
            bytes.write(reinterpret_cast<const char*>(&n),sizeof(n));
            bytes.write(reinterpret_cast<const char*>(flag.reason.data()),n*sizeof(wchar_t));
        }
        bytes.close();
        if (!bytes || !MoveFileExW(temp.c_str(),markPath.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
            status=L"标记已留在窗口，写入标记文件失败。";
    }

    void OpenMarks()
    {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr,exe,MAX_PATH);
        char full[MAX_PATH]{};
        const char* name=CFinalSunApp::MapPath();
        std::string key=name && *name ? name : "";
        if (!key.empty() && GetFullPathNameA(key.c_str(),MAX_PATH,full,nullptr) < MAX_PATH && full[0])
            key=full;

        if (key.empty())
        {
            if (unnamed.empty())
                unnamed="unsaved-"+std::to_string(GetCurrentProcessId())+"-"+std::to_string(GetTickCount64());
            key=unnamed;
        }
        unsigned long long hash=14695981039346656037ULL;
        for (unsigned char ch : key)
            hash=(hash^ch)*1099511628211ULL;
        markPath=std::filesystem::path(exe).parent_path() /
            (L"GlobalEditor.marks."+std::to_wstring(hash)+L".bin");
        flags.clear();
        status.clear();
        std::ifstream bytes(markPath,std::ios::binary);
        int x,y;
        unsigned n;
        while (bytes.read(reinterpret_cast<char*>(&x),sizeof(x)) &&
            bytes.read(reinterpret_cast<char*>(&y),sizeof(y)) &&
            bytes.read(reinterpret_cast<char*>(&n),sizeof(n)) && n<=1024)
        {
            std::wstring reason(n,L'\0');
            if (!bytes.read(reinterpret_cast<char*>(reason.data()),n*sizeof(wchar_t)))
                break;
            flags.push_back({{x,y},std::move(reason)});
        }
    }

    void FlagProblem(HWND hwnd, Cell at, const wchar_t* why)
    {
        EditorTrace::Log(L"红叉 (%d,%d) %ls",at.first,at.second,why);
        const auto same = [&](const ImportMark& item){return item.cell==at && item.reason==why;};
        if (std::none_of(flags.begin(),flags.end(),same))
            flags.push_back({at,why});
        Status(hwnd,why);
    }

    RECT CanvasRect(HWND hwnd)
    {
        RECT rect{};
        GetClientRect(hwnd, &rect);
        rect.top = ToolbarHeight;
        rect.bottom = std::max(rect.top+1, rect.bottom-72);
        return rect;
    }
    int mapWidth = 0;
    int mapHeight = 0;



    double Scale(const RECT& rect)
    {
        const int width = std::max(1L, rect.right);
        const int height = std::max(1L, rect.bottom - rect.top);
        return zoom * std::min(double(width) / bitmap.bmiHeader.biWidth,
            double(height) / bitmap.bmiHeader.biHeight);
    }

    RECT PreviewRect(const RECT& client)
    {
        const double scale = Scale(client);
        const LONG width = std::max(1L, std::lround(bitmap.bmiHeader.biWidth * scale));
        const LONG height = std::max(1L, std::lround(bitmap.bmiHeader.biHeight * scale));
        const LONG left = std::lround((client.right - width) / 2.0 + panX);
        const LONG top = std::lround((client.bottom + client.top - height) / 2.0 + panY);
        return {left, top, left + width, top + height};
    }

    POINT MapToPreview(const POINT& cell)
    {
        // Use the same flat projection as the built-in minimap.
        return {mapWidth - cell.x + cell.y, (cell.x + cell.y) / 2 - mapWidth / 2};
    }

    std::optional<POINT> PointToCell(HWND hwnd, LPARAM position)
    {
        const RECT view = PreviewRect(CanvasRect(hwnd));
        const POINT point{GET_X_LPARAM(position), GET_Y_LPARAM(position)};
        if (!PtInRect(&view, point))
            return std::nullopt;

        const int px = int(double(point.x - view.left) * (mapWidth * 2) /
            (view.right - view.left));
        const int py = int(double(point.y - view.top) * mapHeight /
            (view.bottom - view.top));
        const int difference = px - mapWidth;
        const int sum = 2 * (py + mapWidth / 2) + (std::abs(difference) % 2);
        const POINT cell{(sum - difference) / 2, (sum + difference) / 2};
        if (!CMapData::Instance->IsCoordInMap(cell.x, cell.y))
            return std::nullopt;
        return cell;
    }

    bool IsLineTool(int value)
    {
        return value == Line || value == Polyline;
    }

    void Stamp(Draft& target, POINT cell)
    {
        auto& map = CMapData::Instance();
        auto apply = [&](int x, int y)
        {
            if (!map.IsCoordInMap(x, y))
                return;
            if (tool == Eraser)
            {
                if(InRegion(target,{x,y})){
                    for(auto [dx,dy]:cardinal)
                        if(!InRegion(target,{x+dx,y+dy})){
                            target.gaps.emplace(x,y);
                            break;
                        }
                    auto m=target.find({x,y});
                    if(m==target.end() || m->second.tool==Spray ||
                        target.regions.contains(m->second.stroke)) return;
                }
                target.erase({x, y});
                if (reverseMode)
                {
                    const auto hit = pieceAt.find(map.GetCoordIndex(x,y));
                    if (hit != pieceAt.end())
                        target.erasedPieces.insert(hit->second);
                }
            }
            else
            {
                const auto old = target.find({x, y});
                if (old != target.end() && old->second.stroke == strokeId && tool != Spray)
                    return;
                const auto* preset=GroupAt(terrainKey);
                int key=(colorless || paintMode!=0) ? -1 : terrainKey;
                if(tool==Spray && (!preset || IsRoad(preset->Type))) key=-1;
                if(!colorless && tool==Spray && old!=target.end() &&
                    target.regions.contains(old->second.stroke) && old->second.group==key) return;
                target.insert_or_assign({x,y},Mark{tool,sampledTile,key,strokeId,sequence++});
            }
        };
        if (tool == Brush || IsLineTool(tool))
        {
            apply(cell.x, cell.y);
            return;
        }
        if (tool == Spray)
        {
            static std::mt19937 rng(std::random_device{}());
            std::uniform_int_distribution<int> chance(1,100);
            for (int dx=-spraySize/2; dx<spraySize-spraySize/2; ++dx)
                for (int dy=-spraySize/2; dy<spraySize-spraySize/2; ++dy)
                    if (chance(rng)<=sprayDensity)
                        apply(cell.x+dx,cell.y+dy);
            return;
        }
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                apply(cell.x + dx, cell.y + dy);
    }

    void DrawSegment(Draft& target, POINT from, POINT to)
    {
        const LONG steps = std::abs(to.x - from.x) + std::abs(to.y - from.y);
        if (steps == 0)
        {
            Stamp(target, from);
            return;
        }
        for (LONG i = 0; i <= steps; ++i)
        {
            const double t = double(i) / steps;
            Stamp(target, {std::lround(std::lerp(double(from.x), double(to.x), t)),
                std::lround(std::lerp(double(from.y), double(to.y), t))});
        }
    }

    InkPoint InkAt(HWND hwnd, LPARAM pos, POINT cell)
    {
        const RECT view = PreviewRect(CanvasRect(hwnd));
        return {(GET_X_LPARAM(pos)-view.left)*double(bitmap.bmiHeader.biWidth)/(view.right-view.left),
            (GET_Y_LPARAM(pos)-view.top)*double(bitmap.bmiHeader.biHeight)/(view.bottom-view.top),
            {cell.x,cell.y}};
    }

    void Remember();

    RopePoint RopeCursor(HWND hwnd, LPARAM pos)
    {
        const auto point=InkAt(hwnd,pos,{});
        return {point.x,point.y};
    }

    POINT RopeScreen(HWND hwnd, RopePoint p)
    {
        const auto view=PreviewRect(CanvasRect(hwnd));
        return {view.left+std::lround(p.x*(view.right-view.left)/bitmap.bmiHeader.biWidth),
            view.top+std::lround(p.y*(view.bottom-view.top)/bitmap.bmiHeader.biHeight)};
    }

    RopePoint PortInk(Port port)
    {
        if(port.snap) return *port.snap;
        constexpr Cell step[]{{-1,0},{-1,1},{0,1},{1,1},{1,0},{1,-1},{0,-1},{-1,-1}};
        const auto [dx,dy]=step[unsigned(port.direction)%8];
        const auto [x,y]=port.point;
        return {mapWidth-x+y+0.5+0.5*(dy-dx),
            (x+y-mapWidth)*0.5+0.5+0.25*(dx+dy)};
    }

    RopePoint CellInk(Cell cell)
    {
        const auto point=MapToPreview({cell.first,cell.second});
        return {point.x+0.5,point.y+0.5};
    }

    std::set<Cell> CliffEndpoints(const Draft& marks)
    {
        std::map<unsigned,std::map<unsigned,Cell>> strokes;
        for (const auto& [cell,mark] : marks)
            if (const auto* group=GroupAt(mark.group); mark.tool!=Spray && !marks.regions.contains(mark.stroke) && group && group->Type<=V::IceCliff)
                strokes[mark.stroke].emplace(mark.order,cell);
        std::set<Cell> ends;
        for (const auto& [id,ordered] : strokes)
        {
            std::optional<Cell> previous;
            for (const auto& [order,cell] : ordered)
            {
                if (previous && (std::abs(cell.first-previous->first)>1 ||
                    std::abs(cell.second-previous->second)>1))
                {
                    ends.insert(*previous);
                    ends.insert(cell);
                }
                previous=cell;
            }
            if (!marks.closedLines.contains(id) && previous)
            {
                ends.insert(ordered.begin()->second);
                ends.insert(*previous);
            }
        }
        return ends;
    }

    std::optional<Cell> EndpointAt(HWND hwnd, POINT cursor)
    {
        std::optional<Cell> hit;
        double best=12.0;
        for (auto cell : CliffEndpoints(draft))
        {
            const auto pt=RopeScreen(hwnd,CellInk(cell));
            const double distance=std::hypot(double(pt.x-cursor.x),double(pt.y-cursor.y));
            if (distance<=best)
            {
                best=distance;
                hit=cell;
            }
        }
        return hit;
    }

    void PairEndpoints(Draft& marks, Cell a, Cell b)
    {
        std::erase_if(marks.ramps,[&](const auto& gap)
        {
            return gap.first==a || gap.second==a || gap.first==b || gap.second==b;
        });
        marks.ramps.emplace_back(std::min(a,b),std::max(a,b));
    }

    bool EraseBoundary(HWND hwnd, POINT cursor)
    {
        for (auto it=draft.ramps.begin(); it!=draft.ramps.end(); ++it)
        {
            const auto a=RopeScreen(hwnd,CellInk(it->first)), b=RopeScreen(hwnd,CellInk(it->second));
            const double dx=b.x-a.x,dy=b.y-a.y;
            const double length=dx*dx+dy*dy;
            if (!length)
                continue;
            const double t=std::clamp(((cursor.x-a.x)*dx+(cursor.y-a.y)*dy)/length,0.0,1.0);
            if (std::hypot(cursor.x-a.x-t*dx,cursor.y-a.y-t*dy)>6)
                continue;
            Remember();
            draft.rampRopes.erase(*it);
            draft.ramps.erase(it);
            UpdateButtons(hwnd);
            InvalidateRect(hwnd,nullptr,FALSE);
            return true;
        }
        return false;
    }

    bool BeginPull(HWND hwnd, LPARAM pos, WPARAM keys)
    {
        const auto mouse=RopeCursor(hwnd,pos);
        const double scale=Scale(CanvasRect(hwnd));
        double best=7.0;
        pulling.reset();
        auto pick=[&](unsigned id,Mark mark,const Rope& rope,
            std::optional<std::pair<Cell,Cell>> ramp,const std::vector<unsigned>& source)
        {
            const size_t n=rope.points.size();
            for (size_t i=0; i<n-(rope.closed?0:1); ++i)
            {
                const auto a=rope.points[i], b=rope.points[(i+1)%n];
                const double dx=b.x-a.x,dy=b.y-a.y;
                const double length=dx*dx+dy*dy;
                const double t=length>0 ? std::clamp(((mouse.x-a.x)*dx+(mouse.y-a.y)*dy)/length,0.0,1.0) : 0;
                const RopePoint point{a.x+t*dx,a.y+t*dy};
                const double distance=std::hypot(mouse.x-point.x,mouse.y-point.y)*scale;
                if (distance>=best)
                    continue;
                best=distance;
                size_t vertex=i;
                Rope candidate=rope;
                if (t>=0.95)
                    vertex=(i+1)%n;
                else if (t>0.05)
                {
                    vertex=i+1;
                    candidate.points.insert(candidate.points.begin()+vertex,point);
                }
                pulling=PullGesture{id,mark,std::move(candidate),vertex,mouse,(keys&MK_CONTROL)!=0,false,ramp,source};
            }
        };
        for (const auto& [id, trace] : draft.ink)
        {
            if (trace.size()<2)
                continue;
            const auto mark=draft.find(trace.front().cell);
            if (mark==draft.end() || mark->second.stroke!=id || !IsLineTool(mark->second.tool))
                continue;
            std::map<unsigned,Cell> cells;
            for (const auto& [cell,entry] : draft)
                if (entry.stroke==id)
                    cells.emplace(entry.order,cell);
            if (cells.size()<2 || std::adjacent_find(cells.begin(),cells.end(),[](const auto& a,const auto& b)
                {return b.first!=a.first+1;})!=cells.end())
                continue;
            Rope rope;
            if (auto saved=draft.ropes.find(id); saved!=draft.ropes.end())
                rope=saved->second;
            else
            {
                for (const auto& p : trace)
                    rope.points.push_back({p.x,p.y});
                const auto a=rope.points.front(), b=rope.points.back();
                if (rope.points.size()>3 && std::hypot(a.x-b.x,a.y-b.y)*scale<=3)
                {
                    rope.points.pop_back();
                    rope.closed=true;
                }
            }
            pick(id,mark->second,rope,{}, {});
        }
        for (const auto& gap : draft.ramps)
        {
            const auto it=draft.rampRopes.find(gap);
            const Rope shape=it!=draft.rampRopes.end() ? it->second :
                Rope{{CellInk(gap.first),CellInk(gap.second)}};
            pick(0,{},shape,gap,{});
        }
        if (reverseMode)
        {
            using Joint = std::tuple<int,double,double>;
            auto joint=[](int key,RopePoint p) { return Joint{key,p.x,p.y}; };
            std::map<Joint,std::vector<unsigned>> at;
            for (unsigned i=0;i<originals.size();++i)
            {
                const auto& part=originals[i];
                if (draft.erasedPieces.contains(i))
                    continue;
                at[joint(part.key,PortInk(part.a))].push_back(i);
                at[joint(part.key,PortInk(part.b))].push_back(i);
            }
            std::set<unsigned> visited;
            for (unsigned i=0;i<originals.size();++i)
            {
                if (draft.erasedPieces.contains(i) || !visited.insert(i).second)
                    continue;
                const auto& part=originals[i];
                std::vector<unsigned> source{i};
                std::vector<RopePoint> left{PortInk(part.a)},right{PortInk(part.b)};
                for (auto* side : {&left,&right})
                {
                    unsigned current=i;
                    for (;;)
                    {
                        const auto key=joint(part.key,side->back());
                        const auto& neighbors=at.at(key);
                        if (neighbors.size()!=2)
                            break;
                        const unsigned other=neighbors[0]==current ? neighbors[1] : neighbors[0];
                        if (!visited.insert(other).second)
                            break;
                        const auto& next=originals[other];
                        const auto a=PortInk(next.a), b=PortInk(next.b);
                        side->push_back(joint(part.key,a)==key ? b : a);
                        source.push_back(other);
                        current=other;
                    }
                }
                Rope shape;
                shape.points.assign(left.rbegin(),left.rend());
                shape.points.insert(shape.points.end(),right.begin(),right.end());
                if (shape.points.size()>3 && joint(part.key,shape.points.front())==joint(part.key,shape.points.back()))
                {
                    shape.points.pop_back();
                    shape.closed=true;
                }
                const auto saved=draft.originalPins.find(i);
                if (saved!=draft.originalPins.end())
                    shape=saved->second;
                pick(i,Mark{Line,-1,part.key,0,0},shape,{},source);
            }
        }
        if (!pulling)
            return false;
        if(!pulling->originals.empty()){
            char msg[96]{};sprintf_s(msg,"[GlobalEditor] Pull chain: %u pieces.\n",unsigned(pulling->originals.size()));Logger::Raw(msg);
        }
        if (keys&MK_SHIFT)
        {
            auto& gesture=*pulling;
            gesture.rope.points[gesture.grabbed].pinned=true;
            Remember();
            if (gesture.ramp)
                draft.rampRopes.insert_or_assign(*gesture.ramp,std::move(gesture.rope));
            else if (!gesture.originals.empty())
                draft.originalPins.insert_or_assign(gesture.id,std::move(gesture.rope));
            else
                draft.ropes.insert_or_assign(gesture.id,std::move(gesture.rope));
            pulling.reset();
            UpdateButtons(hwnd);
        }
        else
            SetCapture(hwnd);
        InvalidateRect(hwnd,nullptr,FALSE);
        return true;
    }

    void MovePull(HWND hwnd, LPARAM pos)
    {
        auto& gesture=*pulling;
        const auto cursor=RopeCursor(hwnd,pos);
        const double dx=cursor.x-gesture.anchor.x,dy=cursor.y-gesture.anchor.y;
        if (!gesture.moved && std::hypot(dx,dy)*Scale(CanvasRect(hwnd))<2)
            return;
        Rope rope=gesture.rope;
        const auto& src=gesture.rope.points;
        auto& pts=rope.points;
        const size_t n=pts.size(), grab=gesture.grabbed;
        if (gesture.rigid)
            for (auto& p : pts)
            {
                p.x+=dx;
                p.y+=dy;
            }
        else
        {
            pts[grab].pinned=false;
            size_t pins=0;
            for (const auto& p : pts)
                pins+=p.pinned;
            std::vector<size_t> left,right;
            auto walk=[&](int step,std::vector<size_t>& side)
            {
                for (int j=int(grab)+step; rope.closed || (j>=0 && j<int(n)); j+=step)
                {
                    const auto i=size_t((j+int(n))%int(n));
                    if (i==grab)
                        break;
                    side.push_back(i);
                    if (pts[i].pinned)
                        return true;
                }
                return false;
            };
            const bool before=walk(-1,left),after=walk(1,right);
            if (pins>=2 && !(before && after))
                return;
            pts[grab].x+=dx;
            pts[grab].y+=dy;
            auto dist=[](RopePoint a,RopePoint b){return std::hypot(a.x-b.x,a.y-b.y);};
            if (pins>=2)
            {
                for (const auto* side : {&left,&right})
                {
                    double length=0;
                    size_t last=grab;
                    for (size_t i : *side)
                    {
                        length+=dist(src[last],src[i]);
                        last=i;
                    }
                    double traveled=0;
                    last=grab;
                    for (size_t i : *side)
                    {
                        traveled+=dist(src[last],src[i]);
                        const double weight=length>0 ? 1-traveled/length : 0;
                        pts[i].x+=dx*weight;
                        pts[i].y+=dy*weight;
                        last=i;
                    }
                }
            }
            else
                for (int pass=0; pass<32; ++pass)
                {
                    double error=0;
                    for (const auto* side : {&left,&right})
                    {
                        size_t last=grab;
                        for (size_t i : *side)
                        {
                            const double limit=dist(src[last],src[i]),length=dist(pts[last],pts[i]);
                            if (length>limit+0.001)
                            {
                                error=std::max(error,length-limit);
                                const double ratio=limit/length;
                                if (!pts[i].pinned)
                                {
                                    pts[i].x=std::lerp(pts[last].x,pts[i].x,ratio);
                                    pts[i].y=std::lerp(pts[last].y,pts[i].y,ratio);
                                }
                                else
                                {
                                    pts[last].x=std::lerp(pts[i].x,pts[last].x,ratio);
                                    pts[last].y=std::lerp(pts[i].y,pts[last].y,ratio);
                                }
                            }
                            last=i;
                        }
                    }
                    if (error<0.001)
                        break;
                }
        }

        Draft next=draft;
        if (gesture.ramp)
        {
            next.rampRopes.insert_or_assign(*gesture.ramp,std::move(rope));
            pending=std::move(next);
            gesture.moved=true;
            InvalidateRect(hwnd,nullptr,FALSE);
            return;
        }
        if (!gesture.originals.empty() && !gesture.mark.stroke)
            gesture.mark.stroke=++strokeId;
        const unsigned editedId=gesture.mark.stroke;
        next.erasedPieces.insert(gesture.originals.begin(),gesture.originals.end());
        next.movedPieces.insert(gesture.originals.begin(),gesture.originals.end());
        std::erase_if(next,[&](const auto& e){return e.second.stroke==editedId;});
        auto& ink=next.ink[editedId];
        ink.clear();
        unsigned order=0;
        std::optional<Cell> previousCell;
        auto place=[&](Cell cell)
        {
            if (!CMapData::Instance->IsCoordInMap(cell.first,cell.second))
                return false;
            const auto existing=next.find(cell);
            if (existing!=next.end())
                return existing->second.stroke==editedId;
            Mark mark=gesture.mark;
            mark.order=order++;
            next.emplace(cell,mark);
            return true;
        };
        auto sample=[&](double x,double y)
        {
            if (x<0 || y<0 || x>=bitmap.bmiHeader.biWidth || y>=bitmap.bmiHeader.biHeight)
                return false;
            const int diff=int(x)-mapWidth;
            const int sum=2*(int(y)+mapWidth/2)+std::abs(diff)%2;
            const Cell cell{(sum-diff)/2,(sum+diff)/2};
            if (previousCell)
            {
                const auto [px,py]=*previousCell;
                const int steps=std::max(std::abs(cell.first-px),std::abs(cell.second-py));
                for (int i=1; i<steps; ++i)
                {
                    const double t=double(i)/steps;
                    if (!place({int(std::lround(std::lerp(double(px),double(cell.first),t))),
                                int(std::lround(std::lerp(double(py),double(cell.second),t)))}))
                        return false;
                }
            }
            if (!place(cell))
                return false;
            previousCell=cell;
            ink.push_back({x,y,cell});
            return true;
        };
        if (!sample(pts.front().x,pts.front().y))
            return;
        for (size_t i=0; i<n-(rope.closed?0:1); ++i)
        {
            const auto a=pts[i],b=pts[(i+1)%n];
            const int count=std::max(1,int(std::ceil(2*std::hypot(b.x-a.x,b.y-a.y))));
            for (int j=1; j<=count; ++j)
                if (!sample(std::lerp(a.x,b.x,double(j)/count),std::lerp(a.y,b.y,double(j)/count)))
                    return;
        }
        if (rope.closed)
            next.closedLines.insert(editedId);
        else
            next.closedLines.erase(editedId);
        next.ropes.insert_or_assign(editedId,std::move(rope));
        pending=std::move(next);
        gesture.moved=true;
        InvalidateRect(hwnd,nullptr,FALSE);
    }

    std::optional<POINT> PolylineOrigin(HWND hwnd)
    {
        if (!pending || tool!=Polyline)
            return std::nullopt;
        const auto it=pending->ink.find(strokeId);
        if (it==pending->ink.end() || it->second.empty())
            return std::nullopt;
        const auto& p=it->second.back();
        const auto view=PreviewRect(CanvasRect(hwnd));
        return POINT{view.left+std::lround(p.x*(view.right-view.left)/bitmap.bmiHeader.biWidth),
            view.top+std::lround(p.y*(view.bottom-view.top)/bitmap.bmiHeader.biHeight)};
    }

    constexpr double ClosingRadius = 12.0;

    bool CanCloseLine(HWND hwnd, const std::vector<InkPoint>& ink, POINT cursor)
    {
        if (ink.size()<4)
            return false;
        const auto& first=ink.front();
        const POINT origin=RopeScreen(hwnd,{first.x,first.y});
        if (std::hypot(double(cursor.x-origin.x),double(cursor.y-origin.y))>ClosingRadius)
            return false;
        const double scale=Scale(CanvasRect(hwnd));
        return std::any_of(ink.begin(),ink.end(),[&](const auto& point)
        {
            return std::hypot(point.x-first.x,point.y-first.y)*scale>=2*ClosingRadius;
        });
    }

    std::optional<POINT> PolylineSnap(HWND hwnd, POINT cursor)
    {
        if (!pending)
            return {};
        const auto& ink=pending->ink.at(strokeId);
        if (!CanCloseLine(hwnd,ink,cursor))
            return {};
        const auto& first=ink.front();
        return RopeScreen(hwnd,{first.x,first.y});
    }

    // The click fixes the origin. Only the signs choose the ray: there is no
    // nearest-angle rotation, no grid rounding of the displayed vertex.
    std::optional<POINT> PolylineEnd(HWND hwnd, POINT cursor)
    {
        if (const auto snap=PolylineSnap(hwnd,cursor))
            return snap;
        const auto origin=PolylineOrigin(hwnd);
        if (!origin || !diamond)
            return cursor;
        const int dx=cursor.x-origin->x, dy=cursor.y-origin->y;
        if (!dx && !dy)
            return origin;
        if (dx)
            rayX=dx>0 ? 1 : -1;
        if (dy)
            rayY=dy>0 ? 1 : -1;
        if (!rayX || !rayY)
            return std::nullopt;
        RECT area=CanvasRect(hwnd), view=PreviewRect(area), clip{};
        if (!IntersectRect(&clip,&area,&view))
            return std::nullopt;
        const LONG limit=std::min(rayX>0 ? clip.right-1-origin->x : origin->x-clip.left,
            rayY>0 ? clip.bottom-1-origin->y : origin->y-clip.top);
        LONG extent=std::min(limit,std::lround(std::hypot(double(dx),double(dy))/std::sqrt(2.0)));
        for (;extent>0;--extent)
        {
            POINT end{origin->x+rayX*extent,origin->y+rayY*extent};
            if (PointToCell(hwnd,MAKELPARAM(end.x,end.y)))
                return end;
        }
        return std::nullopt;
    }

    void UpdateGuide(HWND hwnd, POINT cursor)
    {
        guideMouse=cursor;
        guide=PolylineEnd(hwnd,cursor);
        InvalidateRect(hwnd,nullptr,FALSE);
    }

    void TraceInk(HWND hwnd, LPARAM pos, POINT cell)
    {
        if (!pending || (tool!=Brush && !IsLineTool(tool)))
            return;
        auto& line = pending->ink[strokeId];
        const auto point = InkAt(hwnd,pos,cell);
        if (line.empty())
        {
            line.push_back(point);
            return;
        }
        const auto from = line.back();
        if (from.x==point.x && from.y==point.y)
            return;
        // Interpolated samples are used for clipping at erased cells only.
        // Their positions remain on the original mouse segment at any zoom.
        const int n = std::max(1,std::abs(point.cell.first-from.cell.first)+
            std::abs(point.cell.second-from.cell.second));
        for (int i=1; i<=n; ++i)
        {
            const double t = double(i)/n;
            line.push_back({std::lerp(from.x,point.x,t),std::lerp(from.y,point.y,t),
                {int(std::lround(std::lerp(double(from.cell.first),double(point.cell.first),t))),
                 int(std::lround(std::lerp(double(from.cell.second),double(point.cell.second),t)))}});
        }
    }

    void CancelStroke();

    void AnchorPolyline(HWND hwnd, LPARAM pos)
    {
        const POINT mouse{GET_X_LPARAM(pos),GET_Y_LPARAM(pos)};
        const auto snap=PolylineSnap(hwnd,mouse);
        const auto end=PolylineEnd(hwnd,mouse);
        if (!end)
            return;
        const auto at=MAKELPARAM(end->x,end->y);
        const auto cell=snap ? std::optional<POINT>(POINT{pending->ink.at(strokeId).front().cell.first,
            pending->ink.at(strokeId).front().cell.second}) : PointToCell(hwnd,at);
        if (!cell)
            return;
        if (!pending)
        {
            ++strokeId;
            pending=draft;
            const auto endpoint=EndpointAt(hwnd,mouse);
            const auto* group=GroupAt(terrainKey);
            if (endpoint && group && group->Type<=V::IceCliff)
            {
                last=POINT{endpoint->first,endpoint->second};
                const auto pt=RopeScreen(hwnd,CellInk(*endpoint));
                TraceInk(hwnd,MAKELPARAM(pt.x,pt.y),*last);
            }
            else
            {
                last=cell;
                TraceInk(hwnd,at,*cell);
            }
        }
        else
        {
            const auto origin=PolylineOrigin(hwnd);
            if (origin && origin->x==end->x && origin->y==end->y)
                return;
            TraceInk(hwnd,at,*cell);
            DrawSegment(*pending,*last,*cell);
            start=last;
            last=cell;
            if (snap)
            {
                auto& ink=pending->ink.at(strokeId);
                ink.back()=ink.front();
                pending->closedLines.insert(strokeId);
                Remember();
                CommitGeometry(*pending);
                CancelStroke();
                NeedsDirection(draft,strokeId,false);
                UpdateButtons(hwnd);
                InvalidateRect(hwnd,nullptr,FALSE);
                return;
            }
        }
        guide.reset();
        guideMouse.reset();
        rayX=rayY=0;
        InvalidateRect(hwnd,nullptr,FALSE);
    }

    void UpdateStroke(HWND hwnd, POINT cell, LPARAM pos)
    {
        if (!start)
            start = cell;
        TraceInk(hwnd,pos,cell);
        DrawSegment(*pending,last.value_or(cell),cell);
        last = cell;
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void CloseLine(HWND hwnd, LPARAM pos)
    {
        if (tool!=Line || !pending || !last)
            return;
        auto& ink=pending->ink[strokeId];
        if (!CanCloseLine(hwnd,ink,{GET_X_LPARAM(pos),GET_Y_LPARAM(pos)}))
            return;
        const InkPoint first=ink.front();
        const auto at=RopeScreen(hwnd,{first.x,first.y});
        const POINT cell{first.cell.first,first.cell.second};
        UpdateStroke(hwnd,cell,MAKELPARAM(at.x,at.y));
        ink.back()=first;
        pending->closedLines.insert(strokeId);
    }

    void RecordRampGap(Draft& result)
    {
        std::map<unsigned,std::map<unsigned,Cell>> strokes;
        for (const auto& [cell,mark] : draft)
            if (const auto* group=GroupAt(mark.group); mark.tool!=Spray && !draft.regions.contains(mark.stroke) && group && group->Type<=V::IceCliff)
                strokes[mark.stroke].emplace(mark.order,cell);

        // Use stroke order. Spatial neighbors can belong to a different
        // fold of the same curve even when they are only one cell away.
        for (const auto& [id,ordered] : strokes)
        {
            std::vector<Cell> cells;
            for (const auto& [order,cell] : ordered)
                cells.push_back(cell);
            const auto first=std::find_if(cells.begin(),cells.end(),
                [&](Cell cell){return result.contains(cell);});
            if (first==cells.end())
            {
                result.closedLines.erase(id);
                continue;
            }
            const bool closed=draft.closedLines.contains(id);
            if (closed)
                std::rotate(cells.begin(),first,cells.end());
            std::optional<Cell> before;
            bool cut=false;
            for (size_t i=0;i<cells.size()+(closed ? 1 : 0);++i)
            {
                const Cell cell=cells[i%cells.size()];
                if (!result.contains(cell))
                {
                    cut=true;
                    continue;
                }
                if (cut && before && *before!=cell)
                    PairEndpoints(result,*before,cell);
                before=cell;
                cut=false;
            }
        }
        std::erase_if(result.ramps, [&](const auto& gap)
        {
            return !result.contains(gap.first) || !result.contains(gap.second);
        });
    }

    void CancelStroke()
    {
        mouthStart.reset();aiming=false;
        pulling.reset();
        guide.reset();
        guideMouse.reset();
        rayX = rayY = 0;
        pending.reset();
        start.reset();
        last.reset();
    }

    void Remember()
    {
        constexpr size_t limit = 32;
        if (undo.size() == limit)
            undo.erase(undo.begin());
        undo.push_back(draft);
        redo.clear();
    }

    void ReadOriginals();

    bool CaptureMap()
    {
        auto& map = CMapData::Instance();
        if (!map.CellDatas || map.CellDataCount <= 0 ||
            map.Size.Width <= 0 || map.Size.Height <= 0)
            return false;

        BITMAPINFO info{};
        void* buffer = nullptr;
        int stride = 0;
        map.GetMapPreview(buffer, &info, stride);
        const auto* source = static_cast<const BYTE*>(buffer);
        const auto& header = info.bmiHeader;
        if (!source || header.biWidth != 2 * map.Size.Width ||
            header.biHeight != map.Size.Height || header.biBitCount != 24 ||
            header.biCompression != BI_RGB || stride != ((header.biWidth * 3 + 3) & ~3))
            return false;

        const auto bytes = size_t(stride) * header.biHeight;
        pixels.resize(bytes);
        std::memcpy(pixels.data(), source, bytes);
        bitmap = info;
        mapWidth = map.Size.Width;
        mapHeight = map.Size.Height;
        draft = Draft{};
        directionPick.reset();
        undo.clear();
        redo.clear();
        CancelStroke();
        sampledTile = -1;
        zoom = 1.0;
        panX = panY = 0.0;
        if (reverseMode)
            ReadOriginals();
        return true;
    }

    bool IsFlatSingleTile(int tile)
    {
        auto& map = *CMapDataExt::GetExtension();
        if (tile < 0 || tile >= *CTileTypeClass::InstanceCount || !map.TileData)
            return false;
        const auto& data = map.TileData[tile];
        return data.Width == 1 && data.Height == 1 && data.TileBlockDatas &&
            data.TileBlockDatas[0].Height == 0 && data.TileBlockDatas[0].RampType == 0;
    }

    int TileAt(const CellData& cell)
    {
        if (cell.TileIndex == 0xFFFF && cell.TileIndexHiPart == 0)
            return 0;
        return (int(cell.TileIndexHiPart) << 16) | cell.TileIndex;
    }

    // Store one record per native TMP placement, even for irregular footprints.
    // The stroke layer never owns these cells, so a read-only preview is lossless.
    // Pair exposed cliff ports once, in native half-cell coordinates. Both
    // picking and painting use the resulting shared preview coordinates.
    void JoinCliffPorts()
    {
        constexpr Cell step[]{{-1,0},{-1,1},{0,1},{1,1},{1,0},{1,-1},{0,-1},{-1,-1}};
        struct End {Port* port; unsigned piece; int key,z,x,y,dx,dy;};
        std::vector<End> ends;
        std::map<Cell,std::vector<int>> bins;
        auto& map=CMapData::Instance();
        for(unsigned i=0;i<originals.size();++i){
            auto& p=originals[i];
            auto* g=GroupAt(p.key);
            if(!g || (g->Type!=V::Cliff && g->Type!=V::CityCliff && g->Type!=V::IceCliff)) continue;
            auto& c=map.CellDatas[p.cells.front()];
            int z=int(c.Height)-CMapDataExt::TileData[p.tile].TileBlockDatas[c.TileSubIndex].Height;
            for(auto* port:{&p.a,&p.b}){
                auto [dx,dy]=step[unsigned(port->direction)%8];
                int x=port->point.first*2+dx,y=port->point.second*2+dy;
                bins[{x,y}].push_back(int(ends.size()));
                ends.push_back({port,i,p.key,z,x,y,dx,dy});
            }
        }
        std::vector<std::tuple<int,int,int>> edges;
        for(int i=0;i<int(ends.size());++i){
            auto& a=ends[i];
            for(int dx=-3;dx<=3;++dx)for(int dy=-3;dy<=3;++dy){
                int d=dx*dx+dy*dy;
                if(d>10) continue;
                auto found=bins.find({a.x+dx,a.y+dy});
                if(found==bins.end()) continue;
                for(int j:found->second){
                    auto& b=ends[j];
                    if(i>=j || a.piece==b.piece || a.key!=b.key || a.z!=b.z) continue;
                    int facing=a.dx*b.dx+a.dy*b.dy;
                    if(d){
                        bool touching=false;
                        for(int u:originals[a.piece].cells) for(int v:originals[b.piece].cells)
                            if(std::abs(u%map.MapWidthPlusHeight-v%map.MapWidthPlusHeight)<=1 &&
                               std::abs(u/map.MapWidthPlusHeight-v/map.MapWidthPlusHeight)<=1) touching=true;
                        if(!touching || (facing>0 && d>8)) continue;
                    }
                    int forward=(a.dx-b.dx)*dx+(a.dy-b.dy)*dy;
                    edges.emplace_back(d?100+(facing>0?500:0)+10*d+4*facing-3*forward:0,i,j);
                }
            }
        }
        std::sort(edges.begin(),edges.end());
        // At a diagonal turn two source tiles can have parallel exits.
        // Only close such a gap on the same already-connected chain.
        std::vector<unsigned> parent(originals.size()),length(originals.size(),1);
        for(unsigned i=0;i<parent.size();++i) parent[i]=i;
        auto root=[&](unsigned i){
            while(parent[i]!=i){parent[i]=parent[parent[i]];i=parent[i];}
            return i;
        };
        int matched=0,bridged=0;
        std::set<std::pair<unsigned,unsigned>> linked;
        for(auto [cost,i,j]:edges){
            auto& a=ends[i];auto& b=ends[j];
            unsigned u=root(a.piece),v=root(b.piece);
            if(cost>=500 && (u!=v || length[u]<5)) continue;
            if(a.port->snap || b.port->snap || !linked.emplace(std::min(a.piece,b.piece),std::max(a.piece,b.piece)).second) continue;
            if(u!=v){parent[v]=u;length[u]+=length[v];}
            auto p=PortInk(*a.port),q=PortInk(*b.port);
            RopePoint mid{(p.x+q.x)*0.5,(p.y+q.y)*0.5};
            a.port->snap=mid;b.port->snap=mid;
            ++matched;if(cost) ++bridged;
        }
        char msg[140]{};
        sprintf_s(msg,"[GlobalEditor] Cliff ports %u, links %d, snapped %d, loose %d.\n",unsigned(ends.size()),matched,bridged,int(ends.size())-2*matched);
        Logger::Raw(msg);
    }

    void ReadOriginals()
    {
        originals.clear();
        pieceAt.clear();
        auto& map = CMapData::Instance();
        if (!reverseMode || !map.CellDatas || map.MapWidthPlusHeight<=0 || !CMapDataExt::TileData)
            return;

        struct Shape { int key; Port a, b; };
        std::map<int, Shape> catalog;
        for (const auto& [key, color] : colors)
        {
            const auto* group = GroupAt(key);
            if (!group)
                continue;
            for (const auto& part : group->ConnectedTile)
                for (int offset : part.TileIndices)
                {
                    const int tile = group->StartTile + offset;
                    if (offset < 0 || tile <= 0 || tile >= CMapDataExt::TileDataCount)
                        continue;
                    catalog.try_emplace(tile,Shape{key,
                        {{part.ConnectionPoint0.X,part.ConnectionPoint0.Y},part.Direction0},
                        {{part.ConnectionPoint1.X,part.ConnectionPoint1.Y},part.Direction1}});
                }
        }

        std::map<std::pair<int,Cell>,unsigned> placements;
        for (int pos=0; pos<map.CellDataCount; ++pos)
        {
            const auto& data = map.CellDatas[pos];
            const int tile = TileAt(data);
            if (!tile)
                continue;
            const auto found = catalog.find(tile);
            if (found == catalog.end())
                continue;
            const auto& info = CMapDataExt::TileData[tile];
            const int sub = data.TileSubIndex;
            if (!info.TileBlockDatas || info.Width < 1 || sub >= info.TileBlockCount ||
                !info.TileBlockDatas[sub].ImageData)
                continue;
            const int x = pos % map.MapWidthPlusHeight, y = pos / map.MapWidthPlusHeight;
            if (!map.IsCoordInMap(x,y))
                continue;
            const Cell origin{x-sub/info.Width,y-sub%info.Width};
            auto [it, added] = placements.try_emplace({tile,origin},unsigned(originals.size()));
            if (added)
            {
                const auto& shape = found->second;
                auto endpoint = [&](Port port)
                {
                    port.point.first += origin.first;
                    port.point.second += origin.second;
                    return port;
                };
                originals.push_back({shape.key,tile,endpoint(shape.a),endpoint(shape.b),{}});
            }
            originals[it->second].cells.push_back(pos);
            pieceAt.emplace(pos,it->second);
        }
        JoinCliffPorts();
        char log[128]{};
        sprintf_s(log,"[GlobalEditor] Reverse: %u pieces, %u cells.\n",unsigned(originals.size()),unsigned(pieceAt.size()));
        Logger::Raw(log);
    }

    // Only explicitly erased pieces and actual successful writes can retire
    // an old footprint. A failed connection must not wipe its proposed course.
    std::vector<int> RetiredCells(const std::vector<int>& hits, bool includeErased)
    {
        std::vector<int> cells;
        if (!reverseMode)
            return cells;
        std::set<unsigned> selected;
        if (includeErased)
            selected = draft.erasedPieces;
        for (int pos : hits)
            if (auto it = pieceAt.find(pos); it != pieceAt.end())
                selected.insert(it->second);
        auto& map = CMapData::Instance();
        for (unsigned id : selected)
        {
            const auto& piece = originals.at(id);
            // A map-side edit can fragment a TMP between preview and import.
            // Never erase the surviving parts of a stale placement.
            if (std::all_of(piece.cells.begin(),piece.cells.end(),[&](int pos)
                { return pos < map.CellDataCount && TileAt(map.CellDatas[pos]) == piece.tile; }))
                cells.insert(cells.end(),piece.cells.begin(),piece.cells.end());
        }
        return cells;
    }

    int GroundHeight(const CellData& data)
    {
        const int tile=TileAt(data);
        if (tile<0 || tile>=CMapDataExt::TileDataCount)
            return data.Height;
        const auto& info=CMapDataExt::TileData[tile];
        if (!info.TileBlockDatas || data.TileSubIndex>=info.TileBlockCount)
            return data.Height;
        return std::max(0,int(data.Height)-int(info.TileBlockDatas[data.TileSubIndex].Height));
    }

    void ClearTerrain(CellData& data)
    {
        data.Height=GroundHeight(data);
        data.TileIndex = 0;
        data.TileIndexHiPart = 0;
        data.TileSubIndex = 0;
        data.Flag.AltIndex = 0;
    }

    // Join compatible open ends before selecting waypoints. Keep undo history
    // at the original stroke granularity and never reconnect two eraser fragments.
    void JoinPaths(std::vector<GlobalEditor::ConnectedPath>& paths)
    {
        auto distance = [](POINT a, POINT b)
        {
            return std::hypot(double(a.x - b.x), double(a.y - b.y));
        };
        for (size_t i = 0; i < paths.size(); ++i)
        {
            auto& chain = paths[i];
            if (chain.points.empty())
                continue;
            for (;;)
            {
                double best = 3.1;
                size_t match = paths.size();
                bool atHead = false, reverse = false;
                for (size_t j = i + 1; j < paths.size(); ++j)
                {
                    const auto& other = paths[j];
                    if (other.menuKey != chain.menuKey || other.points.empty() ||
                        other.stroke == chain.stroke)
                        continue;
                    for (bool head : {false, true})
                        for (bool end : {false, true})
                        {
                            // Reversing a directed cliff reverses the native face.
                            const auto* terrain=GroupAt(chain.menuKey);
                            if (head!=end && terrain && terrain->Type<=V::IceCliff)
                                continue;
                            const POINT a = head ? chain.points.front() : chain.points.back();
                            const POINT b = end ? other.points.back() : other.points.front();
                            const double gap = distance(a, b);
                            if (gap >= best)
                                continue;
                            if (gap > 1.5 && chain.points.size() > 1 && other.points.size() > 1)
                            {
                                auto toward = [&](const auto& points, bool front, POINT point, POINT target)
                                {
                                    const POINT adjacent = front ? points[1] : points[points.size() - 2];
                                    return (point.x - adjacent.x) * (target.x - point.x) +
                                        (point.y - adjacent.y) * (target.y - point.y) >= 0;
                                };
                                if (!toward(chain.points, head, a, b) || !toward(other.points, !end, b, a))
                                    continue;
                            }
                            best = gap;
                            match = j;
                            atHead = head;
                            reverse = head != end;
                        }
                }
                if (match == paths.size())
                    break;
                auto& part = paths[match].points;
                if (reverse)
                    std::reverse(part.begin(), part.end());
                chain.points.insert(atHead ? chain.points.begin() : chain.points.end(), part.begin(), part.end());
                part.clear();
            }
        }
        std::erase_if(paths, [](const auto& path) {return path.points.empty();});
        for (auto& path : paths)
        {
            std::vector<POINT> anchors{path.points.front()};
            for (size_t i = 1; i + 1 < path.points.size(); ++i)
            {
                const POINT point = path.points[i];
                if (distance(anchors.back(), point) >= 10.0 && distance(point, path.points.back()) >= 4.0)
                    anchors.push_back(point);
            }
            anchors.push_back(path.points.back());
            path.points.swap(anchors);
        }
    }

    // All coordinates below are native map (X,Y), with sub = dx * width + dy.
    // A closed contour bounds a plateau. For an open contour use the signed
    // tangent normal and stop the fill at the endpoints of its raised strip.
    struct PlateauPlan
    {
        struct Tile { int index; int sub; int z; };
        std::map<Cell, Tile> changes;
        std::set<Cell> upper;
        std::set<Cell> outline;
        int base = -1;
        int cliffs = -1;
        int ramps = -1;
        int slopes = -1;
        const wchar_t* problem = nullptr;
        std::optional<Cell> problemAt;
        // A request exists even if every candidate fails. Only associate cells
        // from a committed candidate, never borrow a neighboring mouth's caps.
        struct Request {
            Mask rim;
            std::map<Cell,Tile> expected;
            bool single=false, offEdge=false, diagnostic=false;
            std::map<Cell,std::wstring> sideErrors;
        };
        std::vector<Request> requests;
        void Register(Mask left,bool off=false){
            while(!left.empty()){
                std::vector<Cell> q{*left.begin()};left.erase(q.front());
                for(size_t i=0;i<q.size();++i){
                    auto [x,y]=q[i];
                    for(int a=x-1;a<=x+1;++a)for(int b=y-1;b<=y+1;++b)
                        if(left.erase({a,b}))q.emplace_back(a,b);
                }
                requests.push_back({Mask(q.begin(),q.end()),{},false,off});
            }
        }
        void Bind(Cell key,const std::map<Cell,Tile>& before){
            for(auto& r:requests)if(!r.offEdge && r.rim.contains(key)){
                for(auto& [c,t]:changes)if(!before.contains(c))r.expected.emplace(c,t);
                return;
            }
        }
        struct Result {
            int total=0,good=0,bare=0,broken=0,covered=0,empty=0,trial=0;
            int Bad()const{return bare+broken+empty+trial;}
            std::wstring Text()const{
                return L"坡口/端点 "+std::to_wstring(total)+L"　结构完整 "+std::to_wstring(good)+
                    L"　失败试拼 "+std::to_wstring(trial)+L"　遮挡待查 "+std::to_wstring(covered)+L"　裸坡 "+std::to_wstring(bare)+
                    L"　残缺 "+std::to_wstring(broken)+L"　未生成 "+std::to_wstring(empty)+L"。外观与通行未验。";
            }
        };
        Result Audit(HWND hwnd,const wchar_t* mode){
            Result out;
            auto& map=CMapData::Instance();
            int cliff=FirstTile("CliffSet");
            for(auto& req:requests){
                ++out.total;
                auto at=*req.rim.begin();
                auto match=[&](Cell p,int id,int sub,int z){
                    if(!map.IsCoordInMap(p.first,p.second))return false;
                    auto& v=*map.GetCellAt(p.first,p.second);
                    return TileAt(v)==id && int(v.TileSubIndex)==sub && int(v.Height)==z;
                };
                std::map<std::pair<int,Cell>,int> roots;
                int ordinary=0,wrong=0,missing=0,orphan=0,main=0,cover=0;
                Cell fault=at;
                auto slope=[&](int id){return id>=0 && id<CMapDataExt::TileDataCount &&
                    CMapDataExt::TileData[id].TileSet==CMapDataExt::RampBase;};
                for(auto& [c,v]:req.expected){
                    if(slope(v.index) && match(c,v.index,v.sub,v.z))++ordinary;
                    if(v.index<0)continue;
                    if(!match(c,v.index,v.sub,v.z)){++wrong;fault=c;}
                    if(ramps<0 || v.index<ramps || v.index>=ramps+10 || v.index>=CMapDataExt::TileDataCount)continue;
                    auto& td=CMapDataExt::TileData[v.index];
                    if(!td.TileBlockDatas || td.Width<=0 || v.sub<0 || v.sub>=td.TileBlockCount){++wrong;fault=c;continue;}
                    Cell origin{c.first-v.sub/td.Width,c.second-v.sub%td.Width};
                    roots[{v.index-ramps+1,origin}]=v.z-td.TileBlockDatas[v.sub].Height;
                }
                if(roots.empty() && req.expected.empty()){
                    Mask seen;
                    for(auto [x,y]:req.rim)for(int i=x-2;i<=x+2;++i)for(int j=y-2;j<=y+2;++j){
                        Cell c{i,j};
                        if(!seen.insert(c).second || !slopeCells.contains(c) || !map.IsCoordInMap(i,j))continue;
                        if(slope(TileAt(*map.GetCellAt(i,j))))++ordinary;
                    }
                }
                std::wstring pieces,detail;
                for(auto& [key,z]:roots){
                    auto [k,p]=key;auto [x,y]=p;
                    pieces+=L" R"+std::to_wstring(k);
                    if(k!=7 && k!=10)++main;
                    if(k==6||k==7||k==9||k==10){
                        int d=(k==6||k==9)?1:-1;
                        Cell pair{x+d*(k<=7?2:1),y+d*(k<=7?1:2)};
                        auto it=roots.find({k+d,pair});
                        if(it==roots.end()||it->second!=z){
                            ++orphan;fault=p;detail+=L" 缺同高配对 R"+std::to_wstring(k+d);
                        }
                    }
                    int id=ramps+k-1;
                    auto& td=CMapDataExt::TileData[id];
                    for(int i=0;i<td.TileBlockCount;++i){
                        auto& block=td.TileBlockDatas[i];
                        if(!block.ImageData)continue;
                        Cell c{x+i/td.Width,y+i%td.Width};
                        if(match(c,id,i,z+block.Height))continue;
                        if(k==4 && i==2 && cliff>=0 && match(c,cliff+12,0,z) &&
                           req.expected.contains(c) && req.expected.at(c).index==cliff+12){++cover;continue;}
                        ++missing;fault=c;
                        EditorTrace::Log(L"坡口 #%d R%d 子格=%d 缺失或错高 (%d,%d) 应高=%d",out.total,k,i,c.first,c.second,z+block.Height);
                    }
                }
                int need=req.single?1:2;
                std::wstring reason;
                if(req.offEdge){++out.empty;reason=L"未生成：选区没有接触崖缘";}
                else if(wrong||missing||orphan||(!roots.empty()&&main!=need)){
                    ++out.broken;reason=L"残缺：坡肩 "+std::to_wstring(main)+L"/"+std::to_wstring(need)+detail+
                        L"，子格异常 "+std::to_wstring(missing)+L"，写入不符 "+std::to_wstring(wrong);
                }else if(req.diagnostic){
                    ++out.trial;reason=L"失败试拼：正常拼接失败，已保留候选坡肩，请检查断层与缺面";
                }else if(roots.empty()){
                    if(ordinary){++out.bare;reason=L"裸坡：只有普通坡面，未放置原生坡肩";}
                    else{++out.empty;reason=L"未生成：未确认原生坡肩或普通坡面";}
                }else if(cover){++out.covered;reason=L"遮挡待查：R4 子格 2 由 C13 覆盖";}
                else ++out.good;
                if(req.diagnostic && main!=need)reason=L"失败试拼（仅一侧） "+reason;
                EditorTrace::Log(L"%ls 坡口 #%d (%d,%d) 请求格=%u 期望肩=%d 实际肩=%d 组合=%ls 普通坡格=%d 结果=%ls",
                    mode,out.total,at.first,at.second,unsigned(req.rim.size()),need,main,pieces.c_str(),ordinary,
                    reason.empty()?L"结构完整":reason.c_str());
                if(!req.sideErrors.empty()&&!wrong&&!missing&&!orphan){
                    for(auto& [point,msg]:req.sideErrors)
                        FlagProblem(hwnd,point,(L"坡口 #"+std::to_wstring(out.total)+L" "+msg+pieces).c_str());
                }else if(!reason.empty()){
                    if(!map.IsCoordInMap(fault.first,fault.second))fault=at;
                    FlagProblem(hwnd,fault,(L"坡口 #"+std::to_wstring(out.total)+L" "+reason+pieces).c_str());
                }
            }
            if(out.total)EditorTrace::Log(L"%ls 核验 %ls",mode,out.Text().c_str());
            if(out.Bad()||out.covered)StoreMarks();
            return out;
        }

        int rampCount = 0;
        bool repairing=false;
        int remainingErrors=0;
        int Support(int r,int lip,int foot) const {
            struct Case {int ramp,lip,foot,count;};
            static constexpr Case cases[]={
                #include "CliffCases.inc"
            };
            for(auto& v:cases)if(v.ramp==r && v.lip==lip && v.foot==foot)return v.count;
            return 0;
        }
        static int PortId(bool axis,int sign,bool left){
            return axis?(sign>0?(left?4:3):(left?8:9)):(sign>0?(left?1:2):(left?5:6));
        }

        std::set<Cell> slopeBoundary;
        std::set<Cell> slopeCells,legacySlope;
        std::vector<Cell> unresolvedMouths;

        std::optional<unsigned> missingSide;

        bool OpenEdge(const Draft& marks)
        {
            std::map<unsigned, std::map<unsigned, Cell>> strokes;
            for (const auto& [cell, mark] : marks)
                strokes[mark.stroke][mark.order] = cell;
            for (const auto& [id, ordered] : strokes)
            {
                if (ordered.size() < 2)
                    return Fail(L"起笔太短，请先延长崖线。");
                auto found = marks.highSide.find(id);
                if (found == marks.highSide.end())
                {
                    missingSide = id;
                    return Fail(L"请在起点的一侧点击，指定高地。");
                }
                const int side = found->second;
                auto prev = ordered.begin()->second;
                for (auto it=std::next(ordered.begin()); it!=ordered.end(); ++it)
                {
                    const Cell next = it->second;
                    const int dx = next.first-prev.first, dy = next.second-prev.second;
                    const int count = std::max(std::abs(dx),std::abs(dy));
                    if (count > 1 && !std::any_of(marks.ramps.begin(),marks.ramps.end(),[&](const auto& gap)
                        {return (gap.first==prev && gap.second==next) || (gap.second==prev && gap.first==next);}))
                        return Fail(L"这段崖线存在未标记的断口，请撤销擦除或将断口两侧分笔绘制。");
                    const int nx = std::abs(dy)>=std::abs(dx) ? (dy>0 ? -side : side) : 0;
                    const int ny = nx==0 ? (dx>0 ? side : -side) : 0;
                    for (int i=0; i<=count; ++i)
                    {
                        const int x=prev.first+int(std::lround(double(dx)*i/count));
                        const int y=prev.second+int(std::lround(double(dy)*i/count));
                        upper.emplace(x,y);
                        for (int step=1; step<=4; ++step)
                            upper.emplace(x+step*nx,y+step*ny);
                    }
                    prev=next;
                }
            }
            return true;
        }

        bool Fail(const wchar_t* text)
        {
            problem = text;
            return false;
        }

        int FirstTile(const char* name)
        {
            const int set = CINI::CurrentTheater->GetInteger("General", name, -1);
            const auto& starts = CMapDataExt::TileSet_starts;
            if (set < 0 || set + 1 >= int(starts.size()) || starts[set + 1] <= starts[set])
                return -1;
            return starts[set];
        }

        // Height-only cells retain the original TMP placement and alternate image.
        bool Lift(Cell c,int rise)
        {
            auto& map=CMapData::Instance();
            auto& old=*map.GetCellAt(c.first,c.second);
            const int index=TileAt(old);
            problemAt=c;
            if(index<0 || index>=CMapDataExt::TileDataCount) return Fail(L"无法读取内部地形");
            const auto& td=CMapDataExt::TileData[index];
            if(!td.TileBlockDatas || old.TileSubIndex>=td.TileBlockCount) return Fail(L"内部瓦片不可用");
            int z=old.Height+rise;
            int kind=td.TileBlockDatas[old.TileSubIndex].RampType;
            if(z>14 || (kind && z+(kind>=13 && kind<=16?2:1)>14)) return Fail(L"原有地形抬升后超过高度上限");
            changes[c]=Tile{-1,0,z};
            return true;
        }
        Mask retired;
        bool replacing=false;
        bool open = false;
        bool Add(Cell cell, int tile, int sub, int height)
        {
            auto& map = CMapData::Instance();
            const auto [x, y] = cell;
            problemAt=cell;
            if(protectedCells.contains(cell))return Fail(L"此格已有地形或物件，保留原格");
            if (changes.contains(cell))
            {
                char info[130]{};
                sprintf_s(info,"[GlobalEditor] Conflict at %d,%d: %d and %d.\n",x,y,changes.at(cell).index,tile);
                Logger::Raw(info);
                return Fail(L"坡口和已有过渡瓦块重叠，请把缺口移到较长的直边。");
            }
            if(!map.IsCoordInMap(x,y))return Fail(L"拼块子格超出地图边界，请把坡口向图内移。");
            if(height<0 || height>14)return Fail(L"拼块高度超出 0 到 14 的范围。");
            const auto& old = *map.GetCellAt(x, y);
            if(replacing){
                int id=TileAt(old);
                if(!retired.contains(cell) && (!IsFlatSingleTile(id) || !CMapDataExt::TileData[id].Morphable ||
                    (old.Height!=base && old.Height!=base+4) || old.Structure>=0 || old.Terrain>=0))return false;
            }else if (old.Height != base || !IsFlatSingleTile(TileAt(old)))
                return Fail(L"范围内有高度变化或多格瓦片。请在等高平地上画崖线。");
            changes.emplace(cell, Tile{tile, sub, height});
            return true;
        }

        bool Piece(int tile, int tileSet, int x, int y)
        {
            if (tile < 0 || tile >= CMapDataExt::TileDataCount)
                return Fail(L"当前剧场缺少所需的悬崖或斜坡瓦块。");
            const auto& data = CMapDataExt::TileData[tile];
            if (data.TileSet != tileSet || !data.TileBlockDatas || data.Width < 1 ||
                data.Height < 1 || data.Width * data.Height > data.TileBlockCount)
                return Fail(L"当前剧场的连接块尺寸不匹配。");
            for (int dx = 0; dx < data.Height; ++dx)
                for (int dy = 0; dy < data.Width; ++dy)
                {
                    const int sub = dx * data.Width + dy;
                    const auto& block = data.TileBlockDatas[sub];
                    if (block.ImageData && !Add({x + dx, y + dy}, tile, sub, base + block.Height)){
                        for(int i=0;i<sub;++i)if(data.TileBlockDatas[i].ImageData)
                            changes.erase({x+i/data.Width,y+i%data.Width});
                        return false;
                    }
                }
            return true;
        }

        bool EndMouth(Cell end, Cell inside)
        {
            const int dx=end.first-inside.first, dy=end.second-inside.second;
            const bool alongX=std::abs(dx)>std::abs(dy);
            if (std::abs(dx)==std::abs(dy))
                return false;
            const int t=alongX ? end.first : end.second;
            const int edge=alongX ? end.second : end.first;
            const bool atLow=(alongX ? dx : dy)>0;
            auto coord=[&](int u,int v) -> Cell { return alongX ? Cell{u,v} : Cell{v,u}; };
            const bool upperMinus=upper.contains(coord(t,edge-1));
            if (upperMinus==upper.contains(coord(t,edge+1)))
                return false;

            const int first=alongX ? (upperMinus ? 3 : 7) : (upperMinus ? 0 : 4);
            const int second=alongX ? (upperMinus ? 2 : 8) : (upperMinus ? 1 : 5);
            const int rampSet=CINI::CurrentTheater->GetInteger("General","CliffRamps",-1);
            const int normal=edge-(upperMinus ? 1 : 2);
            const int step=atLow ? 1 : -1;
            for (int move=0;move<=1;++move)
            {
                const int u=t+step*move;
                const auto [x,y]=coord(u+(atLow ? 1 : -3),normal);
                auto saved=changes;
                bool ok=Piece(ramps+(atLow ? first : second),rampSet,x,y);
                if (ok && !atLow && !upperMinus)
                {
                    const auto [cx,cy]=coord(u-2,normal+2);
                    ok=Piece(ramps+(alongX ? 9 : 6),rampSet,cx,cy);
                }
                if (ok)
                    for (const auto& [cell,tile] : changes)
                        if (!saved.contains(cell) && outline.contains(cell) && !slopeBoundary.contains(cell))
                        {
                            ok=false;
                            break;
                        }
                // Extend the mouth's open side with a traversable two-cell lane.
                const int direction=upperMinus ? 1 : -1;
                const int slope=slopes+(alongX ? (upperMinus ? 2 : 0) : (upperMinus ? 3 : 1));
                if (ok && (slopes<0 || slope>=CMapDataExt::TileDataCount ||
                    CMapDataExt::TileData[slope].TileSet!=CMapDataExt::RampBase ||
                    !CMapDataExt::TileData[slope].TileBlockDatas ||
                    !CMapDataExt::TileData[slope].TileBlockDatas[0].RampType))
                    ok=false;
                for (int lane=0;ok && lane<2;++lane)
                {
                    const int along=u+step*(4+lane);
                    for (int level=0;ok && level<4;++level)
                    {
                        const Cell cell=coord(along,edge+direction*(level-1));
                        ok=!outline.contains(cell) && Add(cell,slope,0,base+3-level);
                    }
                }
                // The high corner of the native cap is an empty sub-tile.
                if (ok)
                {
                    const Cell corner=coord(u+step,edge-direction);
                    const auto [cx,cy]=corner;
                    auto& map=CMapData::Instance();
                    ok=map.IsCoordInMap(cx,cy) && !outline.contains(corner) &&
                        !slopeBoundary.contains(corner) &&
                        Add(corner,TileAt(*map.GetCellAt(cx,cy)),0,base+4);
                }
                // Join the lane tops to the existing plateau across the entire cap.
                for (int depth=2;ok && depth<=3;++depth)
                {
                    for (int i=5;ok && i>=-move;--i)
                    {
                        const Cell lip=coord(u+step*i,edge-depth*direction);
                        if (upper.contains(lip) && !outline.contains(lip) &&
                            !slopeBoundary.contains(lip) && !changes.contains(lip))
                            break;
                        const auto [lx,ly]=lip;
                        auto& map=CMapData::Instance();
                        ok=i>-move && map.IsCoordInMap(lx,ly) && !outline.contains(lip) &&
                            !slopeBoundary.contains(lip) &&
                            Add(lip,TileAt(*map.GetCellAt(lx,ly)),0,base+4);
                    }
                }
                if (ok)
                {
                    ++rampCount;
                    return true;
                }
                changes.swap(saved);
                problem=nullptr;
                problemAt.reset();
            }
            return false;
        }

        // A curved opening has two local frames. Fit each cap on its own
        // tangent; the two tangents need not be parallel.
            struct CapPort {
                Cell origin; bool axis; int dir,sign;
                Cell at(int u,int v) const {
                    return {origin.first+(axis?dir*u:sign*v),origin.second+(axis?sign*v:dir*u)};
                }
            };
        bool CurvedMouth(const Mask& rim, const std::vector<CapPort>* retry=nullptr)
        {
            auto reject=[](int line){char log[90]{};sprintf_s(log,"[GlobalEditor] cap reject %d.\n",line);Logger::Raw(log);return false;};
            if(rim.size()<6 || ramps<0 || slopes<0)return false;
            auto& map=CMapData::Instance();
            using Port=CapPort;
            std::vector<Port> ports;
            Mask origins=rim;
            for(auto [x,y]:rim)for(auto [dx,dy]:cardinal)origins.emplace(x+dx,y+dy);
            for(auto c:origins)for(bool axis:{true,false})for(int dir:{-1,1})for(int sign:{1,-1}){
                Port p{c,axis,dir,sign};
                if(!outline.contains(p.at(-1,0)) || slopeBoundary.contains(p.at(-1,0)) ||
                   rim.contains(p.at(-1,0)) || !upper.contains(p.at(-1,-1)) || upper.contains(p.at(-1,1)) ||
                   !upper.contains(p.at(0,-1)) || upper.contains(p.at(0,2)) ||
                   !(rim.contains(c)||rim.contains(p.at(0,-1))||rim.contains(p.at(0,1))))continue;
                bool ok=true;
                for(int u=1;u<=2;++u){
                    if(!upper.contains(p.at(u,-1)) || upper.contains(p.at(u,2)) ||
                       !(rim.contains(p.at(u,-1))||rim.contains(p.at(u,0))||rim.contains(p.at(u,1))))ok=false;
                }
                if(ok)ports.push_back(p);
            }
            if(ports.size()==1 && replacing){
                std::vector<Port> relaxed;
                for(auto c:origins)for(bool axis:{true,false})for(int dir:{-1,1})for(int sign:{1,-1}){
                    Port p{c,axis,dir,sign};
                    auto a=p.at(-1,0);
                    if(!outline.contains(a)||rim.contains(a)||!upper.contains(p.at(-1,-1))||
                       upper.contains(p.at(-1,1)) || !rim.contains(p.at(0,-1)) ||
                       std::abs(c.first-ports[0].origin.first)+std::abs(c.second-ports[0].origin.second)<6)continue;
                    bool fits=true;
                    for(int u=1;u<=2;++u){
                        if(!rim.contains(p.at(u,-1))&&!rim.contains(p.at(u,-2))&&!rim.contains(p.at(u,0)))fits=false;
                    }
                    if(fits)relaxed.push_back(p);
                }
                if(relaxed.size()==1)ports.push_back(relaxed.front());
            }
            // Orient a continuous staircase by its inward normals. Both ends
            // must still have a surviving high corner for the cap to meet.
            bool diagonal=false;
            if(ports.empty() && rim.size()>=9){
                for(int sx:{1,-1})for(int sy:{1,-1}){
                    auto [a,b]=sx>0?*rim.begin():*rim.rbegin();
                    int span=int(rim.size())-1;
                    int x=a+sx*span,y=b-sy*span;
                    if(!outline.contains({a-sx,b+sy}) || !outline.contains({x+sx,y-sy}))continue;
                    bool fits=true;
                    for(int k=0;k<=span;++k){
                        int i=a+k*sx,j=b-k*sy;
                        if(!rim.contains({i,j}) || !upper.contains({i+sx,j}) ||
                           !upper.contains({i,j+sy}) || upper.contains({i-sx,j}) ||
                           upper.contains({i,j-sy})){fits=false;break;}
                    }
                    if(!fits || diagonal)continue;
                    diagonal=true;
                    ports.push_back({{a,b+sy},true,sx,-sy});
                    ports.push_back({{x+sx,y},false,sy,-sx});
                }
            }
            if(retry)ports=*retry;
            char dbg[140]{};
            sprintf_s(dbg,"[GlobalEditor] curved rim %u start %d,%d ports %u.\n",unsigned(rim.size()),rim.begin()->first,rim.begin()->second,unsigned(ports.size()));
            Logger::Raw(dbg);
            if(!retry)EditorTrace::Log(L"接坡轮廓 (%d,%d) 长度=%u 候选端=%u",rim.begin()->first,rim.begin()->second,unsigned(rim.size()),unsigned(ports.size()));
            if(ports.size()!=2)return reject(__LINE__);
            auto clear=[&](Cell c){
                auto [x,y]=c;
                if(!map.IsCoordInMap(x,y) || changes.contains(c))return false;
                auto& old=*map.GetCellAt(x,y);
                int id=TileAt(old);
                if(old.Structure>=0 || old.Terrain>=0 || old.Unit>=0 || old.Aircraft>=0 ||
                   old.Infantry[0]>=0 || old.Infantry[1]>=0 || old.Infantry[2]>=0)return reject(__LINE__);
                if(replacing && retired.contains(c))return true;
                return (old.Height==base || (replacing && old.Height==base+4)) &&
                    IsFlatSingleTile(id) && CMapDataExt::TileData[id].Morphable;
            };
            Mask caps,blocked,patch,capHigh;
            std::map<Cell,int> fixed;
            auto lock=[&](Cell c,int h){
                auto [it,inserted]=fixed.emplace(c,h);
                return inserted || it->second==h;
            };
            for(auto p:ports){
                for(int u=-4;u<0;++u)for(int v=-2;v<=3;++v)blocked.insert(p.at(u,v));
                for(int u=0;u<3;++u)for(int v=-1;v<=2;++v){
                    auto c=p.at(u,v);
                    if(v<=0)capHigh.insert(c);
                    if(!clear(c) || !caps.insert(c).second || (outline.contains(c)&&!rim.contains(c)))return reject(__LINE__);
                }
                // Pin the four shared edges at the inside of each TMP.
                for(int i=0;i<=4;++i){
                    auto [x,y]=p.at(3,-1+i);
                    int du=p.dir<0,dv=p.sign<0;
                    if(!lock({x+(p.axis?du:dv),y+(p.axis?dv:du)},4-i))return reject(__LINE__);
                }
            }
            for(auto c:rim){
                if(caps.contains(c))continue;
                if(!clear(c)||blocked.contains(c))return reject(__LINE__);
                patch.insert(c);
            }
            for(int i=0;i<(replacing || diagonal?6:4);++i){
                Mask next=patch;
                for(auto [x,y]:patch)for(auto [dx,dy]:cardinal){
                    Cell c{x+dx,y+dy};
                    if(caps.contains(c)||blocked.contains(c)||next.contains(c)||!clear(c))continue;
                    if(outline.contains(c) && !rim.contains(c))continue;
                    if(!upper.contains(c)){
                        bool foot=false;
                        for(auto [a,b]:cardinal){
                            Cell n{c.first+a,c.second+b};
                            if(outline.contains(n)&&!rim.contains(n))foot=true;
                        }
                        if(foot)continue;
                    }
                    next.insert(c);
                }
                patch.swap(next);
            }
            if(replacing)for(auto c:retired)if(!patch.contains(c)&&!caps.contains(c)){
                if(!clear(c))return reject(__LINE__);
                if(!Add(c,0,0,base+(upper.contains(c)?4:0)))return reject(__LINE__);
            }
            Mask vertices;
            for(auto [x,y]:patch){
                for(int i=0;i<2;++i)for(int j=0;j<2;++j)vertices.emplace(x+i,y+j);
                for(auto [dx,dy]:cardinal){
                    Cell n{x+dx,y+dy};
                    if(patch.contains(n))continue;
                    for(int i=0;i<2;++i){
                        Cell v{x+(dx?int(dx>0):i),y+(dy?int(dy>0):i)};
                        if(caps.contains(n)&&fixed.contains(v))continue;
                        if(!lock(v,(caps.contains(n)?capHigh.contains(n):upper.contains(n))?4:0))return reject(__LINE__);
                    }
                }
            }
            // Intersect unit-gradient bounds propagated from the fixed seams.
            std::map<Cell,int> low,high;
            for(auto v:vertices){low[v]=0;high[v]=4;}
            for(auto [v,h]:fixed)if(vertices.contains(v))low[v]=high[v]=h;
            for(int step=0;step<4;++step)for(auto c:vertices)for(auto [dx,dy]:cardinal){
                Cell n{c.first+dx,c.second+dy};
                if(!vertices.contains(n))continue;
                low[c]=std::max(low[c],low[n]-1);high[c]=std::min(high[c],high[n]+1);
                if(low[c]>high[c])return reject(__LINE__);
            }
            int set=CINI::CurrentTheater->GetInteger("General","CliffRamps",-1);
            for(auto p:ports){
                bool front=p.sign>0,left=p.dir>0;
                int off=p.axis?(front?(left?3:2):(left?7:8)):(front?(left?0:1):(left?4:5));
                auto [x,y]=p.at(left?0:2,front?-1:2);
                if(!Piece(ramps+off,set,x,y))return reject(__LINE__);
                if(!front&&!left && !Piece(ramps+(p.axis?9:6),set,x+(p.axis?1:2),y+(p.axis?2:1)))return reject(__LINE__);
                for(int u=0;u<3;++u)for(int v=-1;v<=2;++v){
                    auto c=p.at(u,v);
                    if(!changes.contains(c)&&!Add(c,0,0,base+(v<=0?4:0)))return reject(__LINE__);
                }
            }
            auto vertex=[&](int x,int y){
                Cell v{x,y};
                int goal=0;
                for(int i=-1;i<=0;++i)for(int j=-1;j<=0;++j)goal+=upper.contains({x+i,y+j});
                return VertexHeight{x,y,std::clamp(goal,low.at(v),high.at(v))};
            };
            // Project the target onto the feasible field, one vertex at a time.
            for(auto c:vertices)low[c]=vertex(c.first,c.second).Height;
            for(int step=0;step<4;++step)for(auto c:vertices)for(auto [dx,dy]:cardinal){
                Cell n{c.first+dx,c.second+dy};
                if(vertices.contains(n))low[c]=std::min(low[c],low[n]+1);
            }
            auto v=[&](int x,int y){return VertexHeight{x,y,low.at({x,y})};};
            for(auto [x,y]:patch){
                std::array<VertexHeight,4> corners{v(x,y),v(x,y+1),v(x+1,y+1),v(x+1,y)};
                int type=VertexHeight::GetRampType(corners,true);
                int tile=type<0?0:CMapDataExt::GetRampIndex(0,type);
                if(type==-2 || tile<0 || tile>=CMapDataExt::TileDataCount ||
                   !CMapDataExt::TileData[tile].TileBlockDatas ||
                   CMapDataExt::TileData[tile].TileBlockDatas[0].RampType!=type+1)return reject(__LINE__);
                int z=base+VertexHeight::GetBasicHeight(corners);
                auto& old=*map.GetCellAt(x,y);
                if(type==-1 && !retired.contains({x,y}) && z==old.Height && !upper.contains({x,y}))continue;
                if(type==-1 && !retired.contains({x,y}))tile=TileAt(old);
                if(!Add({x,y},tile,0,z))return reject(__LINE__);
            }
            ++rampCount;
            Logger::Raw("[GlobalEditor] K9 curved mouth, two local caps.\n");
            return true;
        }

        // Retry only failed rear openings. Keep each surviving cliff intact.
        bool RearPair(const Mask& rim)
        {
            if(!replacing || rim.size()<6 || rim.size()>96)return false;
            auto& map=CMapData::Instance();
            int cliff=FirstTile("CliffSet");
            if(cliff<0)return false;
            std::vector<CapPort> ends;
            for(auto [x,y]:rim)for(bool axis:{false,true})for(int dir:{-1,1})
                for(int shift:{0,1,-1,2,-2}){
                    CapPort p{{x+(axis?0:shift),y+(axis?shift:0)},axis,dir,-1};
                    Cell anchor=p.at(-1,0);
                    if(!outline.contains(anchor) || rim.contains(anchor) || retired.contains(anchor) ||
                       !upper.contains(p.at(-1,-1)) || upper.contains(p.at(-1,1)))continue;
                    auto& old=*map.GetCellAt(anchor.first,anchor.second);
                    int k=TileAt(old)-cliff;
                    if(k<0 || k>=38 || GroundHeight(old)!=base || old.Height!=base+4)continue;
                    bool fitsRear=true;
                    for(int u=0;u<3;++u){
                        bool hit=false;
                        for(int v=-2;v<=2;++v)hit|=rim.contains(p.at(u,v));
                        if(!hit || !upper.contains(p.at(u,-2)) || upper.contains(p.at(u,3)))fitsRear=false;
                    }
                    if(!fitsRear)continue;
                    if(std::none_of(ends.begin(),ends.end(),[&](const CapPort& a){
                        return a.origin==p.origin && a.axis==p.axis && a.dir==p.dir;
                    }))ends.push_back(p);
                }
            int attempts=0;
            for(size_t i=0;i<ends.size();++i)for(size_t j=i+1;j<ends.size();++j){
                auto a=ends[i],b=ends[j];
                int dx=b.origin.first-a.origin.first,dy=b.origin.second-a.origin.second;
                if((a.axis?dx:dy)*a.dir<3 || (b.axis?dx:dy)*b.dir>-3)continue;
                if(++attempts>16)return false;
                std::vector<CapPort> pair{a,b};
                changes.clear();
                if(CurvedMouth(rim,&pair)){
                    EditorTrace::Log(L"背坡双端试拼通过 (%d,%d) (%d,%d)",a.origin.first,a.origin.second,b.origin.first,b.origin.second);
                    return true;
                }
            }
            changes.clear();
            return false;
        }

        bool Ramp(Cell a, Cell b)
        {
            problemAt=Cell{(a.first+b.first)/2,(a.second+b.second)/2};
            const bool alongX = std::abs(a.first - b.first) > std::abs(a.second - b.second);
            auto coord = [&](int t, int n) -> Cell {return alongX ? Cell{t,n} : Cell{n,t};};
            const int lo = alongX ? std::min(a.first,b.first) : std::min(a.second,b.second);
            const int hi = alongX ? std::max(a.first,b.first) : std::max(a.second,b.second);
            const int edge = alongX ? a.second : a.first;
            if (hi - lo < 7 || (alongX ? b.second : b.first) != edge)
                return Fail(L"坡口需要沿地图格直边擦出至少 6 格，左右各留出接崖的位置。");
            const bool positive = upper.contains(coord(lo, edge - 1));
            const int sign = positive ? 1 : -1;
            for (int t = lo - 1; t <= hi + 1; ++t)
            {
                if (!outline.contains(coord(t, edge)) || !upper.contains(coord(t, edge - sign)) ||
                    upper.contains(coord(t, edge + sign)))
                    return Fail(L"坡口两端必须落在同一段直崖上，且高地朝向一致。");
            }
            // Native RAMP pieces run along X in the first pair, Y in the second.
            // The two back-facing mouths each need a separate corner cap.
            const int first = alongX ? (positive ? 3 : 7) : (positive ? 0 : 4);
            const int second = alongX ? (positive ? 2 : 8) : (positive ? 1 : 5);
            const int normal = edge - (positive ? 1 : 2);
            const int rampSet = CINI::CurrentTheater->GetInteger("General", "CliffRamps", -1);
            auto place = [&](int offset, int t, int n)
            {
                const auto [x,y] = coord(t, n);
                return Piece(ramps + offset, rampSet, x, y);
            };
            if (!place(first, lo + 1, normal) || !place(second, hi - 3, normal))
                return false;
            if (!positive && !place(alongX ? 9 : 6, hi - 2, normal + 2))
                return false;
            const int slope = slopes + (alongX ? (positive ? 2 : 0) : (positive ? 3 : 1));
            if (slope < 0 || slope >= CMapDataExt::TileDataCount ||
                CMapDataExt::TileData[slope].TileSet != CMapDataExt::RampBase ||
                !CMapDataExt::TileData[slope].TileBlockDatas ||
                CMapDataExt::TileData[slope].TileBlockDatas[0].RampType == 0)
                return Fail(L"当前剧场没有匹配方向的单格坡面。");
            for (int t = lo + 4; t <= hi - 4; ++t)
                for (int step = 0; step < 4; ++step)
                    if (!Add(coord(t, edge + sign * (step - 1)), slope, 0, base + 3 - step))
                        return false;
            ++rampCount;
            return true;
        }

        // A continuous U-shaped erasure opens an entire side of a plateau.
        // Work in local coordinates with t increasing towards the downhill end.
        bool HalfSlope(bool alongX,int sign)
        {
            if(slopeBoundary.empty() || ramps<0 || slopes<0) return false;
            auto cell=[&](int t,int n)->Cell{return alongX?Cell{sign*t,n}:Cell{n,sign*t};};
            int start=10000,end=-10000,lo=10000,hi=-10000;
            for(auto [x,y]:slopeBoundary){
                int t=sign*(alongX?x:y), n=alongX?y:x;
                start=std::min(start,t);end=std::max(end,t);
                lo=std::min(lo,n);hi=std::max(hi,n);
            }
            if(end-start<6 || hi-lo<8 || slopeBoundary.size()!=size_t(hi-lo+1+2*(end-start))) return false;
            for(int n=lo;n<=hi;++n)
                if(!slopeBoundary.contains(cell(end,n)) || upper.contains(cell(end+1,n))) return false;
            for(int n:{lo,hi})
                if(!outline.contains(cell(start-1,n)) || !upper.contains(cell(start-1,n+(n==lo?1:-1)))) return false;
            auto& map=CMapData::Instance();
            for(int t=start;t<=end;++t)
                for(int n=lo-2;n<=hi+2;++n){
                    auto c=cell(t,n);
                    auto [x,y]=c;
                    if(!map.IsCoordInMap(x,y) || upper.contains(c)!=(n>=lo && n<=hi) ||
                        slopeBoundary.contains(c)!=(n==lo || n==hi || (t==end && n>=lo && n<=hi))) return false;
                    const auto& old=*map.GetCellAt(x,y);
                    if(old.Structure>=0 || old.Terrain>=0 || old.Height!=base ||
                        !IsFlatSingleTile(TileAt(old)) || !CMapDataExt::TileData[TileAt(old)].Morphable) return false;
                }
            const auto group=CINI::CurrentTheater->GetInteger("General","CliffRamps",-1);
            auto cap=[&](int offset,int dt,int n){
                auto [x,y]=cell(start+(sign>0?dt:2-dt),n);
                return Piece(ramps+offset,group,x,y);
            };
            if(!cap(alongX?(sign>0?7:8):(sign>0?4:5),0,lo-2) ||
               !cap(alongX?(sign>0?3:2):(sign>0?0:1),0,hi-1)) return false;
            // The missing corner belongs to RAMP06 or RAMP09 only.
            if(alongX && sign<0 && !cap(9,1,lo)) return false;
            if(!alongX && sign<0 && !cap(6,1,lo)) return false;
            auto vertex=[&](int x,int y){
                int t=sign*(alongX?x:y)+(sign<0?1:0),n=alongX?y:x;
                int side=std::min(n-lo+2,hi+3-n),foot=end+1-t;
                int h=std::min({4,side,foot});
                // Blend the two toe corners, keeping the native cap seam fixed.
                // Minima of unit-gradient fields preserve shared edge heights.
                if(end-start>=9)h=std::min(h,(side+foot+1)/3);
                if(end-start>=8 && hi-lo>=10){
                    const int mid=(lo+hi)/2;
                    int center=mid+((start+lo)&3)-1;
                    int width=std::max(1,(hi-lo)/6);
                    int offset=std::max(0,std::abs(n-center)-width);
                    int bench=2+std::abs(foot-3)+offset;

                    if(end-start>=10)bench=2+std::max({0,3-foot,foot-4})+offset;
                    h=std::min(h,bench);
                }
                return VertexHeight{x,y,h};

            };
            for(int t=start;t<=end;++t)
                for(int n=lo-2;n<=hi+2;++n){
                    Cell c=cell(t,n);
                    if(changes.contains(c)) continue;
                    auto [x,y]=c;
                    int tile=TileAt(*map.GetCellAt(x,y)),z=4;
                    if(t<start+3){
                        if(n<lo || n>hi) continue;
                    }else{
                        std::array<VertexHeight,4> v{vertex(x,y),vertex(x,y+1),vertex(x+1,y+1),vertex(x+1,y)};
                        z=VertexHeight::GetBasicHeight(v);
                        int type=VertexHeight::GetRampType(v,true);
                        if(type==-2) return false;
                        if(type>=0){
                            tile=CMapDataExt::GetRampIndex(0,type);
                            if(tile<0 || tile>=CMapDataExt::TileDataCount || !CMapDataExt::TileData[tile].TileBlockDatas ||
                               CMapDataExt::TileData[tile].TileBlockDatas[0].RampType!=type+1) return false;
                        }
                    }
                    if(!Add(c,tile,0,base+z)) return false;
                }
            ++rampCount;
            slopeBoundary.clear();
            Logger::Raw("[GlobalEditor] Half slope with two native transitions.\n");
            return true;
        }

        Mask protectedCells,forcedLips;
        unsigned issues=0;
        void MarkFailure(Cell c,const wchar_t* reason){
            ++issues;
            FlagProblem(window,c,reason?reason:L"局部拼接失败，已跳过");
            problem=nullptr;problemAt.reset();
        }
        void KeepHigh(Cell c){
            if(protectedCells.contains(c) || changes.contains(c) || !CMapData::Instance->IsCoordInMap(c.first,c.second))return;
            auto& old=*CMapData::Instance->GetCellAt(c.first,c.second);
            if(old.Height==base && IsFlatSingleTile(TileAt(old)) && old.Structure<0 && old.Terrain<0)
                if(Lift(c,4))forcedLips.insert(c);
        }
        bool Plan(const Draft& marks)
        {
            bool stone=false;
            cliffs = FirstTile("CliffSet");
            ramps = FirstTile("CliffRamps");
            slopes = FirstTile("RampBase");
            if (cliffs < 0)
                return Fail(L"当前剧场缺少悬崖、坡道或基础斜坡组。");
            auto& map = CMapData::Instance();
            int left = map.MapWidthPlusHeight, top = left, right = 0, bottom = 0;
            for (const auto& [cell, mark] : marks)
            {
                const auto* set = GroupAt(mark.group);
                if (!set || set->WaterCliff || (set->Type != V::Cliff && set->Type != V::CityCliff) || set->StartTile != cliffs)
                    return Fail(L"当前区域支持本剧场基础陆地悬崖或基础水泥高台。");
                const auto [x, y] = cell;
                if (!map.IsCoordInMap(x,y))
                    return Fail(L"轮廓超出地图。");
                if(set->Type==V::CityCliff) stone=true;
                if (base < 0)
                    base = map.GetCellAt(x,y)->Height;
                if (base > 10)base=-1;
                outline.insert(cell);
                left = std::min(left,x); right = std::max(right,x);
                top = std::min(top,y); bottom = std::max(bottom,y);
            }
            if (outline.empty())
                return Fail(L"请先画一段悬崖。");
            if(base<0)return Fail(L"所选地面都超过抬升上限");
            const bool regionMode=!marks.regions.empty() ||
                std::any_of(marks.begin(),marks.end(),[](const auto& e){return e.second.tool==Spray;});
            if(regionMode){
                upper=AreaOf(marks);
                const bool outside=!marks.exterior.empty();
                outline.clear();
                for(auto [x,y]:upper){
                    if(!map.IsCoordInMap(x,y)) return Fail(L"区域超出可用地图");
                    if(outside){
                        const auto& old=*map.GetCellAt(x,y);
                        if(old.Structure>=0 || old.Terrain>=0 || old.Unit>=0 || old.Aircraft>=0 ||
                            old.Infantry[0]>=0 || old.Infantry[1]>=0 || old.Infantry[2]>=0 ||
                            old.Height>10)
                            {protectedCells.emplace(x,y);MarkFailure({x,y},L"圈外障碍或高度越界，保留原格");continue;}
                    }
                    for(auto [dx,dy]:cardinal)
                        if(!upper.contains({x+dx,y+dy}) && map.IsCoordInMap(x+dx,y+dy)){
                            outline.emplace(x,y);
                            if(marks.gaps.contains({x,y})) slopeBoundary.emplace(x,y);
                            break;
                        }
                }
                if(outline.empty())return Fail(L"需要保留悬崖外缘");
                auto edge=*outline.begin();
                base=map.GetCellAt(edge.first,edge.second)->Height;
                if(base>10){
                    for(auto [a,b]:outline)if(map.GetCellAt(a,b)->Height<=10){base=map.GetCellAt(a,b)->Height;break;}
                    if(base>10)return Fail(L"外缘全部超过抬升上限");
                }
                for(auto c:upper){
                    if(protectedCells.contains(c))continue;
                    auto [x,y]=c;
                    auto& old=*map.GetCellAt(x,y);
                    int id=TileAt(old);
                    if(old.Height==base && IsFlatSingleTile(id) && CMapDataExt::TileData[id].Morphable &&
                       !old.TileSubIndex && !id)continue;
                    bool inner=true;
                    for(int dx=-1;dx<=1;++dx)for(int dy=-1;dy<=1;++dy)
                        if(!upper.contains({x+dx,y+dy}) && map.IsCoordInMap(x+dx,y+dy)) inner=false;
                    if(!inner){
                        if(old.Height!=base || !IsFlatSingleTile(id) || !CMapDataExt::TileData[id].Morphable){
                            protectedCells.insert(c);MarkFailure(c,L"外缘切到已有地形，保留原格");continue;
                        }
                        continue;
                    }
                    if(!slopeBoundary.empty() && old.Height==base && IsFlatSingleTile(id) && CMapDataExt::TileData[id].Morphable) continue;
                    if(!Lift(c,4)){protectedCells.insert(c);MarkFailure(c,problem);}
                }
                // Chamfer only a wide re-entrant notch. Preserve ramps, narrow
                // channels and the original outline of engineered platforms.
                if(!stone && slopeBoundary.empty()){
                    std::set<Cell> fillet;
                    for(auto [x,y]:outline) for(int dx:{-1,1}) for(int dy:{-1,1}){
                        int a=x+dx,b=y;
                        if(upper.contains({a,b}) || !upper.contains({x,b-dy}) ||
                           !upper.contains({a,b-dy}) || !upper.contains({a+dx,b-dy}) ||
                           !upper.contains({x,b+dy}) || !map.IsCoordInMap(a,b)) continue;
                        bool clear=true;
                        for(int i=0;i<3;++i) for(int j=0;j<3;++j)
                            if(upper.contains({a+i*dx,b+j*dy})) clear=false;
                        const auto& old=*map.GetCellAt(a,b);
                        if(clear && old.Height==base && old.Structure<0 && old.Terrain<0 &&
                           IsFlatSingleTile(TileAt(old)) && CMapDataExt::TileData[TileAt(old)].Morphable)
                            fillet.emplace(a,b);
                    }
                    for(auto c:fillet){upper.insert(c);outline.insert(c);}
                }
                for(auto& [c,m]:marks)
                    if(!upper.contains(c)) MarkFailure(c,L"独立崖线未计入区域，保留草稿");
            }
            if(!regionMode)
            for (const auto& [a,b] : marks.ramps)
            {
                if (!marks.contains(a) || !marks.contains(b))
                    return Fail(L"坡口端点已失效。");
                const int dx = b.first - a.first, dy = b.second - a.second;
                const int steps = std::max(std::abs(dx),std::abs(dy));
                for (int i=1; i<steps; ++i)
                {
                    Cell at{a.first+int(std::lround(double(dx)*i/steps)),
                        a.second+int(std::lround(double(dy)*i/steps))};
                    if (outline.insert(at).second)
                        slopeBoundary.insert(at);
                }
            }
            constexpr int dirs[][2]{{1,0},{-1,0},{0,1},{0,-1}};
            if(!regionMode){
            std::vector<Cell> outside{{left-1,top-1}};
            std::set<Cell> visited{outside.front()};
            for (size_t i=0; i<outside.size(); ++i)
            {
                const auto [x,y] = outside[i];
                for (auto& delta : dirs)
                {
                    const Cell n{x+delta[0],y+delta[1]};
                    if (n.first >= left-1 && n.first <= right+1 && n.second >= top-1 &&
                        n.second <= bottom+1 && !outline.contains(n) && visited.insert(n).second)
                        outside.push_back(n);
                }
            }
            for (int x=left; x<=right; ++x)
                for (int y=top; y<=bottom; ++y)
                    if (!visited.contains({x,y}))
                        upper.emplace(x,y);
            if (upper.size() <= outline.size())
            {
                if (!marks.ramps.empty())
                    return Fail(L"崖线与黑线没有围成闭合选区。");
                open = true;
                upper.clear();
                if (!OpenEdge(marks))
                    return false;
            }
            }
            Register(slopeBoundary);
            if(regionMode && !marks.intents.empty()){
                Mask unused;
                for(auto& [c,opt]:marks.intents)if(marks.gaps.contains(c))unused.insert(c);
                std::vector<Cell> touched(slopeBoundary.begin(),slopeBoundary.end());
                for(size_t i=0;i<touched.size();++i){
                    auto [x,y]=touched[i];
                    for(int a=x-1;a<=x+1;++a)for(int b=y-1;b<=y+1;++b)
                        if(unused.erase({a,b}))touched.emplace_back(a,b);
                }
                Register(unused,true);
            }
            // Trial the native cliff-mouth pair on a compatible straight edge.
            // A rejected mouth must leave all cells available to the slope pass.
            if(regionMode && !open && !slopeBoundary.empty()){
                for(int dir=0;dir<4;++dir){
                    auto before=changes;
                    if(HalfSlope(dir<2,(dir%2)?-1:1)){Bind(*requests.front().rim.begin(),before);break;}
                    changes.swap(before);problem=nullptr;problemAt.reset();
                }
            }
            // Fit each erased rim independently. Commit the one-cell adjustment
            // only if the native pieces and their approach fit on clear ground.
            if(regionMode && !open && !stone && marks.exterior.empty() && ramps>=0 && slopes>=0){
                Mask pending=slopeBoundary;
                while(!pending.empty()){
                    std::vector<Cell> run{*pending.begin()};
                    pending.erase(run.front());
                    for(size_t i=0;i<run.size();++i){
                        auto [x,y]=run[i];
                        for(int a=-1;a<=1;++a)for(int b=-1;b<=1;++b)
                            if(pending.erase({x+a,y+b})) run.emplace_back(x+a,y+b);
                    }
                    if(run.size()<3)continue;
                    const MouthIntent* intent=nullptr;
                    for(auto c:run)if(auto it=marks.intents.find(c);it!=marks.intents.end()){intent=&it->second;break;}
                    int flex=intent?intent->flex:3;
                    bool fitted=false;
                    Mask rim(run.begin(),run.end());
                    bool curved=false;
                    for(int axis=0;axis<2;++axis){
                        int mn=INT_MAX,mx=0;
                        for(auto [x,y]:rim){int n=axis?x:y;mn=std::min(mn,n);mx=std::max(mx,n);}
                        if(mx-mn<=2){curved=false;break;}
                        curved=true;
                    }
                    if(curved && !intent){
                        auto before=changes;
                        if(CurvedMouth(rim)){
                            Bind(*rim.begin(),before);
                            for(auto c:rim)slopeBoundary.erase(c);
                            continue;
                        }
                        changes.swap(before);problem=nullptr;problemAt.reset();
                    }
                    for(int axis=0;axis<2;++axis){
                        auto at=[&](int t,int n)->Cell{return axis?Cell{t,n}:Cell{n,t};};
                        int lo=INT_MAX,hi=0,mn=INT_MAX,mx=0;
                        for(auto [x,y]:run){
                            int t=axis?x:y,n=axis?y:x;
                            lo=std::min(lo,t);hi=std::max(hi,t);
                            mn=std::min(mn,n);mx=std::max(mx,n);
                        }
                        if(hi-lo<2 || mx-mn>5 || (intent && axis!=intent->axis))continue;
                        int mid=(lo+hi)/2,edge=(mn+mx)/2;
                        int sign=upper.contains(at(mid,edge-3))?1:-1;
                        // Allow the approach to occupy up to three erased cells
                        // near a bend. Restore those cells as cliff, never as holes.
                        if(intent)sign=intent->sign;
                        struct Fit {int cost,l,r,n;};
                        std::vector<Fit> fits;
                        for(int dl=-flex;dl<=flex;++dl)for(int dr=-flex;dr<=flex;++dr){
                            int l=lo+dl,r=hi-dr;
                            if(r-l<5 || l>hi || r<lo || std::max(0,dl)+std::max(0,dr)>(hi-lo+1)/2)continue;
                            for(int n=mn-2;n<=mx+2;++n){
                                int cost=(std::abs(dl)+std::abs(dr))*4;
                                bool fitsHere=true;
                                for(int t=l-2;t<=r+2 && fitsHere;++t){
                                    if(!upper.contains(at(t,n-2*sign)) || upper.contains(at(t,n+2*sign)) ||
                                        (!upper.contains(at(t,n)) && upper.contains(at(t,n+sign))))fitsHere=false;
                                    if(!upper.contains(at(t,n)))++cost;
                                    if(!upper.contains(at(t,n-sign)))cost+=2;
                                    if(upper.contains(at(t,n+sign)))cost+=3;
                                    for(int k=-2;k<=2;++k){
                                        auto c=at(t,n+k);
                                        if(slopeBoundary.contains(c)&&!rim.contains(c))fitsHere=false;
                                    }
                                }
                                if(!flex && cost)continue;
                                if(intent)cost+=6*std::abs(n-edge-sign*std::clamp(intent->depth-4,-1,2));
                                if(fitsHere)fits.push_back({cost,l,r,n});
                            }
                        }
                        std::stable_sort(fits.begin(),fits.end(),[](auto a,auto b){return a.cost<b.cost;});
                        int skip=intent?intent->choice:0;
                        for(int pass=0;pass<2 && !fitted;++pass){
                        if(pass && (!intent||!intent->choice))break;
                        if(pass)skip=0;
                        for(auto fit:fits){
                        lo=fit.l;hi=fit.r;edge=fit.n;
                        bool ok=true;
                        Mask add,remove;
                        for(int t=lo-2;t<=hi+2 && ok;++t){
                            for(int k=-2;k<=2;++k){
                                Cell c=at(t,edge+sign*k);
                                auto [x,y]=c;
                                if(!map.IsCoordInMap(x,y)||changes.contains(c)){ok=false;break;}
                                auto& old=*map.GetCellAt(x,y);
                                int id=TileAt(old);
                                if(old.Height!=base || old.Structure>=0 || old.Terrain>=0 ||
                                   old.Unit>=0 || old.Aircraft>=0 || old.Infantry[0]>=0 ||
                                   old.Infantry[1]>=0 || old.Infantry[2]>=0 ||
                                   !IsFlatSingleTile(id)||!CMapDataExt::TileData[id].Morphable){ok=false;break;}
                                if(upper.contains(c)==(k<=0))continue;
                                if(k!=0 && k!=1 && k!=-1){ok=false;break;}
                                (k<=0?add:remove).insert(c);
                            }
                        }
                        if(!ok)continue;
                        auto before=changes;
                        Mask saved=outline;
                        upper.insert(add.begin(),add.end());
                        for(auto c:remove)upper.erase(c);
                        for(int t=lo-3;t<=hi+3;++t)for(int k=-2;k<=2;++k){
                            auto c=at(t,edge+k);
                            outline.erase(c);
                            if(upper.contains(c))for(auto [dx,dy]:cardinal)
                                if(map.IsCoordInMap(c.first+dx,c.second+dy) && !upper.contains({c.first+dx,c.second+dy})){outline.insert(c);break;}
                        }
                        int oldCount=rampCount;
                        bool placed=Ramp(at(lo-1,edge),at(hi+1,edge));
                        if(placed && !skip){
                            Bind(run.front(),before);
                            fitted=true;
                            EditorTrace::Log(L"P14 先坡后崖 轴=%d 方向=%d 区间=%d..%d 边=%d 备选=%u 外延=%u 内收=%u",axis,sign,lo,hi,edge,unsigned(fits.size()),unsigned(add.size()),unsigned(remove.size()));
                            for(auto c:run)slopeBoundary.erase(c);
                            Logger::Raw("[GlobalEditor] P14 fitted native mouth.\n");
                            break;
                        }
                        if(placed)--skip;
                        rampCount=oldCount;
                        for(auto c:add)upper.erase(c);
                        upper.insert(remove.begin(),remove.end());
                        outline.swap(saved);changes.swap(before);problem=nullptr;problemAt.reset();
                        }
                        }
                        if(fitted)break;
                    }
                    if(!fitted && (!curved || intent) && flex){
                        auto before=changes;int old=rampCount;
                        if(CurvedMouth(rim)){
                            Bind(*rim.begin(),before);
                            for(auto c:rim)slopeBoundary.erase(c);
                        }else{changes.swap(before);rampCount=old;problem=nullptr;problemAt.reset();}
                    }
                }
            }
            auto gaps=marks.ramps;
            // Spray has no stroke-ordered outline. Find maximal straight runs
            // of erased rim cells bounded by two surviving brush cells.
            if(regionMode && !slopeBoundary.empty()){
                for(auto [x,y]:slopeBoundary)
                    for(int axis=0;axis<2;++axis){
                        auto at=[&](int i){return Cell{x+(axis?i:0),y+(axis?0:i)};};
                        auto endpoint=[&](Cell c){
                            return outline.contains(c) && !marks.gaps.contains(c);
                        };
                        if(!endpoint(at(-1))) continue;
                        int n=1;
                        while(slopeBoundary.contains(at(n))) ++n;
                        if(n>=7 && endpoint(at(n))) gaps.emplace_back(at(-1),at(n));
                    }
            }
            std::set<Cell> handled;
            if (!open && ramps>=0 && slopes>=0)
                for (const auto& [a,b] : gaps)
                {
                    auto before=changes;
                    if (Ramp(a,b))
                    {
                        Cell first{a.first+(b.first>a.first)-(b.first<a.first),a.second+(b.second>a.second)-(b.second<a.second)};
                        if(!slopeBoundary.contains(first))requests.push_back({Mask{first}});
                        Bind(first,before);
                        handled.insert(a);
                        handled.insert(b);
                        for (const auto& [at,tile] : changes)
                            if (!before.contains(at))
                                slopeBoundary.erase(at);
                    }
                    else
                    {
                        changes.swap(before);
                        problem=nullptr;
                        problemAt.reset();
                    }
                }
            if (ramps>=0)
                for (Cell end : CliffEndpoints(marks))
                {
                    if (handled.contains(end) || marks.at(end).tool==Spray)
                        continue;
                    const auto& mark=marks.at(end);
                    std::optional<Cell> inside;
                    unsigned best=~0u;
                    for (const auto& [cell,other] : marks)
                    {
                        if (other.stroke!=mark.stroke || cell==end ||
                            std::max(std::abs(cell.first-end.first),std::abs(cell.second-end.second))>1)
                            continue;
                        const unsigned distance=std::max(other.order,mark.order)-std::min(other.order,mark.order);
                        if (distance<best)
                        {
                            best=distance;
                            inside=cell;
                        }
                    }
                    auto beforeEnd=changes;
                    requests.push_back({Mask{end},{},true});
                    if (!inside || !EndMouth(end,*inside))
                        unresolvedMouths.push_back(end);
                    else Bind(end,beforeEnd);
                }
            if (!open)
            {
                if(regionMode&&!stone)for(auto& req:requests)TryFailed(req);
                std::map<Cell,int> band;
                // Extend only exposed slope toes. The painted plateau and the
                // surviving cliff outline stay independent of this support mask.
                Mask apron;
                auto clearToe=[&](Cell c){
                    auto [x,y]=c;
                    if(!map.IsCoordInMap(x,y) || changes.contains(c) || protectedCells.contains(c) ||
                       upper.contains(c) || apron.contains(c))return false;
                    const auto& old=*map.GetCellAt(x,y);
                    int id=TileAt(old);
                    if(old.Height!=base || old.Structure>=0 || old.Terrain>=0 || old.Unit>=0 ||
                       old.Aircraft>=0 || old.Infantry[0]>=0 || old.Infantry[1]>=0 || old.Infantry[2]>=0 ||
                       !IsFlatSingleTile(id) || !CMapDataExt::TileData[id].Morphable)return false;
                    for(auto [dx,dy]:cardinal){
                        Cell n{x+dx,y+dy};
                        if((upper.contains(n) && !slopeBoundary.contains(n)) || changes.contains(n))return false;
                    }
                    return true;
                };
                if(regionMode && !stone){
                    for(auto [x,y]:slopeBoundary)for(auto [dx,dy]:cardinal){
                        if(!upper.contains({x-dx,y-dy}))continue;
                        for(int step=1;step<=2;++step){
                            Cell dest{x+step*dx,y+step*dy};
                            if(apron.contains(dest))continue;
                            if(!clearToe(dest))break;
                            apron.insert(dest);
                        }
                    }
                }
                auto support=[&](Cell c){return upper.contains(c)||apron.contains(c);};
                Mask row;
                auto seed=[&](Cell c){
                    for(auto [dx,dy]:cardinal)
                        if(!support({c.first+dx,c.second+dy})){row.insert(c);break;}
                };
                for(auto c:slopeBoundary)seed(c);
                for(auto c:apron)seed(c);
                if(!apron.empty())EditorTrace::Log(L"坡脚外伸 候选格=%u 直向扩展两格",unsigned(apron.size()));
                for (int rise=0; rise<4; ++rise)
                {
                    std::set<Cell> next;
                    for (const auto& [x,y] : row)
                    {
                        if (!band.try_emplace({x,y},rise).second)
                            continue;
                        for (const auto& delta : dirs)
                        {
                            Cell neighbor{x+delta[0],y+delta[1]};
                            if (support(neighbor) && (!outline.contains(neighbor) || slopeBoundary.contains(neighbor)))
                                next.insert(neighbor);
                        }
                    }
                    row=std::move(next);
                }
                for (const auto& [at,rise] : band)
                {
                    const auto [x,y]=at;
                    const auto& old=*map.GetCellAt(x,y);
                    if (!IsFlatSingleTile(TileAt(old)) || !CMapDataExt::TileData[TileAt(old)].Morphable)
                        continue;
                    if(changes.contains(at))continue;
                    auto v=[&](int a,int b){
                        int z=4;
                        for(int i=-1;i<=0;++i)for(int j=-1;j<=0;++j){
                            Cell c{a+i,b+j};
                            if(!support(c))z=0;
                            else if(auto it=band.find(c);it!=band.end())z=std::min(z,it->second+1);
                        }
                        return VertexHeight{a,b,z};
                    };
                    std::array<VertexHeight,4> corners{v(x,y),v(x,y+1),v(x+1,y+1),v(x+1,y)};
                    int type=VertexHeight::GetRampType(corners,true);
                    int id=type<0?TileAt(old):CMapDataExt::GetRampIndex(0,type);
                    if(type!=-2 && id>=0 && id<CMapDataExt::TileDataCount &&
                       CMapDataExt::TileData[id].TileBlockDatas &&
                       CMapDataExt::TileData[id].TileBlockDatas[0].RampType==type+1){
                        if(!Add(at,id,0,base+VertexHeight::GetBasicHeight(corners)))MarkFailure(at,problem);
                    }else if(Add(at,TileAt(old),0,base+rise))legacySlope.insert(at);else MarkFailure(at,problem);
                    slopeCells.insert(at);
                }
            }

            const int group = CINI::CurrentTheater->GetInteger("General", "CliffSet", -1);
            // Only substitute native variants whose occupied cells and heights match.
            auto sameShape=[&](int a,int b){
                if(a<0 || b<0 || a>=CMapDataExt::TileDataCount || b>=CMapDataExt::TileDataCount) return false;
                const auto& u=CMapDataExt::TileData[a];
                const auto& v=CMapDataExt::TileData[b];
                if(u.TileSet!=group || v.TileSet!=group || u.Width!=v.Width || u.Height!=v.Height ||
                    !u.TileBlockDatas || !v.TileBlockDatas || u.Width*u.Height>u.TileBlockCount ||
                    v.Width*v.Height>v.TileBlockCount) return false;
                for(int i=0;i<u.Width*u.Height;++i){
                    const auto& p=u.TileBlockDatas[i]; const auto& q=v.TileBlockDatas[i];
                    if(bool(p.ImageData)!=bool(q.ImageData) || (p.ImageData && (p.Height!=q.Height || p.RampType!=q.RampType))) return false;
                }
                return true;
            };
            std::map<int,int> lastVariant;
            auto variant=[&](int offset,int count,int x,int y){
                unsigned seed=unsigned(x)*73856093u ^ unsigned(y)*19349663u;
                seed^=seed>>16; seed*=0x7feb352du; seed^=seed>>15;
                if(stone && offset<22) return cliffs+offset;
                // Adjacent front faces are diagonal in map coordinates, and
                // are not necessarily consecutive in the traversal order.
                if(offset==11 && count==3){
                    auto neighbour=[&](int dx,int dy){
                        auto it=changes.find({x+dx,y+dy});
                        return it==changes.end() ? -1 : it->second.index;
                    };
                    int left=neighbour(-1,1),right=neighbour(1,-1);
                    int best=-1,score=100;
                    for(int i=0;i<count;++i){
                        int n=offset+int((seed+i)%count),idx=cliffs+n;
                        if(!sameShape(cliffs+offset,idx)) continue;
                        int cost=10*((left==idx)+(right==idx))+
                            2*((neighbour(-2,2)==idx)+(neighbour(2,-2)==idx))+(lastVariant[offset]==n);
                        if(cost<score){score=cost;best=n;}
                    }
                    if(best>=0){lastVariant[offset]=best;return cliffs+best;}
                }
                for(int i=0;i<count;++i){
                    int n=offset+int((seed+i)%count);
                    if(lastVariant[offset]!=n && sameShape(cliffs+offset,cliffs+n)){
                        lastVariant[offset]=n;return cliffs+n;
                    }
                }
                return cliffs+offset;
            };
            // An isolated one-cell spur has no room for opposing cliff faces.
            // End the wall at its supported root, keeping channels and bridges.
            if(regionMode && !open && !stone){
                Mask trim;
                for(auto [x,y]:outline){
                    Cell c{x,y},root{};
                    if(!upper.contains(c)||changes.contains(c)||slopeBoundary.contains(c)||
                       protectedCells.contains(c))continue;
                    int count=0;
                    for(auto [dx,dy]:cardinal){
                        Cell n{x+dx,y+dy};
                        if(!map.IsCoordInMap(n.first,n.second)){count=4;break;}
                        if(upper.contains(n)){++count;root=n;}
                    }
                    if(count!=1 || changes.contains(root) || slopeBoundary.contains(root) ||
                       protectedCells.contains(root))continue;
                    int support=0;
                    for(auto [dx,dy]:cardinal)if(upper.contains({root.first+dx,root.second+dy}))++support;
                    if(support==4)trim.insert(c);
                }
                for(auto c:trim){
                    upper.erase(c);outline.erase(c);
                    for(auto [dx,dy]:cardinal){
                        Cell n{c.first+dx,c.second+dy};
                        if(upper.contains(n))outline.insert(n);
                    }
                    MarkFailure(c,L"单格尖端无法容纳两面悬崖，崖线已向内收一格");
                }
            }
            for (const auto& [x,y] : upper)
            {
                if (protectedCells.contains({x,y}) || changes.contains({x,y}) || slopeBoundary.contains({x,y}))
                    continue;
                // The exterior of the playable diamond is not a lower terrace.
                auto exposed=[&](int a,int b){
                    return (!regionMode || map.IsCoordInMap(a,b)) && !upper.contains({a,b});
                };
                bool east=exposed(x+1,y),south=exposed(x,y+1);
                bool west=exposed(x-1,y),north=exposed(x,y-1);
                // A reentrant corner shares one low cell between two faces.
                // Use a full inner corner rather than overlapping two straight pieces.
                if(regionMode && !east && !south && !west && !north &&
                    map.IsCoordInMap(x+1,y+1) && upper.contains({x+1,y}) && upper.contains({x,y+1}) &&
                    !upper.contains({x+1,y+1}) && !slopeBoundary.contains({x+1,y}) &&
                    !slopeBoundary.contains({x,y+1}) && !changes.contains({x+1,y}) &&
                    !changes.contains({x,y+1}) && !changes.contains({x+1,y+1})){
                    // Keep the three upper cells free of the back-cliff rock overlay.
                    for(Cell c:{Cell{x,y},Cell{x+1,y},Cell{x,y+1}}){
                        const auto& old=*CMapData::Instance->GetCellAt(c.first,c.second);
                        if(!Add(c,TileAt(old),0,base+4))MarkFailure(c,problem);
                    }
                    if(!Piece(variant(11,3,x,y),group,x+1,y+1))MarkFailure({x+1,y+1},problem);
                    continue;
                }
                if (open && outline.contains({x,y}))
                {
                    if (outline.contains({x,y-1}) || outline.contains({x,y+1}))
                        north = south = false;
                    if (outline.contains({x-1,y}) || outline.contains({x+1,y}))
                        east = west = false;
                }
                if (open && !outline.contains({x,y}))
                {
                    if (!Add({x,y},TileAt(*CMapData::Instance->GetCellAt(x,y)),0,base+4))
                        return false;
                    continue;
                }
                if (!open && ((east && west) || (north && south)))
                {
                    MarkFailure({x,y},L"高台过窄，已尝试平滑衔接，请检查尖端");
                    KeepHigh({x,y});
                    continue;
                }
                if (east || south || west || north)
                {
                    const int offset = east && south ? 8 : east ? 7 : south ? 17 : west ? 29 : 25;
                    int tile=cliffs+offset;
                    if(regionMode){
                        if(offset==8){
                            // Bevel an exposed tip by one cell. A short face is based
                            // at the lower level, so it replaces the tip itself.
                            bool bevel=!open && !west && !north && upper.contains({x-1,y-1});
                            for(Cell c:{Cell{x-1,y},Cell{x,y-1},Cell{x+1,y},Cell{x,y+1}}){
                                if(slopeBoundary.contains(c)) bevel=false;
                                if(auto it=changes.find(c);it!=changes.end() &&
                                    (it->second.z!=base+4 || (ramps>=0 && it->second.index>=ramps && it->second.index<ramps+10))) bevel=false;
                            }
                            int face=bevel ? variant(11,3,x,y) : -1;
                            if(face>=0 && sameShape(face,face)){
                                const auto& shortFace=CMapDataExt::TileData[face];
                                bevel=shortFace.Width==1 && shortFace.Height==1 &&
                                    shortFace.TileBlockDatas[0].ImageData &&
                                    shortFace.TileBlockDatas[0].Height==0 && !shortFace.TileBlockDatas[0].RampType;
                            }else bevel=false;
                            tile=bevel ? face : variant(8,3,x,y);
                        }
                        if(offset==7 || offset==17){
                            bool e=offset==7;
                            Cell next{x+!e,y+e},foot{x+1,y+1};
                            // Leave a short end piece before each bend or ramp mouth.
                            auto straight=[&](int i){
                                Cell q{x+i*int(!e),y+i*int(e)};
                                return upper.contains(q) && !slopeBoundary.contains(q) &&
                                    upper.contains({q.first-int(e),q.second-int(!e)}) &&
                                    !upper.contains({q.first+int(e),q.second+int(!e)}) &&
                                    !slopeBoundary.contains({q.first+int(e),q.second+int(!e)});
                            };
                            bool pair=straight(-1) && straight(2) && !changes.contains({x+2*int(!e),y+2*int(e)}) &&
                                upper.contains(next) && !upper.contains(foot) &&
                                !changes.contains(next) && !changes.contains(foot) &&
                                !slopeBoundary.contains(next) &&
                                upper.contains({next.first+!e,next.second+e}) &&
                                upper.contains({next.first-int(e),next.second-int(!e)});
                            if(pair){
                                int first=e?4:14;
                                int candidate=variant(first,3,x,y);
                                if(candidate<CMapDataExt::TileDataCount && sameShape(candidate,candidate)){
                                    const auto& d=CMapDataExt::TileData[candidate];
                                    bool match=d.Width==2 && d.Height==2;
                                    for(int i=0;match && i<4;++i)
                                        match=d.TileBlockDatas[i].ImageData && d.TileBlockDatas[i].Height==((e?i/2:i%2)?0:4);
                                    if(match) tile=candidate;
                                }
                            }
                            // Unpaired faces retain the short single-span pieces (56 / 66 in TEMPERATE).
                        }
                        if(!open && (offset==25 || offset==29)){
                            // Native top-right and top-left runs have different ports.
                            if(west && north){
                                tile=variant(28,2,x,y);
                            } else {
                                int single=west?25:37, first=west?22:34;
                                auto at=[&](int i)->Cell{return {x+(west?0:i),y+(west?i:0)};};
                                auto backRun=[&](int i){
                                    auto [a,b]=at(i);
                                    return upper.contains({a,b}) && !slopeBoundary.contains({a,b}) &&
                                        !upper.contains({a-int(west),b-int(north)}) &&
                                        upper.contains({a+int(west),b+int(north)}) &&
                                        upper.contains(at(i-1)) && upper.contains(at(i+1));
                                };
                                if(sameShape(cliffs+25,cliffs+single)) tile=cliffs+single;
                                if(backRun(0) && backRun(1) && !changes.contains(at(1))){
                                    int pair=variant(first,3,x,y);
                                    if(sameShape(pair,pair)){
                                        const auto& d=CMapDataExt::TileData[pair];
                                        if(d.Width==(west?2:1) && d.Height==(west?1:2) &&
                                            d.TileBlockDatas[0].ImageData && d.TileBlockDatas[1].ImageData &&
                                            d.TileBlockDatas[0].Height==4 && d.TileBlockDatas[1].Height==4)
                                            tile=pair;
                                    }
                                }
                            }
                        }
                    }
                    if (!Piece(tile,group,x,y)){
                        if(open)return false;
                        auto where=problemAt.value_or(Cell{x,y});
                        bool boundary=!map.IsCoordInMap(where.first,where.second);
                        EditorTrace::Log(L"崖块失败 tile=%d 锚点=(%d,%d) 子格=(%d,%d) 原因=%ls",tile,x,y,where.first,where.second,problem?problem:L"未知");
                        MarkFailure({x,y},boundary ? L"崖块子格越出地图边界，已保留图内高度" :
                            (problem?problem:L"崖块无法拼接，已保留图内高度"));
                        KeepHigh({x,y});
                        problem=nullptr;problemAt.reset();
                    }
                }
                else if (!Add({x,y}, TileAt(*CMapData::Instance->GetCellAt(x,y)), 0, base+4))
                    MarkFailure({x,y},problem);
            }
            // Re-entrant corners may claim a high cell before its second face
            // is visited. Audit the final high/low boundary, not the input loop.
            if(regionMode && !open && !stone){
                auto protectedCell=[&](Cell c){
                    auto it=changes.find(c);
                    if(slopeCells.contains(c) || slopeBoundary.contains(c)) return true;
                    if(it==changes.end()) return false;
                    int id=it->second.index;
                    return id<0 || (ramps>=0 && id>=ramps && id<ramps+10) ||
                        CMapDataExt::TileData[id].TileSet==CMapDataExt::RampBase;
                };
                auto high=[&](Cell c){
                    auto it=changes.find(c);
                    return it!=changes.end() && it->second.z==base+4;
                };
                std::set<Cell> feet;
                for(auto& [c,v]:changes) if(v.z==base+4){
                    auto [x,y]=c;
                    for(auto foot:{Cell{x+1,y},Cell{x,y+1}})
                        if(!changes.contains(foot) && !protectedCell(c)) feet.insert(foot);
                }
                int fixed=0,pairs=0;
                for(auto [x,y]:feet){
                    if(!map.IsCoordInMap(x,y)) continue;
                    const auto& old=*map.GetCellAt(x,y);
                    if(old.Structure>=0 || old.Terrain>=0 || old.Height!=base ||
                        !IsFlatSingleTile(TileAt(old)) || !CMapDataExt::TileData[TileAt(old)].Morphable) continue;
                    Cell left{x-1,y},right{x,y-1};
                    if(protectedCell(left)||protectedCell(right)||protectedCell({x,y})) continue;
                    bool a=high(left),b=high(right);
                    if(a && b){
                        if(!Piece(variant(11,3,x,y),group,x,y)){MarkFailure({x,y},problem);continue;}
                    }else{
                        Cell lip=a?left:right;
                        auto it=changes.find(lip);
                        if(it==changes.end() || !IsFlatSingleTile(it->second.index) ||
                           !CMapDataExt::TileData[it->second.index].Morphable) continue;
                        auto saved=it->second;
                        changes.erase(it);
                        if(!Piece(cliffs+(a?7:17),group,lip.first,lip.second)){
                            changes.emplace(lip,saved);
                            MarkFailure({x,y},problem);continue;
                        }
                    }
                    ++fixed;
                }
                // If a long straight wall occupies an inside corner, split it
                // into complete short pieces before placing the single face.
                std::vector<Cell> joints;
                for(auto& [c,v]:changes){
                    auto [x,y]=c;
                    int k=v.index-cliffs;
                    if(v.z==base && ((k>=4 && k<=7) || (k>=14 && k<=17)) &&
                       !protectedCell({x-1,y}) && !protectedCell({x,y-1}) && high({x-1,y}) && high({x,y-1})) joints.push_back(c);
                }
                for(auto [x,y]:joints){
                    auto& low=changes.at({x,y});
                    int k=low.index-cliffs;
                    bool e=k<=7;
                    Cell lip{x-e,y-!e};
                    if(k!=7 && k!=17){
                        int step=(e?low.sub%2:low.sub/2)?-1:1;
                        Cell l{x+step*!e,y+step*e},h{l.first-e,l.second-!e};
                        if(!changes.contains(l) || !changes.contains(h) ||
                            changes.at(l).index!=low.index || changes.at(h).index!=low.index) continue;
                        changes.at(l)=Tile{cliffs+(e?7:17),1,base};
                        changes.at(h)=Tile{cliffs+(e?7:17),0,base+4};
                    }
                    changes.at(lip)=Tile{TileAt(*map.GetCellAt(lip.first,lip.second)),0,base+4};
                    low=Tile{variant(11,3,x,y),0,base};
                }
                // Only adjacent complete straight pieces can be merged. The
                // superficially similar end caps have different connection ports.
                for(auto& [c,v]:changes){
                    if(v.z!=base+4 || v.sub!=0 || (v.index!=cliffs+7 && v.index!=cliffs+17)) continue;
                    auto [x,y]=c;
                    bool e=v.index==cliffs+7;
                    Cell next{x+!e,y+e},low{x+e,y+!e},end{x+1,y+1};
                    auto part=[&](Cell q,int sub){
                        auto it=changes.find(q);
                        return it!=changes.end() && it->second.index==v.index && it->second.sub==sub;
                    };
                    if(!part(next,0) || !part(low,1) || !part(end,1)) continue;
                    int idx=variant(e?4:14,3,x,y);
                    if(!sameShape(idx,idx)) continue;
                    const auto& data=CMapDataExt::TileData[idx];
                    if(data.Width!=2 || data.Height!=2) continue;
                    bool ok=true;
                    for(int i=0;i<4;++i){
                        const auto& block=data.TileBlockDatas[i];
                        if(!block.ImageData || block.Height!=((e?i/2:i%2)?0:4) || block.RampType) ok=false;
                    }
                    if(!ok) continue;
                    for(int i=0;i<4;++i){
                        auto& partTile=changes.at({x+i/2,y+i%2});
                        partTile.index=idx;partTile.sub=i;
                    }
                    ++pairs;
                }
                // Only merge diagonal steps inside a sustained straight run.
                std::vector<Cell> diagonal;
                for(const auto& [c,v]:changes){
                    if(v.z!=base+4 || v.sub!=0 || (v.index!=cliffs+7 && v.index!=cliffs+17)) continue;
                    auto [x,y]=c;
                    bool ok=true;
                    for(int j:{-1,1,2}){
                        auto it=changes.find({x+j,y+j});
                        if(it==changes.end() || it->second.index!=v.index || it->second.sub!=0) ok=false;
                    }
                    if(ok) diagonal.push_back(c);
                }
                for(auto [x,y]:diagonal){
                    int src=changes.at({x,y}).index;
                    if(src!=cliffs+7 && src!=cliffs+17) continue;
                    bool e=src==cliffs+7;
                    int idx=variant(e?2:18,2,x,y);
                    if(!sameShape(idx,idx)) continue;
                    const auto& data=CMapDataExt::TileData[idx];
                    if(data.Height!=(e?3:2) || data.Width!=(e?2:3)) continue;
                    bool ok=true;
                    int count=0;
                    for(int i=0;i<6;++i){
                        auto& b=data.TileBlockDatas[i];
                        if(!b.ImageData) continue;
                        ++count;
                        auto it=changes.find({x+i/data.Width,y+i%data.Width});
                        if(it==changes.end() || it->second.index!=src || it->second.z!=base+b.Height || b.RampType) ok=false;
                    }
                    if(ok && count==4){
                        for(int i=0;i<6;++i) if(data.TileBlockDatas[i].ImageData){
                            auto& v=changes.at({x+i/data.Width,y+i%data.Width});
                            v.index=idx;v.sub=i;
                        }
                    }
                }
                char line[120]{};
                sprintf_s(line,"[GlobalEditor] Cliff boundary: %d gaps filled, %d straight pairs.\n",fixed,pairs);
                Logger::Raw(line);
            }
            // Match the two lower faces at a shared upper vertex. Use the
            // theatre's own inner corners, with the same one-cell height.
            if(regionMode && !open){
                auto offsetAt=[&](Cell c){
                    auto it=changes.find(c);
                    return it==changes.end() ? -1 : it->second.index-cliffs;
                };
                auto shortWall=[&](Cell c){
                    int n=offsetAt(c);
                    return n>=11 && n<=13 && changes.at(c).z==base;
                };
                const bool bottom=sameShape(cliffs+25,cliffs+33);
                const bool top=sameShape(cliffs+25,cliffs+32);
                // Standard URBAN stone caps use the clear concrete floor. PaveTile is red brick.
                for(auto& [c,v]:changes){
                    auto [x,y]=c;
                    if(v.z!=base+4 || slopeBoundary.contains(c) || !IsFlatSingleTile(v.index) ||
                        !CMapDataExt::TileData[v.index].Morphable) continue;
                    int l=offsetAt({x-1,y}),r=offsetAt({x,y-1});
                    if(bottom && shortWall({x+1,y}) && shortWall({x,y+1}))
                        v.index=cliffs+33;
                    else if(top && !upper.contains({x-1,y-1}) && l>=34 && l<=37 && r>=22 && r<=25)
                        v.index=cliffs+32;
                    else if(stone && IsFlatSingleTile(0))
                        v.index=0;
                }
            }
            return true;
        }

        // Only ordinary terrain shares a continuous height field. A cliff can
        // separate two nearby vertices even when both appear in this patch.
        void JoinSlopeEdges()
        {
            slopeCells.insert(forcedLips.begin(),forcedLips.end());
            if((slopeCells.empty() && brushZone.empty()) || base<0 || base>10)return;
            auto& map=CMapData::Instance();
            using Heights=std::array<int,4>;
            auto heights=[&](Cell c)->std::optional<Heights>{
                auto [x,y]=c;
                if(!map.IsCoordInMap(x,y))return {};
                const auto& old=*map.GetCellAt(x,y);
                int id=TileAt(old),z=old.Height;
                if(auto it=changes.find(c);it!=changes.end()){
                    if(it->second.index>=0)id=it->second.index;
                    z=it->second.z;
                }
                if(id<0 || id>=CMapDataExt::TileDataCount)return {};
                const auto& td=CMapDataExt::TileData[id];
                if(td.Width!=1 || td.Height!=1 || !td.TileBlockDatas || !td.TileBlockCount ||
                   !td.TileBlockDatas[0].ImageData || td.TileBlockDatas[0].Height)return {};
                int k=td.TileBlockDatas[0].RampType;
                if(!k && !td.Morphable)return {};
                if(k<0 || k>int(RampTypes.size()))return {};
                auto r=k?RampTypes[k-1]:RampInfo{};
                return Heights{z+r.top,z+r.right,z+r.bottom,z+r.left};
            };
            constexpr Cell corners[]={{0,0},{0,1},{1,1},{1,0}};
            constexpr Cell side[]={{-1,0},{0,1},{1,0},{0,-1}};
            auto neighbor=[&](Cell c,int i){return Cell{c.first+side[i].first,c.second+side[i].second};};
            auto editable=[&](Cell c){
                if(protectedCells.contains(c) || !heights(c))return false;
                if(!brushZone.contains(c) && !upper.contains(c) && !slopeCells.contains(c)){
                    bool close=false;
                    for(int i=-2;i<=2 && !close;++i)for(int j=-2;j<=2;++j)
                        if(upper.contains({c.first+i,c.second+j})){close=true;break;}
                    if(!close)return false;
                }
                auto& old=*map.GetCellAt(c.first,c.second);
                if(old.Structure>=0 || old.Terrain>=0 || old.Unit>=0 || old.Aircraft>=0 ||
                    old.Infantry[0]>=0 || old.Infantry[1]>=0 || old.Infantry[2]>=0)return false;
                if(!slopeCells.contains(c) && changes.contains(c) &&
                   changes.at(c).index>=0 && !IsFlatSingleTile(changes.at(c).index))return false;
                if(repairing)return slopeCells.contains(c);
                return IsFlatSingleTile(TileAt(old)) && old.Height==base;
            };
            auto mismatch=[&](Cell c,int i){
                auto a=heights(c),b=heights(neighbor(c,i));
                return a && b && ((*a)[i]!=(*b)[(i+3)%4] || (*a)[(i+1)%4]!=(*b)[(i+2)%4]);
            };
            Mask patch;
            int before=0;
            for(auto c:slopeCells)for(int i=0;i<4;++i)if(mismatch(c,i)){
                Cell n=neighbor(c,i);
                if(!slopeCells.contains(n)||c<n)++before;
                if(editable(c))patch.insert(c);
                if(editable(n))patch.insert(n);
            }
            // Resolve ordinary ground only. Existing multi-cell shoulders are barriers.
            for(auto c:brushZone)if(editable(c))patch.insert(c);
            if(!before&&patch.empty())return;
            Mask front=patch;
            for(int step=0;step<5;++step){
                Mask next;
                for(auto c:front)for(int i=0;i<4;++i){
                    Cell n=neighbor(c,i);
                    if(!patch.contains(n)&&editable(n)){patch.insert(n);next.insert(n);}
                }
                front.swap(next);
            }
            struct Node {int lo=0,hi=4,sum=0,count=0,z=0;};
            // When opposite quadrants meet only at one point across a cliff,
            // their corners belong to different surfaces.
            std::map<std::pair<Cell,int>,Node> field;
            std::vector<std::pair<Node*,Node*>> edges;
            auto key=[&](Cell c,int i){return Cell{c.first+corners[i].first,c.second+corners[i].second};};
            auto node=[&](Cell c,int i)->Node&{
                bool isolated=!patch.contains(neighbor(c,i)) && !patch.contains(neighbor(c,(i+3)%4));
                return field[{key(c,i),isolated?i+1:0}];
            };
            auto pin=[&](Node& a,int z){a.lo=std::max(a.lo,z-base);a.hi=std::min(a.hi,z-base);};
            for(auto c:patch){
                auto v=*heights(c);
                for(int i=0;i<4;++i){
                    
                    auto& a=node(c,i);auto& b=node(c,(i+1)%4);
                    a.sum+=v[i]-base;++a.count;
                    edges.emplace_back(&a,&b);
                    auto n=neighbor(c,i);
                    if(!patch.contains(n))if(auto ext=heights(n)){
                        pin(a,(*ext)[(i+3)%4]);pin(b,(*ext)[(i+2)%4]);
                    }
                }
            }
            for(int pass=0;pass<4;++pass)for(auto [a,b]:edges){
                a->lo=std::max(a->lo,b->lo-1);b->lo=std::max(b->lo,a->lo-1);
                a->hi=std::min(a->hi,b->hi+1);b->hi=std::min(b->hi,a->hi+1);
            }
            // The outer boundary takes precedence. Add each shoulder constraint
            // inside its reachable interval, then propagate only over editable edges.
            std::map<Node*,std::vector<Node*>> links;
            for(auto [a,b]:edges){links[a].push_back(b);links[b].push_back(a);}
            int softened=0;
            auto constrain=[&](const std::map<Cell,int>& pins){
                for(auto& [key,v]:field){
                    auto it=pins.find(key.first);
                    if(it==pins.end() || v.lo>v.hi)continue;
                    int z=std::clamp(it->second,v.lo,v.hi);
                    if(z!=it->second)++softened;
                    v.lo=v.hi=z;
                    std::vector<Node*> q{&v};
                    for(size_t i=0;i<q.size();++i){
                        Node* a=q[i];
                        for(auto b:links[a]){
                            int lo=std::max(b->lo,a->lo-1),hi=std::min(b->hi,a->hi+1);
                            if(lo<=hi&&(lo!=b->lo||hi!=b->hi)){
                                b->lo=lo;b->hi=hi;q.push_back(b);
                            }
                        }
                    }
                }
            };
            if(!brushZone.empty()){
                constrain(seamPins);constrain(shoulderEdges);
                EditorTrace::Log(L"P14 锁肩平整 可达格=%u 受限顶点=%d",unsigned(patch.size()),softened);
            }
            for(auto& [c,v]:field)
                v.z=std::clamp((v.sum+v.count/2)/v.count,std::min(v.lo,v.hi),std::max(v.lo,v.hi));
            for(int pass=0;pass<4;++pass)for(auto [a,b]:edges){
                a->z=std::min(a->z,b->z+1);b->z=std::min(b->z,a->z+1);
            }
            int fixed=0;
            for(auto c:patch){
                std::array<VertexHeight,4> v{};
                auto prev=*heights(c);
                bool same=true,valid=true;
                for(int i=0;i<4;++i){
                    Cell p=key(c,i);auto& a=node(c,i);
                    if(a.lo>a.hi || a.z<a.lo || a.z>a.hi)valid=false;
                    v[i]={p.first,p.second,a.z};
                    if(prev[i]!=base+a.z)same=false;
                }
                if(!valid)continue;
                if(same){legacySlope.erase(c);continue;}
                int type=VertexHeight::GetRampType(v,true);
                if(type< -1)continue;
                int id=type<0?(repairing?0:TileAt(*map.GetCellAt(c.first,c.second))):CMapDataExt::GetRampIndex(0,type);
                if(id<0 || id>=CMapDataExt::TileDataCount || !CMapDataExt::TileData[id].TileBlockDatas ||
                   CMapDataExt::TileData[id].TileBlockDatas[0].RampType!=type+1)continue;
                changes[c]={id,0,base+VertexHeight::GetBasicHeight(v)};
                legacySlope.erase(c);++fixed;
            }
            patch.insert(slopeCells.begin(),slopeCells.end());
            int after=0;
            for(auto c:patch)for(int i=0;i<4;++i){
                auto n=neighbor(c,i);
                if((!patch.contains(n)||c<n) && mismatch(c,i)){
                    ++after;if(!repairing)MarkFailure(c,L"坡面与邻格的共享边高度不一致，已保留可用地形");
                }
            }
            remainingErrors=after;
            EditorTrace::Log(L"坡面共享边 修正前=%d 调整格数=%d 剩余=%d",before,fixed,after);
        }


        // Check the two mirrored rear caps using the current theater's TMP set.
        // Diagnostic candidates bypass seam matching, never occupancy or TMP integrity.
        std::map<Cell,int> seamPins;
        std::map<Cell,int> shoulderEdges;
        Mask brushZone;
        void ShoulderBrush(CapPort p){
            for(int u=0;u<=3;++u)for(int i:{0,4}){
                auto [x,y]=p.at(u,-1+i);
                int du=p.dir<0,dv=p.sign<0;
                shoulderEdges.emplace(Cell{x+(p.axis?du:dv),y+(p.axis?dv:du)},4-i);
            }
            for(int u=-2;u<=7;++u)for(int v=-5;v<=6;++v)brushZone.insert(p.at(u,v));
        }
        int SeamHeight(int x,int y,int z)const{
            int lo=0,hi=4;
            for(auto& [c,v]:seamPins){
                int d=std::abs(c.first-x)+std::abs(c.second-y);
                lo=std::max(lo,v-d);hi=std::min(hi,v+d);
            }
            return lo<=hi?std::clamp(z,lo,hi):z;
        }
        void TryFailed(Request& req,const std::map<int,CellData>* writes=nullptr){
            if(!forceShoulders || !req.expected.empty() || req.offEdge || req.rim.empty() ||
               ramps<0 || base<0 || base>10)return;
            auto& map=CMapData::Instance();
            auto distance=[](Cell p,Cell q){return std::max(std::abs(p.first-q.first),std::abs(p.second-q.second));};
            // Follow the erased contour, including hairpin turns.
            auto walk=[&](Cell start){
                std::vector<Cell> queue{start};
                std::map<Cell,int> steps{{start,0}};
                for(size_t i=0;i<queue.size();++i){
                    auto p=queue[i];
                    for(int dx=-1;dx<=1;++dx)for(int dy=-1;dy<=1;++dy){
                        Cell n{p.first+dx,p.second+dy};
                        if(req.rim.contains(n)&&steps.emplace(n,steps.at(p)+1).second)queue.push_back(n);
                    }
                }
                return queue.back();
            };
            Cell a=walk(*req.rim.begin()),b=walk(a);
            if(b<a)std::swap(a,b);
            struct Option {int cost,id;Cell root;std::map<Cell,Tile> tiles;CapPort frame;bool aligned;};
            std::vector<Option> options[2];
            int set=CINI::CurrentTheater->GetInteger("General","CliffRamps",-1);
            auto high=[&](Cell c){
                if(!writes)return upper.contains(c);
                return map.IsCoordInMap(c.first,c.second)&&map.GetCellAt(c.first,c.second)->Height==base+4;
            };
            for(int side=0;side<(req.single?1:2);++side){
                Cell end=side?b:a;
                Mask anchors;
                for(auto c:req.rim)if(distance(c,end)<=2)anchors.insert(c);
                // Borrow up to three contiguous lip cells on this bank only.
                if(!writes&&!req.single&&req.rim.size()>=3){
                    Mask front{end};
                    for(int step=0;step<3;++step){
                        Mask next;
                        for(auto [x,y]:front)for(int i=-1;i<=1;++i)for(int j=-1;j<=1;++j){
                            Cell c{x+i,y+j};
                            if(outline.contains(c)&&!slopeBoundary.contains(c)&&!changes.contains(c)&&
                               !protectedCells.contains(c)&&anchors.insert(c).second)next.insert(c);
                        }
                        front.swap(next);
                    }
                }
                for(auto anchor:anchors)
                for(bool axis:{true,false})for(int dir:{1,-1})for(int sign:{1,-1})
                for(int shift=-1;shift<=1;++shift){
                    CapPort port{anchor,axis,dir,sign};
                    bool extended=!req.rim.contains(anchor);
                    int score=distance(anchor,end)*7+std::abs(shift)*4+(extended?50:0);
                    int forward=0;
                    for(int i=0;i<3;++i){
                        if(req.rim.contains(port.at(i,0)) || req.rim.contains(port.at(i,-1)) ||
                           req.rim.contains(port.at(i,1)))++forward;
                        if(!high(port.at(i,shift-1)))score+=8;
                        if(high(port.at(i,shift+1)))score+=8;
                    }
                    if(extended){
                        if(distance(port.at(2,shift),end)>=distance(anchor,end))continue;
                    }else if(forward<2 && req.rim.size()>1)continue;
                    // The opposite endpoint is deliberately absent from this score.
                    auto lip=port.at(-1,shift);
                    bool aligned=high(lip)&&high(port.at(-1,shift-1))&&!high(port.at(-1,shift+1))&&
                        !req.rim.contains(lip) && (writes||outline.contains(lip));
                    if(!aligned)score+=65;
                    for(int v=-1;v<=2;++v)if(high(port.at(-1,shift+v))!=(v<=0))score+=14;
                    score+=6*(3-forward);
                    if(req.rim.contains(port.at(-1,0)))score+=7;
                    if(!high(port.at(-1,shift)) || high(port.at(-1,shift+1)))score+=6;
                    int k=PortId(axis,sign,dir>0);
                    Cell root=port.at(dir>0?0:2,shift+(sign>0?-1:2));
                    Option opt{score,k,root,{},CapPort{port.at(0,shift),axis,dir,sign},aligned};
                    auto add=[&](int r,Cell origin){
                        int id=ramps+r-1;
                        if(id<0||id>=CMapDataExt::TileDataCount)return false;
                        auto& td=CMapDataExt::TileData[id];
                        if(td.TileSet!=set||td.Width<=0||td.Height<=0||!td.TileBlockDatas||
                           td.Width*td.Height>td.TileBlockCount)return false;
                        for(int i=0;i<td.Width*td.Height;++i){
                            auto& sub=td.TileBlockDatas[i];if(!sub.ImageData)continue;
                            int x=origin.first+i/td.Width,y=origin.second+i%td.Width;
                            Cell c{x,y};
                            if(!map.IsCoordInMap(x,y)||protectedCells.contains(c)||
                               (writes&&writes->contains(x+y*map.MapWidthPlusHeight)))return false;
                            auto& v=*map.GetCellAt(x,y);int old=TileAt(v);
                            if(v.Structure>=0||v.Terrain>=0||v.Unit>=0||v.Aircraft>=0||
                               v.Infantry[0]>=0||v.Infantry[1]>=0||v.Infantry[2]>=0)return false;
                            if(!(writes&&retired.contains(c))&&(!IsFlatSingleTile(old)||
                               !CMapDataExt::TileData[old].Morphable||
                               (v.Height!=base&&(!writes||v.Height!=base+4))))return false;
                            auto it=changes.find(c);
                            int z=high(c)?base+4:base;
                            if(it!=changes.end()){
                                auto& t=it->second;
                                if(t.index>=0 && (t.index>=CMapDataExt::TileDataCount ||
                                   (CMapDataExt::TileData[t.index].TileSet!=CMapDataExt::RampBase&&!IsFlatSingleTile(t.index))))return false;
                                z=t.z;
                            }
                            if(!writes&&!req.rim.contains(c)){
                                if(slopeBoundary.contains(c))return false;
                                if(outline.contains(c)&&(!extended||!anchors.contains(c)))return false;
                            }
                            int goal=base+sub.Height;
                            if(goal>14||!opt.tiles.emplace(c,Tile{id,i,goal}).second)return false;
                            if(goal==base||goal==base+4)opt.cost+=2*std::abs(goal-z);
                        }
                        return true;
                    };
                    if(!add(k,root))continue;
                    if((k==6||k==9)&&!add(k+1,{root.first+(k==6?2:1),root.second+(k==6?1:2)}))continue;
                    if(opt.tiles.size()!=10)continue;
                    options[side].push_back(std::move(opt));
                }
            }
            for(auto& list:options)std::stable_sort(list.begin(),list.end(),[](const auto& x,const auto& y){return x.cost<y.cost;});
            // Freeze the better supported bank first. Only its footprint constrains the other.
            int first=options[0].empty()||(!options[1].empty()&&options[1][0].cost<options[0][0].cost)?1:0;
            Mask taken; int lockedId=-1;
            // Keep the first bank fixed. Test the five heights on the open edge,
            // including a full four-cell approach lane, before moving the other.
            Mask lane;
            auto clearance=[&](const Option& o){
                int penalty=o.id==lockedId?180:0;
                auto p=o.frame;
                for(auto& [c,t]:o.tiles){
                    if(taken.contains(c))return 100000;
                    if(lane.contains(c))penalty+=55;
                }
                for(int v=-1;v<=2;++v){
                    auto c=p.at(3,v);
                    if(taken.contains(c))penalty+=55;
                    if(!map.IsCoordInMap(c.first,c.second))penalty+=60;
                    else if(auto it=changes.find(c);it!=changes.end()&&it->second.index>=ramps&&it->second.index<ramps+10)penalty+=45;
                }
                for(int i=0;i<=4;++i){
                    auto [x,y]=p.at(3,i-1);
                    int du=p.dir<0,dv=p.sign<0;
                    x+=p.axis?du:dv;y+=p.axis?dv:du;
                    for(auto& [v,z]:seamPins){
                        int d=std::abs(x-v.first)+std::abs(y-v.second);
                        penalty+=90*std::max(0,std::abs(4-i-z)-d);
                    }
                }
                return penalty;
            };


            for(int pass=0;pass<2;++pass){
                int side=first^pass;
                if(req.single&&side)continue;
                Cell end=side?b:a;
                bool placed=false;
                auto& list=options[side];
                // Preserve cheap, already-supported fits. Don't force extra shoulders into tiny cuts.
                if(!list.empty() && req.rim.size()>=3 && pass==1){
                    auto original=std::find_if(list.begin(),list.end(),[&](const Option& o){
                        for(auto& [c,t]:o.tiles)if(taken.contains(c))return false;
                        return true;
                    });
                    if(original!=list.end() && original->cost>=60 && clearance(*original)>0)
                        for(auto& o:list)o.cost+=clearance(o);
                }
                std::stable_sort(list.begin(),list.end(),[](const Option& x,const Option& y){return x.cost<y.cost;});
                for(auto& o:list){
                    bool conflict=false;
                    for(auto& [c,t]:o.tiles)if(taken.contains(c))conflict=true;
                    if(conflict)continue;
                    auto p=o.frame;
                    lockedId=o.id;for(int v=-1;v<=2;++v)lane.insert(p.at(3,v));
                    if(!writes)ShoulderBrush(p);
                    for(auto& [c,t]:o.tiles){
                        if(!writes&&outline.contains(c))slopeBoundary.insert(c);
                        changes[c]=t;req.expected[c]=t;legacySlope.erase(c);taken.insert(c);
                    }
                    bool exact=o.aligned;
                    for(int i=0;i<=4;++i){
                        auto [x,y]=p.at(3,-1+i);
                        int du=p.dir<0,dv=p.sign<0;
                        Cell v{x+(p.axis?du:dv),y+(p.axis?dv:du)};
                        if(SeamHeight(v.first,v.second,4-i)!=4-i){exact=false;continue;}
                        seamPins.emplace(v,4-i);
                    }
                    for(int u=0;u<3;++u)for(int v=-1;v<=2;++v){
                        Cell c=p.at(u,v);
                        if(changes.contains(c)||!map.IsCoordInMap(c.first,c.second))continue;
                        auto& old=*map.GetCellAt(c.first,c.second);
                        if(old.Structure>=0||old.Terrain>=0||old.Unit>=0||old.Aircraft>=0||
                           old.Infantry[0]>=0||old.Infantry[1]>=0||old.Infantry[2]>=0||
                           (!writes && outline.contains(c)&&!req.rim.contains(c))||
                           (writes&&writes->contains(c.first+c.second*map.MapWidthPlusHeight)))continue;
                        if(!retired.contains(c)&&(!IsFlatSingleTile(TileAt(old))||!CMapDataExt::TileData[TileAt(old)].Morphable))continue;
                        if(Add(c,0,0,base+(v<=0?4:0)))taken.insert(c);
                        else{problem=nullptr;problemAt.reset();}
                    }
                    if(!exact)req.sideErrors[end]=L"独立坡肩试拼：外崖或内侧坡面高度未对齐";
                    EditorTrace::Log(L"独立肩 %d 端点=(%d,%d) R%d 原点=(%d,%d) 外侧与接缝约束=%d 代价=%d",side+1,end.first,end.second,o.id,o.root.first,o.root.second,int(exact),o.cost);
                    placed=true;req.diagnostic=true;break;
                }
                if(!placed)req.sideErrors[end]=L"独立坡肩未放入：空间受阻或与锁定端重叠";
            }
        }

        void CheckRearCaps()
        {
            if(ramps<0)return;
            int paired=0,missing=0;
            for(auto& [c,t]:changes){
                if(t.sub!=0 || (t.index!=ramps+5 && t.index!=ramps+8))continue;
                bool r6=t.index==ramps+5;
                Cell root{c.first+(r6?2:1),c.second+(r6?1:2)};
                int id=t.index+1;
                if(id>=CMapDataExt::TileDataCount)continue;
                auto& info=CMapDataExt::TileData[id];
                if(!info.TileBlockDatas || info.Width!=2 || info.Height!=2 || info.TileBlockCount<4)continue;
                bool ok=true;
                for(int i=0;i<4;++i)if(info.TileBlockDatas[i].ImageData){
                    Cell pos{root.first+i/2,root.second+i%2};
                    auto it=changes.find(pos);
                    if(it==changes.end() || it->second.index!=id || it->second.sub!=i ||
                       it->second.z!=t.z+info.TileBlockDatas[i].Height)ok=false;
                }
                if(ok)++paired;
                else{
                    ++missing;
                    MarkFailure(c,r6?L"R6 的 R7 补角不完整，请检查背坡":L"R9 的 R10 补角不完整，请检查背坡");
                }
            }
            if(paired || missing)EditorTrace::Log(L"背坡补角 完整=%d 异常=%d",paired,missing);
        }

        void Apply()
        {
            auto& map = CMapData::Instance();
            int left=map.MapWidthPlusHeight, top=left, right=0, bottom=0;
            for (const auto& [cell, tile] : changes)
            {
                left=std::min(left,cell.first); right=std::max(right,cell.first);
                top=std::min(top,cell.second); bottom=std::max(bottom,cell.second);
            }
            map.SaveUndoRedoData(true, std::max(0,left-1),std::max(0,top-1),
                std::min(map.MapWidthPlusHeight-1,right+1),std::min(map.MapWidthPlusHeight-1,bottom+1));
            for (const auto& [cell, tile] : changes)
            {
                const auto [x,y]=cell;
                auto& data=*map.GetCellAt(x,y);
                if(tile.index<0){
                    data.Height=tile.z;
                    map.UpdateMapPreviewAt(x,y);
                    continue;
                }
                data.TileIndex=tile.index;
                data.TileIndexHiPart=0;
                data.TileSubIndex=tile.sub;
                data.Flag.AltIndex=0;
                data.Height=tile.z;
                map.UpdateMapPreviewAt(x,y);
            }
            for (const auto& [x,y] : legacySlope)
                CMapDataExt::CreateSlopeAt(x,y,false,true);
            for (const auto& [cell,tile] : changes)
            {
                const auto [x,y]=cell;
                if(!repairing && tile.index>=0) CMapDataExt::SmoothTileAt(x,y,true);
                map.UpdateMapPreviewAt(x,y);
            }
            // LAT may replace the original tile. Choose from the final flat tile's
            // own variants, never from the cliff, ramp or an unrelated tile set.
            unsigned counts[8]{},rampCounts[8]{};
            for(const auto& [cell,tile]:changes){
                const auto [x,y]=cell;
                auto& data=*map.GetCellAt(x,y);
                if(tile.index<0) continue;
                const int id=TileAt(data);
                if(data.TileSubIndex || id<0 || id>=CMapDataExt::TileDataCount) continue;
                const auto& flat=CMapDataExt::TileData[id];
                const int count=std::clamp(int(flat.AltTypeCount),0,7);
                bool ramp=flat.Width==1 && flat.Height==1 && flat.TileBlockDatas &&
                    flat.TileBlockDatas[0].RampType && flat.TileSet==CMapDataExt::RampBase;
                if(!count || (!ramp && (!flat.Morphable || !IsFlatSingleTile(id)))) continue;
                unsigned seed=unsigned(x)*0x9e3779b9u ^ unsigned(y)*0x85ebca6bu ^ unsigned(id)*0xc2b2ae35u;
                seed^=seed>>16; seed*=0x7feb352du; seed^=seed>>15; seed*=0x846ca68bu;seed^=seed>>16;
                int choice=int(seed%unsigned(count+1));
                if(count>=2){
                    for(int i=0;i<3;++i){
                        bool duplicate=false;
                        for(Cell prev:{Cell{x-1,y},Cell{x,y-1}}){
                            if(!changes.contains(prev)) continue;
                            const auto& other=*map.GetCellAt(prev.first,prev.second);
                            if(TileAt(other)==id && other.Flag.AltIndex==choice) duplicate=true;
                        }
                        if(!duplicate) break;
                        choice=(choice+1)%(count+1);
                    }
                }
                data.Flag.AltIndex=choice;
                if(ramp) ++rampCounts[choice]; else ++counts[choice];
                map.UpdateMapPreviewAt(x,y);
            }
            char histogram[160]{};
            sprintf_s(histogram,"[GlobalEditor] Slope variants: %u %u %u %u %u %u %u %u.\n",
                rampCounts[0],rampCounts[1],rampCounts[2],rampCounts[3],rampCounts[4],rampCounts[5],rampCounts[6],rampCounts[7]);
            Logger::Raw(histogram);
            sprintf_s(histogram,"[GlobalEditor] Flat variants: %u %u %u %u %u %u %u %u.\n",
                counts[0],counts[1],counts[2],counts[3],counts[4],counts[5],counts[6],counts[7]);
            Logger::Raw(histogram);
            char log[144]{};
            sprintf_s(log,"[GlobalEditor] Plateau: %u cells, %d ramps, base %d.\n",unsigned(changes.size()),rampCount,base);
            Logger::Raw(log);
        }
    };

    void LoadRegion(HWND hwnd)
    {
        std::ifstream file(std::filesystem::path(paletteFile).parent_path() / "GlobalEditor.area");
        int w,h,rise,x,y;
        std::string version;
        if(!(file>>version>>w>>h>>rise) || (version!="GE1" && version!="GE1C" && version!="GE1CG") || w!=mapWidth || h!=mapHeight || rise<1 || rise>14){
            Status(hwnd,L"请检查 GlobalEditor.area 的版本、地图尺寸和高度");return;
        }
        auto& map=CMapData::Instance();
        const bool cliffArea=version=="GE1C" || version=="GE1CG";
        if(cliffArea && (!GroupAt(terrainKey) || GroupAt(terrainKey)->Type!=V::Cliff || rise!=4)){
            Status(hwnd,L"悬崖区域需选陆地悬崖并使用 4 格高度");return;
        }
        Draft data;
        unsigned order=0;
        while(file>>std::ws && !file.eof()){
            if(!(file>>x>>y) || x<0 || y<0 || x>=w+h || y>=w+h || !map.IsCoordInMap(x,y) || ++order>unsigned((w+h)*(w+h))){
                Status(hwnd,L"区域文件坐标无效，原草稿已保留");return;
            }
            if(version=="GE1CG"){
                int gap;
                if(!(file>>gap) || (gap!=0 && gap!=1)){Status(hwnd,L"坡口数据无效");return;}
                if(gap)data.gaps.emplace(x,y);
            }
            data.emplace(Cell{x,y},Mark{Spray,-1,cliffArea?terrainKey:-1,strokeId+1,order});
        }
        if(data.empty() || !draft.empty() || !draft.regions.empty() || !draft.erasedPieces.empty() || pending){
            Status(hwnd,L"请在空草稿中载入非空区域");return;
        }
        Remember(); ++strokeId;
        draft=std::move(data);
        SendDlgItemMessageW(hwnd,PaintMode,CB_SETCURSEL,cliffArea?0:2,0);
        SendMessageW(hwnd,WM_COMMAND,MAKEWPARAM(PaintMode,CBN_SELCHANGE),0);
        SetDlgItemInt(hwnd,RiseEdit,rise,FALSE);
        UpdateButtons(hwnd);
        Status(hwnd,L"区域已载入，确认后点击地形绘制");
    }

    void PaintRegion(HWND hwnd)
    {
        auto& map=CMapData::Instance();
        if(!map.CellDatas || map.Size.Width!=mapWidth || map.Size.Height!=mapHeight || pending || !draft.erasedPieces.empty()){
            Status(hwnd,L"请完成当前笔画并检查地图与反向草稿");return;
        }
        auto cells=AreaOf(draft);
        for(const auto& [c,m]:draft)
            if(m.tool!=Spray && !draft.regions.contains(m.stroke)){
                Status(hwnd,L"有未闭合的线，请先闭合或单独导入");return;
            }
        if(cells.empty()){ Status(hwnd,L"请先画圈或泼洒选区"); return; }
        const int rise=GetDlgItemInt(hwnd,RiseEdit,nullptr,FALSE);
        if(paintMode==2 && (rise<1 || rise>14)){Status(hwnd,L"抬升高度为 1 到 14 格");return;}
        std::set<int> source;
        if(paintMode==1){
            for(const auto& c:MultiSelection::SelectedCoords)
                if(map.IsCoordInMap(c.X,c.Y)){
                    int tile=TileAt(*map.GetCellAt(c.X,c.Y));
                    if(IsFlatSingleTile(tile)) source.insert(tile);
                }
            if(source.empty()){Status(hwnd,L"请先用地编多选平坦单格瓦片");return;}
        } else if(!paintMode){
            if(!IsFlatSingleTile(sampledTile)){Status(hwnd,L"Shift + 左键采样平坦单格瓦片");return;}
            source.insert(sampledTile);
        }
        std::vector<int> tiles(source.begin(),source.end());
        PlateauPlan plan;
        Mask safe;
        unsigned skipped=0;
        for(auto [x,y]:cells){
            if(!map.IsCoordInMap(x,y)) continue;
            const auto& old=*map.GetCellAt(x,y);
            int tile=TileAt(old);
            if(paintMode!=2 && (!IsFlatSingleTile(tile) || !CMapDataExt::TileData[tile].Morphable ||
                old.Structure>=0 || old.Terrain>=0)){
                ++skipped; FlagProblem(hwnd,{x,y},L"不可覆盖地形、物件或高度越界，已跳过");
                continue;
            }
            safe.emplace(x,y);
        }
        if(skipped) StoreMarks();
        // A ramp can rise one step along each edge and two across a diagonal.
        // Measure distance from the outside along grid edges only.
        constexpr int neighbours[][2]={{1,0},{0,1},{-1,0},{0,-1}};
        std::map<Cell,int> distance;
        std::vector<Cell> queue;
        if(paintMode==2){
            for(auto [x,y]:safe)
                for(auto [dx,dy]:neighbours)
                    if(!safe.contains({x+dx,y+dy})){
                        distance[{x,y}]=0;queue.emplace_back(x,y);break;
                    }
            for(size_t i=0;i<queue.size();++i){
                auto [x,y]=queue[i]; int d=distance.at(queue[i]);
                if(d>=rise) continue;
                for(auto [dx,dy]:neighbours){
                    Cell n{x+dx,y+dy};
                    if(safe.contains(n) && distance.emplace(n,d+1).second) queue.push_back(n);
                }
            }
        }
        // Seed short benches only on sufficiently long stretches of clear
        // ground. Propagate their height limits along edges, never by cell ID.
        std::map<Cell,int> shelves;
        if(paintMode==2 && rise>=2){
            for(const auto& [edge,depth]:distance){
                if(depth)continue;
                auto [x,y]=edge;
                for(auto [dx,dy]:cardinal){
                    if(safe.contains({x-dx,y-dy}))continue;
                    int along=dx?y:x;
                    unsigned mix=unsigned(dx?x:y)*2654435761u ^ unsigned(along/17)*2246822519u;
                    if(along%17!=5+int((mix>>8)%7)) continue;
                    int span=2+int((mix>>4)%3);
                    int pause=rise>2?1+int((mix>>13)%2):1;
                    int level=1+int((mix>>16)%std::min(3,rise-1));
                    auto at=[&](int i,int j)->Cell{return {x+i*dx+j*dy,y+i*dy+j*dx};};
                    bool room=true;
                    int z=map.GetCellAt(x,y)->Height;
                    for(int j=-span-2;j<=span+2 && room;++j){
                        if(safe.contains(at(-1,j))){room=false;break;}
                        for(int i=0;i<=rise+pause+1;++i){
                            auto c=at(i,j);
                            auto it=distance.find(c);
                            if(!safe.contains(c) || (it!=distance.end() && it->second<std::min(i,rise))){room=false;break;}
                            const auto& old=*map.GetCellAt(c.first,c.second);
                            int tile=TileAt(old);
                            if(old.Height!=z || !IsFlatSingleTile(tile) || !CMapDataExt::TileData[tile].Morphable ||
                                old.Terrain>=0 || old.Structure>=0){room=false;break;}
                        }
                    }
                    if(!room)continue;
                    int reach=rise-level;
                    for(int j=-span-reach;j<=span+reach;++j)
                        for(int i=0;i<rise+pause;++i){
                            int h=level+std::max(0,i-level-pause)+std::max(0,std::abs(j)-span);
                            if(h>=rise || h>=i)continue;
                            auto [vx,vy]=at(i,j);
                            Cell key{vx+(dx<0),vy+(dy<0)};
                            auto [it,added]=shelves.emplace(key,h);
                            if(!added)it->second=std::min(it->second,h);
                        }
                }
            }
        }
        int peak=0;
        for(auto c:safe){
            auto [x,y]=c;
            const auto& old=*map.GetCellAt(x,y);
            int dz=0,tile=TileAt(old);
            if(paintMode==2){
                // All incident cells evaluate the same vertex. Pin the perimeter
                // to zero, then take the nearest exterior distance, capped at rise.
                auto vertex=[&](int vx,int vy){
                    int level=rise;
                    if(auto it=shelves.find({vx,vy});it!=shelves.end())level=it->second;
                    for(int i=vx-1;i<=vx;++i)for(int j=vy-1;j<=vy;++j){
                        Cell q{i,j};
                        if(!safe.contains(q)) return VertexHeight{vx,vy,0};
                        if(auto it=distance.find(q);it!=distance.end())
                            level=std::min(level,it->second+1);
                    }
                    return VertexHeight{vx,vy,level};
                };
                std::array<VertexHeight,4> corners{vertex(x,y),vertex(x,y+1),vertex(x+1,y+1),vertex(x+1,y)};
                dz=VertexHeight::GetBasicHeight(corners);
                peak=std::max(peak,dz);
                if(dz==rise){
                    if(!plan.Lift(c,rise)){FlagProblem(hwnd,c,plan.problem);++skipped;continue;}
                    continue;
                }
                if(!IsFlatSingleTile(tile) || !CMapDataExt::TileData[tile].Morphable || old.Structure>=0 ||
                    old.Terrain>=0 || old.Height+rise>14){
                    FlagProblem(hwnd,c,L"边坡碰到已有地形、物件或高度上限");++skipped;continue;
                }
                if(dz<rise){
                    int type=VertexHeight::GetRampType(corners,true);
                    if(type>=0){
                        int index=CMapDataExt::GetRampIndex(tile,type);
                        auto matches=[&](int id){return id>=0 && id<CMapDataExt::TileDataCount &&
                            CMapDataExt::TileData[id].TileBlockDatas &&
                            CMapDataExt::TileData[id].TileBlockDatas[0].RampType==type+1;};
                        if(!matches(index)) index=CMapDataExt::GetRampIndex(0,type);
                        if(!matches(index)){FlagProblem(hwnd,c,L"剧场缺少匹配坡块");++skipped;continue;}
                        tile=index;
                    }
                    if(type==-2){FlagProblem(hwnd,c,L"无法匹配坡面顶点");++skipped;continue;}
                }
            } else {
                unsigned k=unsigned(x)*73856093u ^ unsigned(y)*19349663u;
                k^=k>>16; k*=0x7feb352du; k^=k>>15;
                tile=tiles[k%tiles.size()];
            }
            plan.changes.emplace(c,PlateauPlan::Tile{tile,0,old.Height+dz});
        }
        if(skipped)StoreMarks();
        if(plan.changes.empty() || (paintMode==2 && !peak)){Status(hwnd,L"区域太窄或没有可用地面，草稿已保留");return;}
        plan.base=map.GetCellAt(safe.begin()->first,safe.begin()->second)->Height;
        plan.Apply();
        CMapDataExt::RefreshAllWindows();
        CaptureMap();UpdateButtons(hwnd);
        Status(hwnd,L"已处理 "+std::to_wstring(plan.changes.size())+L" 格，跳过 "+std::to_wstring(skipped)+
            (paintMode==2?L" 格，最高抬升 "+std::to_wstring(peak)+L" 格":L" 格"));
    }

    void PaintSea(HWND hwnd)
    {
        auto& map=CMapData::Instance();
        PlateauPlan plan;
        int water=plan.FirstTile("WaterSet"), shore=plan.FirstTile("ShorePieces");
        const auto& starts=CMapDataExt::TileSet_starts;
        int set=CMapDataExt::ShorePieces;
        // A WaterSet normally starts with several 2x2 pieces.
        // Only the single-cell variants are valid as an arbitrary fill.
        const int ws=CINI::CurrentTheater->GetInteger("General","WaterSet",-1);
        if(water>=0 && ws>=0 && ws+1<int(starts.size())){
            while(water<starts[ws+1] && !IsFlatSingleTile(water)) ++water;
            if(water>=starts[ws+1]) water=-1;
        }
        if(!IsFlatSingleTile(water) || shore<0 || set<0 || set+1>=int(starts.size()) ||
            starts[set+1]-shore<40 || !draft.erasedPieces.empty()){
            Status(hwnd,L"当前剧场缺少完整自然海岸，已保留草稿");return;
        }
        for(const auto& [c,m]:draft){
            auto g=GroupAt(m.group);
            if(!g || g->Type!=V::Shore || g->StartTile!=shore || (m.tool!=Spray && !draft.regions.contains(m.stroke))){
                Status(hwnd,L"请单独绘制闭合的自然水岸，特殊海岸目前仅预览");return;
            }
        }
        auto mask=AreaOf(draft);
        if(mask.empty()) return;
        int l=map.MapWidthPlusHeight,t=l,r=0,b=0;
        Mask blockedWater;
        for(auto [x,y]:mask){
            if(!map.IsCoordInMap(x,y)){blockedWater.emplace(x,y);continue;}
            auto& data=*map.GetCellAt(x,y);
            if(plan.base<0)plan.base=data.Height;
            int tile=TileAt(data);
            if(data.Height!=plan.base || !IsFlatSingleTile(tile) ||
                (!CMapDataExt::TileData[tile].Morphable && tile!=water) ||
                data.Structure>=0 || data.Terrain>=0 || data.Unit>=0 || data.Aircraft>=0 ||
                data.Infantry[0]>=0 || data.Infantry[1]>=0 || data.Infantry[2]>=0){
                FlagProblem(hwnd,{x,y},L"水面需要等高无遮挡地面，已跳过");blockedWater.emplace(x,y);continue;
            }
            l=std::min(l,x);r=std::max(r,x);t=std::min(t,y);b=std::max(b,y);
        }
        for(auto c:blockedWater)mask.erase(c);
        if(!blockedWater.empty())StoreMarks();
        if(mask.empty()){Status(hwnd,L"无可写入水面，已保留草稿");return;}
        int end=map.MapWidthPlusHeight-1;
        l=std::max(0,l-2);t=std::max(0,t-2);r=std::min(end,r+2);b=std::min(end,b+2);
        map.SaveUndoRedoData(true,std::max(0,l-4),std::max(0,t-4),std::min(end,r+4),std::min(end,b+4));
        for(auto [x,y]:mask){
            auto& data=*map.GetCellAt(x,y);
            data.TileIndex=water;data.TileIndexHiPart=0;data.TileSubIndex=0;data.Flag.AltIndex=0;
        }
        int oldSet=CMapDataExt::AutoShore_ShoreTileSet,oldGreen=CMapDataExt::AutoShore_GreenTileSet;
        CMapDataExt::AutoShore_ShoreTileSet=set;
        CMapDataExt::AutoShore_GreenTileSet=CMapDataExt::GreenTile;
        map.CreateShore(l,t,r+1,b+1,true);
        CMapDataExt::AutoShore_ShoreTileSet=oldSet;
        CMapDataExt::AutoShore_GreenTileSet=oldGreen;
        int sea=0,beach=0;
        for(int x=l-2;x<=r+2;++x)for(int y=t-2;y<=b+2;++y){
            if(!map.IsCoordInMap(x,y))continue;
            int tile=TileAt(*map.GetCellAt(x,y));
            if(tile>=shore && tile<starts[set+1]) ++beach;
            if(tile==water) ++sea;
            map.UpdateMapPreviewAt(x,y);
        }
        CMapDataExt::RefreshAllWindows();CaptureMap();UpdateButtons(hwnd);
        Status(hwnd,L"水面 "+std::to_wstring(sea)+L" 格，海岸 "+std::to_wstring(beach)+L" 格");
    }

    // Stage the whole pass together with the original erase, for one native undo.
    int forcedGrades=0;
    PlateauPlan reverseAudit;
    // Hand-fitted front step: C34 over C12..14 beside R4. Only its
    // bottom subcell 2 is intentionally hidden by a single C13 face.
    template<class Read>
    bool CoverFrontStep(PlateauPlan& plan, int cliff, Cell top, Read read)
    {
        if(cliff<0 || plan.ramps<0)return false;
        auto [x,y]=top;
        Cell foot{x,y+1},lip{x-1,y+1},face{x-1,y+2};
        auto oldFace=[&](Cell c){
            for(int k=11;k<=13;++k)if(read(c,cliff+k,0))return true;
            return false;
        };
        if(!read(lip,cliff+33,4) || !oldFace(face) || !oldFace(foot) ||
           plan.changes.contains(lip) || plan.changes.contains(face))return false;
        auto matches=[&](Cell c,int sub,int z){
            auto it=plan.changes.find(c);
            return it!=plan.changes.end() && it->second.index==plan.ramps+3 &&
                it->second.sub==sub && it->second.z==plan.base+z;
        };
        if(!matches(top,1,4) || !matches(foot,2,0) || !matches({x+1,y+1},6,0))return false;
        plan.changes.at(foot)={cliff+12,0,plan.base};
        return true;
    }

    void GradeErased(std::map<int,CellData>& writes)
    {
        auto& map=CMapData::Instance();
        int width=map.MapWidthPlusHeight;
        std::map<int,Mask> levels;
        for(unsigned id:draft.erasedPieces){
            if(id>=originals.size())continue;
            const auto& piece=originals[id];
            char audit[160]{};
            sprintf_s(audit,"[GlobalEditor] P2 erase id=%u tile=%d cell=%d,%d count=%u.\n",
                id,int(piece.tile),piece.cells.front()%width,piece.cells.front()/width,unsigned(piece.cells.size()));
            Logger::Raw(audit);
            EditorTrace::Log(L"擦除 id=%u tile=%d (%d,%d) 子格=%u",id,int(piece.tile),piece.cells.front()%width,piece.cells.front()/width,unsigned(piece.cells.size()));
            auto g=GroupAt(piece.key);
            if(!g || (g->Type!=V::Cliff && g->Type!=V::CityCliff))continue;
            for(int pos:piece.cells){
                auto& old=map.CellDatas[pos];
                if(TileAt(old)!=piece.tile || writes.contains(pos))continue;
                levels[GroundHeight(old)].emplace(pos%width,pos/width);
            }
        }
        int native=0,graded=0;
        for(auto& [base,remaining]:levels)while(!remaining.empty()){
            PlateauPlan plan;
            plan.base=base;plan.replacing=true;
            plan.ramps=plan.FirstTile("CliffRamps");plan.slopes=plan.FirstTile("RampBase");
            std::vector<Cell> q{*remaining.begin()};
            remaining.erase(q.front());
            for(size_t i=0;i<q.size();++i){
                auto [x,y]=q[i];
                for(int dx=-1;dx<=1;++dx)for(int dy=-1;dy<=1;++dy)
                    if(remaining.erase({x+dx,y+dy}))q.emplace_back(x+dx,y+dy);
            }
            reverseAudit.ramps=plan.ramps;
            reverseAudit.requests.push_back({Mask(q.begin(),q.end())});
            plan.retired.insert(q.begin(),q.end());
            auto can=[&](Cell c){
                auto [x,y]=c;
                if(!map.IsCoordInMap(x,y) || writes.contains(x+y*width))return false;
                auto& old=*map.GetCellAt(x,y);
                int id=TileAt(old);
                if(old.Structure>=0 || old.Terrain>=0 || old.Unit>=0 || old.Aircraft>=0 ||
                    old.Infantry[0]>=0 || old.Infantry[1]>=0 || old.Infantry[2]>=0)return false;
                return plan.retired.contains(c) || (IsFlatSingleTile(id) && CMapDataExt::TileData[id].Morphable &&
                    (old.Height==base || old.Height==base+4));
            };
            auto put=[&](Cell c,int tile,int sub,int z){
                auto [x,y]=c;
                auto value=*map.GetCellAt(x,y);
                value.TileIndex=tile;value.TileIndexHiPart=0;value.TileSubIndex=sub;
                value.Height=z;value.Flag.AltIndex=0;
                const auto& info=CMapDataExt::TileData[tile];
                if(!sub && info.TileSet==CMapDataExt::RampBase && info.AltTypeCount)
                    value.Flag.AltIndex=(unsigned(x)*37u+unsigned(y)*71u)%(1+std::min(7,int(info.AltTypeCount)));
                if(writes.emplace(x+y*width,value).second)
                    reverseAudit.requests.back().expected.emplace(c,PlateauPlan::Tile{tile,sub,z});
            };
            bool done=false;
            const MouthIntent* intent=nullptr;
            for(auto c:q)if(auto it=draft.intents.find(c);it!=draft.intents.end()){intent=&it->second;break;}
            // Extend a short erasure only across whole straight TMPs. A second
            // mouth may abut a previous end cap without replacing its subcells.
            if(!done && plan.ramps>=0 && plan.slopes>=0){
                const int group=plan.FirstTile("CliffSet");
                for(int axis=0;axis<2 && !done && group>=0;++axis){
                    auto at=[&](int t,int n)->Cell{return axis?Cell{t,n}:Cell{n,t};};
                    int lo=INT_MAX,hi=0,edge=-1;
                    bool valid=true;
                    for(auto [x,y]:q){
                        int t=axis?x:y,n=axis?y:x;
                        lo=std::min(lo,t);hi=std::max(hi,t);
                        if(map.GetCellAt(x,y)->Height==base+4){
                            if(edge>=0&&edge!=n)valid=false;
                            edge=n;
                        }
                    }
                    if(!valid || edge<0 || hi-lo<1)continue;
                    auto read=[&](Cell c)->const CellData*{
                        if(!map.IsCoordInMap(c.first,c.second))return nullptr;
                        return map.GetCellAt(c.first,c.second);
                    };
                    auto height=[&](Cell c){auto p=read(c);return p?int(p->Height):-1;};
                    int sign=height(at(lo,edge-1))==base+4?1:-1;
                    if(intent && (intent->axis!=axis || intent->sign!=sign))continue;
                    auto code=[&](Cell c){
                        auto v=read(c);if(!v)return -1;
                        int id=TileAt(*v),k=id-group+1;
                        return 16*((k>=1&&k<=40)?k:(id>=plan.ramps&&id<plan.ramps+10)?41:
                            (id>=plan.slopes&&id<plan.slopes+16)?42:0)+int(v->Height)-base;
                    };
                    struct Choice{int score,l,r,count;};
                    std::vector<Choice> options;
                    int flex=intent?intent->flex:3;
                    for(int dl=-flex;dl<=flex;++dl)for(int dr=-flex;dr<=flex;++dr){
                        int l=lo-dl,r=hi+dr;
                        if(r-l<5 || l>hi || r<lo || std::max(-dl,0)+std::max(-dr,0)>(hi-lo+1)/2)continue;
                        int score=10*(std::abs(dl)+std::abs(dr)),count=0;
                        for(int t:{l-1,r+1}){
                            int n=plan.Support(plan.PortId(axis,sign,t<l),code(at(t,edge)),code(at(t,edge+sign)));
                            count+=n;
                            for(;n;n/=2)--score;
                        }
                        options.push_back({score,l,r,count});
                    }
                    std::stable_sort(options.begin(),options.end(),[](auto a,auto b){return a.score<b.score;});
                    int skip=intent?intent->choice:0;
                    for(int pass=0;pass<2&&!done;++pass){
                    if(pass&&(!intent||!intent->choice))break;
                    if(pass)skip=0;
                    for(auto opt:options){
                        int l=opt.l,r=opt.r;
                        PlateauPlan trial;
                        trial.base=base;trial.replacing=true;trial.ramps=plan.ramps;
                        trial.slopes=plan.slopes;
                        bool ok=true;
                        for(int t=l;t<=r && ok;++t){
                            auto c=at(t,edge);
                            auto old=read(c);
                            if(!old || old->Height!=base+4 || height(at(t,edge-sign))!=base+4 ||
                               height(at(t,edge+sign))!=base){ok=false;break;}
                            int k=TileAt(*old)-group;
                            int first=sign>0?(axis?14:4):(axis?34:22);
                            if(k<first||k>first+3){ok=false;break;}
                            auto piece=pieceAt.find(c.first+c.second*width);
                            if(piece==pieceAt.end()||piece->second>=originals.size()){ok=false;break;}
                            const auto& src=originals[piece->second];
                            if(src.cells.size()!=size_t((k==first+3?1:2)*(sign>0?2:1))){ok=false;break;}
                            for(auto pos:src.cells){
                                int x=pos%width,y=pos/width,s=axis?x:y,n=axis?y:x;
                                if(s<l||s>r||(n!=edge && !(sign>0&&n==edge+1))||
                                    writes.contains(pos)||remaining.contains({x,y})||
                                    TileAt(map.CellDatas[pos])!=src.tile){ok=false;break;}
                                trial.retired.emplace(x,y);
                            }
                        }
                        if(!ok)continue;
                        for(int t:{l-1,r+1}){
                            auto old=read(at(t,edge));
                            if(!old||old->Height!=base+4){ok=false;break;}
                            int id=TileAt(*old);
                            int expected=plan.ramps+(axis?(t<l?2:3):(t<l?1:0));
                            if(sign>0 && id==expected)continue;
                            if(height(at(t,edge-sign))!=base+4||height(at(t,edge+sign))!=base){ok=false;break;}
                        }
                        if(!ok)continue;
                        for(int t=l-2;t<=r+2;++t){
                            trial.outline.insert(at(t,edge));trial.upper.insert(at(t,edge-sign));
                        }
                        if(!trial.Ramp(at(l-1,edge),at(r+1,edge)))continue;
                        for(auto c:trial.retired)if(!trial.changes.contains(c))ok=false;
                        for(auto& [c,v]:trial.changes){
                            auto old=read(c);
                            if(!old||writes.contains(c.first+c.second*width)||old->Structure>=0||
                               old->Terrain>=0||old->Unit>=0||old->Aircraft>=0||old->Infantry[0]>=0||
                               old->Infantry[1]>=0||old->Infantry[2]>=0||(!trial.retired.contains(c)&&!can(c)))ok=false;
                        }
                        if(!ok)continue;
                        if(skip){--skip;continue;}
                        for(auto& [c,v]:trial.changes)put(c,v.index,v.sub,v.z);
                        for(auto [x,y]:q)writes.try_emplace(x+y*width,map.CellDatas[x+y*width]);
                        EditorTrace::Log(L"P14 反向整块 原=%d..%d 新=%d..%d 官方端点频次=%d",lo,hi,l,r,opt.count);
                        Logger::Raw("[GlobalEditor] P1 native mouth, complete approach pieces.\n");
                        done=true;++native;break;
                    }
                    }
                }
            }
            if(!intent){
            for(int axis=0;axis<2 && !done;++axis){
                auto at=[&](int t,int n)->Cell{return axis?Cell{t,n}:Cell{n,t};};
                int lo=INT_MAX,hi=0,edge=-1;
                bool straight=true;
                for(auto [x,y]:q){
                    int t=axis?x:y,n=axis?y:x;
                    lo=std::min(lo,t);hi=std::max(hi,t);
                    if(map.GetCellAt(x,y)->Height==base+4){
                        if(edge>=0 && edge!=n)straight=false;
                        edge=n;
                    }
                }
                if(!straight || edge<0 || hi-lo<6 || plan.ramps<0 || plan.slopes<0)continue;
                auto height=[&](Cell c){return map.IsCoordInMap(c.first,c.second)?int(map.GetCellAt(c.first,c.second)->Height):-1;};
                int sign=height(at(lo,edge-1))==base+4?1:-1;
                plan.upper.clear();plan.outline.clear();plan.changes.clear();
                for(int t=lo-2;t<=hi+2;++t){
                    if(height(at(t,edge))!=base+4 || height(at(t,edge-sign))!=base+4 ||
                       height(at(t,edge+sign))!=base){straight=false;break;}
                    plan.outline.insert(at(t,edge));plan.upper.insert(at(t,edge-sign));
                }
                if(!straight || !plan.Ramp(at(lo-1,edge),at(hi+1,edge)))continue;
                for(auto& [c,v]:plan.changes)if(!can(c))straight=false;
                for(auto c:q)if(!plan.changes.contains(c))straight=false;
                if(!straight)continue;
                for(auto& [c,v]:plan.changes)put(c,v.index,v.sub,v.z);
                done=true;++native;
            }
            }
            // Short stepped erasures may contain only the low part of an
            // inner face. Recover its lip from the adjacent high ground.
            for(int axis=0;axis<2 && !done;++axis){
                auto at=[&](int t,int n)->Cell{return axis?Cell{t,n}:Cell{n,t};};
                int lo=INT_MAX,hi=0,mn=INT_MAX,mx=0;
                for(auto [x,y]:q){
                    int t=axis?x:y,n=axis?y:x;
                    lo=std::min(lo,t);hi=std::max(hi,t);
                    mn=std::min(mn,n);mx=std::max(mx,n);
                }
                if(hi-lo<6 || mx-mn>8 || plan.ramps<0 || plan.slopes<0)continue;
                auto height=[&](Cell c){return map.IsCoordInMap(c.first,c.second)?int(map.GetCellAt(c.first,c.second)->Height):-1;};
                int mid=(lo+hi)/2;
                int sign=height(at(mid,mn-1))==base+4?1:-1;
                std::vector<int> lip;
                bool ok=true;
                for(int t=lo;t<=hi;++t){
                    int n=sign>0?mx:mn;
                    while(n>=mn-1 && n<=mx+1 && height(at(t,n))==base)n-=sign;
                    if(n<mn-1 || n>mx+1 || height(at(t,n))!=base+4 ||
                       height(at(t,n-sign))!=base+4 || height(at(t,n+sign))!=base ||
                       !(plan.retired.contains(at(t,n))||plan.retired.contains(at(t,n+sign)))){ok=false;break;}
                    lip.push_back(n);
                }
                if(!ok)continue;
                int a=lip.front(),b=lip.back();
                // At a front-facing staircase the two adjacent single faces can
                // supply one more cell of approach at each end. Never split a TMP.
                Mask corners;
                if(std::abs(a-b)>hi-lo-5){
                    if(sign<0 || std::abs(a-b)>hi-lo-3)continue;
                    int group=plan.FirstTile("CliffSet");
                    if(group<0)continue;
                    for(auto [t,n]:{Cell{lo-1,a},Cell{hi+1,b}}){
                        bool found=false;
                        for(int k=0;k<=1;++k){
                            auto c=at(t,n+k);
                            auto [x,y]=c;
                            if(height(c)!=base || writes.contains(x+y*width))continue;
                            auto& old=*map.GetCellAt(x,y);
                            int id=TileAt(old);
                            if(id<group+11||id>group+13||old.TileSubIndex ||
                               CMapDataExt::TileData[id].Width!=1 || CMapDataExt::TileData[id].Height!=1)continue;
                            corners.insert(c);found=true;break;
                        }
                        if(!found)ok=false;
                    }
                    if(!ok)continue;
                    --lo;++hi;lip.insert(lip.begin(),a);lip.push_back(b);
                }
                int span=hi-lo-5;
                auto edge=[&](int t){return a+int(std::lround(double(b-a)*std::clamp(t-lo-3,0,span)/span));};
                for(int t=lo;t<=hi;++t)if(std::abs(edge(t)-lip[t-lo])>(corners.empty()?1:2))ok=false;
                if(!ok)continue;
                plan.changes.clear();
                int set=CINI::CurrentTheater->GetInteger("General","CliffRamps",-1);
                auto cap=[&](bool left){
                    int off=axis?(sign>0?(left?3:2):(left?7:8)):(sign>0?(left?0:1):(left?4:5));
                    int t=left?lo:hi-2,n=(left?a:b)-(sign>0?1:2);
                    auto [x,y]=at(t,n);
                    if(!plan.Piece(plan.ramps+off,set,x,y))return false;
                    if(!left && sign<0){
                        auto [cx,cy]=at(t+1,n+2);
                        if(!plan.Piece(plan.ramps+(axis?9:6),set,cx,cy))return false;
                    }
                    return true;
                };
                plan.retired.insert(corners.begin(),corners.end());
                bool placed=cap(true)&&cap(false);
                for(auto c:corners)plan.retired.erase(c);
                if(!placed)continue;
                auto v=[&](int x,int y){
                    int t=axis?x:y,n=axis?y:x;
                    return VertexHeight{x,y,std::clamp((sign>0?3:2)+sign*(edge(t)-n),0,4)};
                };
                for(int t=lo+3;t<=hi-3 && ok;++t){
                    int start=std::min(edge(t),edge(t+1))-(sign>0?1:2);
                    int end=std::max(edge(t),edge(t+1))+(sign>0?2:1);
                    for(int n=start;n<=end;++n){
                        auto [x,y]=at(t,n);
                        std::array<VertexHeight,4> corners{v(x,y),v(x,y+1),v(x+1,y+1),v(x+1,y)};
                        int type=VertexHeight::GetRampType(corners,true);
                        int id=type<0?0:CMapDataExt::GetRampIndex(0,type);
                        if(type==-2 || id<0 || id>=CMapDataExt::TileDataCount ||
                           !CMapDataExt::TileData[id].TileBlockDatas ||
                           CMapDataExt::TileData[id].TileBlockDatas[0].RampType!=type+1 ||
                           !plan.Add({x,y},id,0,base+VertexHeight::GetBasicHeight(corners))){ok=false;break;}
                    }
                }
                for(auto c:q)if(!plan.changes.contains(c))ok=false;
                for(auto c:corners)if(!plan.changes.contains(c))ok=false;
                for(auto& [c,vv]:plan.changes)if(!corners.contains(c)&&!can(c))ok=false;
                if(!ok)continue;
                if(!corners.empty()){
                    int group=plan.FirstTile("CliffSet");
                    auto single=[&](Cell c,int k,int h){
                        auto [x,y]=c;
                        if(height(c)!=base+h||writes.contains(x+y*width))return false;
                        auto& old=*map.GetCellAt(x,y);
                        int id=TileAt(old);
                        return id==group+k && !old.TileSubIndex && CMapDataExt::TileData[id].Width==1 &&
                            CMapDataExt::TileData[id].Height==1;
                    };
                    auto face=[&](Cell c){return single(c,11,0)||single(c,12,0)||single(c,13,0);};
                    auto putCorner=[&](Cell c,int id,int dz){
                        auto [x,y]=c;
                        if(!map.IsCoordInMap(x,y) || writes.contains(x+y*width)||plan.changes.contains(c))return false;
                        auto& old=*map.GetCellAt(x,y);
                        if(old.Structure>=0||old.Terrain>=0||old.Unit>=0||old.Aircraft>=0||
                            old.Infantry[0]>=0||old.Infantry[1]>=0||old.Infantry[2]>=0)return false;
                        plan.changes[c]={id,0,base+dz};
                        return true;
                    };
                    for(auto c:corners){
                        int t=axis?c.first:c.second,n=axis?c.second:c.first;
                        int dir=t==lo?-1:1;
                        if(plan.changes.at(c).z==base){
                            // The low subcell of R1 displaces a single inner face.
                            // Bevel the preceding exposed tip to keep the lip level.
                            Cell tip=at(t+dir,n),foot=at(t+dir,n+1);
                            Cell h=at(t+2*dir,n+1),l=at(t+2*dir,n+2);
                            int wall=group+(axis?17:7);
                            auto matches=[&](Cell pos,int sub){
                                if(height(pos)!=base+(sub?0:4))return false;
                                auto& old=*map.GetCellAt(pos.first,pos.second);
                                return TileAt(old)==wall && old.TileSubIndex==sub;
                            };
                            if(single(tip,33,4)&&face(foot)&&matches(h,0)&&matches(l,1)&&
                               height(at(t+2*dir,n))==base+4&&height(at(t+3*dir,n+1))==base+4){
                                ok=putCorner(tip,group+11,0)&&putCorner(foot,0,0)&&
                                    putCorner(h,group+12,0)&&putCorner(l,0,0)&&ok;
                            }
                        }else{
                            Cell toe=at(t+dir,n),inner=at(t+dir,n-1),next=at(t+2*dir,n-1);
                            if(face(inner)&&can(next)&&height(next)==base&&height(at(t+2*dir,n-2))==base+4){
                                ok=putCorner(inner,0,4)&&putCorner(next,group+12,0)&&ok;
                            }
                            if(height(toe)==base&&can(toe))ok=putCorner(toe,group+11,0)&&ok;
                        }
                    }
                }
                if(!ok)continue;
                if(axis && sign>0){
                    int cliff=plan.FirstTile("CliffSet");
                    auto intact=[&](Cell c,int id,int dz){
                        auto [x,y]=c;
                        if(!map.IsCoordInMap(x,y) || writes.contains(x+y*width))return false;
                        const auto& old=*map.GetCellAt(x,y);
                        return TileAt(old)==id && old.TileSubIndex==0 && old.Height==base+dz;
                    };
                    if(cliff>=0 && cliff+33<CMapDataExt::TileDataCount &&
                       IsFlatSingleTile(cliff+12) && CMapDataExt::TileData[cliff+12].TileBlockDatas[0].ImageData &&
                       CMapDataExt::TileData[cliff+12].TileSet==CMapDataExt::TileData[cliff].TileSet &&
                       CoverFrontStep(plan,cliff,at(lo,a),intact))
                        EditorTrace::Log(L"正面遮挡 R4 子格2 → C13 (%d,%d) 高度=%d",lo,a+1,base);
                }
                for(auto& [c,vv]:plan.changes)put(c,vv.index,vv.sub,vv.z);
                done=true;++native;
                Logger::Raw("[GlobalEditor] Stepped reverse mouth.\n");
            }
            // A long rear straight ending with a perpendicular short face:
            // retain that whole end piece as the abutment, never half its TMP.
            for(int axis=0;axis<2 && !done;++axis){
                if(plan.ramps<0||plan.slopes<0||q.size()<10)continue;
                auto at=[&](int t,int n)->Cell{return axis?Cell{t,n}:Cell{n,t};};
                int lo=INT_MAX,hi=0,edge=axis?q.front().second:q.front().first;
                for(auto [x,y]:q){lo=std::min(lo,axis?x:y);hi=std::max(hi,axis?x:y);}
                if(hi-lo+1!=int(q.size()))continue;
                bool straight=true;
                for(int t=lo;t<=hi;++t)if(!plan.retired.contains(at(t,edge)))straight=false;
                if(!straight)continue;
                auto value=[&](Cell c)->const CellData&{return *map.GetCellAt(c.first,c.second);};
                int group=plan.FirstTile("CliffSet");
                if(group<0)continue;
                int last=TileAt(value(at(hi,edge)));
                if(last!=group+(axis?7:17) || TileAt(value(at(hi-1,edge)))!=last ||
                   value(at(hi,edge)).TileSubIndex!=1 || value(at(hi-1,edge)).TileSubIndex!=0)continue;
                plan.changes.clear();plan.upper.clear();plan.outline.clear();
                for(int t=lo-2;t<=hi;++t){
                    Cell inward=at(t,edge+1),outward=at(t,edge-1);
                    if(!map.IsCoordInMap(inward.first,inward.second)||!map.IsCoordInMap(outward.first,outward.second)||
                       value(inward).Height!=base+4 || value(outward).Height!=base){straight=false;break;}
                    plan.upper.insert(inward);plan.outline.insert(at(t,edge));
                }
                if(!straight||!plan.Ramp(at(lo-1,edge),at(hi-1,edge)))continue;
                for(auto& [c,t]:plan.changes)if(!can(c))straight=false;
                if(!straight)continue;
                for(auto& [c,t]:plan.changes)put(c,t.index,t.sub,t.z);
                for(int t=hi-1;t<=hi;++t){
                    auto [x,y]=at(t,edge);
                    writes.try_emplace(x+y*width,*map.GetCellAt(x,y));
                }
                done=true;++native;
                Logger::Raw("[GlobalEditor] Rear mouth with corner abutment.\n");
            }
            if(done)continue;
            if(q.size()>=6 && plan.ramps>=0 && plan.slopes>=0){
                plan.upper.clear();plan.outline.clear();plan.changes.clear();
                Mask rim;
                for(auto [x,y]:q)for(int i=-8;i<=8;++i)for(int j=-8;j<=8;++j)
                    if(map.IsCoordInMap(x+i,y+j)&&map.GetCellAt(x+i,y+j)->Height==base+4)
                        plan.upper.emplace(x+i,y+j);
                for(auto c:plan.upper)for(auto [dx,dy]:cardinal){
                    Cell n{c.first+dx,c.second+dy};
                    if(!plan.upper.contains(n)&&map.IsCoordInMap(n.first,n.second)&&
                       map.GetCellAt(n.first,n.second)->Height==base){
                        plan.outline.insert(c);
                        if(plan.retired.contains(c) || (plan.retired.contains(n) && can(c)))rim.insert(c);
                    }
                }
                if(plan.CurvedMouth(rim) || plan.RearPair(rim)){
                    bool safe=true;
                    for(auto& [c,v]:plan.changes)if(!can(c))safe=false;
                    if(safe){
                        for(auto& [c,v]:plan.changes)put(c,v.index,v.sub,v.z);
                        ++native;continue;
                    }
                }
                plan.changes.clear();
            }
            // Curved openings: grow into clear ground on both sides. Match
            // unchanged terrain at the perimeter with a bounded vertex field.
            Mask patch=plan.retired,vertices;
            for(int step=0;step<5;++step){
                Mask next=patch;
                for(auto [x,y]:patch)for(auto [dx,dy]:cardinal)
                    if(can({x+dx,y+dy}))next.emplace(x+dx,y+dy);
                patch.swap(next);
            }
            for(auto [x,y]:patch)for(int i=0;i<2;++i)for(int j=0;j<2;++j)vertices.emplace(x+i,y+j);
            std::map<Cell,int> low,high;
            bool hasLow=false,hasHigh=false,ok=true;
            for(auto c:vertices){
                low[c]=high[c]=100;
                for(int i=-1;i<=0;++i)for(int j=-1;j<=0;++j){
                    Cell n{c.first+i,c.second+j};
                    if(patch.contains(n) || !map.IsCoordInMap(n.first,n.second))continue;
                    auto& old=*map.GetCellAt(n.first,n.second);
                    if(!IsFlatSingleTile(TileAt(old)))continue;
                    if(old.Height==base){low[c]=0;hasLow=true;}
                    if(old.Height==base+4){high[c]=0;hasHigh=true;}
                }
            }
            if(!hasLow || !hasHigh){
                if(!hasLow && hasHigh){
                    for(auto c:q)if(can(c))put(c,0,0,base+4);
                }else if(!hasLow){
                    for(auto c:q)put(c,0,0,base);
                    ++forcedGrades;
                    FlagProblem(window,q.front(),L"未找到高低参照，已按崖底高度强制清除");StoreMarks();
                }
                continue;
            }
            for(auto* field:{&low,&high}){
                std::vector<Cell> queue;
                for(auto [c,d]:*field)if(!d)queue.push_back(c);
                for(size_t i=0;i<queue.size();++i){
                    auto [x,y]=queue[i];
                    for(auto [dx,dy]:cardinal){
                        auto it=field->find({x+dx,y+dy});
                        if(it!=field->end() && it->second==100){
                            it->second=field->at(queue[i])+1;queue.push_back(it->first);
                        }
                    }
                }
            }
            plan.changes.clear();
            plan.TryFailed(reverseAudit.requests.back(),&writes);
            Cell problemCell=q.front();
            const wchar_t* reason=L"高低两侧的顶点间距不足四格，已强制铺坡，局部可能有落差";
            auto v=[&](int x,int y){
                int a=low.at({x,y}),b=high.at({x,y});
                if(a+b<4 && ok){ok=false;problemCell={x,y};}
                return VertexHeight{x,y,plan.SeamHeight(x,y,std::clamp((a-b+5)/2,0,4))};
            };
            for(auto [x,y]:patch){
                if(plan.changes.contains({x,y}))continue;
                std::array<VertexHeight,4> corners{v(x,y),v(x,y+1),v(x+1,y+1),v(x+1,y)};
                int type=VertexHeight::GetRampType(corners,true);
                auto& old=*map.GetCellAt(x,y);
                int z=base+VertexHeight::GetBasicHeight(corners);
                bool erased=plan.retired.contains({x,y});
                if(!erased && type==-1 && z==old.Height)continue;
                int tile=erased?0:TileAt(old);
                if(type>=0)tile=CMapDataExt::GetRampIndex(tile,type);
                if(!can({x,y}) || type==-2 || tile<0 || tile>=CMapDataExt::TileDataCount ||
                    !CMapDataExt::TileData[tile].TileBlockDatas ||
                    CMapDataExt::TileData[tile].TileBlockDatas[0].RampType!=type+1){
                    ok=false;problemCell={x,y};
                    reason=L"坡格受阻或缺少匹配瓦片，已强制导入可用坡格，缺块处按低角铺平";
                    if(!erased)continue;
                    tile=0;
                }
                plan.changes.emplace(Cell{x,y},PlateauPlan::Tile{tile,0,z});
            }

            for(auto& [c,t]:plan.changes)put(c,t.index,t.sub,t.z);
            ++graded;
            if(!ok){
                ++forcedGrades;
                FlagProblem(window,problemCell,reason);StoreMarks();
                Logger::Raw("[GlobalEditor] Forced grade with seam marker.\n");
            }
        }
        char log[120]{};
        EditorTrace::Log(L"接坡 原生=%d 普通=%d 强制=%d",native,graded,forcedGrades);
        sprintf_s(log,"[GlobalEditor] Reverse grades: %d native, %d fitted.\n",native,graded);
        Logger::Raw(log);
    }

    void ImportDraft(HWND hwnd, bool terrain=false)
    {
        EditorTrace::Log(L"导入 草稿=%u 擦除=%u 移动=%u 区域=%u",unsigned(draft.size()),unsigned(draft.erasedPieces.size()),unsigned(draft.movedPieces.size()),unsigned(draft.regions.size()));
        auto& map = CMapData::Instance();
        if (draft.empty() && draft.erasedPieces.empty())
            return;
        if (map.Size.Width != mapWidth || map.Size.Height != mapHeight || !map.CellDatas){Status(hwnd,L"地图已变化或未就绪，请刷新预览，草稿已保留。");return;}
        for(const auto& [c,m]:draft){
            auto g=GroupAt(m.group);
            if(g && IsShore(g->Type)){
                PaintSea(hwnd);return;
            }
        }
        if (!draft.empty() && terrain)
        {
            PlateauPlan plan;
            if(!draft.empty() && std::all_of(draft.begin(),draft.end(),[](const auto& entry){
                auto g=GroupAt(entry.second.group);
                return entry.second.tool==Spray && g && g->Type==V::Cliff;
            })){
                auto path=std::filesystem::path(paletteFile).parent_path() / "GlobalEditor.last.area";
                std::ofstream file(path);
                file<<"GE1CG "<<mapWidth<<" "<<mapHeight<<" 4\n";
                for(auto& [c,m]:draft)file<<c.first<<" "<<c.second<<" "<<int(draft.gaps.contains(c))<<"\n";
            }
            if (!plan.Plan(draft))
            {
                if (plan.missingSide && NeedsDirection(draft,*plan.missingSide,true))
                    return;
                FlagProblem(hwnd,plan.problemAt.value_or(draft.begin()->first),plan.problem?plan.problem:L"未找到有效拼接方案");
                StoreMarks();
                if(!draft.regions.empty() || std::any_of(draft.begin(),draft.end(),[](const auto& e){return e.second.tool==Spray;})){
                    Status(hwnd,L"区域拼接未完成，已保留草稿和标记");return;
                }
                // A fill conflict must not block the independent cliff traces.
            }
            else
            {
                plan.JoinSlopeEdges();
                // Ordinary ramp cells may be legitimately regraded after the original
                // candidate is bound. Verify their final planned values on readback.
                for(auto& r:plan.requests)for(auto& [c,t]:r.expected){
                    auto it=plan.changes.find(c);
                    if(it==plan.changes.end()||plan.remainingErrors)continue;
                    auto surface=[](int id){return id>=0&&id<CMapDataExt::TileDataCount&&
                        (IsFlatSingleTile(id)||CMapDataExt::TileData[id].TileSet==CMapDataExt::RampBase);};
                    if(surface(t.index)&&surface(it->second.index))t=it->second;
                }

                plan.CheckRearCaps();
                if(plan.issues)StoreMarks();
                if(plan.changes.empty()){Status(hwnd,L"无可写入的地形，已保留草稿和标记");return;}
                if (reverseMode)
                {
                    std::vector<int> hits;
                    for (const auto& [at,value] : plan.changes)
                        hits.push_back(map.GetCoordIndex(at.first,at.second));
                    for (int pos : RetiredCells(hits,true))
                        plan.changes.try_emplace(Cell{pos%map.MapWidthPlusHeight,pos/map.MapWidthPlusHeight},
                            PlateauPlan::Tile{0,0,GroundHeight(map.CellDatas[pos])});
                }
                const bool shapedRamp=!draft.rampRopes.empty();
                plan.Apply();
                auto audit=plan.Audit(hwnd,L"区域");
                CMapDataExt::RefreshAllWindows();
                CaptureMap();
                UpdateButtons(hwnd);
                EditorTrace::Log(L"区域写入=%u 局部异常=%u 未匹配坡口=%d 遮挡待查=%d",unsigned(plan.changes.size()),plan.issues,audit.Bad(),audit.covered);
                auto summary=std::wstring(plan.issues||audit.Bad()?L"已强制导入。":L"已导入。");
                if(audit.total)summary+=audit.Text();
                if(plan.issues)summary+=L" 其他异常 "+std::to_wstring(plan.issues)+L"。";
                if(shapedRamp)summary+=L"黑线按两端直线作为边界。";
                Status(hwnd,summary+L"可在地编撤销。");
                return;
            }
        }
        std::map<unsigned, std::map<unsigned, Cell>> strokes;
        for (const auto& [cell, mark] : draft)
            if (mark.group >= 0)
                strokes[mark.stroke][mark.order] = cell;
        if (!strokes.empty() || draft.empty())
        {
            std::vector<GlobalEditor::ConnectedPath> paths;
            for (const auto& [id, cells] : strokes)
            {
                const size_t offset=paths.size();
                std::optional<Cell> previous;
                std::optional<unsigned> previousOrder;
                for (const auto& [order,cell] : cells)
                {
                    if (!previous || order!=*previousOrder+1 ||
                        std::abs(previous->first-cell.first)>1 || std::abs(previous->second-cell.second)>1)
                        paths.push_back({draft.at(cell).group,{},id});
                    paths.back().points.push_back({cell.first,cell.second});
                    previous=cell;
                    previousOrder=order;
                }
                if (!draft.closedLines.contains(id))
                    continue;
                auto& head=paths[offset].points;
                auto& tail=paths.back().points;
                const auto a=head.front(),b=tail.back();
                if (std::max(std::abs(a.x-b.x),std::abs(a.y-b.y))>1)
                    continue;
                if (paths.size()==offset+1 && head.size()>2)
                    head.push_back(a);
                else if (paths.size()>offset+1)
                {
                    tail.insert(tail.end(),head.begin(),head.end());
                    paths.erase(paths.begin()+offset);
                }
            }
            JoinPaths(paths);
            std::vector<GlobalEditor::ConnectionError> gaps;
            forcedGrades=0;reverseAudit.requests.clear();
            const bool placed = GlobalEditor::ImportConnectedPaths(paths,gaps);
            if (!placed && gaps.empty())
            {
                Status(hwnd,EditorTrace::reason);
                return;
            }
            for (const auto& error : gaps)
            {
                using Issue = GlobalEditor::ConnectionIssue;
                const wchar_t* reason=L"当前连接组不可用";
                switch (error.issue)
                {
                case Issue::TooShort: reason=L"线段太短，接着端点再画几格"; break;
                case Issue::Overlap: reason=L"瓦块重叠，已断开交叉段"; break;
                case Issue::Turn: reason=L"转向无法接通，已在这里断开"; break;
                case Issue::Boundary: reason=L"瓦块越界或组合不匹配"; break;
                default: break;
                }
                FlagProblem(hwnd,{error.cell.x,error.cell.y},reason);
            }
            if (!gaps.empty())
                StoreMarks();
            if (!placed || window != hwnd)
                return;
            CMapDataExt::RefreshAllWindows();
            auto verified=reverseAudit.Audit(hwnd,L"反向");
            reverseAudit.requests.clear();
            Draft remaining = draft;
            remaining.erasedPieces.clear();
            remaining.movedPieces.clear();
            std::erase_if(remaining, [](const auto& entry){return entry.second.group>=0;});
            CaptureMap();
            draft=std::move(remaining);
            UpdateButtons(hwnd);
            if(verified.total)Status(hwnd,std::wstring(verified.Bad()||forcedGrades||!gaps.empty()?L"已强制导入。":L"已导入。")+verified.Text()+
                L"连接错误 "+std::to_wstring(gaps.size())+L"，强制处理 "+std::to_wstring(forcedGrades)+L"。可在地编撤销。");
            else Status(hwnd,forcedGrades ? L"坡面已强制导入，红叉可查看接缝问题，可在地编撤销。" : gaps.empty() ? L"已导入连接地形" : L"已导入可连接的部分，红叉处留空。可在地编中一次撤销。");
            return;
        }
        std::vector<Cell> valid;
        for (const auto& [cell, mark] : draft)
        {
            if (IsLineTool(mark.tool) || !IsFlatSingleTile(mark.tile < 0 ? sampledTile : mark.tile) ||
                !map.IsCoordInMap(cell.first, cell.second) ||
                !IsFlatSingleTile(TileAt(*map.GetCellAt(cell.first, cell.second))))
            {
                FlagProblem(hwnd,cell,IsLineTool(mark.tool) ? L"请先选连接地形再画线" :
                    L"此处需要平坦单格瓦片，Shift + 左键可采样");
                continue;
            }
            valid.push_back(cell);
        }
        if (valid.size()!=draft.size())
            StoreMarks();
        if (valid.empty())
            return;
        std::vector<int> hits;
        for (auto [x,y] : valid)
            hits.push_back(map.GetCoordIndex(x,y));
        const auto retired = RetiredCells(hits,valid.size()==draft.size());
        int left = draft.begin()->first.first;
        int right = left;
        int top = draft.begin()->first.second;
        int bottom = top;
        for (const auto& [cell, mark] : draft)
        {
            left = std::min(left, cell.first);
            right = std::max(right, cell.first);
            top = std::min(top, cell.second);
            bottom = std::max(bottom, cell.second);
        }
        for (int pos : retired)
        {
            const int x=pos%map.MapWidthPlusHeight, y=pos/map.MapWidthPlusHeight;
            left=std::min(left,x); right=std::max(right,x);
            top=std::min(top,y); bottom=std::max(bottom,y);
        }
        map.SaveUndoRedoData(true, std::max(0, left - 1), std::max(0, top - 1),
            std::min(map.MapWidthPlusHeight - 1, right + 1),
            std::min(map.MapWidthPlusHeight - 1, bottom + 1));
        for (int pos : retired)
        {
            ClearTerrain(map.CellDatas[pos]);
            map.UpdateMapPreviewAt(pos%map.MapWidthPlusHeight,pos/map.MapWidthPlusHeight);
        }
        for (const auto& cell : valid)
        {
            const auto& mark=draft.at(cell);
            const auto [x, y] = cell;
            map.SetTileAt(map.GetCoordIndex(x, y), mark.tile < 0 ? sampledTile : mark.tile);
            map.UpdateMapPreviewAt(x, y);
        }
        CMapDataExt::RefreshAllWindows();
        CaptureMap();
        UpdateButtons(hwnd);
        Logger::Raw("[GlobalEditor] Draft imported.\n");
    }

    // Refresh the base layer without resetting zoom, history or uncommitted ink.
    void SyncPreview(HWND hwnd)
    {
        auto& map=CMapData::Instance();
        if(!map.CellDatas || map.CellDataCount<=0 || mapWidth!=map.Size.Width ||
           mapHeight!=map.Size.Height || pending || pulling || rightPressed || IsIconic(hwnd)) return;
        BITMAPINFO info{};
        void* data=nullptr;
        int stride=0;
        map.GetMapPreview(data,&info,stride);
        const auto& h=info.bmiHeader;
        if(!data || h.biWidth!=2*mapWidth || h.biHeight!=mapHeight || h.biBitCount!=24 ||
           h.biCompression!=BI_RGB || stride!=((h.biWidth*3+3)&~3) || pixels.size()!=size_t(stride)*mapHeight) return;
        bool changed=std::memcmp(pixels.data(),data,pixels.size())!=0;
        if(changed) std::memcpy(pixels.data(),data,pixels.size());
        static std::vector<unsigned> terrain;
        bool rebuild=false;
        if(reverseMode){
            if(terrain.size()!=size_t(map.CellDataCount)){terrain.resize(map.CellDataCount);rebuild=true;}
            for(int i=0;i<map.CellDataCount;++i){
                const auto& c=map.CellDatas[i];
                unsigned code=unsigned(TileAt(c)) | (unsigned(c.TileSubIndex)<<16) | (unsigned(c.Height)<<24);
                if(terrain[i]!=code){terrain[i]=code;rebuild=true;}
            }
        }else terrain.clear();
        if(rebuild){
            auto old=std::move(originals);
            ReadOriginals();
            std::map<unsigned,unsigned> ids;
            for(unsigned i=0;i<old.size();++i){
                if(old[i].cells.empty()) continue;
                auto pos=pieceAt.find(old[i].cells.front());
                if(pos==pieceAt.end())continue;
                const auto& now=originals[pos->second];
                if(now.tile==old[i].tile && now.cells==old[i].cells)ids.emplace(i,pos->second);
            }
            auto update=[&](Draft& d){
                for(auto* set:{&d.erasedPieces,&d.movedPieces}){
                    std::set<unsigned> mapped;
                    for(auto i:*set)if(ids.contains(i)) mapped.insert(ids.at(i));
                    set->swap(mapped);
                }
                std::map<unsigned,Rope> pins;
                for(auto& [i,r]:d.originalPins)if(ids.contains(i))pins.emplace(ids.at(i),std::move(r));
                d.originalPins.swap(pins);
            };
            update(draft);
            for(auto& d:undo)update(d);
            for(auto& d:redo)update(d);
            UpdateButtons(hwnd);
        }
        if(changed || rebuild){
            InvalidateRect(hwnd,nullptr,FALSE);
            Logger::Raw("[GlobalEditor] Live preview synchronized.\n");
        }
    }

    void LocalSlope(HWND hwnd,Cell center){
        if(!draft.empty() || !draft.erasedPieces.empty() || !draft.regions.empty()){
            Status(hwnd,L"请先导入草稿，再局部修坡");return;
        }
        auto& map=CMapData::Instance();
        if(!map.CellDatas || map.Size.Width!=mapWidth || map.Size.Height!=mapHeight)return;
        PlateauPlan plan;plan.repairing=true;
        int z=14;
        for(int i=0;i<repairSize;++i)for(int j=0;j<repairSize;++j){
            int x=center.first+i-repairSize/2,y=center.second+j-repairSize/2;
            if(!map.IsCoordInMap(x,y))continue;
            auto& v=*map.GetCellAt(x,y);int id=TileAt(v);
            if(id<0||id>=CMapDataExt::TileDataCount)continue;
            auto& td=CMapDataExt::TileData[id];
            if(td.Width!=1||td.Height!=1||(!td.Morphable&&td.TileSet!=CMapDataExt::RampBase))continue;
            z=std::min(z,int(v.Height));plan.slopeCells.emplace(x,y);
        }
        plan.base=std::min(10,z);
        std::erase_if(plan.slopeCells,[&](auto c){return map.GetCellAt(c.first,c.second)->Height>plan.base+4;});
        plan.JoinSlopeEdges();
        EditorTrace::Log(L"P14 局部修坡 (%d,%d) 范围=%d 候选改动=%u 剩余=%d",center.first,center.second,repairSize,unsigned(plan.changes.size()),plan.remainingErrors);
        if(plan.remainingErrors || plan.changes.empty()){
            Status(hwnd,L"没有可安全修正的普通坡面，保留原图和标记。可换范围或用画坡重开崖口");return;
        }
        plan.Apply();CMapDataExt::RefreshAllWindows();CaptureMap();UpdateButtons(hwnd);
        Status(hwnd,L"局部修坡已写入 "+std::to_wstring(plan.changes.size())+L" 格，可在地编撤销。Ctrl + 左键可删除标记");
    }
    void StampMouth(HWND hwnd,WPARAM keys){
        auto [x,y]=*mouthStart;auto [u,v]=mouthEnd;
        bool axis=std::abs(x-u)>=std::abs(y-v);
        int lo=axis?std::min(x,u):std::min(y,v),hi=axis?std::max(x,u):std::max(y,v);
        int n=axis?(y+v)/2:(x+u)/2;
        int sign=(axis?cursorCell.second:cursorCell.first)>=n?1:-1;
        int flex=(keys&MK_SHIFT)?0:(keys&MK_CONTROL)?5:3;
        if(hi-lo<2){Status(hwnd,L"拖动至少三格以指定坡宽");CancelStroke();return;}
        bool original=draft.empty() && draft.regions.empty();
        if(original&&!reverseMode){
            reverseMode=true;CheckDlgButton(hwnd,ReverseMode,BST_CHECKED);ReadOriginals();
        }
        Draft next=draft;
        auto& map=CMapData::Instance();
        MouthIntent cfg{int(axis),sign,reach,flex,variantNo};
        int hits=0;
        for(int t=lo;t<=hi;++t){
            int edge=(axis?y:x)+int(std::round(double(t-(axis?x:y))*(axis?v-y:u-x)/double(axis?u-x:v-y)));
            for(int step=-1;step<=reach-2;++step){
                int a=edge+sign*step;
                Cell c=axis?Cell{t,a}:Cell{a,t};
                if(!map.IsCoordInMap(c.first,c.second))continue;
                if(original){
                    auto it=pieceAt.find(map.GetCoordIndex(c.first,c.second));
                    if(it==pieceAt.end()||it->second>=originals.size())continue;
                    auto& src=originals[it->second];auto g=GroupAt(src.key);
                    if(!g||g->WaterCliff||g->Type!=V::Cliff)continue;
                    next.erasedPieces.insert(it->second);
                }else{
                    bool inside=next.contains(c);
                    for(auto& [id,m]:next.regions)if(m.contains(c)){inside=true;break;}
                    if(!inside)continue;
                    next.gaps.insert(c);
                }
                next.intents[c]=cfg;++hits;
            }
        }
        EditorTrace::Log(L"P14 画坡 宽=%d 深=%d 轴=%d 方向=%d 调整=%d 方案=%d 命中=%d",hi-lo+1,reach,axis,sign,flex,variantNo+1,hits);
        if(hits){Remember();draft=std::move(next);UpdateButtons(hwnd);}
        Status(hwnd,hits?L"已记录坡口，点击地形绘制导入。可继续画坡或撤回。":L"没有选中陆地悬崖或涂色区，请沿崖口拖动");
        CancelStroke();InvalidateRect(hwnd,nullptr,FALSE);
    }
    LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if(message==WM_LBUTTONDOWN || message==WM_LBUTTONUP || message==WM_RBUTTONDOWN || message==WM_LBUTTONDBLCLK ||
           (message==WM_MOUSEMOVE && pending && (wParam & MK_LBUTTON))){
            auto c=PointToCell(hwnd,lParam);
            if(c && (message!=WM_MOUSEMOVE || !last || last->x!=c->x || last->y!=c->y))
                EditorTrace::Log(L"%ls (%ld,%ld) 工具=%d 地形=%d 反向=%d 修饰=%u",
                    message==WM_MOUSEMOVE?L"经过":message==WM_LBUTTONUP?L"松开":message==WM_RBUTTONDOWN?L"右键":message==WM_LBUTTONDBLCLK?L"双击":L"按下",
                    c->x,c->y,int(tool),int(terrainKey),int(reverseMode),unsigned(wParam));
        }
        if((tool==MouthTool||tool==RepairTool)&&!directionPick){
            if(message==WM_RBUTTONDOWN && tool==MouthTool){
                variantNo=(variantNo+1)%4;
                Status(hwnd,L"优先使用可行方案 "+std::to_wstring(variantNo+1)+L"，不足时用首选。左键确认");return 0;
            }
            if(message==WM_MOUSEWHEEL && tool==MouthTool){
                reach=std::clamp(reach+(GET_WHEEL_DELTA_WPARAM(wParam)>0?1:-1),3,9);
                Status(hwnd,L"坡口选区纵深 "+std::to_wstring(reach)+L" 格，原生接坡保持四级高差");
                InvalidateRect(hwnd,nullptr,FALSE);return 0;
            }
            if(message==WM_LBUTTONDOWN || message==WM_LBUTTONUP || message==WM_MOUSEMOVE){
                auto hit=PointToCell(hwnd,lParam);
                if(hit)cursorCell={hit->x,hit->y};
                if(tool==RepairTool){
                    if(hit && message==WM_LBUTTONDOWN)LocalSlope(hwnd,cursorCell);
                    if(message==WM_MOUSEMOVE)InvalidateRect(hwnd,nullptr,FALSE);
                    if(!rightPressed)return 0;
                }else{
                    if(message==WM_LBUTTONDOWN && hit){
                        if(aiming && mouthStart)StampMouth(hwnd,wParam);
                        else {mouthStart=mouthEnd=cursorCell;SetCapture(hwnd);}
                    }else if(mouthStart && !aiming){
                        mouthEnd=cursorCell;
                        if(message==WM_LBUTTONUP){
                            aiming=true;ReleaseCapture();
                            Status(hwnd,L"移向下坡侧，左键确认。Shift 固定宽度，Ctrl 放宽，右键换方案，滚轮调纵深");
                        }
                    }
                    if(mouthStart)InvalidateRect(hwnd,nullptr,FALSE);
                    return 0;
                }
            }
        }
        switch (message)
        {
        case WM_CREATE:
        {
            EditorTrace::Log(L"P14 全局编辑器打开 %dx%d",mapWidth,mapHeight);
            const wchar_t* labels[]{L"选中工具", L"画线", L"折线", L"泼洒", L"橡皮",
                L"撤回", L"重做", L"全局删除", L"导入"};
            for (int id = Brush; id <= Import; ++id)
            {
                HWND button = CreateWindowW(L"BUTTON", labels[id - Brush], WS_CHILD | WS_VISIBLE |
                    (id <= Eraser ? BS_RADIOBUTTON : BS_PUSHBUTTON),
                    8 + (id - Brush) * 80, 7, id<=Eraser ? 58 : 76, 26, hwnd,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
                SendMessageW(button, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
            }
            for (int id=Brush; id<=Eraser; ++id)
                CreateWindowW(L"BUTTON",L"▾",WS_CHILD|WS_VISIBLE,
                    66+(id-Brush)*80,7,18,26,hwnd,reinterpret_cast<HMENU>(ToolOptions+id-Brush),nullptr,nullptr);
            CreateWindowW(L"BUTTON",L"▾",WS_CHILD,0,0,18,24,hwnd,
                reinterpret_cast<HMENU>(ToolOptions+5),nullptr,nullptr);
            CreateWindowW(L"STATIC",L"",WS_CHILD|SS_CENTER|WS_BORDER,0,0,184,28,hwnd,
                reinterpret_cast<HMENU>(OptionsLabel),nullptr,nullptr);
            CreateWindowW(L"EDIT",L"100",WS_CHILD|WS_BORDER|ES_NUMBER,0,0,47,24,hwnd,
                reinterpret_cast<HMENU>(DensityEdit),nullptr,nullptr);
            CreateWindowW(L"STATIC",L"画笔边长（格）",WS_CHILD|SS_CENTER|WS_BORDER,0,0,184,28,hwnd,
                reinterpret_cast<HMENU>(SizeLabel),nullptr,nullptr);
            CreateWindowW(L"EDIT",std::to_wstring(spraySize).c_str(),WS_CHILD|WS_BORDER|ES_NUMBER|ES_CENTER,0,0,47,24,hwnd,
                reinterpret_cast<HMENU>(SizeEdit),nullptr,nullptr);
            SendDlgItemMessageW(hwnd,SizeEdit,EM_SETLIMITTEXT,2,0);
            SetDlgItemInt(hwnd,DensityEdit,sprayDensity,FALSE);
            HWND fill = CreateWindowW(L"BUTTON", L"地形绘制", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                1173, 7, 96, 26, hwnd, reinterpret_cast<HMENU>(FillPlateau), nullptr, nullptr);
            SendMessageW(fill, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
            HWND clearFlags = CreateWindowW(L"BUTTON", L"清除全部标记", WS_CHILD | WS_VISIBLE,
                6, 0, 110, 24, hwnd,reinterpret_cast<HMENU>(ClearWarnings),nullptr,nullptr);
            SendMessageW(clearFlags,WM_SETFONT,reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),TRUE);
            HWND snap = CreateWindowW(L"BUTTON", L"菱形模式", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                120,0,96,24,hwnd,reinterpret_cast<HMENU>(DiamondMode),nullptr,nullptr);
            SendMessageW(snap,WM_SETFONT,reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),TRUE);
            CheckDlgButton(hwnd,DiamondMode,diamond ? BST_CHECKED : BST_UNCHECKED);
            HWND reverse = CreateWindowW(L"BUTTON", L"反向绘图", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                220,0,96,24,hwnd,reinterpret_cast<HMENU>(ReverseMode),nullptr,nullptr);
            SendMessageW(reverse,WM_SETFONT,reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),TRUE);
            HWND pull=CreateWindowW(L"BUTTON",L"牵线工具",WS_CHILD|WS_VISIBLE|BS_RADIOBUTTON,
                320,0,92,24,hwnd,reinterpret_cast<HMENU>(Pull),nullptr,nullptr);
            SendMessageW(pull,WM_SETFONT,reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),TRUE);
            auto mode=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST,
                418,0,146,160,hwnd,reinterpret_cast<HMENU>(PaintMode),nullptr,nullptr);
            for(auto text:{L"绘制预设瓦片",L"绘制多选块",L"高度抬升"})
                SendMessageW(mode,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(text));
            colorless=false;
            CreateWindowW(L"BUTTON",L"无色",WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,786,0,66,24,hwnd,reinterpret_cast<HMENU>(NoColor),nullptr,nullptr);
            paintMode=0;
            SendMessageW(mode,CB_SETCURSEL,0,0);
            CreateWindowW(L"STATIC",L"抬升格数",WS_CHILD,568,0,74,22,hwnd,reinterpret_cast<HMENU>(RiseLabel),nullptr,nullptr);
            CreateWindowW(L"EDIT",L"3",WS_CHILD|WS_BORDER|ES_NUMBER,644,0,42,22,hwnd,reinterpret_cast<HMENU>(RiseEdit),nullptr,nullptr);
            CreateWindowW(L"BUTTON",L"载入区域",WS_CHILD|WS_VISIBLE,692,0,90,24,hwnd,reinterpret_cast<HMENU>(LoadArea),nullptr,nullptr);
            for(int id:{MouthTool,RepairTool,RangeButton})
                CreateWindowW(L"BUTTON",id==MouthTool?L"画坡":id==RepairTool?L"局部修坡":L"5×5",WS_CHILD|WS_VISIBLE,0,0,90,24,hwnd,reinterpret_cast<HMENU>(id),nullptr,nullptr);
            CreateWindowW(L"BUTTON",L"失败试拼",WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,0,0,110,24,hwnd,reinterpret_cast<HMENU>(ForceShoulders),nullptr,nullptr);
            CheckDlgButton(hwnd,ForceShoulders,forceShoulders?BST_CHECKED:BST_UNCHECKED);
            PopulateGroups(hwnd);
            SetTimer(hwnd,7301,300,nullptr);
            UpdateButtons(hwnd);
            return 0;
        }
        case WM_DRAWITEM:
            if (wParam == PickColor)
            {
                const auto& item = *reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
                RECT rect = item.rcItem;
                DrawFrameControl(item.hDC, &rect, DFC_BUTTON, DFCS_BUTTONPUSH |
                    ((item.itemState & ODS_SELECTED) ? DFCS_PUSHED : 0));
                RECT chip{6, 5, 23, 21};
                SetDCBrushColor(item.hDC, terrainKey >= 0 ? PreviewColor(terrainKey) : GetSysColor(COLOR_GRAYTEXT));
                FillRect(item.hDC, &chip, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                FrameRect(item.hDC, &chip, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                rect.left = 26;
                SetBkMode(item.hDC, TRANSPARENT);
                SetTextColor(item.hDC, GetSysColor(terrainKey >= 0 ? COLOR_BTNTEXT : COLOR_GRAYTEXT));
                DrawTextW(item.hDC, L"颜色", -1, &rect, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
                return TRUE;
            }
            break;
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO*>(lParam)->ptMinTrackSize.x = 1300;
            return 0;
        case WM_COMMAND:
        {
            const int id = LOWORD(wParam);
            if(HIWORD(wParam)==BN_CLICKED || HIWORD(wParam)==CBN_SELCHANGE || HIWORD(wParam)==EN_CHANGE){
                wchar_t name[64]{};
                GetDlgItemTextW(hwnd,id,name,64);
                EditorTrace::Log(L"命令 %d %ls 工具=%d 反向=%d",id,name,int(tool),int(reverseMode));
            }
            if(id==ForceShoulders){
                forceShoulders=IsDlgButtonChecked(hwnd,id)==BST_CHECKED;
                Status(hwnd,forceShoulders?L"失败试拼开启：保留候选坡肩和红叉，方便检查，可能有断层":L"失败试拼关闭：无匹配时保留普通坡面并报错");
                return 0;
            }
            if(id==RangeButton){
                repairSize=repairSize==5?10:5;
                SetDlgItemTextW(hwnd,id,repairSize==5?L"5×5":L"10×10");InvalidateRect(hwnd,nullptr,FALSE);return 0;
            }
            if(id==MouthTool || id==RepairTool){
                if(pending||directionPick){Status(hwnd,L"请先收笔并选定方向");return 0;}
                CancelStroke();tool=id;variantNo=0;UpdateButtons(hwnd);
                Status(hwnd,id==MouthTool?L"沿悬崖拖出坡宽，松开后指向低地。滚轮调纵深，右键换方案":L"点击红叉附近修复框内普通坡面。右侧按钮切换范围，保留标记");
                return 0;
            }
            if (id>=ToolOptions && id<=ToolOptions+5)
            {
                const HWND panel=GetDlgItem(hwnd,OptionsLabel), edit=GetDlgItem(hwnd,DensityEdit);
                static int expanded=0;
                auto sizeLabel=GetDlgItem(hwnd,SizeLabel),sizeEdit=GetDlgItem(hwnd,SizeEdit);
                ShowWindow(sizeLabel,SW_HIDE);ShowWindow(sizeEdit,SW_HIDE);
                if (IsWindowVisible(panel) && expanded==id)
                {
                    ShowWindow(panel,SW_HIDE);
                    ShowWindow(edit,SW_HIDE);
                    return 0;
                }
                expanded=id;
                const bool density=id==ToolOptions+Spray-Brush;
                const int x=id==ToolOptions+5 ? 320 : 8+(id-ToolOptions)*80;
                const int y=id==ToolOptions+5 ? CanvasRect(hwnd).bottom-30 : 35;
                SetWindowTextW(panel,density ? L"涂抹密度 (%)" : L"暂无参数");
                SetWindowPos(panel,HWND_TOP,x,y,density?135:184,28,SWP_SHOWWINDOW|SWP_NOACTIVATE);
                if (density)
                {
                    SetWindowPos(edit,HWND_TOP,x+135,y+2,47,24,SWP_SHOWWINDOW|SWP_NOACTIVATE);
                    SetWindowPos(sizeLabel,HWND_TOP,x,y+28,135,28,SWP_SHOWWINDOW|SWP_NOACTIVATE);
                    SetWindowPos(sizeEdit,HWND_TOP,x+135,y+30,47,24,SWP_SHOWWINDOW|SWP_NOACTIVATE);
                }
                else
                    ShowWindow(edit,SW_HIDE);
                return 0;
            }
            if(id==SizeEdit){
                BOOL valid=FALSE;
                UINT n=GetDlgItemInt(hwnd,SizeEdit,&valid,FALSE);
                if(valid) spraySize=int(std::clamp(n,1U,51U));
                if(HIWORD(wParam)==EN_KILLFOCUS) SetDlgItemInt(hwnd,SizeEdit,spraySize,FALSE);
                InvalidateRect(hwnd,nullptr,FALSE);return 0;
            }
            if (id==DensityEdit)
            {
                BOOL valid=FALSE;
                const UINT value=GetDlgItemInt(hwnd,DensityEdit,&valid,FALSE);
                if (valid)
                    sprayDensity=int(std::min(value,100U));
                if (HIWORD(wParam)==EN_KILLFOCUS)
                    SetDlgItemInt(hwnd,DensityEdit,sprayDensity,FALSE);
                return 0;
            }
            pickedEndpoint.reset();
            if (directionPick)
            {
                directionPick.reset();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (id == ReverseMode)
            {
                if (!draft.erasedPieces.empty() || pending)
                {
                    CheckDlgButton(hwnd,ReverseMode,reverseMode ? BST_CHECKED : BST_UNCHECKED);
                    Status(hwnd,L"请先收笔，导入或撤回对原线的擦除后再切换。");
                    return 0;
                }
                reverseMode=IsDlgButtonChecked(hwnd,ReverseMode)==BST_CHECKED;
                ReadOriginals();
                Status(hwnd,reverseMode ? L"已识别 "+std::to_wstring(originals.size())+
                    L" 块连接地形，橡皮擦除原块，导入时生效。" : L"已关闭反向绘图");
                InvalidateRect(hwnd,nullptr,FALSE);
                return 0;
            }
            if (id == DiamondMode)
            {
                diamond=IsDlgButtonChecked(hwnd,DiamondMode)==BST_CHECKED;
                if (guideMouse)
                    UpdateGuide(hwnd,*guideMouse);
                SetFocus(hwnd);
                return 0;
            }
            if (id == ClearWarnings)
            {
                flags.clear();
                StoreMarks();
                Status(hwnd,L"已清除标记，绘制内容保留。");
                return 0;
            }
            if(id==RiseEdit) return 0;
            if(id==NoColor){
                colorless=IsDlgButtonChecked(hwnd,NoColor)==BST_CHECKED;
                Status(hwnd,colorless?L"无色泼洒或画闭合圈删除范围":L"恢复有色绘制");return 0;
            }
            if(id==LoadArea){ LoadRegion(hwnd); return 0; }
            if(id==PaintMode && HIWORD(wParam)==CBN_SELCHANGE){
                paintMode=int(SendDlgItemMessageW(hwnd,PaintMode,CB_GETCURSEL,0,0));
                for(int control:{RiseEdit,RiseLabel}) ShowWindow(GetDlgItem(hwnd,control),paintMode==2?SW_SHOW:SW_HIDE);
                Status(hwnd,paintMode==2?L"画圈或泼洒，边缘自动生成内坡":paintMode==1?L"读取地编多选，Shift + 左键增减单格":L"预设地形或 Shift 采样");
                return 0;
            }
            if(id==FillPlateau){
                if(pending){ Status(hwnd,L"请先收笔");return 0; }
                if(draft.empty() && !draft.erasedPieces.empty()) ImportDraft(hwnd,false);
                else if(paintMode || std::none_of(draft.begin(),draft.end(),[](const auto& e){return e.second.group>=0;}))
                    PaintRegion(hwnd);
                else ImportDraft(hwnd,true);
                return 0;
            }
            if (id == PickColor || id == DefaultColor)
            {
                ChangeInk(hwnd, id == DefaultColor);
                return 0;
            }
            if (id == TerrainGroup)
            {
                if (HIWORD(wParam) == CBN_SELCHANGE)
                {
                    HWND list = GetDlgItem(hwnd, TerrainGroup);
                    const auto row = SendMessageW(list, CB_GETCURSEL, 0, 0);
                    CancelStroke();
                    terrainKey = int(SendMessageW(list, CB_GETITEMDATA, row, 0));
                    UpdateButtons(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    InvalidateRect(GetDlgItem(hwnd, PickColor), nullptr, TRUE);
                }
                return 0;
            }
            CancelStroke();
            if ((id >= Brush && id <= Eraser) || id==Pull)
            {
                tool = id;
                if (id==Pull)
                    Status(hwnd,L"拖动草稿线、反向线或坡口黑线，Ctrl 平移，Shift 固定图钉。");
            }
            else if (id == Undo && !undo.empty())
            {
                redo.push_back(std::move(draft));
                draft = std::move(undo.back());
                undo.pop_back();
            }
            else if (id == Redo && !redo.empty())
            {
                undo.push_back(std::move(draft));
                draft = std::move(redo.back());
                redo.pop_back();
            }
            else if (id == Clear && (!draft.regions.empty() || !draft.empty() || !draft.erasedPieces.empty()))
            {
                Remember();
                draft = Draft{};
            }
            else if(id==Import){
                bool region=!draft.regions.empty() || std::any_of(draft.begin(),draft.end(),[](const auto& e){return e.second.tool==Spray;});
                bool preset=std::any_of(draft.begin(),draft.end(),[](const auto& e){return e.second.group>=0;});
                if(draft.empty() && !draft.erasedPieces.empty()) ImportDraft(hwnd,false);
                else if(paintMode || (region && !preset)) PaintRegion(hwnd);
                else ImportDraft(hwnd,(region && preset) || !draft.highSide.empty());
            }
            if (!reverseMode && !draft.erasedPieces.empty())
            {
                reverseMode=true;
                CheckDlgButton(hwnd,ReverseMode,BST_CHECKED);
                ReadOriginals();
            }
            UpdateButtons(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_TIMER:
            if(wParam==7301) SyncPreview(hwnd);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
        {
            PAINTSTRUCT paint{};
            HDC target = BeginPaint(hwnd, &paint);
            RECT client{}; GetClientRect(hwnd,&client);
            const auto paintStarted = GetTickCount64();
            if (previewBufferSize.cx != client.right || previewBufferSize.cy != client.bottom)
                ReleasePreviewBuffer();
            if (!previewBuffer && client.right > 0 && client.bottom > 0) {
                previewBuffer = CreateCompatibleDC(target);
                previewBitmap = previewBuffer ? CreateCompatibleBitmap(target, client.right, client.bottom) : nullptr;
                if (previewBitmap)
                    previewBufferSize = {client.right, client.bottom};
                else
                    ReleasePreviewBuffer();
            }
            const auto original = previewBitmap ? SelectObject(previewBuffer, previewBitmap) : nullptr;
            HDC dc = original ? previewBuffer : target;
            FillRect(dc,&client,GetSysColorBrush(COLOR_BTNFACE));
            const RECT rect = CanvasRect(hwnd);
            const RECT view = PreviewRect(rect);
            const int width = view.right - view.left;
            const int height = view.bottom - view.top;
            FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            SetStretchBltMode(dc, COLORONCOLOR);
            const auto& preview=pending?*pending:draft;
            std::vector<BYTE> tinted;
            auto tint=[&](Cell c,COLORREF color){
                auto point=MapToPreview({c.first,c.second});
                int w=bitmap.bmiHeader.biWidth,h=bitmap.bmiHeader.biHeight;
                if(point.x<0||point.y<0||point.x>=w||point.y>=h) return;
                if(tinted.empty()) tinted=pixels;
                auto off=(h-1-point.y)*((w*3+3)&~3)+point.x*3;
                for(int k=0;k<3;++k) tinted[off+k]=BYTE((pixels[off+k]*3+((color>>(16-8*k))&255)*2)/5);
            };
            auto field=RegionField(preview);
            auto shade=[](int key)->COLORREF{return key>=0?PreviewColor(key):RGB(121,221,145);};
            for(const auto& [c,key]:field) tint(c,shade(key));
            StretchDIBits(dc, view.left, view.top, width, height, 0, 0,
                bitmap.bmiHeader.biWidth, bitmap.bmiHeader.biHeight, tinted.empty()?pixels.data():tinted.data(),
                &bitmap, DIB_RGB_COLORS, SRCCOPY);
            SetBkMode(dc,TRANSPARENT);
            const auto& marks = pending ? *pending : draft;
            auto screenPoint = [&](int x, int y)
            {
                const POINT point = MapToPreview({x, y});
                return POINT{
                    view.left + LONG((point.x + 0.5) * width / bitmap.bmiHeader.biWidth),
                    view.top + LONG((point.y + 0.5) * height / bitmap.bmiHeader.biHeight)};
            };
            std::map<int, HPEN> terrainPens;
            HPEN brushPen = CreatePen(PS_SOLID, 3, RGB(107, 198, 255));
            HPEN linePen = CreatePen(PS_SOLID, 3, colorless?RGB(255,255,255):RGB(255,206,85));
            HGDIOBJ previous = GetCurrentObject(dc, OBJ_PEN);
            // Project the four *shared* cell edges. Drawing only exterior
            // edges prevents seams where separate brush passes overlap.
            if(!field.empty()){
                int saved=SaveDC(dc);
                IntersectClipRect(dc,rect.left,rect.top,rect.right,rect.bottom);
                auto corner=[&](int x2,int y2)->POINT{
                    double px=mapWidth+(y2-x2)*0.5+0.5;
                    double py=(x2+y2)*0.25-mapWidth/2+0.25;
                    return {view.left+std::lround(px*width/bitmap.bmiHeader.biWidth),
                            view.top+std::lround(py*height/bitmap.bmiHeader.biHeight)};
                };
                std::map<int,std::vector<POINT>> segments;
                for(const auto& [c,key]:field){
                    if(marks.gaps.contains(c)) continue;
                    auto [x,y]=c;
                    for(auto [dx,dy]:cardinal){
                        if(!marks.exterior.empty() && !CMapData::Instance->IsCoordInMap(x+dx,y+dy)) continue;
                        auto n=field.find({x+dx,y+dy});
                        if(n!=field.end() && n->second==key) continue;
                        auto& points=segments[key];
                        points.push_back(corner(2*x+dx-dy,2*y+dy+dx));
                        points.push_back(corner(2*x+dx+dy,2*y+dy-dx));
                    }
                }
                for(int pass=0;pass<2;++pass)
                    for(const auto& [key,points]:segments){
                        HPEN pen=CreatePen(PS_SOLID,pass?3:5,pass?shade(key):RGB(39,42,45));
                        if(!pen) continue;
                        auto oldPen=SelectObject(dc,pen);
                        for(size_t i=0;i<points.size();i+=2){
                            MoveToEx(dc,points[i].x,points[i].y,nullptr);
                            LineTo(dc,points[i+1].x,points[i+1].y);
                        }
                        SelectObject(dc,oldPen);DeleteObject(pen);
                    }
                if(saved) RestoreDC(dc,saved);
            }
            if (reverseMode)
            {
                auto portPoint = [&](const Port& port){
                    const auto p=PortInk(port);
                    return POINT{view.left+std::lround(p.x*width/bitmap.bmiHeader.biWidth),
                        view.top+std::lround(p.y*height/bitmap.bmiHeader.biHeight)};
                };
                for (unsigned id=0; id<originals.size(); ++id)
                {
                    if (marks.erasedPieces.contains(id))
                        continue;
                    const auto& piece = originals[id];
                    auto [it,added] = terrainPens.try_emplace(piece.key,nullptr);
                    if (added)
                        it->second = CreatePen(PS_SOLID,3,PreviewColor(piece.key));
                    if (!it->second)
                        continue;
                    SelectObject(dc,it->second);
                    const POINT a=portPoint(piece.a), b=portPoint(piece.b);
                    MoveToEx(dc,a.x,a.y,nullptr);
                    LineTo(dc,b.x,b.y);
                }
            }
            auto inkPosition = [&](const InkPoint& sample)
            {
                return POINT{view.left + std::lround(sample.x * width / bitmap.bmiHeader.biWidth),
                    view.top + std::lround(sample.y * height / bitmap.bmiHeader.biHeight)};
            };
            for (const auto& [id, trace] : marks.ink)
            {
                if(marks.regions.contains(id)) continue;
                std::vector<POINT> run;
                HPEN active=nullptr;
                auto finish=[&]()
                {
                    if (run.size()>1)
                    {
                        SelectObject(dc,active);
                        ::Polyline(dc,run.data(),int(run.size()));
                    }
                    run.clear();
                };
                for (const auto& sample : trace)
                {
                    const auto itMark = marks.find(sample.cell);
                    if (itMark == marks.end() || itMark->second.stroke != id)
                    {
                        finish();
                        continue;
                    }
                    const auto& mark = itMark->second;
                    HPEN pen = IsLineTool(mark.tool) ? linePen : brushPen;
                    if (mark.group >= 0)
                    {
                        auto [it, added] = terrainPens.try_emplace(mark.group, nullptr);
                        if (added)
                            {
                                it->second=CreatePen(PS_SOLID,3,PreviewColor(mark.group));
                            }
                        pen = it->second;
                    }
                    if (!pen)
                        continue;
                    const auto point = inkPosition(sample);
                    if (active!=pen)
                    {
                        finish();
                        active=pen;
                    }
                    run.push_back(point);
                }
                finish();
            }
            if (tool == Polyline && pending && last && guide && linePen)
            {
                const POINT a = *PolylineOrigin(hwnd);
                const POINT b = *guide;
                const auto selected = terrainPens.find(terrainKey);
                SelectObject(dc, selected != terrainPens.end() && selected->second ? selected->second : linePen);
                MoveToEx(dc, a.x, a.y, nullptr);
                LineTo(dc, b.x, b.y);
                const int dx=b.x-a.x,dy=a.y-b.y;
                if (dx || dy)
                {
                    // 0 points right. Positive angles run counterclockwise.
                    double angle=std::atan2(double(dy),double(dx))*180.0/std::acos(-1.0);
                    if (angle<0)
                        angle+=360.0;
                    const bool special=std::abs(dx)==std::abs(dy);
                    wchar_t text[64]{};
                    swprintf_s(text,L"%.1f°%s",std::round(angle*10)/10>=360.0 ? 0.0 : angle,
                        special ? L"  ◆" : L"");
                    const int x=std::clamp(int(b.x)+14,3,std::max(3,int(rect.right)-104));
                    const int y=std::clamp(int(b.y)-37,int(rect.top)+2,std::max(int(rect.top)+2,int(rect.bottom)-32));
                    RECT label{x,y,x+98,y+28};
                    SetDCBrushColor(dc,special ? RGB(255,214,74) : RGB(28,35,44));
                    FillRect(dc,&label,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    SetBkMode(dc,TRANSPARENT);
                    SetTextColor(dc,special ? RGB(29,25,11) : RGB(255,255,255));
                    DrawTextW(dc,text,-1,&label,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX);
                }
            }
            SelectObject(dc, previous);
            for (auto [key, pen] : terrainPens)
                if (pen)
                    DeleteObject(pen);
            if (brushPen)
                DeleteObject(brushPen);
            if (linePen)
                DeleteObject(linePen);
            HPEN rampPen = CreatePen(PS_SOLID, 3, RGB(0, 0, 0));
            if (rampPen)
            {
                SelectObject(dc, rampPen);
                for (const auto& [from, to] : marks.ramps)
                {
                    const POINT a = screenPoint(from.first, from.second);
                    const POINT b = screenPoint(to.first, to.second);
                    const auto curve=marks.rampRopes.find({from,to});
                    if (curve==marks.rampRopes.end())
                    {
                        MoveToEx(dc,a.x,a.y,nullptr);
                        LineTo(dc,b.x,b.y);
                    }
                    else
                    {
                        auto at=RopeScreen(hwnd,curve->second.points.front());
                        MoveToEx(dc,at.x,at.y,nullptr);
                        for (auto point : curve->second.points)
                        {
                            at=RopeScreen(hwnd,point);
                            LineTo(dc,at.x,at.y);
                        }
                    }
                    for (const POINT end : {a, b})
                    {
                        SetDCBrushColor(dc, RGB(255, 255, 255));
                        const RECT outer{end.x - 5, end.y - 5, end.x + 6, end.y + 6};
                        FillRect(dc, &outer, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                        const RECT inner{end.x - 3, end.y - 3, end.x + 4, end.y + 4};
                        FillRect(dc, &inner, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                    }
                }
                SelectObject(dc, previous);
                DeleteObject(rampPen);
            }
            for (const auto& endpoint : CliffEndpoints(draft))
            {
                const POINT pt=RopeScreen(hwnd,CellInk(endpoint));
                RECT marker{pt.x-4,pt.y-4,pt.x+5,pt.y+5};
                SetDCBrushColor(dc,pickedEndpoint==endpoint ? RGB(255,211,74) : RGB(255,255,255));
                FillRect(dc,&marker,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                FrameRect(dc,&marker,static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            }
            for (const auto& [id,ink] : marks.ink)
            {
                if (ink.size()<2 || marks.regions.contains(id))
                    continue;
                auto owns=[&](const InkPoint& p)
                {
                    const auto it=marks.find(p.cell);
                    return it!=marks.end() && it->second.stroke==id && IsLineTool(it->second.tool);
                };
                if (!owns(ink.back()) || (!owns(ink.front()) && ink.size()>2))
                    continue;
                const auto a=inkPosition(ink.front()), b=inkPosition(ink.back());
                const bool closed=marks.closedLines.contains(id);
                const bool snap=pending && id==strokeId &&
                    CanCloseLine(hwnd,ink,tool==Polyline && guideMouse ? *guideMouse : b);
                auto marker=[&](POINT at,COLORREF color,int radius)
                {
                    RECT box{at.x-radius,at.y-radius,at.x+radius+1,at.y+radius+1};
                    SetDCBrushColor(dc,color);
                    FillRect(dc,&box,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    FrameRect(dc,&box,static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                };
                if (!closed)
                    marker(b,RGB(255,145,67),4);
                marker(a,RGB(104,240,158),snap || closed ? 6 : 4);
            }
            auto showPins=[&](const Rope& rope)
            {
                for (auto point : rope.points)
                    if (point.pinned)
                    {
                        const auto at=RopeScreen(hwnd,point);
                        RECT ring{at.x-5,at.y-5,at.x+6,at.y+6};
                        FrameRect(dc,&ring,static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
                        InflateRect(&ring,-2,-2);
                        SetDCBrushColor(dc,RGB(255,83,166));
                        FillRect(dc,&ring,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    }
            };
            for (const auto& [id,rope] : marks.ropes)
                showPins(rope);
            for (const auto& [gap,rope] : marks.rampRopes)
                showPins(rope);
            for (const auto& [id,rope] : marks.originalPins)
                if (!marks.erasedPieces.contains(id))
                    showPins(rope);
            if (directionPick)
            {
                const auto [x,y] = directionPick->first;
                const POINT a=screenPoint(x,y);
                POINT b=arrowCursor;
                if(directionPick->closed){
                    if(std::hypot(double(b.x-a.x),double(b.y-a.y))<14){b.x+=44;b.y+=30;}
                    auto hit=PointToCell(hwnd,MAKELPARAM(b.x,b.y));
                    auto it=marks.regions.find(directionPick->stroke);
                    if(hit && it!=marks.regions.end()){
                        auto label=it->second.contains({hit->x,hit->y})?L"填充圈内":L"填充圈外";
                        int state=SaveDC(dc);
                        SetBkMode(dc,OPAQUE);SetBkColor(dc,RGB(22,30,38));SetTextColor(dc,RGB(255,255,255));
                        TextOutW(dc,b.x+8,b.y+8,label,4);RestoreDC(dc,state);
                    }
                }
                HPEN pointer=CreatePen(PS_SOLID,2,RGB(255,255,255));
                if (pointer)
                {
                    const auto old=SelectObject(dc,pointer);
                    const double angle=std::atan2(double(b.y-a.y),double(b.x-a.x));
                    MoveToEx(dc,a.x,a.y,nullptr);
                    LineTo(dc,b.x,b.y);
                    for (double bend : {-0.52,0.52})
                    {
                        MoveToEx(dc,b.x,b.y,nullptr);
                        LineTo(dc,b.x-int(13*std::cos(angle+bend)),b.y-int(13*std::sin(angle+bend)));
                    }
                    SelectObject(dc,old);
                    DeleteObject(pointer);
                }
            }
            HGDIOBJ oldPen=SelectObject(dc,GetStockObject(DC_PEN));
            HGDIOBJ oldBrush=SelectObject(dc,GetStockObject(DC_BRUSH));
            for (const auto& flag : flags)
            {
                const auto at=screenPoint(flag.cell.first,flag.cell.second);
                SetDCPenColor(dc,RGB(255,255,255));
                SetDCBrushColor(dc,RGB(190,36,44));
                Ellipse(dc,at.x-7,at.y-7,at.x+8,at.y+8);
                MoveToEx(dc,at.x-3,at.y-3,nullptr); LineTo(dc,at.x+4,at.y+4);
                MoveToEx(dc,at.x+3,at.y-3,nullptr); LineTo(dc,at.x-4,at.y+4);
            }
            SelectObject(dc,oldPen);
            SelectObject(dc,oldBrush);
            if(tool==Spray && sprayMouse && !rightPressed){
                auto mouse=*sprayMouse;
                if(auto center=PointToCell(hwnd,MAKELPARAM(mouse.x,mouse.y))){
                    int state=SaveDC(dc);
                    IntersectClipRect(dc,rect.left,rect.top,rect.right,rect.bottom);
                    int left=center->x-spraySize/2,top=center->y-spraySize/2;
                    auto vertex=[&](int x,int y)->POINT{
                        return {view.left+std::lround((mapWidth-x+y+0.5)*width/bitmap.bmiHeader.biWidth),
                                view.top+std::lround(((x+y)*0.5-mapWidth/2-0.25)*height/bitmap.bmiHeader.biHeight)};
                    };
                    POINT edge[]{vertex(left,top),vertex(left,top+spraySize),vertex(left+spraySize,top+spraySize),
                        vertex(left+spraySize,top),vertex(left,top)};
                    for(int pass=0;pass<2;++pass){
                        auto pen=CreatePen(PS_SOLID,pass?1:3,pass?RGB(255,255,255):RGB(27,34,39));
                        auto old=SelectObject(dc,pen);::Polyline(dc,edge,5);SelectObject(dc,old);DeleteObject(pen);
                    }
                    auto label=std::to_wstring(spraySize)+L"×"+std::to_wstring(spraySize);
                    int x=std::clamp(int(edge[1].x)+6,2,std::max(2,int(rect.right)-60));
                    int y=std::clamp(int(mouse.y)-10,int(rect.top),std::max(int(rect.top),int(rect.bottom)-22));
                    RECT badge{x,y,x+55,y+21};
                    SetDCBrushColor(dc,RGB(27,34,39));FillRect(dc,&badge,(HBRUSH)GetStockObject(DC_BRUSH));
                    SetTextColor(dc,RGB(255,255,255));DrawTextW(dc,label.c_str(),-1,&badge,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
                    if(state) RestoreDC(dc,state);
                }
            }
            if((tool==MouthTool && mouthStart) || (tool==RepairTool && CMapData::Instance->IsCoordInMap(cursorCell.first,cursorCell.second))){
                int saved=SaveDC(dc);
                IntersectClipRect(dc,rect.left,rect.top,rect.right,rect.bottom);
                SelectObject(dc,GetStockObject(DC_PEN));SetDCPenColor(dc,RGB(255,224,32));
                auto line=[&](Cell a,Cell b){auto x=RopeScreen(hwnd,CellInk(a)),y=RopeScreen(hwnd,CellInk(b));MoveToEx(dc,x.x,x.y,nullptr);LineTo(dc,y.x,y.y);};
                if(tool==MouthTool){
                    Cell a=*mouthStart,b=mouthEnd;line(a,b);
                    if(aiming){
                        Cell m{(a.first+b.first)/2,(a.second+b.second)/2};
                        bool axis=std::abs(a.first-b.first)>=std::abs(a.second-b.second);
                        int d=(axis?cursorCell.second>=m.second:cursorCell.first>=m.first)?1:-1;
                        auto offset=[&](Cell c,int k){return Cell{c.first+(axis?0:k*d),c.second+(axis?k*d:0)};};
                        for(int k:{-1,reach-2})line(offset(a,k),offset(b,k));
                        for(auto c:{a,b})line(offset(c,-1),offset(c,reach-2));
                        line(m,cursorCell);
                    }
                }else{
                    int x=cursorCell.first-repairSize/2,y=cursorCell.second-repairSize/2,k=repairSize-1;
                    line({x,y},{x+k,y});line({x+k,y},{x+k,y+k});line({x+k,y+k},{x,y+k});line({x,y+k},{x,y});
                }
                RestoreDC(dc,saved);
            }
            RECT footer{0,rect.bottom,rect.right,client.bottom};
            FillRect(dc,&footer,GetSysColorBrush(COLOR_BTNFACE));
            footer.left=8; footer.right-=8; footer.top+=3; footer.bottom-=28;
            SetBkMode(dc,TRANSPARENT);
            SetTextColor(dc,GetSysColor(COLOR_BTNTEXT));
            const auto note=L"标记 "+std::to_wstring(flags.size())+L"   "+status;
            DrawTextW(dc,note.c_str(),-1,&footer,DT_WORDBREAK|DT_NOPREFIX);
            if(original){
                const auto& dirty = paint.rcPaint;
                BitBlt(target, dirty.left, dirty.top, dirty.right - dirty.left, dirty.bottom - dirty.top,
                    previewBuffer, dirty.left, dirty.top, SRCCOPY);
                SelectObject(previewBuffer, original);
            }
            EndPaint(hwnd, &paint);
            const auto elapsed = GetTickCount64() - paintStarted;
            if (elapsed >= 80)
                EditorTrace::Log(L"预览重绘耗时 %llu 毫秒 缩放=%.2f 草稿格=%u", elapsed, zoom, unsigned(preview.size()));
            return 0;
        }
        case WM_SIZE:
            if(auto h=GetDlgItem(hwnd,ForceShoulders))MoveWindow(h,1128,std::max(0,GET_Y_LPARAM(lParam)-26),114,24,TRUE);
            for(int id:{MouthTool,RepairTool,RangeButton})
                if(auto h=GetDlgItem(hwnd,id))MoveWindow(h,855+90*(id-MouthTool),std::max(0,GET_Y_LPARAM(lParam)-26),88,24,TRUE);
            for(int control:{PaintMode,RiseEdit,RiseLabel,LoadArea,NoColor}){
                int x=control==PaintMode?418:control==RiseLabel?568:control==RiseEdit?644:control==NoColor?786:692;
                if(HWND child=GetDlgItem(hwnd,control))
                    SetWindowPos(child,nullptr,x,std::max(0,GET_Y_LPARAM(lParam)-26),0,0,SWP_NOSIZE|SWP_NOZORDER);
            }
            if (HWND pull=GetDlgItem(hwnd,Pull))
                MoveWindow(pull,320,std::max(0,GET_Y_LPARAM(lParam)-26),74,24,TRUE);
            if (HWND arrow=GetDlgItem(hwnd,ToolOptions+5))
            {
                MoveWindow(arrow,394,std::max(0,GET_Y_LPARAM(lParam)-26),18,24,TRUE);
                ShowWindow(arrow,SW_SHOW);
            }
            if (HWND reverse = GetDlgItem(hwnd,ReverseMode))
                MoveWindow(reverse,220,std::max(0,GET_Y_LPARAM(lParam)-26),96,24,TRUE);
            if (HWND snap = GetDlgItem(hwnd,DiamondMode))
                MoveWindow(snap,121,std::max(0,GET_Y_LPARAM(lParam)-26),96,24,TRUE);
            if (HWND clearFlags = GetDlgItem(hwnd,ClearWarnings))
                MoveWindow(clearFlags,6,std::max(0,GET_Y_LPARAM(lParam)-26),110,24,TRUE);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEWHEEL:
        {
            POINT anchor{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &anchor);
            const RECT rect = CanvasRect(hwnd);
            if(tool==Spray && (GetKeyState(VK_MENU)&0x8000)){
                wheelSteps+=GET_WHEEL_DELTA_WPARAM(wParam);
                int n=wheelSteps/WHEEL_DELTA;
                wheelSteps%=WHEEL_DELTA;
                spraySize=std::clamp(spraySize+n,1,51);
                sprayMouse=anchor;
                SetDlgItemInt(hwnd,SizeEdit,spraySize,FALSE);
                Status(hwnd,L"泼洒画笔 "+std::to_wstring(spraySize)+L" × "+std::to_wstring(spraySize)+L" 格");
                return 0;
            }
            const double newZoom = std::clamp(
                zoom * std::pow(1.2, double(GET_WHEEL_DELTA_WPARAM(wParam)) / WHEEL_DELTA), 0.25, 32.0);
            const double ratio = newZoom / zoom;
            const double x = anchor.x - rect.right / 2.0;
            const double y = anchor.y - (rect.top + rect.bottom) / 2.0;
            panX = x - (x - panX) * ratio;
            panY = y - (y - panY) * ratio;
            zoom = newZoom;
            if (pending && tool == Polyline)
                UpdateGuide(hwnd,anchor);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONDOWN:
        {
            const POINT mouse{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};
            if (!directionPick && !rightPressed && tool==Brush && !(wParam&MK_SHIFT))
            {
                const auto endpoint=EndpointAt(hwnd,mouse);
                if (endpoint && pickedEndpoint && endpoint!=pickedEndpoint)
                {
                    Remember();
                    PairEndpoints(draft,*pickedEndpoint,*endpoint);
                    pickedEndpoint.reset();
                    UpdateButtons(hwnd);
                }
                else
                    pickedEndpoint=endpoint;
                InvalidateRect(hwnd,nullptr,FALSE);
                return 0;
            }
            if (tool==Eraser && !rightPressed && EraseBoundary(hwnd,mouse))
                return 0;
            if (tool==Line && !pending && !rightPressed && !(wParam&MK_SHIFT))
                if (const auto* group=GroupAt(terrainKey); group && group->Type<=V::IceCliff)
                    if (const auto endpoint=EndpointAt(hwnd,mouse))
                    {
                        SetFocus(hwnd);
                        ++strokeId;
                        pending=draft;
                        const auto pt=RopeScreen(hwnd,CellInk(*endpoint));
                        UpdateStroke(hwnd,{endpoint->first,endpoint->second},MAKELPARAM(pt.x,pt.y));
                        SetCapture(hwnd);
                        return 0;
                    }
            const auto cell = PointToCell(hwnd, lParam);
            if (!directionPick && !pending && !flags.empty())
            {
                const auto view=PreviewRect(CanvasRect(hwnd));
                for (auto it=flags.begin(); it!=flags.end(); ++it)
                {
                    const auto pt=MapToPreview({it->cell.first,it->cell.second});
                    const int x=view.left + int((pt.x+0.5)*(view.right-view.left)/bitmap.bmiHeader.biWidth);
                    const int y=view.top + int((pt.y+0.5)*(view.bottom-view.top)/bitmap.bmiHeader.biHeight);
                    if (std::abs(GET_X_LPARAM(lParam)-x)>7 || std::abs(GET_Y_LPARAM(lParam)-y)>7)
                        continue;
                    if (wParam & MK_CONTROL)
                    {
                        flags.erase(it);
                        Status(hwnd,L"已移除此标记。");
                        StoreMarks();
                    }
                    else
                        Status(hwnd,L"("+std::to_wstring(it->cell.first)+L", "+std::to_wstring(it->cell.second)+L") "+it->reason);
                    return 0;
                }
            }
            if (pending && tool == Polyline && !rightPressed && !(wParam & MK_SHIFT))
            {
                SetFocus(hwnd);
                AnchorPolyline(hwnd,lParam);
                return 0;
            }
            if (!cell)
                return 0;
            SetFocus(hwnd);
            if (directionPick)
            {
                const auto pick = *directionPick;
                if(pick.closed){
                    Cell clicked{cell->x,cell->y};
                    auto it=draft.regions.find(pick.stroke);
                    if(it==draft.regions.end()){directionPick.reset();return 0;}
                    if(auto m=draft.find(clicked);m!=draft.end() && m->second.stroke==pick.stroke){
                        Status(hwnd,L"请点轮廓内侧或外侧，避开框线");return 0;
                    }
                    bool outside=!it->second.contains(clicked);
                    if(outside){
                        Mask wall;
                        for(const auto& [c,m]:draft) if(m.stroke==pick.stroke) wall.insert(c);
                        it->second=Outside(it->second,wall);
                        draft.exterior.insert(pick.stroke);
                    }
                    directionPick.reset();
                    Status(hwnd,outside?L"已选圈外至地图边界，点导入生成":L"已选圈内，点导入生成");
                    SetWindowTextW(hwnd,L"全局编辑器 [P14] - 地形框 · 区域绘制");
                    InvalidateRect(hwnd,nullptr,FALSE);
                    return 0;
                }
                const auto [x,y] = pick.first;
                const int dx=pick.next.first-x, dy=pick.next.second-y;
                int cross=dx*(cell->y-y)-dy*(cell->x-x);
                if (std::abs(cross) <= std::max(std::abs(dx),std::abs(dy)))
                {
                    SetWindowTextW(hwnd,L"全局编辑器 [P14] - 请把箭头向崖线一侧移远一点");
                    return 0;
                }
                // Upper/lower screen direction sets the first face, then the
                // signed side follows the path even when it turns back.
                const int vertical=(cell->x+cell->y)-(x+y);
                if (std::abs(vertical)>=2 && dx!=dy)
                    cross=(vertical>0 ? 1 : -1)*(dx-dy);
                draft.highSide[pick.stroke]=cross>0 ? 1 : -1;
                directionPick.reset();
                SetWindowTextW(hwnd,L"全局编辑器 [P14] - 已确定高地侧，可用橡皮擦开坡口");
                InvalidateRect(hwnd,nullptr,FALSE);
                if (pick.submit)
                    ImportDraft(hwnd,true);
                return 0;
            }
            if (tool==Pull && !rightPressed)
            {
                if (!BeginPull(hwnd,lParam,wParam))
                    Status(hwnd,L"请抓住已收笔的线、反向线或坡口黑线。");
                return 0;
            }
            if (wParam & MK_SHIFT)
            {
                const auto* data = CMapData::Instance->GetCellAt(cell->x, cell->y);
                const int tile = TileAt(*data);
                if (IsFlatSingleTile(tile) && data->TileSubIndex == 0)
                {
                    if(paintMode==1){
                        MultiSelection::ReverseStatus(cell->x,cell->y);
                        Status(hwnd,L"地编多选 "+std::to_wstring(MultiSelection::SelectedCoords.size())+L" 格，Shift + 左键增减");
                        return 0;
                    }
                    sampledTile = tile;
                    SetWindowTextW(hwnd, L"全局编辑器 [P14] - 已采样单格瓦片");
                }
                return 0;
            }
            if(tool==Spray){
                BOOL valid=FALSE;
                auto n=GetDlgItemInt(hwnd,SizeEdit,&valid,FALSE);
                if(valid) spraySize=int(std::clamp(n,1U,51U));
                sprayMouse=POINT{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};
            }
            if (tool == Idle || rightPressed)
                return 0;
            if (tool == Polyline)
                AnchorPolyline(hwnd,lParam);
            else
            {
                ++strokeId;
                pending = draft;
                UpdateStroke(hwnd, *cell, lParam);
                SetCapture(hwnd);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONDBLCLK:
            if (tool == Polyline && pending)
            {
                // The first click of a double-click already fixed the vertex.
                if (guideMouse)
                    AnchorPolyline(hwnd,lParam);
                if (pending && start)
                {
                    Remember();
                    CommitGeometry(*pending);
                    if (!colorless && paintMode==0 && GroupAt(terrainKey) &&
                        GroupAt(terrainKey)->Type==V::Cliff && !GroupAt(terrainKey)->WaterCliff)
                        NeedsDirection(draft,strokeId,false);
                }
                CancelStroke();
                UpdateButtons(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            else
                return WindowProc(hwnd, WM_LBUTTONDOWN, wParam, lParam);
            return 0;
        case WM_LBUTTONUP:
            if (pulling)
            {
                if (pending)
                {
                    Remember();
                    CommitGeometry(*pending);
                }
                CancelStroke();
                ReleaseCapture();
                UpdateButtons(hwnd);
                InvalidateRect(hwnd,nullptr,FALSE);
                return 0;
            }
            if (!rightPressed && tool != Polyline && pending)
            {
                if (const auto cell = PointToCell(hwnd, lParam))
                    UpdateStroke(hwnd, *cell, lParam);
                CloseLine(hwnd,lParam);
                if (tool == Eraser)
                    RecordRampGap(*pending);
                Remember();
                CommitGeometry(*pending);
                CancelStroke();
                ReleaseCapture();
                if(tool==Line && draft.regions.contains(strokeId))
                    NeedsDirection(draft,strokeId,false);
                else if ((tool==Line || tool==Brush) && !draft.closedLines.contains(strokeId) && !colorless && paintMode==0 &&
                    GroupAt(terrainKey) && GroupAt(terrainKey)->Type==V::Cliff && !GroupAt(terrainKey)->WaterCliff)
                    NeedsDirection(draft,strokeId,false);
                UpdateButtons(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_RBUTTONDOWN:
            // Commit before capture changes can clear the active draft.
            // The floating polyline guide has never been stamped.
            if (pending && tool != Polyline)
            {
                if (tool == Eraser)
                    RecordRampGap(*pending);
                Remember();
                CommitGeometry(*pending);
                CancelStroke();
                UpdateButtons(hwnd);
                InvalidateRect(hwnd,nullptr,FALSE);
            }
            rightPressed = true;
            rightDragging = false;
            panStart = dragPoint = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            SetCapture(hwnd);
            return 0;
        case WM_RBUTTONUP:
            if (rightPressed)
            {
                rightPressed = false;
                if (!rightDragging)
                {
                    if (pending && tool == Polyline)
                    {
                        if (start)
                        {
                            Remember();
                            CommitGeometry(*pending);
                        }
                        CancelStroke();
                    }
                    directionPick.reset();
                    tool = Idle;
                    UpdateButtons(hwnd);
                    SetWindowTextW(hwnd, L"全局编辑器 [P14] - 已收笔，选择绘图工具继续");
                }
                rightDragging = false;
                ReleaseCapture();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_CAPTURECHANGED:
            rightPressed = rightDragging = false;
            if (tool != Polyline && !(tool==MouthTool && aiming))
                CancelStroke();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE)
            {
                directionPick.reset();
                CancelStroke();
                if (GetCapture() == hwnd)
                    ReleaseCapture();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            break;
        case WM_MBUTTONDOWN:
            dragPoint = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            SetCapture(hwnd);
            return 0;
        case WM_MOUSELEAVE:
            if(GetCapture()!=hwnd) sprayMouse.reset();trackingSpray=false;InvalidateRect(hwnd,nullptr,FALSE);return 0;
        case WM_MOUSEMOVE:
            if(tool==Spray && !rightPressed){
                POINT pt{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};
                if(!trackingSpray && GetCapture()!=hwnd){
                    TRACKMOUSEEVENT track{sizeof(TRACKMOUSEEVENT),TME_LEAVE,hwnd,0};
                    trackingSpray=TrackMouseEvent(&track)!=FALSE;
                }
                if(!sprayMouse || pt.x!=sprayMouse->x || pt.y!=sprayMouse->y){
                    sprayMouse=pt;InvalidateRect(hwnd,nullptr,FALSE);
                }
            }
            if (pulling && GetCapture()==hwnd && (wParam&MK_LBUTTON))
            {
                MovePull(hwnd,lParam);
                return 0;
            }
            if (directionPick && !rightPressed)
            {
                arrowCursor = {GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};
                InvalidateRect(hwnd,nullptr,FALSE);
                return 0;
            }
            if (rightPressed && GetCapture() == hwnd)
            {
                const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (!rightDragging && (std::abs(point.x - panStart.x) >= GetSystemMetrics(SM_CXDRAG) ||
                    std::abs(point.y - panStart.y) >= GetSystemMetrics(SM_CYDRAG)))
                {
                    rightDragging = true;
                    if (tool != Polyline)
                        CancelStroke();
                }
                if (rightDragging)
                {
                    panX += point.x - dragPoint.x;
                    panY += point.y - dragPoint.y;
                    dragPoint = point;
                    if (pending && tool == Polyline)
                        UpdateGuide(hwnd,point);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            else if (GetCapture() == hwnd && (wParam & MK_MBUTTON))
            {
                const POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                panX += point.x - dragPoint.x;
                panY += point.y - dragPoint.y;
                dragPoint = point;
                if (pending && tool == Polyline)
                    UpdateGuide(hwnd,point);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            else if (pending && tool == Polyline)
            {
                UpdateGuide(hwnd,{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)});
            }
            else if (pending && GetCapture() == hwnd && (wParam & MK_LBUTTON))
            {
                if (const auto cell = PointToCell(hwnd, lParam))
                    if (tool == Brush || IsLineTool(tool) || !last || cell->x != last->x || cell->y != last->y)
                        UpdateStroke(hwnd, *cell, lParam);
            }
            return 0;
        case WM_MBUTTONUP:
            if (GetCapture() == hwnd)
                ReleaseCapture();
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd,7301);
            ReleasePreviewBuffer();
            sprayMouse.reset();trackingSpray=false;wheelSteps=0;
            reverseMode=false;
            originals.clear();
            pieceAt.clear();
            directionPick.reset();
            CancelStroke();
            window = nullptr;
            pixels.clear();
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    HWND CreatePreviewWindow(HWND owner)
    {
        auto instance = static_cast<HINSTANCE>(FA2sp::hInstance);
        WNDCLASSW klass{};
        klass.style = CS_DBLCLKS;
        klass.lpfnWndProc = WindowProc;
        klass.hInstance = instance;
        klass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        klass.lpszClassName = WindowClass;
        if (!RegisterClassW(&klass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return nullptr;

        return CreateWindowExW(0, WindowClass, L"全局编辑器 [P14] - 左键绘制，右键收笔或拖动平移，双击结束折线",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
            1310, 680, owner, nullptr, instance, nullptr);
    }
}

bool GlobalEditor::AddMenuButton(HMENU menu)
{
    if (!menu || !CINI::FAData->GetBool("GlobalEditor", "Enable", true) ||
        GetMenuState(menu, MenuCommand, MF_BYCOMMAND) != UINT(-1))
        return false;

    return AppendMenuW(menu, MF_STRING, MenuCommand, L"\u5168\u5C40\u7F16\u8F91\u5668") != FALSE;
}

bool GlobalEditor::StageReplacement(std::map<int,CellData>& writes, bool complete)
{
    if (!reverseMode)
        return true;
    if (!complete && !draft.movedPieces.empty())
        return false;
    std::vector<int> hits;
    for (const auto& [pos,value] : writes)
        hits.push_back(pos);
    auto& map = CMapData::Instance();
    if(complete && draft.movedPieces.empty() && !draft.erasedPieces.empty())
        GradeErased(writes);
    for (int pos : RetiredCells(hits,true))
    {
        auto [it,added] = writes.try_emplace(pos,map.CellDatas[pos]);
        if (added)
            ClearTerrain(it->second);
    }
    return true;
}

void GlobalEditor::Show(HWND owner)
{
    if (!CINI::FAData->GetBool("GlobalEditor", "Enable", true))
        return;

    if (!window && !CaptureMap())
    {
        if (window)
            DestroyWindow(window);
        Logger::Raw("[GlobalEditor] Map preview is unavailable.\n");
        MessageBoxW(owner, L"\u8BF7\u5148\u6253\u5F00\u6216\u65B0\u5EFA\u5730\u56FE\u3002",
            L"\u5168\u5C40\u7F16\u8F91\u5668", MB_OK | MB_ICONINFORMATION);
        return;
    }

    if (!window)
    {
        OpenMarks();
        window = CreatePreviewWindow(owner);
    }
    if (!window)
    {
        Logger::Raw("[GlobalEditor] Could not create preview window.\n");
        return;
    }

    ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(window);
    InvalidateRect(window, nullptr, FALSE);
    Logger::Raw("[GlobalEditor] Preview refreshed.\n");
}

void GlobalEditor::ResetMap()
{
    EditorTrace::Log(L"地图重置");
    unnamed.clear();
    directionPick.reset();
    terrainKey = -1;
    if (window)
        DestroyWindow(window);
}



