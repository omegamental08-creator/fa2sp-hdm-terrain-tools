#pragma once

#include <FA2PP.h>
#include <vector>
#include <map>
#include <CMapData.h>

namespace GlobalEditor
{
    struct ConnectedPath
    {
        int menuKey;
        std::vector<POINT> points;
        unsigned stroke;
    };
    enum class ConnectionIssue { Busy, Unavailable, TooShort, Turn, Overlap, Boundary };
    struct ConnectionError
    {
        ConnectionIssue issue = ConnectionIssue::Busy;
        unsigned path = 0;
        POINT cell{};
    };
    bool StageReplacement(std::map<int,CellData>& writes, bool complete);
    bool ImportConnectedPaths(const std::vector<ConnectedPath>& paths, std::vector<ConnectionError>& skipped);
    constexpr UINT MenuCommand = 39993;
    bool AddMenuButton(HMENU menu);
    void Show(HWND owner);
    void ResetMap();
}
