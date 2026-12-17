// UnitOutline: reaction-colored silhouette outline on the target and mouseover unit.
// WoW 1.12.1 (build 5875), Direct3D 9.
//
// Selected units' M2 batches are re-issued flat-colored into an offscreen mask. When the world has
// finished rendering (before the UI), the mask is dilated into a ring and blended over the frame.

#include <windows.h>
#include <d3d9.h>

#include <intrin.h>
#include <cstdint>
#include <cmath>
#include <cstdio>

#include "MinHook.h"

namespace
{
    // ---- 1.12.1.5875 addresses
    constexpr uintptr_t kRenderWorld = 0x482D70;  // world frame render, thiscall
    constexpr uintptr_t kReleaseD3d  = 0x599900;  // runs before a device Reset, thiscall(this, int)
    constexpr uintptr_t kGxDevice    = 0xC0ED38;  // *kGxDevice is the CGxDevice, D3D device at +0x38A8
    constexpr uintptr_t kBatch[6]    = { 0x70CB30, 0x70CF70, 0x70D330, 0x70D820, 0x70D8B0, 0x70D960 };
    constexpr int       kDipVtable   = 82;        // IDirect3DDevice9::DrawIndexedPrimitive

    // Game functions, same conventions as UnitXP SP3.
    typedef uint64_t (__fastcall* UnitGuidFn)(const char*);
    typedef uint32_t (__fastcall* GetObjectFn)(uint64_t);
    typedef int      (__thiscall* ReactionFn)(uint32_t self, uint32_t target);
    typedef void*    (__fastcall* GetContextFn)(void);
    typedef double   (__fastcall* ToNumberFn)(void* L, int index);
    typedef int      (__fastcall* LuaCFunction)(void* L);
    struct LuaReg { const char* name; LuaCFunction func; };
    typedef void     (__fastcall* OpenLibFn)(void* L, const char* ns, const LuaReg* reg, int upvalues);

    const UnitGuidFn    GameUnitGuid   = reinterpret_cast<UnitGuidFn>(0x515970);
    const GetObjectFn   GameGetObject  = reinterpret_cast<GetObjectFn>(0x464870);
    const ReactionFn    GameReaction   = reinterpret_cast<ReactionFn>(0x6061E0);
    const GetContextFn  GameContext    = reinterpret_cast<GetContextFn>(0x7040D0);
    const ToNumberFn    GameToNumber   = reinterpret_cast<ToNumberFn>(0x6F3620);
    const OpenLibFn     GameOpenLib    = reinterpret_cast<OpenLibFn>(0x6F4DC0);

