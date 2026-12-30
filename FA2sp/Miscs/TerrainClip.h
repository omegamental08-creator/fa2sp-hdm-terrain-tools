#pragma once

#include <vector>
#include <string>

// 地形剪贴板（FA2sp 内部实现）—— v1a
//
// 设计要点（详见 workspace\terrain_clip_plan.md）：
//   · 捕获：直接复用 CopyPaste::Copy(MultiSelection::SelectedCoords)，
//     它会按 FA 自己的 FINAL*FORMAT 写系统剪贴板；我们再把载荷拷进槽里。
//   · 粘贴：把槽里的载荷按同样格式写回剪贴板，然后直接调
//     CMapData::Instance->Paste(X, Y, baseHeight)，
//     不模拟 Ctrl+V，不依赖窗口焦点。
//   · 缩略图（v1b）：用 CIsoViewExt::MakeImageDataView + TileData 离线拼图。
class TerrainClip
{
public:
    struct Slot
    {
        std::string name;
        std::vector<unsigned char> buf;   // 完整 FA 剪贴板载荷（16 字节头 + cells + 字符串池）
        int cells = 0;
        int theater = 0;
        int minX = 0, minY = 0, maxX = 0, maxY = 0;
        int dominantTile = 0;
        HBITMAP thumb = nullptr;          // 列表里显示的缩略图
        std::vector<unsigned char> thumbRaw;  // 96x96 BGRA，用于存盘/读回
        // 自动分类字段（零整理：全部由载荷算出来，不需要人选）
        int minHeight = 0, maxHeight = 0;
        bool sameHeight = true;
        std::string theaterName;          // TEMPERATE / SNOW / ...
        std::string category;             // 自动推断：cliff / shore / road / ground ...
        std::string filePath;             // 落盘后的路径（为空=还没存）
        // 折叠：.tcb 已移到 TerrainClip\fold\<剧场>\ 下，列表默认不显示。
        // 只控制“列表里看不看得见”，不影响归档状态。槽号按加入顺序固定不变。
        bool folded = false;
        // 归档：素材库成员资格。新截的块默认已归档。
        //   · 只有 archived==true 的块才能导入地图集；
        //   · 取消归档 = 临时块，下次启动被清进 trash\（不做真删）；
        //   · 折叠不影响这个标记（折叠但已归档的块仍可导入）。
        bool archived = true;
        // 已删除：.tcb 移到 TerrainClip\trash\<剧场>\，记录留着只打标记。
        // 这样槽号永不重排（g_visible 映射不会错位），撤回/重做只是搬文件。
        bool deleted = false;
    };

    static constexpr UINT MenuCommand = 39994;
    static bool AddMenuButton(HMENU menu);
    static void OpenWindow();

    static bool Init();                   // 建隐藏消息窗口 + 注册热键
    static void Shutdown();

    static void BeginCopyAndAutoCapture(); // Alt+C：进复制模式，复制完自动存槽
    static int  CaptureFromSelection();   // 返回槽下标，失败 -1
    static bool ArmPaste(int index);      // 进原生 TilePaste 预览模式（跟随鼠标，点击落地）
    static bool PasteSlot(int index);     // 立刻贴到光标所在格（不进预览）
    static bool PasteSlotAt(int index, int x, int y);

    static const std::vector<Slot>& Slots();
    static void Clear();

private:
    static bool ReadClipboardPayload(std::vector<unsigned char>& out, int& theater, int& cells,
                                     int& minX, int& minY, int& maxX, int& maxY, int& dominantTile);
    static bool WriteClipboardPayload(const std::vector<unsigned char>& buf);
    static bool CursorCell(int& x, int& y);
};
