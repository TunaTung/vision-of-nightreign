#include "overlay.h"
#include <d3d12.h>
#include <dxgi1_4.h>
#include <MinHook.h>
#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx12.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace nightreign {

static std::string GetModuleDir()
{
    char path[MAX_PATH] = {};
    HMODULE hm = nullptr;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&GetModuleDir),
            &hm) && hm)
    {
        GetModuleFileNameA(hm, path, MAX_PATH);
        return std::filesystem::path(path).parent_path().string();
    }
    return ".";
}

static std::string GetConfigPath()
{
    return GetModuleDir() + "\\VisionOfNightreign.ini";
}

static std::string GetLogPath()
{
    return GetModuleDir() + "\\VisionOfNightreign.log";
}

static void Log(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    auto now = std::chrono::system_clock::now();
    std::time_t now_c = std::chrono::system_clock::to_time_t(now);
    std::tm parts{};
    localtime_s(&parts, &now_c);

    std::ofstream logFile(GetLogPath(), std::ios::app);
    if (logFile.is_open()) {
        logFile << "[" << std::put_time(&parts, "%H:%M:%S") << "] [DX12 Hook] " << buf << "\n";
    }
}

static float g_Alpha = 0.55f;
static bool  g_ShowSettings = false;
static float g_UIScale = 1.0f;
static float g_FontScale = 1.0f;
static float g_PosX = 50.0f;
static float g_PosY = 50.0f;
static bool  g_AlwaysShowStagger = false;
static bool  g_AlwaysShowEffects = false;
static bool  g_ShowNumericalValues = true;
static int   g_MenuKeyVSC = VK_OEM_3;

static void LoadSettings()
{
    std::string path = GetConfigPath();
    if (!std::filesystem::exists(path)) return;
    auto readInt = [&](const char* key, int def) {
        return GetPrivateProfileIntA("Settings", key, def, path.c_str());
    };
    auto readFloat = [&](const char* key, const char* def) {
        char buf[64] = {};
        GetPrivateProfileStringA("Settings", key, def, buf, 64, path.c_str());
        try { return std::stof(buf); } catch (...) { return std::stof(def); }
    };
    g_Alpha = readFloat("Opacity", "0.55");
    g_UIScale = readFloat("UIScale", "1.0");
    g_FontScale = readFloat("FontScale", "1.0");
    g_PosX = readFloat("PosX", "50.0");
    g_PosY = readFloat("PosY", "50.0");
    g_AlwaysShowStagger = readInt("AlwaysShowStagger", 0) != 0;
    g_AlwaysShowEffects = readInt("AlwaysShowEffects", 0) != 0;
    g_ShowNumericalValues = readInt("ShowNumericalValues", 1) != 0;
    g_MenuKeyVSC = readInt("MenuKeyCode", VK_OEM_3);
}

static void SaveSettings()
{
    std::string path = GetConfigPath();
    auto writeStr = [&](const char* key, const std::string& val) {
        WritePrivateProfileStringA("Settings", key, val.c_str(), path.c_str());
    };
    writeStr("Opacity", std::to_string(g_Alpha));
    writeStr("UIScale", std::to_string(g_UIScale));
    writeStr("FontScale", std::to_string(g_FontScale));
    writeStr("PosX", std::to_string(g_PosX));
    writeStr("PosY", std::to_string(g_PosY));
    writeStr("AlwaysShowStagger", std::to_string(g_AlwaysShowStagger ? 1 : 0));
    writeStr("AlwaysShowEffects", std::to_string(g_AlwaysShowEffects ? 1 : 0));
    writeStr("ShowNumericalValues", std::to_string(g_ShowNumericalValues ? 1 : 0));
    writeStr("MenuKeyCode", std::to_string(g_MenuKeyVSC));
}

template <typename T>
static void SafeRelease(T*& ptr)
{
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

static DXGI_FORMAT NormalizeRTVFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:                                return fmt;
    }
}

static std::mutex                   g_RenderMutex;
static std::mutex                   g_StatusMutex;

static std::atomic<ID3D12CommandQueue*> g_LastCommandQueue{ nullptr };
static ID3D12CommandQueue*          g_CommandQueue = nullptr;
static IDXGISwapChain*              g_RawSwapChain = nullptr;
static IDXGISwapChain3*             g_SwapChain = nullptr;
static ID3D12Device*                g_Device = nullptr;
static ID3D12DescriptorHeap*        g_RTVHeap = nullptr;
static ID3D12DescriptorHeap*        g_SRVHeap = nullptr;
static ID3D12CommandAllocator*      g_CommandAllocators[8] = { nullptr };
static ID3D12GraphicsCommandList*   g_CommandList = nullptr;
static ID3D12Resource*              g_RenderTargets[8] = { nullptr };

static ID3D12Fence*                 g_Fence = nullptr;
static HANDLE                       g_FenceEvent = nullptr;
static UINT64                       g_FenceValue = 0;
static UINT64                       g_FrameFenceValues[8] = { 0 };

static UINT                         g_FrameCount = 0;
static DXGI_FORMAT                  g_RTVFormat = DXGI_FORMAT_UNKNOWN;
static bool                         g_ImGuiInitialized = false;
static bool                         g_BackBuffersReady = false;
static ULONGLONG                    g_LastInitFailTick = 0;
static EnemyStatus                  g_LatestStatus{};

static HWND                         g_GameHwnd = nullptr;
static WNDPROC                      oWndProc = nullptr;