    typedef int  (__thiscall* RenderWorldFn)(void*);
    typedef void (__thiscall* ReleaseFn)(uint32_t, int);
    typedef int  (__thiscall* BatchFn)(void*);
    typedef int  (__thiscall* Batch2Fn)(void*, uint32_t, uint32_t);
    typedef HRESULT (STDMETHODCALLTYPE* DipFn)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);

    RenderWorldFn origRenderWorld;
    ReleaseFn     origRelease;
    uintptr_t     origBatch[6];
    DipFn         origDip;

    // ---- settings, pushed from the GUI addon
    struct Config
    {
        bool  enable = false, players = true, npcs = true;
        bool  debug = false;   // log files (UnitOutline.log) are written only while this is on; /uo debug   // off until the addon pushes settings
        bool  src[2][3] = { { true, true, true }, { true, true, true } };   // [target, mouseover][hostile, neutral, friendly]
        float thickness = 2.0f, opacity = 1.0f;
        float hostile[3]  = { 1.0f, 0.1f, 0.1f };
        float neutral[3]  = { 1.0f, 1.0f, 0.0f };
        float friendly[3] = { 0.0f, 0.8f, 0.0f };
    } cfg;

    DWORD g_lastConfig;   // tick of the addon's last push; it repeats them, so no pushes means no addon

    int __fastcall LuaConfig(void* L)
    {
        g_lastConfig = GetTickCount();
        double v[21];
        for (int i = 0; i < 21; ++i) v[i] = GameToNumber(L, i + 1);
        cfg.enable    = v[0] != 0;
        cfg.thickness = static_cast<float>(v[1] < 0.5 ? 0.5 : v[1] > 6.0 ? 6.0 : v[1]);
        cfg.opacity   = static_cast<float>(v[2] < 0.0 ? 0.0 : v[2] > 1.0 ? 1.0 : v[2]);
        for (int i = 0; i < 3; ++i)
        {
            cfg.hostile[i]  = static_cast<float>(v[3 + i]);
            cfg.neutral[i]  = static_cast<float>(v[6 + i]);
            cfg.friendly[i] = static_cast<float>(v[9 + i]);
            cfg.src[0][i]   = v[12 + i] != 0;
            cfg.src[1][i]   = v[15 + i] != 0;
        }
        cfg.players = v[18] != 0;
        cfg.npcs    = v[19] != 0;
        cfg.debug   = v[20] != 0;
        return 0;
    }

    const LuaReg luaReg[] = { { "Config", LuaConfig }, { nullptr, nullptr } };
    void* luaState;

    // UnitOutline.log next to WoW.exe: one line per event (not per frame), capped.
    void Note(const char* fmt, unsigned a = 0, unsigned b = 0, unsigned c = 0)
    {
        static int lines;
        if (!cfg.debug || lines >= 300) return;
        ++lines;
        if (FILE* f = fopen("UnitOutline.log", "a"))
        {
            fprintf(f, "[%lu] ", GetTickCount());
            fprintf(f, fmt, a, b, c);
            fputc('\n', f);
            fclose(f);
        }
    }

    bool  g_dead;        // a fault happened in our own D3D work: outlines pause, then retry (a few times)
    DWORD g_deadTick;
    int   g_faults;

    // ---- selected models
    struct Target { uint32_t model; float rgb[3]; };
    Target g_t[16];
    int    g_n;
    int    g_cur = -1;   // index into g_t while a selected model's batch is being drawn

    bool Valid(uint32_t p) { return p != 0 && (p & 1) == 0; }

    void AddModel(uint32_t m, const float* rgb)
    {
        if (!Valid(m) || g_n >= 16) return;
        Target& t = g_t[g_n++];
        t.model = m;
        t.rgb[0] = rgb[0]; t.rgb[1] = rgb[1]; t.rgb[2] = rgb[2];
    }

    uint32_t UnitObject(const char* token)
    {
        const uint64_t guid = GameUnitGuid(token);
        const uint32_t obj = guid ? GameGetObject(guid) : 0;
        return Valid(obj) ? obj : 0;
    }

    void AddUnit(uint32_t obj, uint32_t player, int source)
    {
        const int type = *reinterpret_cast<int*>(obj + 0x14);
        if (type == 4 ? !cfg.players : type == 3 ? !cfg.npcs : true) return;   // 3 unit, 4 player
        const int reaction = GameReaction(player, obj);            // 0 hated .. 6 revered
        const int group = reaction <= 2 ? 0 : reaction == 3 ? 1 : 2;
        if (!cfg.src[source][group]) return;
        const float* rgb = group == 0 ? cfg.hostile : group == 1 ? cfg.neutral : cfg.friendly;
        AddModel(*reinterpret_cast<uint32_t*>(obj + 0xD8), rgb);
    }

    void Select()
    {
        g_n = 0;
        static int why;
        const int now = !cfg.enable ? 1 : g_dead ? 2 : (!g_lastConfig || GetTickCount() - g_lastConfig > 30000) ? 3 : 0;
        if (now != why) { Note("select state %u -> %u (1 disabled, 2 fault pause, 3 no addon push)", why, now); why = now; }
        if (!g_dead && g_faults && GetTickCount() - g_deadTick > 60000) g_faults = 0;   // stable for a minute: forgive
        if (g_dead && g_faults < 5 && GetTickCount() - g_deadTick > 3000) g_dead = false;   // resources were dropped on the fault; Ensure rebuilds them
        if (!cfg.enable || g_dead || !g_lastConfig || GetTickCount() - g_lastConfig > 30000) return;
        const uint32_t player = UnitObject("player");
        if (!player) return;
        const uint32_t target = UnitObject("target");
        const uint32_t over   = UnitObject("mouseover");
        if (target && target != player) AddUnit(target, player, 0);
        if (over && over != player && over != target) AddUnit(over, player, 1);
    }

    int Find(uint32_t model)
    {
        for (int i = 0; i < g_n; ++i)
            if (g_t[i].model == model) return i;
        return -1;
    }

    // ---- the device, reached around other mods' hooks
    // ComfyAtmosphere (and similar mods) patch the shared device vtable and read the client's own calls as
    // frame structure: a SetRenderTarget away from the world target means "the world has ended", and every
    // draw is recorded. Our mask work is not the client's, so it calls the functions that were in the vtable
    // before anyone patched it, read from the d3d9 module's file. Without that, the first Stamp ended
    // Comfy's world mid-frame, and Comfy's own shadow/depth draws were stamped into our mask.
    void* g_real[128];
    bool  g_realOk;
    void* g_realDip;    // what Stamp draws with; never a function we hooked (that would recurse)

    void ResolveReal(void** live)
    {
        for (int i = 0; i < 128; ++i) g_real[i] = live[i];
        HMODULE mod = nullptr;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCSTR>(live), &mod) || !mod)
            return;
        char path[MAX_PATH];
        if (!GetModuleFileNameA(mod, path, MAX_PATH)) return;
        HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        const DWORD size = GetFileSize(f, nullptr);
        BYTE* buf = size && size < (64u << 20) ? static_cast<BYTE*>(VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) : nullptr;
        DWORD got = 0;
        if (buf && ReadFile(f, buf, size, &got, nullptr) && got == size)
        {
            auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(buf);
            auto* nt  = reinterpret_cast<IMAGE_NT_HEADERS32*>(buf + dos->e_lfanew);
            const uint32_t base = reinterpret_cast<uint32_t>(mod);
            const uint32_t rva  = reinterpret_cast<uint32_t>(live) - base;
            const uint32_t delta = base - nt->OptionalHeader.ImageBase;
            const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
            for (int k = 0; k < nt->FileHeader.NumberOfSections; ++k, ++sec)
            {
                if (rva < sec->VirtualAddress || rva + 128 * 4 > sec->VirtualAddress + sec->SizeOfRawData) continue;
                const uint32_t* p = reinterpret_cast<uint32_t*>(buf + sec->PointerToRawData + (rva - sec->VirtualAddress));
                void* tmp[128];
                bool ok = true;
                for (int i = 0; i < 128 && ok; ++i)
                {
                    const uint32_t v = p[i] + delta;
                    tmp[i] = reinterpret_cast<void*>(v);
                    ok = v >= base && v < base + nt->OptionalHeader.SizeOfImage;   // relocated pointer into the module
                }
                if (ok) { for (int i = 0; i < 128; ++i) g_real[i] = tmp[i]; g_realOk = true; }
                break;
            }
        }
        if (buf) VirtualFree(buf, 0, MEM_RELEASE);
        CloseHandle(f);
    }

    // Same method names as IDirect3DDevice9, forwarded to g_real.
    struct Dev
    {
        IDirect3DDevice9* p;
        template <class F> F fn(int i) const { return reinterpret_cast<F>(g_real[i]); }
        HRESULT GetRenderTarget(DWORD i, IDirect3DSurface9** s) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, DWORD, IDirect3DSurface9**)>(38)(p, i, s); }
        HRESULT SetRenderTarget(DWORD i, IDirect3DSurface9* s) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, DWORD, IDirect3DSurface9*)>(37)(p, i, s); }
        HRESULT GetDepthStencilSurface(IDirect3DSurface9** s) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, IDirect3DSurface9**)>(40)(p, s); }
        HRESULT SetDepthStencilSurface(IDirect3DSurface9* s) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, IDirect3DSurface9*)>(39)(p, s); }
        HRESULT GetViewport(D3DVIEWPORT9* v) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, D3DVIEWPORT9*)>(48)(p, v); }
        HRESULT SetViewport(const D3DVIEWPORT9* v) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, const D3DVIEWPORT9*)>(47)(p, v); }
        HRESULT Clear(DWORD n, const D3DRECT* r, DWORD fl, D3DCOLOR c, float z, DWORD st) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD)>(43)(p, n, r, fl, c, z, st); }
        HRESULT SetRenderState(D3DRENDERSTATETYPE t, DWORD v) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, D3DRENDERSTATETYPE, DWORD)>(57)(p, t, v); }
        HRESULT GetRenderState(D3DRENDERSTATETYPE t, DWORD* v) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, D3DRENDERSTATETYPE, DWORD*)>(58)(p, t, v); }
        HRESULT SetTexture(DWORD s, IDirect3DBaseTexture9* t) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, DWORD, IDirect3DBaseTexture9*)>(65)(p, s, t); }
        HRESULT SetTextureStageState(DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD v) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, DWORD, D3DTEXTURESTAGESTATETYPE, DWORD)>(67)(p, s, t, v); }
        HRESULT SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, DWORD, D3DSAMPLERSTATETYPE, DWORD)>(69)(p, s, t, v); }
        HRESULT DrawPrimitiveUP(D3DPRIMITIVETYPE t, UINT n, const void* d, UINT st) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, D3DPRIMITIVETYPE, UINT, const void*, UINT)>(83)(p, t, n, d, st); }
        HRESULT SetFVF(DWORD f) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, DWORD)>(89)(p, f); }
        HRESULT SetVertexShader(IDirect3DVertexShader9* s) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, IDirect3DVertexShader9*)>(92)(p, s); }
        HRESULT SetPixelShader(IDirect3DPixelShader9* s) const { return fn<HRESULT (STDMETHODCALLTYPE*)(void*, IDirect3DPixelShader9*)>(107)(p, s); }
        HRESULT DrawIndexedPrimitive(D3DPRIMITIVETYPE t, INT bv, UINT mi, UINT nv, UINT si, UINT pc) const { return reinterpret_cast<DipFn>(g_realDip)(p, t, bv, mi, nv, si, pc); }
    };

    // ---- D3D resources
    IDirect3DTexture9*    maskTex;
    IDirect3DTexture9*    ringTex;
    IDirect3DSurface9*    maskSurf;
    IDirect3DSurface9*    ringSurf;
    IDirect3DStateBlock9* stateBlock;
    UINT g_w, g_h;
    bool g_stamped;       // mask holds this frame's silhouettes
