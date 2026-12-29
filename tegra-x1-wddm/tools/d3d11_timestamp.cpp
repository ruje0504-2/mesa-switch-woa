/* SPDX-License-Identifier: MIT
 * Native Windows regression for applications which create timing queries
 * immediately after creating a D3D11 device, before initializing their UI.
 * Build with each Windows target and link d3d11, user32 and dxguid.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

static bool check(const char *step, HRESULT hr, ID3D11Device *dev)
{
    const HRESULT reason = dev ? dev->GetDeviceRemovedReason() : S_OK;
    std::printf("%s hr=%08lx removed=%08lx\n", step, static_cast<unsigned long>(hr),
                static_cast<unsigned long>(reason));
    return hr == S_OK && reason == S_OK;
}

static HRESULT read_query(ID3D11DeviceContext *ctx, ID3D11Query *query, void *data, UINT size)
{
    const ULONGLONG start = GetTickCount64();
    do {
        HRESULT hr = ctx->GetData(query, data, size, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr != S_FALSE) return hr;
        Sleep(1);
    } while (GetTickCount64() - start < 5000);
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
}

static bool run(HWND window)
{
    DXGI_SWAP_CHAIN_DESC swap = {};
    swap.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swap.BufferCount = 2;
    swap.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap.SampleDesc.Count = 1;
    swap.OutputWindow = window;
    swap.Windowed = TRUE;
    swap.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &swap, &chain, &dev, &level, &ctx);
    if (!check("device", hr, dev.Get())) return false;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc = {};
    if (FAILED(dev.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc)))
        return false;
    std::printf("client=%u feature=%x adapter=%08x:%08x\n", unsigned(sizeof(void *) * 8),
                static_cast<unsigned>(level), desc.VendorId, desc.DeviceId);
    if (level != D3D_FEATURE_LEVEL_11_0 || desc.VendorId != 0x414f5753 || desc.DeviceId != 0x31304630) return false;

    ComPtr<ID3D11Texture2D> color, copy;
    ComPtr<ID3D11RenderTargetView> view;
    if (!check("buffer", chain->GetBuffer(0, IID_PPV_ARGS(&color)), dev.Get()) ||
        !check("view", dev->CreateRenderTargetView(color.Get(), nullptr, &view), dev.Get()))
        return false;
    D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    ComPtr<ID3D11Query> clock, begin, end;
    if (!check("disjoint", dev->CreateQuery(&qd, &clock), dev.Get())) return false;
    qd.Query = D3D11_QUERY_TIMESTAMP;
    if (!check("start", dev->CreateQuery(&qd, &begin), dev.Get()) ||
        !check("end", dev->CreateQuery(&qd, &end), dev.Get())) return false;

    D3D11_TEXTURE2D_DESC td = {};
    color->GetDesc(&td);
    td.Width = td.Height = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.BindFlags = td.MiscFlags = 0;
    if (!check("staging", dev->CreateTexture2D(&td, nullptr, &copy), dev.Get())) return false;

    LARGE_INTEGER freq, previousStart = {}, previousEnd = {};
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return false;
    bool measured = false;
    UINT64 previous = 0;
    for (unsigned i = 0; i < 3; i++) {
        const float rgba[] = {1.0f, float(i & 1), 0.0f, 1.0f};
        if (i) Sleep(400);
        LARGE_INTEGER start, finish;
        if (!QueryPerformanceCounter(&start)) return false;
        ctx->Begin(clock.Get());
        ctx->End(begin.Get());
        ctx->ClearRenderTargetView(view.Get(), rgba);
        const D3D11_BOX box = {0, 0, 0, 1, 1, 1};
        ctx->CopySubresourceRegion(copy.Get(), 0, 0, 0, 0, color.Get(), 0, &box);
        ctx->End(end.Get());
        ctx->End(clock.Get());
        ctx->Flush();
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT timing = {};
        UINT64 first = 0, last = 0;
        if (!check("clock", read_query(ctx.Get(), clock.Get(), &timing, sizeof(timing)), dev.Get()) ||
            !check("first", read_query(ctx.Get(), begin.Get(), &first, sizeof(first)), dev.Get()) ||
            !check("last", read_query(ctx.Get(), end.Get(), &last, sizeof(last)), dev.Get())) return false;
        if (!QueryPerformanceCounter(&finish)) return false;
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (!check("map", ctx->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped), dev.Get())) return false;
        UINT pixel;
        std::memcpy(&pixel, mapped.pData, sizeof(pixel));
        ctx->Unmap(copy.Get(), 0);
        std::printf("frame=%u hz=%llu disjoint=%u first=%llu last=%llu pixel=%08x\n",
                    i, timing.Frequency, unsigned(timing.Disjoint), first, last, pixel);
        if (timing.Frequency != 1000000000ULL || timing.Disjoint || first <= previous || last <= first ||
            pixel != ((i & 1) ? 0xff00ffffu : 0xff0000ffu)) return false;
        // Both timestamps lie between submission and completed readback.
        // Bound their separation without treating Sleep as a precise clock.
        if (i) {
            const double low = double(start.QuadPart - previousEnd.QuadPart) / freq.QuadPart;
            const double high = double(finish.QuadPart - previousStart.QuadPart) / freq.QuadPart;
            const double gpu = double(first - previous) / timing.Frequency;
            std::printf("interval=%.6f host_bounds=%.6f..%.6f\n", gpu, low, high);
            if (low <= 0 || high < low || gpu < 0.95 * low || gpu > 1.05 * high) return false;
            if (high <= 1.25 * low) measured = true;
        }
        previousStart = start;
        previousEnd = finish;
        previous = last;
    }
    if (!measured) std::puts("Host clock bounds too wide to verify timestamp rate");
    return measured;
}

int main()
{
    std::setbuf(stdout, nullptr);
    HWND window = CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW, 100, 100, 1180, 720,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return 2;
    bool ok = run(window);
    DestroyWindow(window);
    return ok ? 0 : 1;
}