typedef void(__stdcall* ExecuteFn)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
typedef HRESULT(__stdcall* PresentFn)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(__stdcall* ResizeBuffersFn)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
typedef HRESULT(__stdcall* ResizeBuffers1Fn)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);

static ExecuteFn        oExecute = nullptr;
static PresentFn        oPresent = nullptr;
static ResizeBuffersFn  oResizeBuffers = nullptr;
static ResizeBuffers1Fn oResizeBuffers1 = nullptr;

static void WaitForGpu()
{
    if (!g_CommandQueue || !g_Fence || !g_FenceEvent) return;
    if (g_Device && g_Device->GetDeviceRemovedReason() != S_OK) return;

    UINT64 signalVal = ++g_FenceValue;
    if (SUCCEEDED(g_CommandQueue->Signal(g_Fence, signalVal))) {
        if (g_Fence->GetCompletedValue() < signalVal) {
            if (SUCCEEDED(g_Fence->SetEventOnCompletion(signalVal, g_FenceEvent))) {
                WaitForSingleObject(g_FenceEvent, 2000);
            }
        }
    }
}

static void ReleaseBackBuffers()
{
    for (UINT i = 0; i < 8; i++) {
        SafeRelease(g_RenderTargets[i]);
        g_FrameFenceValues[i] = 0;
    }
    g_BackBuffersReady = false;
}

static void CleanupD3DResources()
{
    WaitForGpu();
    ReleaseBackBuffers();

    if (oWndProc && g_GameHwnd) {
        WNDPROC current = reinterpret_cast<WNDPROC>(GetWindowLongPtr(g_GameHwnd, GWLP_WNDPROC));
        if (current) {
            SetWindowLongPtr(g_GameHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(oWndProc));
        }
        oWndProc = nullptr;
        g_GameHwnd = nullptr;
    }

    if (g_ImGuiInitialized) {
        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        g_ImGuiInitialized = false;
    }

    SafeRelease(g_CommandList);
    for (UINT i = 0; i < 8; i++) {
        SafeRelease(g_CommandAllocators[i]);
    }
    SafeRelease(g_RTVHeap);
    SafeRelease(g_SRVHeap);
    SafeRelease(g_Fence);
    if (g_FenceEvent) {
        CloseHandle(g_FenceEvent);
        g_FenceEvent = nullptr;
    }
    SafeRelease(g_SwapChain);
    SafeRelease(g_Device);
    g_RawSwapChain = nullptr;
    g_CommandQueue = nullptr;
    g_FrameCount = 0;
    g_RTVFormat = DXGI_FORMAT_UNKNOWN;
    g_FenceValue = 0;
}

