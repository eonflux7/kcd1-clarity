#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kc::dxbc {
// Exact shipping local-light shaders only. Adds b13.xy to the contact depth UV,
// after the original frustum test; all other executable tokens stay unchanged.
bool patch_contact_depth_uv(const void* code, size_t size, std::vector<uint8_t>& patched);
// Exact shipping fur shaders: use allocation dimensions only for depth origins derived
// from already-scaled screen UVs. Projected ray steps keep viewport dimensions.
bool patch_forward_depth_origins(const void* code, size_t size, std::vector<uint8_t>& patched);
// Water surface shaders (WaterPS, any permutation): the reflection reads whose wave offset is
// masked out also get the shift into the bottom-left sub-rect. refl_slot is the ReflSampler
// texture register, PS_HPosScale is cb<hpos_cb>[hpos_vec]. Fails closed on any other shape.
bool patch_water_refl_fallback(const void* code, size_t size, unsigned refl_slot, unsigned hpos_cb,
                               unsigned hpos_vec, std::vector<uint8_t>& patched);
// SceneRainPS: the textures in `slots` (sub-rect layout) are read at the depth texture's (depth_slot)
// HPosScale-scaled projected UV instead of the full-screen one. Fails closed on any other shape.
bool patch_scene_rain_reads(const void* code, size_t size, const unsigned* slots, size_t nslots, unsigned depth_slot,
                            std::vector<uint8_t>& patched);
// SceneRainOccAccumulatePS: its scene depth read (texture depth_slot, at the WPOS vertex position) is scaled by
// cb13[0].xy, which the caller binds to the viewport scale. Fails closed on any other shape.
bool patch_rain_occ_depth(const void* code, size_t size, unsigned depth_slot, std::vector<uint8_t>& patched);
// Refractive particle shaders (Particles.cfx ParticlePS, %REFRACTION): every read of the scene copy (texture
// refr_slot) has its coordinate clamped to cb13[0].xy, which the caller binds to the sub-rect's far edge (minus half
// a texel). Fails closed on any other shape.
bool patch_particle_refraction(const void* code, size_t size, unsigned refr_slot, std::vector<uint8_t>& patched);
} // namespace kc::dxbc
