#pragma once
#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <string>
namespace EditorTrace {
inline const wchar_t* reason=L"没有可写入的地形，草稿已保留。";
inline void Log(const wchar_t* format,...) noexcept {
    static const std::wstring path=[]{
        wchar_t file[MAX_PATH]{};
        if(GetModuleFileNameW(nullptr,file,MAX_PATH)>=MAX_PATH)return std::wstring{};
        std::wstring p=file;
        return p.substr(0,p.find_last_of(L"\\")+1)+L"GlobalEditor.steps.log";
    }();
    if(path.empty() || GetFileAttributesW((path+L".off").c_str())!=INVALID_FILE_ATTRIBUTES)return;
    wchar_t detail[768]{},line[900]{};
    va_list args;
    va_start(args,format);_vsnwprintf_s(detail,_countof(detail),_TRUNCATE,format,args);va_end(args);
    SYSTEMTIME now{};GetLocalTime(&now);
    swprintf_s(line,L"%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu] %ls\r\n",
        now.wYear,now.wMonth,now.wDay,now.wHour,now.wMinute,now.wSecond,now.wMilliseconds,GetCurrentProcessId(),detail);
    char bytes[3600]{};
    int n=WideCharToMultiByte(CP_UTF8,0,line,-1,bytes,sizeof(bytes),nullptr,nullptr);
    if(n<=1)return;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if(GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&data) && (data.nFileSizeHigh || data.nFileSizeLow>4194304))
        MoveFileExW(path.c_str(),(path+L".1").c_str(),MOVEFILE_REPLACE_EXISTING);
    HANDLE h=CreateFileW(path.c_str(),FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(h==INVALID_HANDLE_VALUE)return;
    DWORD written=0;WriteFile(h,bytes,n-1,&written,nullptr);CloseHandle(h);
}
inline bool Fail(const wchar_t* why){reason=why;Log(L"导入未写入 %ls",why);return false;}
}