static bool CreateBackBuffersAndRTVs()
{
    if (!g_SwapChain || !g_Device || !g_RTVHeap) return false;

    DXGI_SWAP_CHAIN_DESC desc{};
    HRESULT hr = g_SwapChain->GetDesc(&desc);
    if (FAILED(hr) || desc.BufferCount == 0) {
        Log("GetDesc failed: hr=0x%08X bufferCount=%u", static_cast<unsigned>(hr), desc.BufferCount);
        return false;
    }

    UINT count = std::min<UINT>(desc.BufferCount, 8);
    if (count > g_FrameCount) {
        // Recreate full resources when buffer count grows.
        return false;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = g_RTVHeap->GetCPUDescriptorHandleForHeapStart();
    UINT rtvSize = g_Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    DXGI_FORMAT detectedFormat = NormalizeRTVFormat(desc.BufferDesc.Format);
    for (UINT i = 0; i < count; i++) {
        hr = g_SwapChain->GetBuffer(i, IID_PPV_ARGS(&g_RenderTargets[i]));
        if (FAILED(hr) || !g_RenderTargets[i]) {
            Log("GetBuffer(%u) failed: hr=0x%08X", i, static_cast<unsigned>(hr));
            ReleaseBackBuffers();
            return false;
        }
        if (i == 0) {
            D3D12_RESOURCE_DESC backDesc = g_RenderTargets[0]->GetDesc();
            if (backDesc.Format != DXGI_FORMAT_UNKNOWN) {
                detectedFormat = NormalizeRTVFormat(backDesc.Format);
            }
        }
        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = detectedFormat;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g_Device->CreateRenderTargetView(g_RenderTargets[i], &rtvDesc, rtvHandle);
        rtvHandle.ptr += rtvSize;
    }

    g_FrameCount = count;
    g_RTVFormat = detectedFormat;
    g_BackBuffersReady = true;
    return true;
}

static bool InitOverlayForSwapChain(IDXGISwapChain* swapChain)
{
    ID3D12CommandQueue* candidateQueue = g_LastCommandQueue.load(std::memory_order_acquire);
    if (!swapChain || !candidateQueue) return false;

    ULONGLONG nowTick = GetTickCount64();
    if (g_LastInitFailTick != 0 && (nowTick - g_LastInitFailTick) < 3000) {
        return false;
    }

    ID3D12Device* queueDevice = nullptr;
    if (FAILED(candidateQueue->GetDevice(IID_PPV_ARGS(&queueDevice))) || !queueDevice) {
        g_LastInitFailTick = nowTick;
        return false;
    }

    IDXGISwapChain3* sc3 = nullptr;
    HRESULT hr = swapChain->QueryInterface(IID_PPV_ARGS(&sc3));
    if (FAILED(hr) || !sc3) {
        queueDevice->Release();
        g_LastInitFailTick = nowTick;
        Log("SwapChain QueryInterface(IDXGISwapChain3) failed: hr=0x%08X", static_cast<unsigned>(hr));
        return false;
    }

    ID3D12Device* scDevice = nullptr;
    hr = sc3->GetDevice(IID_PPV_ARGS(&scDevice));
    if (FAILED(hr) || !scDevice) {
        sc3->Release();
        queueDevice->Release();
        g_LastInitFailTick = nowTick;
        Log("SwapChain GetDevice failed: hr=0x%08X", static_cast<unsigned>(hr));
        return false;
    }

    // Ensure the captured command queue belongs to the same D3D12 device as the swapchain.
    if (scDevice != queueDevice) {
        Log("Device mismatch between swapchain (%p) and last command queue (%p); waiting.", scDevice, queueDevice);
        scDevice->Release();
        sc3->Release();
        queueDevice->Release();
        g_LastInitFailTick = nowTick;
        return false;
    }
    queueDevice->Release();

    DXGI_SWAP_CHAIN_DESC desc{};
    hr = sc3->GetDesc(&desc);
    if (FAILED(hr) || desc.BufferCount == 0) {
        Log("SwapChain GetDesc failed: hr=0x%08X bufferCount=%u", static_cast<unsigned>(hr), desc.BufferCount);
        scDevice->Release();
        sc3->Release();
        g_LastInitFailTick = nowTick;
        return false;
    }

    g_RawSwapChain = swapChain;
    g_SwapChain = sc3;
    g_Device = scDevice;
    g_CommandQueue = candidateQueue;
    g_FrameCount = std::min<UINT>(desc.BufferCount, 8);
    g_GameHwnd = desc.OutputWindow;

    hr = g_Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_Fence));
    if (FAILED(hr) || !g_Fence) {
        Log("CreateFence failed: hr=0x%08X", static_cast<unsigned>(hr));
        CleanupD3DResources();
        g_LastInitFailTick = nowTick;
        return false;
    }

    g_FenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (!g_FenceEvent) {
        Log("CreateEvent failed: err=%lu", GetLastError());
        CleanupD3DResources();
        g_LastInitFailTick = nowTick;
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
    srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvDesc.NumDescriptors = 1;
    srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = g_Device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&g_SRVHeap));
    if (FAILED(hr) || !g_SRVHeap) {
        Log("CreateDescriptorHeap(SRV) failed: hr=0x%08X", static_cast<unsigned>(hr));
        CleanupD3DResources();
        g_LastInitFailTick = nowTick;
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
    rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = g_FrameCount;
    rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    hr = g_Device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&g_RTVHeap));
    if (FAILED(hr) || !g_RTVHeap) {
        Log("CreateDescriptorHeap(RTV) failed: hr=0x%08X", static_cast<unsigned>(hr));
        CleanupD3DResources();
        g_LastInitFailTick = nowTick;
        return false;
    }

    if (!CreateBackBuffersAndRTVs()) {
        CleanupD3DResources();
        g_LastInitFailTick = nowTick;
        return false;
    }

    for (UINT i = 0; i < g_FrameCount; i++) {
        hr = g_Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_CommandAllocators[i]));
        if (FAILED(hr) || !g_CommandAllocators[i]) {
            Log("CreateCommandAllocator(%u) failed: hr=0x%08X", i, static_cast<unsigned>(hr));
            CleanupD3DResources();
            g_LastInitFailTick = nowTick;
            return false;
        }
    }

    hr = g_Device->CreateCommandList(
        0,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        g_CommandAllocators[0],
        nullptr,
        IID_PPV_ARGS(&g_CommandList));
    if (FAILED(hr) || !g_CommandList) {
        Log("CreateCommandList failed: hr=0x%08X", static_cast<unsigned>(hr));
        CleanupD3DResources();
        g_LastInitFailTick = nowTick;
        return false;
    }
    hr = g_CommandList->Close();
    if (FAILED(hr)) {
        Log("CommandList Close failed: hr=0x%08X", static_cast<unsigned>(hr));
        CleanupD3DResources();
        g_LastInitFailTick = nowTick;
        return false;
    }

    if (g_GameHwnd) {
        oWndProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtr(g_GameHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(
                +[](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
                    if (g_ShowSettings) {
                        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
                        if (msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
                            msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_MOUSEWHEEL) {
                            return true;
                        }
                    }
                    return oWndProc ? CallWindowProc(oWndProc, hwnd, msg, wParam, lParam)
                                    : DefWindowProc(hwnd, msg, wParam, lParam);
                })));
    }

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    io.Fonts->Build();

    if (!ImGui_ImplWin32_Init(g_GameHwnd)) {
        Log("ImGui_ImplWin32_Init failed");
        ImGui::DestroyContext();
        CleanupD3DResources();
        g_LastInitFailTick = nowTick;
        return false;
    }

    if (!ImGui_ImplDX12_Init(
            g_Device,
            static_cast<int>(g_FrameCount),
            g_RTVFormat,
            g_SRVHeap,
            g_SRVHeap->GetCPUDescriptorHandleForHeapStart(),
            g_SRVHeap->GetGPUDescriptorHandleForHeapStart()))
    {
        Log("ImGui_ImplDX12_Init failed (format=%d buffers=%u)", static_cast<int>(g_RTVFormat), g_FrameCount);
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        CleanupD3DResources();
        g_LastInitFailTick = nowTick;
        return false;
    }

    g_ImGuiInitialized = true;
    g_LastInitFailTick = 0;
    Log("ImGui Init SUCCESS! format=%d buffers=%u %ux%u hwnd=%p",
        static_cast<int>(g_RTVFormat), g_FrameCount,
        desc.BufferDesc.Width, desc.BufferDesc.Height, g_GameHwnd);
    return true;
}