#ifdef OUTLINE_DEBUG
    // per-second counters, written to UnitOutline.log next to WoW.exe
    struct Stats { unsigned frames, selected, batches, matched, draws, stamped, mt[6], dt[6], prim[6]; } st;
    int g_type;
    DWORD statTick;

    void Log(const char* text)
    {
        if (cfg.debug)
        if (FILE* f = fopen("UnitOutline.log", "a")) { fputs(text, f); fclose(f); }
    }

    void FlushStats()
    {
        const DWORD now = GetTickCount();
        if (now - statTick < 1000) return;
        statTick = now;
        char line[256];
        uint32_t tm = 0;
        if (g_n) tm = g_t[0].model;
        sprintf(line, "frames=%u selected=%u matched=%u draws=%u model=%08X n=%d | type:matched/draws/prims 0:%u/%u/%u 1:%u/%u/%u 2:%u/%u/%u 3:%u/%u/%u 4:%u/%u/%u 5:%u/%u/%u\n",
                st.frames, st.selected, st.matched, st.draws, tm, g_n,
                st.mt[0], st.dt[0], st.prim[0], st.mt[1], st.dt[1], st.prim[1], st.mt[2], st.dt[2], st.prim[2],
                st.mt[3], st.dt[3], st.prim[3], st.mt[4], st.dt[4], st.prim[4], st.mt[5], st.dt[5], st.prim[5]);
        Log(line);
        st = Stats{};
    }
