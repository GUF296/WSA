// SPDX-License-Identifier: BSD-2-Clause-Patent
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
#include <objbase.h>
#include <sddl.h>
#include <oleauto.h>

// WsaComHost uses a custom entry point so the normal CRT startup is skipped.
// Keep the two CRT helpers that MSVC may reference in the COM object local to
// this small host. The COM implementation allocates objects with HeapAlloc
// and placement new, so there is no CRT-owned allocation to release here.
#pragma function(memset)
extern "C" __declspec(noinline) void* __cdecl memset(void* destination, int value, size_t count)
{
    auto* bytes = static_cast<unsigned char*>(destination);
    const auto fill = static_cast<unsigned char>(value);
    while (count--)
        *bytes++ = fill;
    return destination;
}

extern "C" __declspec(noinline) void __cdecl free(void*)
{
}

static constexpr GUID ClientClass = {0xe04ae257, 0xe3b5, 0x4a50, {0x83, 0x0f, 0x7c, 0xfb, 0x12, 0x4a, 0x86, 0x61}};
static constexpr GUID ClientInterface = {0xbc35c837, 0x7915, 0x45de, {0xac, 0x1b, 0x7a, 0x74, 0x3a, 0xad, 0x71, 0x88}};
static constexpr GUID UnknownInterface = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static constexpr GUID FactoryInterface = {1, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static constexpr PCWSTR ClientAccess = L"O:PSG:PSD:(A;;3;;;SY)(A;;3;;;PS)"
    L"(A;;3;;;S-1-15-2-336581839-3466158877-2293177301-2976497185-847425688-317332005-1663392731)";
static HANDLE idleEvent;

static void Log(const char* line)
{
    WCHAR path[1024];
    DWORD length = GetEnvironmentVariableW(L"USERPROFILE", path, ARRAYSIZE(path));
    if (!length || length >= ARRAYSIZE(path) - 40)
        return;
    lstrcatW(path, L"\\.wsa-gunyah\\ComClient.log");
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written;
        WriteFile(file, line, lstrlenA(line), &written, nullptr);
        CloseHandle(file);
    }
}

static HRESULT Unsupported(const char* slot)
{
    Log(slot);
    return E_NOTIMPL;
}

static bool IsPackageName(BSTR value)
{
    UINT length = SysStringLen(value);
    if (!length || length > 255)
        return false;
    bool atStart = true;
    bool hasDot = false;
    for (UINT i = 0; i < length; ++i) {
        WCHAR c = value[i];
        bool letter = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
        if (atStart && !letter)
            return false;
        if (!letter && c != L'.' && c != L'_' && (c < L'0' || c > L'9'))
            return false;
        atStart = c == L'.';
        hasDot |= atStart;
    }
    return hasDot && !atStart;
}