static void PollMenuHotkey()
{
    static bool wasKeyPressed = false;
    bool isKeyPressed = (GetAsyncKeyState(g_MenuKeyVSC) & 0x8000) || (GetAsyncKeyState(VK_INSERT) & 0x8000);
    if (isKeyPressed && !wasKeyPressed) {
        g_ShowSettings = !g_ShowSettings;
        if (!g_ShowSettings) SaveSettings();
    }
    wasKeyPressed = isKeyPressed;
}

void __stdcall hkExecute(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists)
{
    if (queue && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        g_LastCommandQueue.store(queue, std::memory_order_release);
    }
    if (oExecute) {
        oExecute(queue, numLists, lists);
    }
}

HRESULT __stdcall hkResizeBuffers(IDXGISwapChain* swapChain, UINT bufferCount, UINT width, UINT height, DXGI_FORMAT newFormat, UINT swapChainFlags)
{
    {
        std::lock_guard<std::mutex> lock(g_RenderMutex);
        if (swapChain == g_RawSwapChain) {
            Log("ResizeBuffers(%u, %ux%u, fmt=%d)", bufferCount, width, height, static_cast<int>(newFormat));
            WaitForGpu();
            ReleaseBackBuffers();
        }
    }
    return oResizeBuffers(swapChain, bufferCount, width, height, newFormat, swapChainFlags);
}

HRESULT __stdcall hkResizeBuffers1(
    IDXGISwapChain3* swapChain, UINT bufferCount, UINT width, UINT height,
    DXGI_FORMAT format, UINT swapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue)
{
    {
        std::lock_guard<std::mutex> lock(g_RenderMutex);
        if (static_cast<IDXGISwapChain*>(swapChain) == g_RawSwapChain) {
            Log("ResizeBuffers1(%u, %ux%u, fmt=%d)", bufferCount, width, height, static_cast<int>(format));
            WaitForGpu();
            ReleaseBackBuffers();
        }
    }
    return oResizeBuffers1(swapChain, bufferCount, width, height, format, swapChainFlags, pCreationNodeMask, ppPresentQueue);
}

HRESULT __stdcall hkPresent(IDXGISwapChain* swapChain, UINT sync, UINT flags)
{
    // Guard against DXGI test probes and same-thread re-entrant Present calls (e.g., Streamline/ERSS).
    static thread_local bool t_InPresent = false;
    if (t_InPresent || (flags & DXGI_PRESENT_TEST) || !swapChain) {
        return oPresent(swapChain, sync, flags);
    }
    t_InPresent = true;

    EnemyStatus statusCopy{};
    {
        std::lock_guard<std::mutex> lock(g_StatusMutex);
        statusCopy = g_LatestStatus;
    }

    PollMenuHotkey();

    // Only touch D3D12 when we actually have something to draw (keeps startup & Streamline/Reflex handshake clean).
    bool wantDraw = statusCopy.valid || g_ShowSettings;

    {
        std::lock_guard<std::mutex> lock(g_RenderMutex);

        if (g_ImGuiInitialized && g_RawSwapChain != swapChain) {
            Log("SwapChain changed (%p -> %p); rebuilding overlay resources.", g_RawSwapChain, swapChain);
            CleanupD3DResources();
        }

        if (g_ImGuiInitialized && g_Device && g_Device->GetDeviceRemovedReason() != S_OK) {
            Log("Device removed (0x%08X); tearing down overlay.", static_cast<unsigned>(g_Device->GetDeviceRemovedReason()));
            CleanupD3DResources();
        }

        if (!g_ImGuiInitialized && wantDraw && g_LastCommandQueue.load(std::memory_order_acquire)) {
            InitOverlayForSwapChain(swapChain);
        }

        if (g_ImGuiInitialized && wantDraw && g_CommandQueue && g_SwapChain && g_Device && g_CommandList) {
            if (!g_BackBuffersReady) {
                DXGI_FORMAT prevFmt = g_RTVFormat;
                if (!CreateBackBuffersAndRTVs()) {
                    CleanupD3DResources();
                } else if (prevFmt != g_RTVFormat) {
                    Log("SwapChain format changed (%d -> %d); re-initializing ImGui DX12.",
                        static_cast<int>(prevFmt), static_cast<int>(g_RTVFormat));
                    CleanupD3DResources();
                    InitOverlayForSwapChain(swapChain);
                }
            }

            if (g_ImGuiInitialized && g_BackBuffersReady && g_CommandQueue) {
                UINT frameIndex = g_SwapChain->GetCurrentBackBufferIndex();
                if (frameIndex < g_FrameCount && g_RenderTargets[frameIndex] && g_CommandAllocators[frameIndex]) {
                    if (g_Fence->GetCompletedValue() < g_FrameFenceValues[frameIndex]) {
                        if (SUCCEEDED(g_Fence->SetEventOnCompletion(g_FrameFenceValues[frameIndex], g_FenceEvent))) {
                            WaitForSingleObject(g_FenceEvent, 2000);
                        }
                    }

                    if (SUCCEEDED(g_CommandAllocators[frameIndex]->Reset()) &&
                        SUCCEEDED(g_CommandList->Reset(g_CommandAllocators[frameIndex], nullptr)))
                    {
                        D3D12_RESOURCE_BARRIER barrier{};
                        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                        barrier.Transition.pResource = g_RenderTargets[frameIndex];
                        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        g_CommandList->ResourceBarrier(1, &barrier);

                        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = g_RTVHeap->GetCPUDescriptorHandleForHeapStart();
                        rtvHandle.ptr += static_cast<SIZE_T>(frameIndex) * g_Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                        g_CommandList->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);

                        ID3D12DescriptorHeap* heaps[] = { g_SRVHeap };
                        g_CommandList->SetDescriptorHeaps(1, heaps);

                        ImGui_ImplDX12_NewFrame();
                        ImGui_ImplWin32_NewFrame();
                        ImGui::NewFrame();

                        Overlay::Render(statusCopy);

                        ImGui::Render();
                        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_CommandList);

                        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                        g_CommandList->ResourceBarrier(1, &barrier);

                        if (SUCCEEDED(g_CommandList->Close())) {
                            ID3D12CommandList* cmdLists[] = { g_CommandList };
                            // Call original ExecuteCommandLists directly to avoid re-entering hkExecute.
                            if (oExecute) {
                                oExecute(g_CommandQueue, 1, cmdLists);
                            } else {
                                g_CommandQueue->ExecuteCommandLists(1, cmdLists);
                            }
                            g_FenceValue++;
                            if (SUCCEEDED(g_CommandQueue->Signal(g_Fence, g_FenceValue))) {
                                g_FrameFenceValues[frameIndex] = g_FenceValue;
                            }
                        }
                    }
                }
            }
        }
    }

    HRESULT hr = oPresent(swapChain, sync, flags);
    t_InPresent = false;
    return hr;
}

