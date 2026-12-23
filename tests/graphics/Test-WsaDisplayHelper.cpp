// SPDX-License-Identifier: BSD-2-Clause-Patent
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <vector>
#include "gfxstream/display-resource-win32.h"
#include "Test-WSARenderer.h"

struct DisplayHandle;
using CreateDisplay = void* (*)(HWND);
using ImportDisplay = int (*)(void*,uint32_t,const GfxstreamDisplayResource*);
using PresentDisplay = int (*)(void*,uint32_t,uint32_t,uint32_t);
using RemoveDisplay = void (*)(void*,uint32_t);
using DestroyDisplay = void (*)(void*);

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW wc{}; wc.hInstance=GetModuleHandleW(nullptr);wc.lpfnWndProc=DefWindowProcW;wc.lpszClassName=L"WsaDisplayHelper";
    RegisterClassW(&wc);
    HWND hwnd=CreateWindowExW(0,wc.lpszClassName,L"WSA direct display",WS_OVERLAPPEDWINDOW,
        40,40,900,650,nullptr,nullptr,wc.hInstance,nullptr);
    if(!hwnd) return 1;
    ShowWindow(hwnd,SW_SHOW);UpdateWindow(hwnd);
    HMODULE helper=LoadLibraryW(L"WsaDisplayPresent.dll");
    if(!helper) {printf("helper load error %lu\n",GetLastError());return 2;}
#define GET(type,name) auto name=reinterpret_cast<type>(GetProcAddress(helper,#name));if(!name){puts("missing " #name);return 2;}
    GET(CreateDisplay,wsa_display_create);GET(ImportDisplay,wsa_display_import);
    GET(PresentDisplay,wsa_display_present);GET(RemoveDisplay,wsa_display_remove);GET(DestroyDisplay,wsa_display_destroy);
    void* display=wsa_display_create(hwnd);if(!display){puts("display create failed");return 3;}
    RendererImages renderer;
    wchar_t path[MAX_PATH]{};
    if(!GetEnvironmentVariableW(L"WSA_TEST_RENDERER",path,MAX_PATH)||!renderer.start(path)){puts("renderer init failed");return 4;}
    struct Item {uint32_t id,w,h;GfxstreamDisplayResource resource{};};
    std::vector<Item> items;
    for(uint32_t i=0;i<2;i++){
        GfxstreamDisplayResource r{};r.size=sizeof(r);
        if(!renderer.allocate(875,616,r)){puts("resource alloc failed");return 5;}
        uint32_t id=64+i;
        if(wsa_display_import(display,id,&r)){puts("resource import failed");return 6;}
        items.push_back({id,875,616,r});
    }
    unsigned ok=0;
    for(unsigned frame=0;frame<240;frame++){
        auto& item=items[frame%items.size()];
        int rc=wsa_display_present(display,item.id,item.w,item.h);
        if(rc){printf("present frame=%u rc=%d\n",frame,rc);break;}
        ++ok;
        MSG msg{};while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE))DispatchMessageW(&msg);
    }
    printf("helper presented=%u/240\n",ok);
    for(auto& item:items)wsa_display_remove(display,item.id);
    wsa_display_destroy(display);
    DestroyWindow(hwnd);
    return ok==240?0:7;
}
