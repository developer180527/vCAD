// vCAD's scene for the librhi renderer (ADR 0012): shaded faces and edges.
//
// A port of render/shaders/{vs,fs}_{shaded,edge}.sc, and held to the same pictures by
// tests/acceptance/renderer_conformance.cpp. The lighting, the highlight tints and the section test
// are the bgfx shaders' own, number for number; what differs is only how data arrives. librhi has
// no vertex buffers and no per-draw uniforms, so:
//
//   - Vertices and instances are PULLED from storage buffers by index, as raw 32-bit words. Not as
//     structs: CadVertex is 28 bytes, and a float3 member is aligned to 16 by some of the layouts
//     Slang targets, which would read every vertex after the first from the wrong place -- the
//     failure the bgfx backend's comments record for its edge stride. Words have no alignment to
//     disagree about. The C++ structs are in render/include/cad/render/{Backend,RenderMesh}.h.
//   - What is the same for every draw of a frame is in one small buffer (FrameWords below);
//     what changes per draw is in the root words.
//
// Root words (rhi_userWord), per draw:
//   0 the frame's buffer          1 vertices (CadVertex or EdgeVertex)    2 instances (Instance)
//   3 edges: colour, RGBA8        4, 5 edges: screen offset in pixels (float bits)
//   6 edges: 1 = keep only highlighted fragments (the thickening pass)
//   7 faces: opacity, written as alpha (float bits; 1 unless the batch is blended)
import rhi.indirect;
import rhi.bindless;

// The frame's buffer, as float4s:
//   0..3  view-projection rows: clip = (dot(row0, p), dot(row1, p), dot(row2, p), dot(row3, p))
//   4     section plane: xyz normal, w offset (off when the normal is zero)
//   5     x ambient, y edge depth bias (NDC), z, w viewport width and height in pixels
//   6     x highlight table's buffer (uint bits), y its slot count (uint bits); count 0: none
float4 frameWord(uint i) { return rhi_buffer<float4>(rhi_userWord(0))[i]; }

float4 project(float3 p)
{
    const float4 w = float4(p, 1);
    return float4(dot(frameWord(0), w), dot(frameWord(1), w), dot(frameWord(2), w), dot(frameWord(3), w));
}

// Instance: 16 words. 0..11 three slots of (basis column N .xyz, translation N .w); 12..14 colour;
// 15 the element base, a float (Backend.h).
struct Placed { float3 position; float3 normal; float3 colour; uint elementBase; }

Placed place(uint instance, float3 p, float3 n)
{
    let words = rhi_buffer<uint>(rhi_userWord(2));
    const uint b = instance * 16;
    float4 r[3];
    for (uint s = 0; s < 3; ++s)
        r[s] = float4(asfloat(words[b + s * 4]), asfloat(words[b + s * 4 + 1]), asfloat(words[b + s * 4 + 2]),
                      asfloat(words[b + s * 4 + 3]));
    Placed o;
    // As common.sh: explicit arithmetic, no matrix whose constructor order could be read two ways.
    o.position = r[0].xyz * p.x + r[1].xyz * p.y + r[2].xyz * p.z + float3(r[0].w, r[1].w, r[2].w);
    o.normal = r[0].xyz * n.x + r[1].xyz * n.y + r[2].xyz * n.z;
    o.colour = float3(asfloat(words[b + 12]), asfloat(words[b + 13]), asfloat(words[b + 14]));
    o.elementBase = uint(asfloat(words[b + 15]) + 0.5);
    return o;
}

struct VOut
{
    float4 pos : SV_Position;
    float3 normal : NORMAL;
    float3 world : WORLD;
    nointerpolation float3 colour : COLOR0;
    // An integer, not interpolated: the bgfx shaders carried it as a float and had to round it.
    nointerpolation uint slot : SLOT;
};

// The section: everything on the near side of the plane is cut away (fs_shaded.sc).
void clipSection(float3 world)
{
    const float4 plane = frameWord(4);
    if (dot(plane.xyz, plane.xyz) > 0.25 && dot(world, plane.xyz) > plane.w) discard;
}

// 0 none, 1 hovered, 2 selected, 3 error: one byte per element slot, four to a word.
uint highlightOf(uint slot)
{
    const float4 h = frameWord(6);
    const uint count = asuint(h.y);
    if (slot >= count) return 0;
    const uint word = rhi_buffer<uint>(asuint(h.x))[slot >> 2];
    return (word >> ((slot & 3) * 8)) & 0xFF;
}

float3 highlightTint(uint kind)
{
    if (kind == 3) return float3(0.85, 0.24, 0.18);   // error
    if (kind == 2) return float3(0.10, 0.45, 0.91);   // selected
    return float3(0.36, 0.72, 0.98);                  // hovered
}

float highlightStrength(uint kind)
{
    if (kind == 0) return 0.0;
    if (kind >= 2) return 0.55;   // selected (and error): unmistakable
    return 0.30;                  // hovered: a hint
}

// ── shaded faces ──────────────────────────────────────────────────────────────────────────────────