struct VTableTarget {
    std::string module;
    uintptr_t   rva = 0;
};

struct VTableProbeResult {
    VTableTarget execute;
    VTableTarget present;
    VTableTarget resizeBuffers;
    VTableTarget resizeBuffers1;
    bool ok() const
    {
        return !execute.module.empty() && execute.rva != 0 &&
               !present.module.empty() && present.rva != 0 &&
               !resizeBuffers.module.empty() && resizeBuffers.rva != 0;
    }
};

static bool DescribeCodeAddress(void* addr, VTableTarget& out)
{
    if (!addr) return false;
    HMODULE mod = nullptr;
    if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(addr),
            &mod) || !mod)
    {
        return false;
    }
    char path[MAX_PATH] = {};
    DWORD len = GetModuleFileNameA(mod, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    out.module = std::filesystem::path(path).filename().string();
    out.rva = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod);
    return out.rva != 0;
}

static bool TrimQuotesInPlace(std::wstring& s)
{
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n')) s.pop_back();
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') {
        s = s.substr(1, s.size() - 2);
    }
    return !s.empty();
}

static bool RunVTableProbeToFile(const std::filesystem::path& outPath)
{
    WNDCLASSEXA wc = { sizeof(WNDCLASSEXA), CS_CLASSDC, DefWindowProcA, 0L, 0L, GetModuleHandle(nullptr), nullptr, nullptr, nullptr, nullptr, "VoNProbeWin", nullptr };
    RegisterClassExA(&wc);
    HWND dummyHwnd = CreateWindowA("VoNProbeWin", "", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummyHwnd) {
        UnregisterClassA("VoNProbeWin", wc.hInstance);
        return false;
    }

    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain1* swapChain1 = nullptr;
    IDXGISwapChain3* swapChain3 = nullptr;
    VTableProbeResult result{};

    auto cleanup = [&]() {
        SafeRelease(swapChain3);
        SafeRelease(swapChain1);
        SafeRelease(queue);
        SafeRelease(device);
        SafeRelease(adapter);
        SafeRelease(factory);
        DestroyWindow(dummyHwnd);
        UnregisterClassA("VoNProbeWin", wc.hInstance);
    };

    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        cleanup();
        return false;
    }

    // Prefer WARP so we never spin up the dGPU or touch vendor NGX/DRS stacks in the probe child.
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) || !adapter) {
        if (FAILED(factory->EnumAdapters1(0, &adapter)) || !adapter) {
            cleanup();
            return false;
        }
    }

    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) || !device) {
        cleanup();
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue))) || !queue) {
        cleanup();
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 scdesc{};
    scdesc.Width = 64;
    scdesc.Height = 64;
    scdesc.BufferCount = 2;
    scdesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scdesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scdesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scdesc.SampleDesc.Count = 1;

    if (FAILED(factory->CreateSwapChainForHwnd(queue, dummyHwnd, &scdesc, nullptr, nullptr, &swapChain1)) || !swapChain1) {
        cleanup();
        return false;
    }

    void** vtableQueue = *reinterpret_cast<void***>(queue);
    void** vtableSwap = *reinterpret_cast<void***>(swapChain1);
    DescribeCodeAddress(vtableQueue[10], result.execute);
    DescribeCodeAddress(vtableSwap[8], result.present);
    DescribeCodeAddress(vtableSwap[13], result.resizeBuffers);

    if (SUCCEEDED(swapChain1->QueryInterface(IID_PPV_ARGS(&swapChain3))) && swapChain3) {
        void** vtableSwap3 = *reinterpret_cast<void***>(swapChain3);
        DescribeCodeAddress(vtableSwap3[39], result.resizeBuffers1);
    }

    cleanup();
    if (!result.ok()) return false;

    std::ofstream out(outPath, std::ios::trunc);
    if (!out.is_open()) return false;
    out << "Execute=" << result.execute.module << "," << std::hex << result.execute.rva << "\n";
    out << "Present=" << result.present.module << "," << std::hex << result.present.rva << "\n";
    out << "ResizeBuffers=" << result.resizeBuffers.module << "," << std::hex << result.resizeBuffers.rva << "\n";
    if (!result.resizeBuffers1.module.empty() && result.resizeBuffers1.rva != 0) {
        out << "ResizeBuffers1=" << result.resizeBuffers1.module << "," << std::hex << result.resizeBuffers1.rva << "\n";
    }
    return true;
}

