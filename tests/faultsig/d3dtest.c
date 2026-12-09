/* WynlandOS - Direct3D 11 under Wine (DXVK -> Vulkan): the adapter, an
 * offscreen draw read back, then (arg "window") a window presenting frames.
 * Build: x86_64-w64-mingw32-gcc -O1 -o d3dtest.exe d3dtest.c -ld3d11 -ldxgi -ld3dcompiler_47 -luuid
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>

/* VS -> PS through one struct, position first (as games write it); the
   old form (an out parameter + a returned SV_Position) gave black under
   Wine with both wined3d and DXVK; kept as SRC_OUTPARAM for "outparam" */
static const char *SRC =
    "struct V { float4 pos : SV_Position; float4 c : COLOR; };\n"
    "V vs(uint id : SV_VertexID) {\n"
    "  float2 p[3] = { float2(0, 0.8), float2(0.8, -0.8), float2(-0.8, -0.8) };\n"
    "  float4 k[3] = { float4(1,0,0,1), float4(0,1,0,1), float4(0,0,1,1) };\n"
    "  V o; o.pos = float4(p[id], 0, 1); o.c = k[id]; return o; }\n"
    "float4 ps(V i) : SV_Target { return i.c; }\n";
static const char *SRC_OUTPARAM =
    "float4 vs(uint id : SV_VertexID, out float4 c : COLOR) : SV_Position {\n"
    "  float2 p[3] = { float2(0, 0.8), float2(0.8, -0.8), float2(-0.8, -0.8) };\n"
    "  float4 k[3] = { float4(1,0,0,1), float4(0,1,0,1), float4(0,0,1,1) };\n"
    "  c = k[id]; return float4(p[id], 0, 1); }\n"
    "float4 ps(float4 pos : SV_Position, float4 c : COLOR) : SV_Target { return c; }\n";
static const char *src;

static ID3D11VertexShader *vs;
static ID3D11PixelShader *ps;

static int shaders(ID3D11Device *dev) {
    ID3DBlob *b = 0, *err = 0;
    if (FAILED(D3DCompile(src, strlen(src), 0, 0, 0, "vs", "vs_4_0", 0, 0, &b, &err))) {
        printf("  FAIL vs compile: %s\n", err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?"); return 0; }
    ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), 0, &vs);
    ID3D10Blob_Release(b);
    if (FAILED(D3DCompile(src, strlen(src), 0, 0, 0, "ps", "ps_4_0", 0, 0, &b, &err))) {
        printf("  FAIL ps compile\n"); return 0; }
    ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), 0, &ps);
    ID3D10Blob_Release(b);
    return vs && ps;
}

static void draw(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv, int w, int h, float t) {
    float clear[4] = { 0.1f, 0.1f + 0.1f * t, 0.3f, 1 };
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
    D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, vs, 0, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps, 0, 0);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
}

static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcA(h, m, w, l);
}

int main(int argc, char **argv) {
    setvbuf(stdout, 0, _IONBF, 0);
    int fails = 0;
    src = (argc > 1 && !strcmp(argv[argc - 1], "outparam")) ? SRC_OUTPARAM : SRC;
    ID3D11Device *dev = 0; ID3D11DeviceContext *ctx = 0;
    D3D_FEATURE_LEVEL fl = 0;
    HRESULT hr = D3D11CreateDevice(0, D3D_DRIVER_TYPE_HARDWARE, 0, 0, 0, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) { printf("  FAIL D3D11CreateDevice %08lx\nd3dtest: FAILED\n", hr); return 1; }
    IDXGIDevice *xd; IDXGIAdapter *ad; DXGI_ADAPTER_DESC desc;
    ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&xd);
    IDXGIDevice_GetAdapter(xd, &ad);
    IDXGIAdapter_GetDesc(ad, &desc);
    printf("  adapter: %ls, feature level %x, %lu MB\n", desc.Description, fl, (unsigned long)(desc.DedicatedVideoMemory >> 20));
    if (!shaders(dev)) { printf("d3dtest: FAILED\n"); return 1; }

    /* offscreen: 64x64, the triangle's middle must be coloured, a corner the clear colour */
    D3D11_TEXTURE2D_DESC td = { 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
    ID3D11Texture2D *rt, *st; ID3D11RenderTargetView *rtv;
    ID3D11Device_CreateTexture2D(dev, &td, 0, &rt);
    ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, 0, &rtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Device_CreateTexture2D(dev, &td, 0, &st);
    draw(ctx, rtv, 64, 64, 0);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)rt);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) { printf("  FAIL map\n"); fails++; }
    else {
        unsigned *px = m.pData;
        unsigned mid = px[(40 * m.RowPitch / 4) + 32], corner = px[0];
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
        /* the middle: a mix of red, green and blue, opaque, clearly lit */
        int okm = (mid >> 24) == 0xFF && (mid & 0xFF) + ((mid >> 8) & 0xFF) + ((mid >> 16) & 0xFF) > 0x80
                  && (mid & 0xFFFFFF) != (corner & 0xFFFFFF);
        int cr = corner & 0xFF, cb = (corner >> 16) & 0xFF;              /* 0.1, 0.1, 0.3: 0x19-0x1a, 0x4c-0x4d */
        int okc = cr >= 0x18 && cr <= 0x1b && cb >= 0x4b && cb <= 0x4e;
        printf("  %s triangle drawn (middle %08x)\n", okm ? "ok  " : "FAIL", mid);
        printf("  %s clear colour (corner %08x)\n", okc ? "ok  " : "FAIL", corner);
        fails += !okm + !okc;
    }

    if (argc > 1 && !strcmp(argv[1], "window")) {
        WNDCLASSA wc = { 0 }; wc.lpfnWndProc = wp; wc.hInstance = GetModuleHandleA(0); wc.lpszClassName = "d3dtest";
        wc.hCursor = LoadCursor(0, IDC_ARROW);
        RegisterClassA(&wc);
        HWND w = CreateWindowA("d3dtest", "d3dtest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 640, 480, 0, 0, wc.hInstance, 0);
        IDXGIFactory *f; IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory, (void **)&f);
        DXGI_SWAP_CHAIN_DESC sd = { 0 };
        sd.BufferDesc.Width = 640; sd.BufferDesc.Height = 480; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2;
        sd.OutputWindow = w; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGISwapChain *sc = 0;
        hr = IDXGIFactory_CreateSwapChain(f, (IUnknown *)dev, &sd, &sc);
        if (FAILED(hr)) { printf("  FAIL CreateSwapChain %08lx\n", hr); fails++; }
        else {
            ID3D11Texture2D *bb; ID3D11RenderTargetView *brtv;
            IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb);
            ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, 0, &brtv);
            DWORD t0 = GetTickCount(); int n = 0;
            while (GetTickCount() - t0 < 15000) {
                MSG msg;
                while (PeekMessageA(&msg, 0, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
                draw(ctx, brtv, 640, 480, (float)((GetTickCount() - t0) % 2000) / 2000.0f);
                if (FAILED(IDXGISwapChain_Present(sc, 1, 0))) { printf("  FAIL Present\n"); fails++; break; }
                n++;
            }
            printf("  presented %d frames in 15 s (%.1f fps)\n", n, n / 15.0);
            if (n < 15) { printf("  FAIL too few frames\n"); fails++; }
        }
    }
    printf(fails ? "d3dtest: %d FAILED\n" : "d3dtest: all passed\n", fails);
    return fails;
}