[shader("vertex")]
VOut vcad_shaded_vs(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    // CadVertex: 7 words, position xyz, normal xyz, element (RenderMesh.h).
    let v = rhi_buffer<uint>(rhi_userWord(1));
    const uint b = rhi_vertexIndex(vid) * 7;
    const float3 p = float3(asfloat(v[b]), asfloat(v[b + 1]), asfloat(v[b + 2]));
    const float3 n = float3(asfloat(v[b + 3]), asfloat(v[b + 4]), asfloat(v[b + 5]));
    const Placed pl = place(rhi_instanceIndex(iid), p, n);
    VOut o;
    o.pos = project(pl.position);
    o.world = pl.position;
    o.normal = pl.normal;
    o.colour = pl.colour;
    o.slot = v[b + 6] + pl.elementBase;
    return o;
}

[shader("fragment")]
float4 vcad_shaded_fs(VOut i) : SV_Target
{
    clipSection(i.world);
    // Two-sided lighting, a key light and a dimmer fill from below (fs_shaded.sc).
    const float3 n = normalize(i.normal);
    const float key = abs(dot(n, normalize(float3(0.4, 0.5, 0.75))));
    const float fill = abs(dot(n, normalize(float3(-0.3, -0.4, -0.2)))) * 0.35;
    const float ambient = frameWord(5).x;
    const float lit = ambient + (1.0 - ambient) * saturate(key + fill);
    const uint kind = highlightOf(i.slot);
    return float4(lerp(i.colour * lit, highlightTint(kind), highlightStrength(kind)), asfloat(rhi_userWord(7)));
}

// ── edges ─────────────────────────────────────────────────────────────────────────────────────────

[shader("vertex")]
VOut vcad_edge_vs(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    // EdgeVertex: 4 words, xyz and element (RenderMesh.h).
    let v = rhi_buffer<uint>(rhi_userWord(1));
    const uint b = rhi_vertexIndex(vid) * 4;
    const float3 p = float3(asfloat(v[b]), asfloat(v[b + 1]), asfloat(v[b + 2]));
    const Placed pl = place(rhi_instanceIndex(iid), p, float3(0, 0, 1));
    float4 clip = project(pl.position);
    const float4 f = frameWord(5);
    // Pulled toward the viewer, constant in screen terms at any distance (vs_edge.sc).
    clip.z -= f.y * clip.w;
    // The thickening pass's offset, a fixed number of pixels at any distance.
    if (f.z > 0 && f.w > 0) {
        clip.x += asfloat(rhi_userWord(4)) * 2.0 / f.z * clip.w;
        clip.y += asfloat(rhi_userWord(5)) * 2.0 / f.w * clip.w;
    }
    VOut o;
    o.pos = clip;
    o.world = pl.position;
    o.normal = float3(0, 0, 1);
    o.colour = pl.colour;
    o.slot = v[b + 3] + pl.elementBase;
    return o;
}

[shader("fragment")]
float4 vcad_edge_fs(VOut i) : SV_Target
{
    clipSection(i.world);
    const uint kind = highlightOf(i.slot);
    // The thickening pass keeps only highlighted fragments, or it would smear every edge.
    if (rhi_userWord(6) != 0 && kind == 0) discard;
    const uint c = rhi_userWord(3);
    const float3 colour = float3(float(c & 0xFF), float((c >> 8) & 0xFF), float((c >> 16) & 0xFF)) / 255.0;
    // An edge takes the tint outright: a thin line mixed at 55% is barely visible (fs_edge.sc).
    return float4(kind == 0 ? colour : highlightTint(kind), 1.0);
}

// ── picking ───────────────────────────────────────────────────────────────────────────────────────

// The element slot + 1 (0: nothing here), into a single-sample R32Uint target, behind either vertex
// shader above. An integer target, where bgfx packs the id into RGBA8 bytes; and single-sample,
// because a resolved id is an average that names an element nobody pointed at.
[shader("fragment")]
uint vcad_pick_fs(VOut i) : SV_Target
{
    clipSection(i.world);   // what the section has cut away cannot be picked
    return i.slot + 1;
}

// ── presenting ────────────────────────────────────────────────────────────────────────────────────

// The scene's colour target copied into the window's image, pixel for pixel. A pass rather than a
// copy because the two are different formats: the scene draws RGBA8 (what the goldens, the capture
// and the interface sample), and a CAMetalLayer offers BGRA8 and wider, never RGBA8. Load, not
// Sample: the sizes are equal, and a filter could only blur.
//
// Root words: 0 the scene's colour texture (its bindless index).
struct PresentOut
{
    float4 pos : SV_Position;
}

// One triangle covering the target: (-1,-1), (3,-1), (-1,3).
[shader("vertex")]
PresentOut vcad_present_vs(uint vertex : SV_VertexID)
{
    const float2 p = float2(float((vertex << 1) & 2), float(vertex & 2));
    PresentOut o;
    o.pos = float4(p * 2.0 - 1.0, 0, 1);
    return o;
}

[shader("fragment")]
float4 vcad_present_fs(PresentOut i) : SV_Target
{
    return rhi_texture(rhi_userWord(0)).Load(int3(int2(i.pos.xy), 0));
}
