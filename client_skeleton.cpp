// MOS Client - Minecraft Bedrock DLL client skeleton (MinHook + Dear ImGui, D3D11 想定)
// 出力DLL名の推奨: MOSClient.dll
static constexpr const char* CLIENT_NAME = "MOS Client";
// ビルド: x64 / C++17 / MSVC。依存: MinHook, imgui(imgui_impl_dx11, imgui_impl_win32)
// 注意: SIG_* はバージョン(26.65)ごとにIDA/Ghidra等で自分で探す必要あり。
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <chrono>
#include <string>
#include <vector>
#include <mutex>
#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

// ===== 状態 =====
static bool g_toggleSprint = false;
static bool g_tabHeld = false;
static std::mutex g_playersMtx;
static std::vector<std::string> g_players;   // サーバー内プレイヤー名

// ===== 1) キー入力フック: 右Ctrlでトグルダッシュ / Tabでタブリスト =====
// キーイベント関数 void KeyHandler(uint32_t key, bool isDown) をシグネチャで特定してフック
using KeyFn = void(__fastcall*)(uint32_t, bool);
static KeyFn oKey = nullptr;
static void __fastcall hKey(uint32_t key, bool down) {
    if (key == VK_RCONTROL && down) g_toggleSprint = !g_toggleSprint;
    if (key == VK_TAB) g_tabHeld = down;
    oKey(key, down);
}

// ===== 2) ダッシュ: MoveInputの更新後に sprint フラグを立てる =====
using MoveFn = void(__fastcall*)(void* input, void* player);
static MoveFn oMove = nullptr;
static constexpr size_t OFF_SPRINT_FLAG = 0x0; // TODO: MoveInputの sprint フィールドoffset
static void __fastcall hMove(void* input, void* player) {
    oMove(input, player);
    if (g_toggleSprint) *((bool*)input + OFF_SPRINT_FLAG) = true;
}

// ===== 3) フルブライト: 「値を書き込む」のではなく gamma の getter を常に上書き =====
// メニュー/インベントリを開くと設定が再読込されて書き込み型は消える。
// getter自体をフックして常に大きな値を返せば画面遷移で消えない。
using GammaFn = float(__fastcall*)(void* options);
static GammaFn oGamma = nullptr;
static float __fastcall hGamma(void* options) { return 15.0f; }

// ===== 4) 描画: FPS(右下・白・小) と タブリスト =====
static ID3D11Device* g_dev = nullptr;
static ID3D11DeviceContext* g_ctx = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static bool g_init = false;
static HWND g_hwnd = nullptr;

using PresentFn = HRESULT(__stdcall*)(IDXGISwapChain*, UINT, UINT);
static PresentFn oPresent = nullptr;

static float CalcFps() {
    static auto last = std::chrono::steady_clock::now();
    static int frames = 0; static float fps = 0.f;
    frames++;
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - last).count();
    if (dt >= 0.5f) { fps = frames / dt; frames = 0; last = now; }
    return fps;
}

static HRESULT __stdcall hPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_init) {
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&g_dev))) {
            g_dev->GetImmediateContext(&g_ctx);
            DXGI_SWAP_CHAIN_DESC d; sc->GetDesc(&d); g_hwnd = d.OutputWindow;
            ID3D11Texture2D* bb = nullptr;
            sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
            g_dev->CreateRenderTargetView(bb, nullptr, &g_rtv); bb->Release();
            ImGui::CreateContext();
            ImGui_ImplWin32_Init(g_hwnd);
            ImGui_ImplDX11_Init(g_dev, g_ctx);
            g_init = true;
        }
    }
    if (g_init) {
        ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame(); ImGui::NewFrame();
        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        ImVec2 ds = ImGui::GetIO().DisplaySize;

        // FPS: 右下に小さく白
        char buf[32]; snprintf(buf, sizeof(buf), "%d FPS", (int)CalcFps());
        float fs = 13.0f;
        ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, buf);
        dl->AddText(ImGui::GetFont(), fs, ImVec2(ds.x - ts.x - 8, ds.y - ts.y - 6),
                    IM_COL32(255, 255, 255, 255), buf);

        // タブリスト: Tab押してる間だけ
        if (g_tabHeld) {
            std::lock_guard<std::mutex> lk(g_playersMtx);
            float w = 220, lh = 18, h = 30 + lh * g_players.size();
            ImVec2 p0(ds.x / 2 - w / 2, 40), p1(p0.x + w, p0.y + h);
            dl->AddRectFilled(p0, p1, IM_COL32(0, 0, 0, 150), 4.f);
            std::string head = "Players: " + std::to_string(g_players.size());
            dl->AddText(ImVec2(p0.x + 8, p0.y + 6), IM_COL32(255, 255, 255, 255), head.c_str());
            float y = p0.y + 28;
            for (auto& n : g_players) {
                dl->AddText(ImVec2(p0.x + 8, y), IM_COL32(255, 255, 255, 255), n.c_str());
                y += lh;
            }
        }
        ImGui::EndFrame(); ImGui::Render();
        g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }
    return oPresent(sc, sync, flags);
}

// ===== プレイヤー一覧の更新 =====
// PlayerListPacket のハンドラ or Level->getPlayerMap をフックして g_players を更新する。
// TODO: Add/Remove エントリのhook (SIG_PLAYERLIST)

// ===== シグネチャ (TODO: 26.65で探して埋める) =====
static const char* SIG_KEY    = "";  // キー入力関数
static const char* SIG_MOVE   = "";  // MoveInputHandler更新
static const char* SIG_GAMMA  = "";  // Options::getGamma
uintptr_t SigScan(const char* sig); // 自前のパターンスキャン実装を用意

static DWORD WINAPI Init(LPVOID) {
    MH_Initialize();
    // Present のvtableアドレスはダミーswapchainを作って取得
    // void** vt = GetSwapChainVTable(); MH_CreateHook(vt[8], hPresent, (void**)&oPresent);
    // MH_CreateHook((void*)SigScan(SIG_KEY),   hKey,   (void**)&oKey);
    // MH_CreateHook((void*)SigScan(SIG_MOVE),  hMove,  (void**)&oMove);
    // MH_CreateHook((void*)SigScan(SIG_GAMMA), hGamma, (void**)&oGamma);
    MH_EnableHook(MH_ALL_HOOKS);
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(h); CreateThread(nullptr, 0, Init, nullptr, 0, nullptr); }
    return TRUE;
}
