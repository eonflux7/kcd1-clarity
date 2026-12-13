#include "renderer/subrect_fixes.h"

#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstring>
#include <mutex>
#include <vector>

#include "core/log.h"
#include "renderer/dxbc_patch.h"
#include "renderer/caustics_fix.h"
#include "game/renderer.h"
#include "renderer/taa_dlss.h"

namespace kc::subrect_fixes {
using Microsoft::WRL::ComPtr;
namespace {
std::mutex g_mutex;
std::vector<ComPtr<ID3D11PixelShader>> g_replacements;  // guarded by g_mutex, never released
ComPtr<ID3D11Device> g_device;
ComPtr<ID3D11Buffer> g_params;
// Process-lifetime GPU cache: do not call D3D Release from DLL detach under the loader lock.
CausticsDepthPatch* g_caustics = nullptr;

bool hash_is(const void* code, SIZE_T size, const char* hash) {
    const auto* p = static_cast<const unsigned char*>(code);
    if (!p || size < 32 || std::memcmp(p, "DXBC", 4))
        return false;
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; ++i)
        if (hex[p[4 + i] >> 4] != hash[i * 2] || hex[p[4 + i] & 15] != hash[i * 2 + 1])
            return false;
    return true;
}
// Match the reflection producer by used reflection bindings, independent of material permutations.
bool water_reflection(const void* code, SIZE_T size) {
    const auto* bytes = static_cast<const char*>(code);
    constexpr char name[] = "ReflSamplerPrev";
    bool candidate = false;
    for (SIZE_T i = 0; i + sizeof(name) <= size; ++i)
        if (!std::memcmp(bytes+i, name, sizeof(name))) { candidate = true; break; }
    if (!candidate) return false;
    ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(r.GetAddressOf())))) return false;
    D3D11_SHADER_DESC desc{}; r->GetDesc(&desc);
    // CryEngine retains identical names for the sampler and texture entries.
    for (const char* texture : {"ReflSamplerPrev", "sceneDepthSamplerScaled"}) {
        bool found = false;
        for (UINT i = 0; i < desc.BoundResources; ++i) {
            D3D11_SHADER_INPUT_BIND_DESC d{};
            if (SUCCEEDED(r->GetResourceBindingDesc(i, &d)) && d.Type == D3D_SIT_TEXTURE &&
                d.Dimension == D3D_SRV_DIMENSION_TEXTURE2D && !std::strcmp(d.Name, texture)) found = true;
        }
        if (!found) return false;
    }
    for (UINT i = 0; i < desc.ConstantBuffers; ++i) {
        auto* var = r->GetConstantBufferByIndex(i)->GetVariableByName("mViewProjPrev");
        D3D11_SHADER_VARIABLE_DESC d{};
        if (SUCCEEDED(var->GetDesc(&d)) && (d.uFlags & D3D_SVF_USED)) return true;
    }
    return false;
}
// The water surface (WaterPS, any permutation): the ReflSampler texture register and where
// PS_HPosScale lives (constant buffer register, float4 index). False if it is not one.
bool water_surface(const void* code, SIZE_T size, unsigned& refl, unsigned& cb, unsigned& vec) {
    const auto* bytes = static_cast<const char*>(code);
    constexpr char name[] = "ReflSampler";
    bool candidate = false;
    for (SIZE_T i = 0; i + sizeof(name) <= size && !candidate; ++i)
        candidate = !std::memcmp(bytes + i, name, sizeof(name));
    if (!candidate)
        return false;
    ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(r.GetAddressOf()))))
        return false;
    D3D11_SHADER_DESC desc{};
    r->GetDesc(&desc);
    bool found = false;
    for (UINT i = 0; i < desc.BoundResources && !found; ++i) {
        D3D11_SHADER_INPUT_BIND_DESC d{};
        // CryEngine retains identical names for the sampler and texture entries.
        if (SUCCEEDED(r->GetResourceBindingDesc(i, &d)) && d.Type == D3D_SIT_TEXTURE &&
            d.Dimension == D3D_SRV_DIMENSION_TEXTURE2D && !std::strcmp(d.Name, name)) {
            refl = d.BindPoint;
            found = true;
        }
    }
    if (!found)
        return false;
    for (UINT i = 0; i < desc.ConstantBuffers; ++i) {
        auto* buffer = r->GetConstantBufferByIndex(i);
        D3D11_SHADER_VARIABLE_DESC v{};
        D3D11_SHADER_BUFFER_DESC b{};
        D3D11_SHADER_INPUT_BIND_DESC d{};
        if (SUCCEEDED(buffer->GetVariableByName("PS_HPosScale")->GetDesc(&v)) && SUCCEEDED(buffer->GetDesc(&b)) &&
            SUCCEEDED(r->GetResourceBindingDescByName(b.Name, &d)) && d.Type == D3D_SIT_CBUFFER &&
            v.StartOffset % 16 == 0) {
            cb = d.BindPoint;
            vec = v.StartOffset / 16;
            return true;
        }
    }
    return false;
}
// SceneRainPS (PostEffectsGame.cfx, drawn by CSceneRain::Render): the texture registers of its sub-rect inputs read at
// full-screen UVs, rainDistOccSampler (screen-space rain occlusion, RT_SAMPLE0 permutation only) and, in the reworked
// shader of the shaders_mod.pak cache, rainHDRSampler2 ($HDRTargetPrev, day lighting: StretchRect of $HDRTarget with the
// downscaled viewport), and of depthMapSampler. The stock shader (shadercache.pak) has only the occlusion read.
// $HDR_FinalBloom (rainHDRSampler) is full layout already (bloom fix), _tex0 is the 1x1 tone map.
bool scene_rain(const void* code, SIZE_T size, unsigned* slots, size_t& nslots, unsigned& depth) {
    const auto* bytes = static_cast<const char*>(code);
    constexpr char occ[] = "rainDistOccSampler", lighting[] = "rainHDRSampler2";
    auto contains = [&](const char* name, size_t n) {
        for (SIZE_T i = 0; i + n <= size; ++i)
            if (!std::memcmp(bytes + i, name, n))
                return true;
        return false;
    };
    if (!contains(occ, sizeof(occ)) && !contains(lighting, sizeof(lighting)))
        return false;
    ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(r.GetAddressOf()))))
        return false;
    D3D11_SHADER_DESC desc{};
    r->GetDesc(&desc);
    // CryEngine retains identical names for the sampler and texture entries: look for the texture.
    auto texture = [&](const char* texture_name, unsigned& slot) {
        D3D11_SHADER_INPUT_BIND_DESC d{};
        for (UINT i = 0; i < desc.BoundResources; ++i)
            if (SUCCEEDED(r->GetResourceBindingDesc(i, &d)) && d.Type == D3D_SIT_TEXTURE &&
                d.Dimension == D3D_SRV_DIMENSION_TEXTURE2D && !std::strcmp(d.Name, texture_name)) {
                slot = d.BindPoint;
                return true;
            }
        return false;
    };
    nslots = 0;
    for (const char* n : {occ, lighting})
        if (texture(n, slots[nslots]))
            ++nslots;
    return nslots && texture("depthMapSampler", depth);
}
// SceneRainOccAccumulatePS (the screen-space rain occlusion, drawn with DrawFullScreenTriWPOS into $RainSSOcclusion0):
// the sceneZSampler texture register. Its depth read uses the vertex position, see dxbc::patch_rain_occ_depth.
bool rain_occ_accumulate(const void* code, SIZE_T size, unsigned& depth) {
    const auto* bytes = static_cast<const char*>(code);
    constexpr char occ[] = "rainOccSampler";
    bool candidate = false;
    for (SIZE_T i = 0; i + sizeof(occ) <= size && !candidate; ++i)
        candidate = !std::memcmp(bytes + i, occ, sizeof(occ));
    if (!candidate)
        return false;
    ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(r.GetAddressOf()))))
        return false;
    D3D11_SHADER_DESC desc{};
    r->GetDesc(&desc);
    bool found_occ = false, found_depth = false;
    for (UINT i = 0; i < desc.BoundResources; ++i) {
        D3D11_SHADER_INPUT_BIND_DESC d{};
        if (FAILED(r->GetResourceBindingDesc(i, &d)) || d.Type != D3D_SIT_TEXTURE ||
            d.Dimension != D3D_SRV_DIMENSION_TEXTURE2D)
            continue;
        found_occ |= !std::strcmp(d.Name, occ);
        if (!std::strcmp(d.Name, "sceneZSampler")) {
            depth = d.BindPoint;
            found_depth = true;
        }
    }
    return found_occ && found_depth;
}
// Refractive particle shaders (Particles.cfx ParticlePS with %REFRACTION; Particles.cfx is the only shader with
// g_gridCenter, Illum shares the rest of its PER_BATCH layout): the envMapSamplerRefr ($SceneTarget copy) texture
// register.
bool particle_refraction(const void* code, SIZE_T size, unsigned& refr) {
    const auto* bytes = static_cast<const char*>(code);
    auto contains = [&](const char* name, size_t n) {
        for (SIZE_T i = 0; i + n <= size; ++i)
            if (!std::memcmp(bytes + i, name, n))
                return true;
        return false;
    };
    constexpr char grid[] = "g_gridCenter", name[] = "envMapSamplerRefr";
    if (!contains(grid, sizeof(grid)) || !contains(name, sizeof(name)))
        return false;
    ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(r.GetAddressOf()))))
        return false;
    D3D11_SHADER_DESC desc{};
    r->GetDesc(&desc);
    for (UINT i = 0; i < desc.BoundResources; ++i) {
        D3D11_SHADER_INPUT_BIND_DESC d{};
        if (SUCCEEDED(r->GetResourceBindingDesc(i, &d)) && d.Type == D3D_SIT_TEXTURE &&
            d.Dimension == D3D_SRV_DIMENSION_TEXTURE2D && !std::strcmp(d.Name, name)) {
            refr = d.BindPoint;
            return true;
        }
    }
    return false;
}
constexpr char kStencil[] = R"(
Texture2D<uint2> StencilTex : register(t4);
float4 main(float4 p : SV_Position) : SV_Target {
    int stencil = int(StencilTex.Load(int3(int2(p.xy), 0)).y) & 127;
    return float(max(stencil - 64, 1)) / 255.0;
})";
} // namespace