static bool ParseProbeFile(const std::filesystem::path& path, VTableProbeResult& out)
{
    std::ifstream in(path);
    if (!in.is_open()) return false;
    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        size_t comma = line.find(',');
        if (eq == std::string::npos || comma == std::string::npos || comma <= eq + 1) continue;
        std::string key = line.substr(0, eq);
        std::string mod = line.substr(eq + 1, comma - eq - 1);
        std::string rvaStr = line.substr(comma + 1);
        uintptr_t rva = 0;
        std::istringstream iss(rvaStr);
        iss >> std::hex >> rva;
        if (mod.empty() || rva == 0) continue;

        if (key == "Execute") out.execute = { mod, rva };
        else if (key == "Present") out.present = { mod, rva };
        else if (key == "ResizeBuffers") out.resizeBuffers = { mod, rva };
        else if (key == "ResizeBuffers1") out.resizeBuffers1 = { mod, rva };
    }
    return out.ok();
}

static bool ProbeVTablesOutOfProcess(VTableProbeResult& out)
{
    HMODULE selfMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ProbeVTablesOutOfProcess),
            &selfMod) || !selfMod)
    {
        Log("GetModuleHandleExW(self) failed: err=%lu", GetLastError());
        return false;
    }

    wchar_t dllPathW[MAX_PATH] = {};
    DWORD dllLen = GetModuleFileNameW(selfMod, dllPathW, MAX_PATH);
    if (dllLen == 0 || dllLen >= MAX_PATH) {
        Log("GetModuleFileNameW(self) failed: err=%lu", GetLastError());
        return false;
    }

    std::filesystem::path dllPath(dllPathW);
    std::filesystem::path dllDir = dllPath.parent_path();
    std::wstring dllName = dllPath.filename().wstring();

    wchar_t sysDir[MAX_PATH] = {};
    if (!GetSystemDirectoryW(sysDir, MAX_PATH)) {
        Log("GetSystemDirectoryW failed: err=%lu", GetLastError());
        return false;
    }
    std::filesystem::path rundllPath = std::filesystem::path(sysDir) / L"rundll32.exe";

    wchar_t tempDir[MAX_PATH] = {};
    std::filesystem::path probeFile;
    if (GetTempPathW(MAX_PATH, tempDir) > 0) {
        probeFile = std::filesystem::path(tempDir) / (L"von_vtable_probe_" + std::to_wstring(GetCurrentProcessId()) + L".txt");
    } else {
        probeFile = dllDir / (L"von_vtable_probe_" + std::to_wstring(GetCurrentProcessId()) + L".txt");
    }

    DeleteFileW(probeFile.c_str());

    // Invoke rundll32 with cwd=dllDir so the DLL arg has no spaces, and CREATE_NO_WINDOW prevents console flashes.
    // Pass ProbeVTables (without trailing W) so rundll32 resolves ProbeVTablesW and passes UTF-16 LPWSTR.
    std::wstring cmd = L"\"" + rundllPath.wstring() + L"\" " + dllName + L",ProbeVTables \"" + probeFile.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};

    if (!CreateProcessW(
            rundllPath.c_str(),
            cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            dllDir.c_str(),
            &si,
            &pi))
    {
        Log("CreateProcessW(rundll32) failed: err=%lu", GetLastError());
        return false;
    }

    DWORD waitRes = WaitForSingleObject(pi.hProcess, 10000);
    if (waitRes != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        DeleteFileW(probeFile.c_str());
        Log("VTable probe child timed out (wait=%lu)", waitRes);
        return false;
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    bool ok = ParseProbeFile(probeFile, out);
    DeleteFileW(probeFile.c_str());
    if (!ok) {
        Log("Failed to parse VTable probe output");
    }
    return ok;
}

static void* ResolveTargetInCurrentProcess(const VTableTarget& t)
{
    if (t.module.empty() || t.rva == 0) return nullptr;
    HMODULE mod = GetModuleHandleA(t.module.c_str());
    if (!mod) return nullptr;
    void* addr = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(mod) + t.rva);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0) return nullptr;
    if (mbi.State != MEM_COMMIT) return nullptr;
    DWORD prot = mbi.Protect & 0xFF;
    if (prot != PAGE_EXECUTE && prot != PAGE_EXECUTE_READ && prot != PAGE_EXECUTE_READWRITE && prot != PAGE_EXECUTE_WRITECOPY) {
        return nullptr;
    }
    return addr;
}

extern "C" __declspec(dllexport) void CALLBACK ProbeVTablesW(HWND, HINSTANCE, LPWSTR lpszCmdLine, int)
{
    if (!lpszCmdLine) return;
    std::wstring arg(lpszCmdLine);
    if (!TrimQuotesInPlace(arg)) return;
    RunVTableProbeToFile(std::filesystem::path(arg));
}