#endif

    template <class T> void Release(T*& p) { if (p) { p->Release(); p = nullptr; } }

    void ReleaseResources()
    {
        Release(maskSurf); Release(ringSurf); Release(maskTex); Release(ringTex); Release(stateBlock);
        g_stamped = false;
    }

    IDirect3DDevice9* Device()
    {
        const uint32_t gx = *reinterpret_cast<uint32_t*>(kGxDevice);
        return Valid(gx) ? *reinterpret_cast<IDirect3DDevice9**>(gx + 0x38A8) : nullptr;
    }

    HRESULT CreateTexture_(IDirect3DDevice9* d)
    {
        HRESULT h = d->CreateTexture(g_w, g_h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &maskTex, nullptr);
        if (SUCCEEDED(h)) h = maskTex->GetSurfaceLevel(0, &maskSurf);
        if (SUCCEEDED(h)) h = d->CreateTexture(g_w, g_h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &ringTex, nullptr);
        if (SUCCEEDED(h)) h = ringTex->GetSurfaceLevel(0, &ringSurf);
        if (SUCCEEDED(h)) h = d->CreateStateBlock(D3DSBT_ALL, &stateBlock);
        return h;
    }

    bool Ensure(IDirect3DDevice9* d)
    {
        if (maskSurf) return true;
        static DWORD failedAt;
        if (failedAt && GetTickCount() - failedAt < 2000) return false;   // a failing allocation is not retried every draw
        IDirect3DSurface9* bb = nullptr;
        if (FAILED(d->GetRenderTarget(0, &bb))) return false;
        D3DSURFACE_DESC desc;
        bb->GetDesc(&desc);
        bb->Release();
        g_w = desc.Width; g_h = desc.Height;
        const HRESULT h = CreateTexture_(d);
        if (SUCCEEDED(h)) { failedAt = 0; return true; }
        Note("resource creation failed hr=%08X (%ux%u)", static_cast<unsigned>(h), g_w, g_h);
        ReleaseResources();
        failedAt = GetTickCount();
        return false;
    }

    struct Saved { IDirect3DSurface9* rt; IDirect3DSurface9* ds; D3DVIEWPORT9 vp; };
    Saved g_saved;
    bool  g_open;   // mask work has redirected the render target and not yet put it back

    void Begin(const Dev& d, Saved& s, IDirect3DSurface9* into)
    {
        d.GetRenderTarget(0, &s.rt);
        d.GetDepthStencilSurface(&s.ds);
        d.GetViewport(&s.vp);
        g_open = true;
        stateBlock->Capture();
        d.SetRenderTarget(0, into);
        d.SetDepthStencilSurface(nullptr);
    }

    void End(const Dev& d, Saved& s)
    {
        stateBlock->Apply();
        d.SetRenderTarget(0, s.rt);
        d.SetDepthStencilSurface(s.ds);
        d.SetViewport(&s.vp);
        Release(s.rt);
        Release(s.ds);
        g_open = false;
    }

    // Re-issues the draw that just happened as a flat color into the mask.
    void Stamp(const Dev& d, D3DPRIMITIVETYPE t, INT bv, UINT mi, UINT nv, UINT si, UINT pc)
    {
        if (!Ensure(d.p)) return;
#ifdef OUTLINE_DEBUG
        ++st.stamped;
#endif
        DWORD blend;
        d.GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);

        Saved& s = g_saved;
        Begin(d, s, maskSurf);
        if (!g_stamped)
        {
            d.Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
            g_stamped = true;
        }
        const float* c = g_t[g_cur].rgb;
        d.SetPixelShader(nullptr);
        d.SetRenderState(D3DRS_ZENABLE, FALSE);
        d.SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        d.SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        d.SetRenderState(D3DRS_ALPHATESTENABLE, blend);           // translucent layer: keep only its mostly-opaque texels
        if (blend)
        {
            d.SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
            d.SetRenderState(D3DRS_ALPHAREF, 0x80);
        }
        d.SetRenderState(D3DRS_FOGENABLE, FALSE);
        d.SetRenderState(D3DRS_STENCILENABLE, FALSE);
        d.SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        d.SetRenderState(D3DRS_TEXTUREFACTOR, D3DCOLOR_ARGB(255, int(c[0] * 255.0f + 0.5f), int(c[1] * 255.0f + 0.5f), int(c[2] * 255.0f + 0.5f)));
        d.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        d.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TFACTOR);
        d.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        d.SetTextureStageState(0, D3DTSS_ALPHAARG1, blend ? D3DTA_TEXTURE : D3DTA_TFACTOR);
        d.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        d.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        d.DrawIndexedPrimitive(t, bv, mi, nv, si, pc);
        End(d, s);
    }

    struct Vtx { float x, y, z, rhw, u, v; };

    void Quad(const Dev& d, float du, float dv)
    {
        const float r = static_cast<float>(g_w) - 0.5f, b = static_cast<float>(g_h) - 0.5f;
        const Vtx q[4] = {
            { -0.5f, -0.5f, 0.0f, 1.0f, du,        dv        },
            { r,     -0.5f, 0.0f, 1.0f, 1.0f + du, dv        },
            { -0.5f, b,     0.0f, 1.0f, du,        1.0f + dv },
            { r,     b,     0.0f, 1.0f, 1.0f + du, 1.0f + dv },
        };
        d.DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(Vtx));
    }

    // Mask -> ring (mask dilated, then its own interior carved out) -> blended over the frame.
    void Composite(const Dev& d)
    {
        g_stamped = false;
        Saved& s = g_saved;
        Begin(d, s, ringSurf);

        d.SetVertexShader(nullptr);
        d.SetPixelShader(nullptr);
        d.SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        d.SetRenderState(D3DRS_ZENABLE, FALSE);
        d.SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        d.SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        d.SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        d.SetRenderState(D3DRS_FOGENABLE, FALSE);
        d.SetRenderState(D3DRS_STENCILENABLE, FALSE);
        d.SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        d.SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        d.SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        d.SetTexture(0, maskTex);
        d.SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        d.SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        d.SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        d.SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        d.SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        d.SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        d.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        d.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        d.SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        d.SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);

        d.Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
        d.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
        d.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        static const float dir[8][2] = { {1,0}, {-1,0}, {0,1}, {0,-1}, {0.7071f,0.7071f}, {-0.7071f,0.7071f}, {0.7071f,-0.7071f}, {-0.7071f,-0.7071f} };
        for (int ring = 0; ring < 2; ++ring)
        {
            const float r = ring ? cfg.thickness * 0.5f : cfg.thickness;
            for (int i = 0; i < 8; ++i)
                Quad(d, dir[i][0] * r / g_w, dir[i][1] * r / g_h);
        }
        d.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
        d.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        Quad(d, 0.0f, 0.0f);

        d.SetRenderTarget(0, s.rt);
        d.SetDepthStencilSurface(s.ds);
        d.SetViewport(&s.vp);
        d.SetTexture(0, ringTex);
        d.SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        d.SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        d.SetRenderState(D3DRS_TEXTUREFACTOR, D3DCOLOR_ARGB(int(cfg.opacity * 255.0f + 0.5f), 255, 255, 255));
        d.SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
        d.SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        d.SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_TFACTOR);
        Quad(d, 0.0f, 0.0f);

        stateBlock->Apply();
        Release(s.rt);
        Release(s.ds);
        g_open = false;
    }

    // ---- hooks
    // A fault inside our own D3D work (a resource another mod released under us, say) must not take the
    // client with it: outlines go off for the session instead. No C++ objects in these, so __try is allowed.
    void Restore(IDirect3DDevice9* d)
    {
        __try
        {
            const Dev dv{ d };
            if (g_open)
            {
                if (g_saved.rt) dv.SetRenderTarget(0, g_saved.rt);
                dv.SetDepthStencilSurface(g_saved.ds);
                dv.SetViewport(&g_saved.vp);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        g_open = false;
    }

    void DropResources()
    {
        __try { ReleaseResources(); }
        __except (EXCEPTION_EXECUTE_HANDLER) { maskSurf = ringSurf = nullptr; maskTex = ringTex = nullptr; stateBlock = nullptr; }
    }

    // Put the client's render target back first (a fault mid-Stamp would otherwise leave the world drawing
    // into our mask), drop our resources, and pause; Select resumes after a cooldown.
    unsigned g_exCode, g_exAddr;
    int Filter(EXCEPTION_POINTERS* e)
    {
        g_exCode = e->ExceptionRecord->ExceptionCode;
        g_exAddr = reinterpret_cast<unsigned>(e->ExceptionRecord->ExceptionAddress);
        return EXCEPTION_EXECUTE_HANDLER;
    }

    void OnFault(IDirect3DDevice9* d)
    {
        Note("fault code=%08X addr=%08X n=%u", g_exCode, g_exAddr, g_n);
        Restore(d);
        DropResources();
        g_dead = true;
        g_deadTick = GetTickCount();
        ++g_faults;
        g_stamped = false;
    }

    void SafeStamp(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT bv, UINT mi, UINT nv, UINT si, UINT pc)
    {
        __try { Stamp(Dev{ d }, t, bv, mi, nv, si, pc); }
        __except (Filter(GetExceptionInformation())) { OnFault(d); }
    }

    void SafeComposite(IDirect3DDevice9* d)
    {
        __try { Composite(Dev{ d }); }
        __except (Filter(GetExceptionInformation())) { OnFault(d); }
    }

    // True when the call came from WoW.exe itself. Other mods (ComfyAtmosphere) issue extra draws of their own
    // around the client's (held water chunks, grass, stealth passes, shadow replays); depending on which DLL
    // patched the draw function first those reach this hook too, and with a selected unit's batch active they
    // were stamped into the mask as terrain-shaped blobs. Only the client's own draw is the unit's.
    bool g_gateCaller;   // set when another module already owns the draw slot, i.e. we are the outermost hook

    bool FromClient(void* ret)
    {
        static uintptr_t lo, hi;
        if (!lo)
        {
            const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
            hi = base + nt->OptionalHeader.SizeOfImage;
            lo = base;
        }
        const uintptr_t r = reinterpret_cast<uintptr_t>(ret);
        return r >= lo && r < hi;
    }

    HRESULT STDMETHODCALLTYPE DipDetour(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT bv, UINT mi, UINT nv, UINT si, UINT pc)
    {
        // Draws another mod issues from inside the client's draw (shadow/depth passes) come back through the
        // same slot; they are not the selected unit's.
        const bool client = !g_gateCaller || FromClient(_ReturnAddress());
        static bool inside;
        if (inside || !client) return origDip(d, t, bv, mi, nv, si, pc);
        inside = true;
        const HRESULT hr = origDip(d, t, bv, mi, nv, si, pc);
        inside = false;
        if (g_cur >= 0 && !g_dead && g_realDip)
        {
#ifdef OUTLINE_DEBUG
            ++st.draws;
            if (g_type >= 0 && g_type < 6) { ++st.dt[g_type]; st.prim[g_type] += pc; }
#endif
            SafeStamp(d, t, bv, mi, nv, si, pc);
        }
        return hr;
    }

    // The scene keeps the batch being drawn at +0x3300 and its model at +0x3310.
    inline void EnterBatch(void* scene)
    {
        if (!g_n) return;
        const uintptr_t sc = reinterpret_cast<uintptr_t>(scene);
        const int type = **reinterpret_cast<int**>(sc + 0x3300);   // 0/1 model geometry, 5 the model's floating text
        if (type <= 1) g_cur = Find(*reinterpret_cast<uint32_t*>(sc + 0x3310));
#ifdef OUTLINE_DEBUG
        ++st.batches;
        g_type = type;
        if (g_cur >= 0) { ++st.matched; ++st.mt[type]; }
#endif
    }

    template <int I> int __fastcall BatchDetour(void* scene, void*)
    {
        EnterBatch(scene);
        const int r = reinterpret_cast<BatchFn>(origBatch[I])(scene);
        g_cur = -1;
        return r;
    }

    int __fastcall BatchDetour2(void* scene, void*, uint32_t a, uint32_t b)
    {
        EnterBatch(scene);
        const int r = reinterpret_cast<Batch2Fn>(origBatch[2])(scene, a, b);
        g_cur = -1;
        return r;
    }

    bool dipHooked;

    void HookDevice(IDirect3DDevice9* d)
    {
        void** vtbl = *reinterpret_cast<void***>(d);
        ResolveReal(vtbl);
        const bool sameDip = g_real[kDipVtable] == vtbl[kDipVtable];   // nobody patched before us: the pristine function is the one we hook
        {
            HMODULE vt = nullptr, fn = nullptr;
            const DWORD fl = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
            GetModuleHandleExA(fl, reinterpret_cast<LPCSTR>(vtbl), &vt);
            GetModuleHandleExA(fl, reinterpret_cast<LPCSTR>(vtbl[kDipVtable]), &fn);
            g_gateCaller = vt && fn && vt != fn;
        }
        if (MH_CreateHook(vtbl[kDipVtable], reinterpret_cast<void*>(&DipDetour), reinterpret_cast<void**>(&origDip)) == MH_OK)
            MH_EnableHook(vtbl[kDipVtable]);
        g_realDip = sameDip ? reinterpret_cast<void*>(origDip) : g_real[kDipVtable];   // the trampoline skips our own hook
        dipHooked = true;
    }

    bool Hook(uintptr_t target, void* detour, void* original)
    {
        void* t = reinterpret_cast<void*>(target);
        return MH_CreateHook(t, detour, reinterpret_cast<void**>(original)) == MH_OK && MH_EnableHook(t) == MH_OK;
    }

    // Hooked on the first world frame, not in DllMain, so DLLs that patch these functions
    // (wow_turbo replaces kBatch[0]) have already done so and we wrap theirs.
    bool HookBatches()
    {
        void* const detour[6] = {
            reinterpret_cast<void*>(&BatchDetour<0>), reinterpret_cast<void*>(&BatchDetour<1>), reinterpret_cast<void*>(&BatchDetour2),
            reinterpret_cast<void*>(&BatchDetour<3>), reinterpret_cast<void*>(&BatchDetour<4>), reinterpret_cast<void*>(&BatchDetour<5>),
        };
        for (int i = 0; i < 6; ++i)
            if (!Hook(kBatch[i], detour[i], &origBatch[i])) return false;
        return true;
    }

    bool batchesTried;

    int __fastcall RenderWorldDetour(void* self, void*)
    {
        if (!batchesTried) { batchesTried = true; if (!HookBatches()) OutputDebugStringA("UnitOutline: batch hooks failed, outlines stay off\n"); }
        void* L = GameContext();
        static unsigned tick;
        if (Valid(reinterpret_cast<uint32_t>(L)) && (L != luaState || (++tick & 63) == 0))
        {
            luaState = L;
            GameOpenLib(L, "UnitOutline", luaReg, 0);              // a UI reload wipes globals, possibly at the same state address
        }
        IDirect3DDevice9* d = Device();
        if (d && !dipHooked) HookDevice(d);

        Select();
#ifdef OUTLINE_DEBUG
        ++st.frames;
        if (g_n) ++st.selected;
        FlushStats();
#endif
        const int r = origRenderWorld(self);
        if (g_stamped && d && !g_dead && g_realDip) SafeComposite(d);
        g_n = 0;
        return r;
    }

    void __fastcall ReleaseDetour(uint32_t self, void*, int flag)
    {
        ReleaseResources();
        origRelease(self, flag);
    }
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID)
{
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    if (MH_Initialize() != MH_OK) return FALSE;

    const bool ok = Hook(kRenderWorld, reinterpret_cast<void*>(&RenderWorldDetour), &origRenderWorld)
                 && Hook(kReleaseD3d, reinterpret_cast<void*>(&ReleaseDetour), &origRelease);
    return ok ? TRUE : FALSE;
}