Shader classify_ps(ID3D11Device* device, const void* code, SIZE_T size) {
    Kind kind = Kind::None;
    if (hash_is(code, size, "999180901f1932b132f6eef394ee28f2"))
        kind = Kind::Stencil;
    else if (hash_is(code, size, "5e3a6ad3509e433d1d3c8db283922c29") ||
             hash_is(code, size, "e108b18fdae5607bc3144b28e6d0c1f4"))
        kind = Kind::Contact;
    else if (hash_is(code, size, "605729c33fe3e25d2ab7d10740ac8bab") ||
             hash_is(code, size, "84962ebe5751261dcade7dc5f97345dc"))
        kind = Kind::Bloom;
    else if (hash_is(code, size, "4006e5a4dbb3eca402502c4ae3cdf9e7"))
        kind = Kind::Caustics;
    else if (hash_is(code, size, "7f6e903383ed45db5fe3d976914710a2"))
        kind = Kind::HairOpaqueContact;
    else if (hash_is(code, size, "c19c94272450fac6642d7abfde00d1b3"))
        kind = Kind::HairContact;
    if (kind == Kind::None && water_reflection(code, size))
        kind = Kind::WaterReflection;
    unsigned refl = 0, hpos_cb = 0, hpos_vec = 0;
    if (kind == Kind::None && water_surface(code, size, refl, hpos_cb, hpos_vec))
        kind = Kind::WaterSurface;
    unsigned rain_slots[2] = {}, rain_depth = 0;
    size_t rain_nslots = 0;
    if (kind == Kind::None && scene_rain(code, size, rain_slots, rain_nslots, rain_depth))
        kind = Kind::SceneRain;
    unsigned occ_depth = 0;
    if (kind == Kind::None && rain_occ_accumulate(code, size, occ_depth))
        kind = Kind::RainOccDepth;
    unsigned refr = 0;
    if (kind == Kind::None && particle_refraction(code, size, refr))
        kind = Kind::ParticleRefraction;
    if (kind == Kind::None)
        return {};
    ComPtr<ID3D11PixelShader> replacement;
    HRESULT hr = S_OK;
    if (kind == Kind::Stencil) {
        ComPtr<ID3DBlob> blob, error;
        hr = D3DCompile(kStencil, sizeof(kStencil) - 1, "subrect_stencil", nullptr, nullptr, "main", "ps_5_0",
                        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &error);
        if (SUCCEEDED(hr))
            hr = device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &replacement);
    } else if (kind == Kind::Contact || kind == Kind::HairOpaqueContact || kind == Kind::HairContact) {
        std::vector<uint8_t> patched;
        const bool ok = kind == Kind::Contact ? dxbc::patch_contact_depth_uv(code, size, patched)
                                              : dxbc::patch_forward_depth_origins(code, size, patched);
        hr = ok ? device->CreatePixelShader(patched.data(), patched.size(), nullptr, &replacement) : E_FAIL;
    } else if (kind == Kind::WaterSurface) {
        std::vector<uint8_t> patched;
        if (!dxbc::patch_water_refl_fallback(code, size, refl, hpos_cb, hpos_vec, patched)) {
            static int logged;
            if (logged++ < 4)
                logf("subrect: water surface shader (ReflSampler t%u) not recognised, left as is", refl);
            return {};
        }
        hr = device->CreatePixelShader(patched.data(), patched.size(), nullptr, &replacement);
        static int logged;
        if (SUCCEEDED(hr) && logged++ < 4)
            logf("subrect: water surface shader #%d: masked reflection reads shifted into the sub-rect", logged);
    } else if (kind == Kind::SceneRain) {
        std::vector<uint8_t> patched;
        if (!dxbc::patch_scene_rain_reads(code, size, rain_slots, rain_nslots, rain_depth, patched)) {
            static int logged;
            if (logged++ < 4)
                logf("subrect: scene rain shader (%zu screen reads, depth t%u) not recognised, left as is",
                     rain_nslots, rain_depth);
            return {};
        }
        hr = device->CreatePixelShader(patched.data(), patched.size(), nullptr, &replacement);
        static int logged;
        if (SUCCEEDED(hr) && logged++ < 4)
            logf("subrect: scene rain shader #%d: %zu screen read(s) moved into the sub-rect", logged, rain_nslots);
    } else if (kind == Kind::RainOccDepth) {
        std::vector<uint8_t> patched;
        if (!dxbc::patch_rain_occ_depth(code, size, occ_depth, patched)) {
            static int logged;
            if (logged++ < 4)
                logf("subrect: rain occlusion shader (depth t%u) not recognised, left as is", occ_depth);
            return {};
        }
        hr = device->CreatePixelShader(patched.data(), patched.size(), nullptr, &replacement);
        static int logged;
        if (SUCCEEDED(hr) && logged++ < 4)
            logf("subrect: rain occlusion shader #%d: depth read moved into the sub-rect", logged);
    } else if (kind == Kind::ParticleRefraction) {
        std::vector<uint8_t> patched;
        if (!dxbc::patch_particle_refraction(code, size, refr, patched)) {
            static int logged;
            if (logged++ < 4)
                logf("subrect: refractive particle shader (t%u) not recognised, left as is", refr);
            return {};
        }
        hr = device->CreatePixelShader(patched.data(), patched.size(), nullptr, &replacement);
        static int logged;
        if (SUCCEEDED(hr) && logged++ < 4)
            logf("subrect: refractive particle shader #%d: scene reads clamped to the sub-rect", logged);
    }
    if (FAILED(hr)) {
        logf("subrect: shader correction setup failed 0x%08lx", hr);
        return {};
    }
    Shader shader{kind, replacement.Get(), kind == Kind::ParticleRefraction ? refr : 0};
    if (replacement) {
        std::lock_guard lock(g_mutex);
        g_replacements.push_back(std::move(replacement));
    }
    return shader;
}