bool Overlay::Initialize()
{
    LoadSettings();

    std::ofstream logFile(GetLogPath(), std::ios::trunc);
    logFile.close();
    Log("--- Overlay Hook Starting (Safe Out-Of-Process VTable Probe + Lazy 10-bit/HDR DX12 Hook) ---");

    if (MH_Initialize() != MH_OK) {
        Log("MH_Initialize failed");
        return false;
    }

    // Probe real Microsoft DX12/DXGI vtable RVAs in an isolated rundll32 child process so we NEVER call
    // CreateDXGIFactory/D3D12CreateDevice/CreateSwapChain inside the game process (which poisons ERSS/Streamline).
    VTableProbeResult probe{};
    if (!ProbeVTablesOutOfProcess(probe)) {
        Log("Out-of-process VTable probe failed; aborting hooks to keep ERSS/DLSS clean.");
        return false;
    }

    Log("Probe RVAs: Execute=%s+0x%llX Present=%s+0x%llX ResizeBuffers=%s+0x%llX ResizeBuffers1=%s+0x%llX",
        probe.execute.module.c_str(), static_cast<unsigned long long>(probe.execute.rva),
        probe.present.module.c_str(), static_cast<unsigned long long>(probe.present.rva),
        probe.resizeBuffers.module.c_str(), static_cast<unsigned long long>(probe.resizeBuffers.rva),
        probe.resizeBuffers1.module.c_str(), static_cast<unsigned long long>(probe.resizeBuffers1.rva));

    // Wait for the game to load the target runtime modules (e.g., dxgi.dll & D3D12Core.dll).
    void* pExecute = nullptr;
    void* pPresent = nullptr;
    void* pResize = nullptr;
    void* pResize1 = nullptr;
    for (int i = 0; i < 300; i++) {
        pExecute = ResolveTargetInCurrentProcess(probe.execute);
        pPresent = ResolveTargetInCurrentProcess(probe.present);
        pResize = ResolveTargetInCurrentProcess(probe.resizeBuffers);
        if (!probe.resizeBuffers1.module.empty()) {
            pResize1 = ResolveTargetInCurrentProcess(probe.resizeBuffers1);
        }
        if (pExecute && pPresent && pResize) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    if (!pExecute || !pPresent || !pResize) {
        Log("Timed out waiting for runtime modules to load (exec=%p present=%p resize=%p).", pExecute, pPresent, pResize);
        return false;
    }

    bool ok = true;
    if (MH_CreateHook(pExecute, hkExecute, reinterpret_cast<void**>(&oExecute)) == MH_OK) {
        MH_EnableHook(pExecute);
    } else {
        Log("MH_CreateHook(Execute) failed at %p", pExecute);
        ok = false;
    }
    if (MH_CreateHook(pPresent, hkPresent, reinterpret_cast<void**>(&oPresent)) == MH_OK) {
        MH_EnableHook(pPresent);
    } else {
        Log("MH_CreateHook(Present) failed at %p", pPresent);
        ok = false;
    }
    if (MH_CreateHook(pResize, hkResizeBuffers, reinterpret_cast<void**>(&oResizeBuffers)) == MH_OK) {
        MH_EnableHook(pResize);
    } else {
        Log("MH_CreateHook(ResizeBuffers) failed at %p", pResize);
        ok = false;
    }
    if (pResize1 && MH_CreateHook(pResize1, hkResizeBuffers1, reinterpret_cast<void**>(&oResizeBuffers1)) == MH_OK) {
        MH_EnableHook(pResize1);
    }

    if (!ok) {
        Log("One or more DX12/DXGI hooks failed.");
        return false;
    }

    Log("DX12 hooks installed on raw runtime (exec=%p present=%p resize=%p resize1=%p).",
        pExecute, pPresent, pResize, pResize1);
    return true;
}

void Overlay::UpdateAndRender(const EnemyStatus& status)
{
    std::lock_guard<std::mutex> lock(g_StatusMutex);
    g_LatestStatus = status;
}

void Overlay::Render(const EnemyStatus& status)
{
    ImGui::GetStyle().Alpha = g_Alpha;

    static const ImVec4 COLOR_POISON   = ImVec4(0.45f, 0.65f, 0.15f, 1.0f);
    static const ImVec4 COLOR_ROT      = ImVec4(0.75f, 0.25f, 0.10f, 1.0f);
    static const ImVec4 COLOR_BLEED    = ImVec4(0.85f, 0.10f, 0.10f, 1.0f);
    static const ImVec4 COLOR_BLIGHT   = ImVec4(0.55f, 0.55f, 0.45f, 1.0f);
    static const ImVec4 COLOR_FROST    = ImVec4(0.40f, 0.70f, 0.90f, 1.0f);
    static const ImVec4 COLOR_SLEEP    = ImVec4(0.50f, 0.40f, 0.75f, 1.0f);
    static const ImVec4 COLOR_MADNESS  = ImVec4(0.95f, 0.70f, 0.10f, 1.0f);
    static const ImVec4 COLOR_HP       = ImVec4(0.75f, 0.15f, 0.10f, 1.0f);
    static const ImVec4 COLOR_STAGGER  = ImVec4(0.85f, 0.85f, 0.85f, 1.0f);
    const ImVec4 statusColors[7] = { COLOR_POISON, COLOR_ROT, COLOR_BLEED, COLOR_BLIGHT, COLOR_FROST, COLOR_SLEEP, COLOR_MADNESS };

    float baseScale = (ImGui::GetIO().DisplaySize.y / 1080.0f) * g_UIScale;
    if (baseScale < 0.1f) baseScale = 0.1f;

    if (status.valid || g_ShowSettings) {
        float windowWidth = 320.0f * baseScale;

        ImGuiCond posCond = g_ShowSettings ? ImGuiCond_Appearing : ImGuiCond_Always;
        ImGui::SetNextWindowPos(ImVec2(g_PosX, g_PosY), posCond);
        ImGui::SetNextWindowSize(ImVec2(windowWidth, 0.0f), ImGuiCond_Always);

        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.05f, 0.05f, 0.05f, g_ShowSettings ? 0.7f : 0.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, g_ShowSettings ? ImVec4(1, 1, 1, 0.5f) : ImVec4(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * baseScale, 10.0f * baseScale));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * baseScale, 4.0f * baseScale));

        ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_AlwaysAutoResize;
        if (!g_ShowSettings) {
            flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground;
        }

        if (ImGui::Begin("Vision of Nightreign ##Main", nullptr, flags)) {
            ImGui::SetWindowFontScale(g_FontScale);

            g_PosX = ImGui::GetWindowPos().x;
            g_PosY = ImGui::GetWindowPos().y;

            if (status.valid) {
                ImGui::TextColored(COLOR_HP, "HP");
                if (g_ShowNumericalValues) {
                    char hpBuf[64];
                    sprintf_s(hpBuf, "%d / %d", status.hp, status.maxHp);
                    float valWidth = ImGui::CalcTextSize(hpBuf).x;
                    ImGui::SameLine(windowWidth - valWidth - (24.0f * baseScale));
                    ImGui::TextColored(COLOR_HP, "%s", hpBuf);
                }
                float hpRatio = std::clamp(static_cast<float>(status.hp) / static_cast<float>(status.maxHp > 0 ? status.maxHp : 1), 0.0f, 1.0f);
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, COLOR_HP);
                ImGui::ProgressBar(hpRatio, ImVec2(-1, 12.0f * baseScale), "");
                ImGui::PopStyleColor();

                if (g_AlwaysShowStagger || status.stagger > 0) {
                    ImGui::Spacing();
                    ImGui::TextColored(COLOR_STAGGER, "Poise");
                    if (g_ShowNumericalValues) {
                        char sBuf[32];
                        sprintf_s(sBuf, "%.0f / %.0f", status.stagger, status.maxStagger);
                        float valWidth = ImGui::CalcTextSize(sBuf).x;
                        ImGui::SameLine(windowWidth - valWidth - (24.0f * baseScale));
                        ImGui::TextColored(COLOR_STAGGER, "%s", sBuf);
                    }
                    float sRatio = std::clamp(status.stagger / (status.maxStagger > 0 ? status.maxStagger : 1), 0.0f, 1.0f);
                    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, COLOR_STAGGER);
                    ImGui::ProgressBar(sRatio, ImVec2(-1, 6.0f * baseScale), "");
                    ImGui::PopStyleColor();
                }

                bool anyEff = false;
                for (int i = 0; i < 7; i++) {
                    if (status.effects[i].current > 0) anyEff = true;
                }

                if (anyEff || g_AlwaysShowEffects) {
                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    for (int i = 0; i < 7; i++) {
                        if (g_AlwaysShowEffects || status.effects[i].current > 0) {
                            ImVec4 eColor = statusColors[i];

                            ImGui::TextColored(eColor, "%s", status.effects[i].name);

                            if (g_ShowNumericalValues) {
                                char eBuf[32];
                                sprintf_s(eBuf, "%d / %d", status.effects[i].current, status.effects[i].max);
                                float valWidth = ImGui::CalcTextSize(eBuf).x;
                                ImGui::SameLine(windowWidth - valWidth - (24.0f * baseScale));
                                ImGui::TextColored(eColor, "%s", eBuf);
                            }

                            float eRatio = std::clamp(static_cast<float>(status.effects[i].current) / static_cast<float>(status.effects[i].max > 0 ? status.effects[i].max : 1), 0.0f, 1.0f);
                            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, eColor);
                            ImGui::ProgressBar(eRatio, ImVec2(-1, 4.0f * baseScale), "");
                            ImGui::PopStyleColor();
                            ImGui::Spacing();
                        }
                    }
                }
            } else {
                ImGui::TextDisabled("Waiting for target...");
            }
        }
        ImGui::End();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
    }

    if (g_ShowSettings) {
        ImGui::SetNextWindowPos(ImVec2(20, ImGui::GetIO().DisplaySize.y - 280), ImGuiCond_Appearing);
        ImGui::SetNextWindowSize(ImVec2(320, 0));
        if (ImGui::Begin("Overlay Settings", &g_ShowSettings, ImGuiWindowFlags_NoResize)) {
            ImGui::SliderFloat("Opacity", &g_Alpha, 0.1f, 1.0f);
            ImGui::SliderFloat("UI Scale", &g_UIScale, 0.5f, 2.5f);
            ImGui::SliderFloat("Font Scale", &g_FontScale, 0.5f, 2.0f);

            ImGui::Separator();
            ImGui::Checkbox("Always Show Poise", &g_AlwaysShowStagger);
            ImGui::Checkbox("Always Show Status", &g_AlwaysShowEffects);
            ImGui::Checkbox("Show Numerical Values", &g_ShowNumericalValues);

            ImGui::Separator();
            if (ImGui::Button("Reload INI")) LoadSettings();
            ImGui::SameLine();
            if (ImGui::Button("Reset All")) {
                g_Alpha = 0.55f;
                g_UIScale = 1.0f;
                g_FontScale = 1.0f;
                g_PosX = 50.0f;
                g_PosY = 50.0f;
                g_AlwaysShowStagger = false;
                g_AlwaysShowEffects = false;
                g_ShowNumericalValues = true;
            }
            ImGui::TextDisabled("Toggle Menu: [~] or [Insert]");
        }
        ImGui::End();
    }
}

void Overlay::Shutdown()
{
    SaveSettings();
    {
        std::lock_guard<std::mutex> lock(g_RenderMutex);
        CleanupD3DResources();
    }
    MH_Uninitialize();
}

} // namespace nightreign