static HRESULT RunClient(PCWSTR arguments, PCWSTR package)
{
    WCHAR client[MAX_PATH];
    DWORD length = GetModuleFileNameW(nullptr, client, ARRAYSIZE(client));
    if (!length || length >= ARRAYSIZE(client))
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    while (length && client[length - 1] != L'\\')
        --length;
    client[length] = 0;
    lstrcatW(client, L"WsaClient.exe");

    WCHAR command[MAX_PATH + 300] = L"\"";
    lstrcatW(command, client);
    lstrcatW(command, L"\" ");
    lstrcatW(command, arguments);
    if (package) {
        lstrcatW(command, L" ");
        lstrcatW(command, package);
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(client, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &process))
        return HRESULT_FROM_WIN32(GetLastError());
    CloseHandle(process.hThread);
    HRESULT hr = E_FAIL;
    DWORD wait = WaitForSingleObject(process.hProcess, 65000);
    if (wait == WAIT_OBJECT_0) {
        DWORD exitCode;
        if (GetExitCodeProcess(process.hProcess, &exitCode) && exitCode == 0)
            hr = S_OK;
    } else if (wait == WAIT_TIMEOUT) {
        hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    CloseHandle(process.hProcess);
    return hr;
}

static bool SameGuid(REFGUID a, REFGUID b)
{
    const auto* left = reinterpret_cast<const BYTE*>(&a);
    const auto* right = reinterpret_cast<const BYTE*>(&b);
    for (SIZE_T i = 0; i < sizeof(GUID); ++i) {
        if (left[i] != right[i])
            return false;
    }
    return true;
}

static void DropServerReference()
{
    if (CoReleaseServerProcess() == 0)
        SetEvent(idleEvent);
}

// Slots follow IWsaClient in the original ARM64 2407.40000.4.0 proxy.
struct WsaClient : IUnknown {
    LONG refs;
    SRWLOCK referenceLock;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
    {
        if (!result)
            return E_POINTER;
        *result = nullptr;
        if (!SameGuid(iid, ClientInterface) && !SameGuid(iid, UnknownInterface))
            return E_NOINTERFACE;
        *result = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        AcquireSRWLockExclusive(&referenceLock);
        LONG remaining = ++refs;
        ReleaseSRWLockExclusive(&referenceLock);
        return remaining;
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        AcquireSRWLockExclusive(&referenceLock);
        LONG remaining = --refs;
        ReleaseSRWLockExclusive(&referenceLock);
        if (!remaining) {
            HeapFree(GetProcessHeap(), 0, this);
            DropServerReference();
        }
        return remaining;
    }
    virtual HRESULT STDMETHODCALLTYPE Slot3(BSTR) { return Unsupported("IWsaClient slot 3\r\n"); }
    virtual HRESULT STDMETHODCALLTYPE Slot4() { return Unsupported("IWsaClient slot 4\r\n"); }
    virtual HRESULT STDMETHODCALLTYPE Slot5(BSTR* value)
    {
        if (value)
            *value = nullptr;
        return Unsupported("IWsaClient slot 5\r\n");
    }
    virtual HRESULT STDMETHODCALLTYPE Slot6() { return Unsupported("IWsaClient slot 6\r\n"); }
    virtual HRESULT STDMETHODCALLTYPE Slot7() { return Unsupported("IWsaClient slot 7\r\n"); }
    virtual HRESULT STDMETHODCALLTYPE Slot8() { return Unsupported("IWsaClient slot 8\r\n"); }
    virtual HRESULT STDMETHODCALLTYPE Slot9() { return Unsupported("IWsaClient slot 9\r\n"); }
    virtual HRESULT STDMETHODCALLTYPE Slot10() { return Unsupported("IWsaClient slot 10\r\n"); }
    virtual HRESULT STDMETHODCALLTYPE Slot11() { return Unsupported("IWsaClient slot 11\r\n"); }
    virtual HRESULT STDMETHODCALLTYPE ForceStopPackage(BSTR package)
    {
        if (!IsPackageName(package))
            return E_INVALIDARG;
        HRESULT hr = RunClient(L"/force-stop", package);
        Log(SUCCEEDED(hr) ? "IWsaClient ForceStopPackage completed\r\n" : "IWsaClient ForceStopPackage failed\r\n");
        return hr;
    }
    virtual HRESULT STDMETHODCALLTYPE Shutdown()
    {
        HRESULT hr = RunClient(L"/shutdown", nullptr);
        Log(SUCCEEDED(hr) ? "IWsaClient Shutdown completed\r\n" : "IWsaClient Shutdown failed\r\n");
        return hr;
    }

    static void* operator new(SIZE_T, void* storage) { return storage; }
};

struct Factory : IClassFactory {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
    {
        if (!result)
            return E_POINTER;
        *result = nullptr;
        if (!SameGuid(iid, FactoryInterface) && !SameGuid(iid, UnknownInterface))
            return E_NOINTERFACE;
        *result = static_cast<IClassFactory*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID iid, void** result) override
    {
        if (!result)
            return E_POINTER;
        *result = nullptr;
        if (outer)
            return CLASS_E_NOAGGREGATION;

        void* memory = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(WsaClient));
        if (!memory)
            return E_OUTOFMEMORY;
        CoAddRefServerProcess();
        auto* client = new (memory) WsaClient;
        client->refs = 1;
        Log("IWsaClient activated\r\n");
        HRESULT hr = client->QueryInterface(iid, result);
        client->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override
    {
        if (lock)
            CoAddRefServerProcess();
        else
            DropServerReference();
        return S_OK;
    }
};

static HRESULT Run()
{
    SECURITY_DESCRIPTOR absolute;
    PSECURITY_DESCRIPTOR relative;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(ClientAccess, SDDL_REVISION_1, &relative, nullptr))
        return HRESULT_FROM_WIN32(GetLastError());

    PSID owner, group;
    PACL dacl;
    BOOL flag, present;
    HRESULT hr = E_FAIL;
    if (InitializeSecurityDescriptor(&absolute, SECURITY_DESCRIPTOR_REVISION) &&
        GetSecurityDescriptorOwner(relative, &owner, &flag) &&
        GetSecurityDescriptorGroup(relative, &group, &flag) &&
        GetSecurityDescriptorDacl(relative, &present, &dacl, &flag) &&
        SetSecurityDescriptorOwner(&absolute, owner, FALSE) &&
        SetSecurityDescriptorGroup(&absolute, group, FALSE) &&
        SetSecurityDescriptorDacl(&absolute, present, dacl, FALSE)) {
        hr = CoInitializeSecurity(&absolute, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT,
                                  RPC_C_IMP_LEVEL_IDENTIFY, nullptr, EOAC_NONE, nullptr);
    }
    if (SUCCEEDED(hr)) {
        idleEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!idleEvent) {
            hr = HRESULT_FROM_WIN32(GetLastError());
        } else {
            Factory factory;
            DWORD cookie;
            hr = CoRegisterClassObject(ClientClass, &factory, CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE, &cookie);
            if (SUCCEEDED(hr)) {
                Log("Registered native IWsaClient BindOnly\r\n");
                WaitForSingleObject(idleEvent, INFINITE);
                CoRevokeClassObject(cookie);
            }
            CloseHandle(idleEvent);
        }
    }
    LocalFree(relative);
    return hr;
}

extern "C" void WINAPI WsaComMain()
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        hr = Run();
        CoUninitialize();
    }
    ExitProcess(hr);
}