bool is_bloom_vs(const void* code, SIZE_T size) {
    return hash_is(code, size, "6e7f9495da6310c380b5dfb8a01f1f8b");
}

DrawState before_draw(ID3D11DeviceContext* ctx, Shader shader, ID3D11PixelShader* original) {
    DrawState old;
    const auto& settings = taa_dlss::settings();
    if (!original || settings.mode != taa_dlss::Mode::Dlss ||
        settings.render_scale >= .999f)
        return old;
    if (shader.kind == Kind::Caustics) {
        if (!g_caustics)
            g_caustics = new CausticsDepthPatch;
        old.params = g_caustics->before_draw(ctx);
        old.caustics = old.params != nullptr;
        return old;
    }
    if (!shader.replacement)
        return old;
    // cb13[0] for the patched shaders that read it.
    auto bind_params = [&](const float (&params)[4]) {
        ComPtr<ID3D11Device> device;
        ctx->GetDevice(&device);
        if (g_device.Get() != device.Get()) {
            g_params.Reset();
            g_device = device;
        }
        if (!g_params) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 16;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            if (FAILED(device->CreateBuffer(&bd, nullptr, &g_params)))
                return false;
        }
        ctx->UpdateSubresource(g_params.Get(), 0, nullptr, params, 0, 0);
        ctx->PSGetConstantBuffers(13, 1, &old.params);
        ctx->PSSetConstantBuffers(13, 1, g_params.GetAddressOf());
        old.contact = true;
        return true;
    };
    if (shader.kind == Kind::RainOccDepth) {
        // The WPOS vertex position spans the viewport (the sub-rect); the depth holds the frame at that scale.
        const game::Vec2 s = game::current_viewport_scale();
        if (!(s.x < 0.999f || s.y < 0.999f) || s.x <= 0 || s.y <= 0 || !bind_params({s.x, s.y, 0, 0}))
            return old;
    }
    if (shader.kind == Kind::ParticleRefraction) {
        // The scene copy holds the frame in its top-left (viewport scale) part: clamp half a texel inside it.
        const game::Vec2 s = game::current_viewport_scale();
        if (!(s.x < 0.999f || s.y < 0.999f) || s.x <= 0 || s.y <= 0)
            return old;
        ComPtr<ID3D11ShaderResourceView> srv;
        ctx->PSGetShaderResources(shader.slot, 1, &srv);
        if (!srv)
            return old;
        ComPtr<ID3D11Resource> res;
        srv->GetResource(&res);
        D3D11_RESOURCE_DIMENSION dim;
        res->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
            return old;
        D3D11_TEXTURE2D_DESC td;
        static_cast<ID3D11Texture2D*>(res.Get())->GetDesc(&td);
        if (!td.Width || !td.Height || !bind_params({s.x - 0.5f / td.Width, s.y - 0.5f / td.Height, 0, 0}))
            return old;
    }
    const bool hair = shader.kind == Kind::HairOpaqueContact || shader.kind == Kind::HairContact;
    if (shader.kind == Kind::Contact || hair) {
        ComPtr<ID3D11ShaderResourceView> srv;
        ctx->PSGetShaderResources(hair ? (shader.kind == Kind::HairOpaqueContact ? 4 : 6) : 0, 1, &srv);
        if (!srv)
            return old;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd;
        srv->GetDesc(&vd);
        if (vd.Format != DXGI_FORMAT_R32_FLOAT || vd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
            vd.Texture2D.MostDetailedMip != 0)
            return old;
        ComPtr<ID3D11Resource> res;
        srv->GetResource(&res);
        D3D11_RESOURCE_DIMENSION dim;
        res->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
            return old;
        D3D11_TEXTURE2D_DESC td;
        static_cast<ID3D11Texture2D*>(res.Get())->GetDesc(&td);
        D3D11_VIEWPORT vp{};
        UINT n = 1;
        ctx->RSGetViewports(&n, &vp);
        if (n != 1 || td.SampleDesc.Count != 1 || vp.TopLeftX != 0 || vp.TopLeftY != 0 || vp.Width <= 0 ||
            vp.Height <= 0 || vp.Width > td.Width || vp.Height > td.Height)
            return old;
        if (vp.Width >= td.Width * .999f && vp.Height >= td.Height * .999f)
            return old;
        if (!bind_params({hair ? float(td.Width) : vp.Width / td.Width,
                          hair ? float(td.Height) : vp.Height / td.Height, 0, 0}))
            return old;
    }
    original->AddRef();
    old.original = original;
    ctx->PSSetShader(shader.replacement, nullptr, 0);
    return old;
}
void after_draw(ID3D11DeviceContext* ctx, DrawState& old) {
    if (old.caustics) {
        CausticsDepthPatch::after_draw(ctx, old.params);
        old = {};
        return;
    }
    if (!old.original)
        return;
    ctx->PSSetShader(old.original, nullptr, 0);
    old.original->Release();
    if (old.contact) {
        ctx->PSSetConstantBuffers(13, 1, &old.params);
        if (old.params)
            old.params->Release();
    }
    old = {};
}
} // namespace kc::subrect_fixes
