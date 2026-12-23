// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "gfxstream/display-resource-win32.h"
// Test-only gfxstream ABI subset, matching the host's WsaGfxstreamBridge.cs.
// Use the public renderer API for resource lifetime, never map guest memory here.
struct RendererImages {
    struct Param { uint64_t key, value; };
    struct Resource { uint32_t id,target,format,bind,w,h,depth,layers,lastLevel,samples,flags; };
    struct Box { uint32_t x,y,z,w,h,d; };
    struct Iov { void* data; size_t size; };
    struct Debug { uint32_t type; const char* message; };
    int (*init)(Param*,uint64_t) = nullptr;
    void (*shutdown)() = nullptr;
    int (*create)(Resource*,Iov*,uint32_t) = nullptr;
    void (*release)(uint32_t) = nullptr;
    int (*write)(uint32_t,uint32_t,int,uint32_t,uint32_t,Box*,uint64_t,Iov*,unsigned) = nullptr;
    int (*getDisplay)(uint32_t,GfxstreamDisplayResource*) = nullptr;
    unsigned created = 0;
    bool running = false;
    static void fence(void*,void*) {}
    static void debug(void*,Debug* msg) { if (msg && msg->message) fprintf(stderr,"%s\n",msg->message); }
    bool start(const wchar_t* path) {
        HMODULE module = LoadLibraryExW(path, nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) { printf("renderer load error %lu\n",GetLastError()); return false; }
#define SYM(field,name) field = reinterpret_cast<decltype(field)>(GetProcAddress(module, name)); \
        if (!field) { puts("missing " name); return false; }
        SYM(init,"stream_renderer_init");
        SYM(shutdown,"stream_renderer_teardown");
        SYM(create,"stream_renderer_resource_create");
        SYM(release,"stream_renderer_resource_unref");
        SYM(write,"stream_renderer_transfer_write_iov");
        SYM(getDisplay,"gfxstream_export_display_resource");
#undef SYM
        Param p[] = {{1,0},{2,(1u<<3)|(1u<<5)|(1u<<8)},
                     {3,reinterpret_cast<uint64_t>(&fence)},{4,800},{5,480},
                     {6,reinterpret_cast<uint64_t>(&debug)}};
        running = init(p,ARRAYSIZE(p)) == 0;
        return running;
    }
    static unsigned color(unsigned i) {
        // Similar shades for alternating static images in presentation tests.
        return 0xffbf6020u + i * 0x00030304u;
    }
    bool allocate(unsigned w,unsigned h,GfxstreamDisplayResource& out) {
        unsigned index = created, id = 64 + index;
        Resource r{id,2,67,2,w,h,1,1,0,0,0};
        if (create(&r,nullptr,0)) { puts("renderer resource_create failed"); return false; }
        ++created;
        // One initialization upload per resource, excluded from the timed display loop.
        std::vector<uint32_t> seed(size_t(w)*h,color(index));
        Iov data{seed.data(),seed.size()*4};
        Box box{0,0,0,w,h,1};
        if (write(id,0,0,w*4,0,&box,0,&data,1)) { puts("renderer seed failed"); return false; }
        out.size = sizeof(out);
        if (getDisplay(id,&out)) { puts("gfxstream export unavailable"); return false; }
        printf("gfxstream ColorBuffer id=%u size=%ux%u format=%u usage=0x%x flags=0x%x bytes=%llu\n",
               id,out.width,out.height,out.format,out.usage,out.imageFlags,out.allocationSize);
        return true;
    }
    ~RendererImages() {
        while (created) release(64 + --created);
        if (running) shutdown();
    }
};
