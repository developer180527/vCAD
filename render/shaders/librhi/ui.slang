// vCAD's interface for the librhi renderer (ADR 0012, librhi phase 5): libgui's frame, drawn from
// its INSTANCED form -- one instance per primitive, six vertices each.
//
// A port of libgui's reference shader `ui.wgsl`, render contract version 5, function for function
// and in its order, so the two can be read side by side. It is held to libgui's own CPU renderer by
// shell_libgui/tests/ui_conformance.cpp. What differs is only how data arrives, as in scene.slang:
// librhi has no vertex buffers and no bind groups, so
//
//   - instances are PULLED from a storage buffer by index, as raw 32-bit words: an instance is six
//     float4s (rect, uv, color, border_color, clip, params), 24 words, and words have no alignment
//     to disagree about;
//   - the globals and the texture arrive as root words (rhi_userWord);
//   - the texture is a bindless index, read with Load and filtered by hand, exactly as ui.wgsl's
//     textureLoad does -- no sampler, so the filter is the reference's and not the hardware's.
//
// Root words, per draw:
//   0 the instances' buffer      1 the texture (bindless index)
//   2, 3 screen width and height, logical pixels (float bits)      4 scale (float bits)
//
// Output is premultiplied alpha; blend ONE, ONE_MINUS_SRC_ALPHA. No depth, no culling, no scissor:
// clipping is per instance, in the fragment stage.
import rhi.indirect;
import rhi.bindless;

// libgui::render_contract, version 5.
static const uint KIND_SHAPE = 0;
static const uint KIND_GLYPH = 1;
static const uint KIND_IMAGE = 2;
static const uint KIND_LINE = 3;
static const uint KIND_TRIANGLE = 4;
static const float TRIANGLE_PAD = 1.0;
static const float TRIANGLE_MITER_LIMIT = 16.0;

float2 screenSize() { return float2(asfloat(rhi_userWord(2)), asfloat(rhi_userWord(3))); }
float uiScale() { return asfloat(rhi_userWord(4)); }

struct Inst
{
    float4 rect;
    float4 uv;
    float4 color;
    float4 border_color;
    float4 clip;
    float4 params;
}

Inst loadInst(uint index)
{
    let w = rhi_buffer<uint>(rhi_userWord(0));
    const uint b = index * 24;
    float4 f[6];
    for (uint k = 0; k < 6; ++k)
        f[k] = float4(asfloat(w[b + k * 4]), asfloat(w[b + k * 4 + 1]), asfloat(w[b + k * 4 + 2]),
                      asfloat(w[b + k * 4 + 3]));
    Inst i;
    i.rect = f[0];
    i.uv = f[1];
    i.color = f[2];
    i.border_color = f[3];
    i.clip = f[4];
    i.params = f[5];
    return i;
}

struct VOut
{
    float4 pos : SV_Position;
    float2 local : LOCAL;
    float2 uv : UV;
    float4 color : COLOR0;
    // Flat: a triangle's third corner rides here, and two triangles sharing an edge must see
    // bit-identical corners for the seam rule to hold.
    nointerpolation float4 border_color : COLOR1;
    nointerpolation float4 clip : CLIP;
    nointerpolation float4 params : PARAMS;
    nointerpolation float2 half_size : HALFSIZE;
    float2 world : WORLD;
    // KIND_LINE endpoints; flat, because the fragment needs the segment itself.
    nointerpolation float4 seg : SEG;
}

// Which quad corner vertex `vi` is: 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right, for the
// two triangles (0,1,2) and (2,1,3).
uint vi_corner(uint vi)
{
    const uint m[6] = { 0, 1, 2, 2, 1, 3 };
    return m[vi];
}

// The unit normal pointing out of a triangle from edge a->b (the contract's winding).
float2 tri_outward(float2 a, float2 b)
{
    const float2 d = b - a;
    const float l = sqrt(d.x * d.x + d.y * d.y);
    if (l <= 0.0)
        return float2(0.0, 0.0);
    return float2(d.y / l, -d.x / l);
}

// render_contract::triangle_corners: each corner pushed out so every edge moves out by TRIANGLE_PAD,
// clamped at needle-sharp corners.
void triangle_corners(float2 a, float2 b, float2 c, out float2 o[3])
{
    const float2 v[3] = { a, b, c };
    for (uint i = 0; i < 3; ++i)
    {
        const float2 p = v[i];
        const float2 prev = v[(i + 2) % 3];
        const float2 next = v[(i + 1) % 3];
        const float2 n1 = tri_outward(prev, p);
        const float2 n2 = tri_outward(p, next);
        const float2 m = n1 + n2;
        const float d = 1.0 + n1.x * n2.x + n1.y * n2.y;
        float k = 0.0;
        if (d > 1e-6)
            k = min(TRIANGLE_PAD / d, TRIANGLE_PAD * TRIANGLE_MITER_LIMIT * 0.5);
        o[i] = float2(p.x + m.x * k, p.y + m.y * k);
    }
}

[shader("vertex")]
VOut vcad_ui_vs(uint vi : SV_VertexID, uint iid : SV_InstanceID)
{
    const Inst i = loadInst(rhi_instanceIndex(iid));
    const float2 corners[6] = { float2(0.0, 0.0), float2(1.0, 0.0), float2(0.0, 1.0),
                                float2(0.0, 1.0), float2(1.0, 0.0), float2(1.0, 1.0) };
    const float2 c = corners[vi];
    const uint kind = uint(round(i.params.w));
    // Rotation, as (cos - 1, sin) in border_color.xy: zero is upright.
    const bool turned = (kind == KIND_IMAGE || kind == KIND_GLYPH) && (i.border_color.x != 0.0 || i.border_color.y != 0.0);
    float pad = 0.0;
    if (kind == KIND_SHAPE)
        pad = i.params.z + 1.0;   // room for softness + AA
    else if (turned && kind == KIND_IMAGE)
        pad = 1.0;                // a turned edge crosses pixels: room to anti-alias it
    const float2 half_size = i.rect.zw * 0.5;
    const float2 center = i.rect.xy + half_size;
    const float2 local = (c * 2.0 - 1.0) * (half_size + float2(pad, pad));
    float2 world = center + local;
    float2 cuv = c;
    if (turned)
    {
        const float cs = 1.0 + i.border_color.x;
        const float sn = i.border_color.y;
        world = center + float2(local.x * cs - local.y * sn, local.x * sn + local.y * cs);
        if (kind == KIND_IMAGE)
            cuv = local / max(half_size, float2(1e-6, 1e-6)) * 0.5 + 0.5;
    }
    // A triangle's quad is the triangle, padded: corners 0, 1, 2 and 2 again.
    if (kind == KIND_TRIANGLE)
    {
        float2 q[3];
        triangle_corners(i.uv.xy, i.uv.zw, i.border_color.xy, q);
        world = q[min(vi_corner(vi), 2u)];
    }

    const float2 screen = screenSize();
    VOut o;
    o.pos = float4(world.x / screen.x * 2.0 - 1.0, 1.0 - world.y / screen.y * 2.0, 0.0, 1.0);
    o.local = local;
    o.uv = lerp(i.uv.xy, i.uv.zw, cuv);
    o.color = i.color;
    o.border_color = i.border_color;
    o.clip = i.clip;
    o.params = i.params;
    o.half_size = half_size;
    o.world = world;
    o.seg = i.uv;
    return o;
}

// render_contract::triangle_edge: one edge's coverage, endpoints in a fixed order so two triangles
// sharing an edge compute the same number exactly, with opposite signs.
float triangle_edge(float2 p, float2 a, float2 b, bool outer, float aa)
{
    float2 lo = a;
    float2 hi = b;
    float sgn = 1.0;
    if (b.x < a.x || (b.x == a.x && b.y < a.y))
    {
        lo = b;
        hi = a;
        sgn = -1.0;
    }
    const float2 d = hi - lo;
    const float e = sgn * (d.x * (p.y - lo.y) - d.y * (p.x - lo.x));
    if (outer)
    {
        const float len = max(sqrt(d.x * d.x + d.y * d.y), 1e-12);
        return clamp(0.5 + e / (len * aa), 0.0, 1.0);
    }
    if (e > 0.0)
        return 1.0;
    if (e < 0.0)
        return 0.0;
    const float2 dir = b - a;
    if (dir.y > 0.0 || (dir.y == 0.0 && dir.x < 0.0))
        return 1.0;
    return 0.0;
}

float sd_segment(float2 p, float2 a, float2 b)
{
    const float2 pa = p - a;
    const float2 ba = b - a;
    const float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-6), 0.0, 1.0);
    return length(pa - ba * h);
}

float sd_round_rect(float2 p, float2 b, float r)
{
    const float2 q = abs(p) - b + float2(r, r);
    return length(max(q, float2(0.0, 0.0))) + min(max(q.x, q.y), 0.0) - r;
}

float4 premul(float4 c) { return float4(c.rgb * c.a, c.a); }

float4 texel(Texture2D t, int2 p, int2 hi) { return t.Load(int3(clamp(p, int2(0, 0), hi), 0)); }

// Manual bilinear filter with clamp-to-edge, as ui.wgsl: exact at texel centres.
float4 sample_bilinear(float2 uv)
{
    const Texture2D t = rhi_texture(rhi_userWord(1));
    uint w, h;
    t.GetDimensions(w, h);
    const int2 dim = int2(int(w), int(h));
    const float2 p = uv * float2(dim) - 0.5;
    const float2 f = frac(p);
    const int2 i = int2(floor(p));
    const int2 hi = dim - int2(1, 1);
    const float4 a = texel(t, i, hi);
    const float4 b = texel(t, i + int2(1, 0), hi);
    const float4 c = texel(t, i + int2(0, 1), hi);
    const float4 d = texel(t, i + int2(1, 1), hi);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// For a straight-alpha texture: each texel premultiplied BEFORE it is interpolated.
float4 sample_bilinear_premul(float2 uv)
{
    const Texture2D t = rhi_texture(rhi_userWord(1));
    uint w, h;
    t.GetDimensions(w, h);
    const int2 dim = int2(int(w), int(h));
    const float2 p = uv * float2(dim) - 0.5;
    const float2 f = frac(p);
    const int2 i = int2(floor(p));
    const int2 hi = dim - int2(1, 1);
    const float4 a = premul(texel(t, i, hi));
    const float4 b = premul(texel(t, i + int2(1, 0), hi));
    const float4 c = premul(texel(t, i + int2(0, 1), hi));
    const float4 d = premul(texel(t, i + int2(1, 1), hi));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

[shader("fragment")]
float4 vcad_ui_fs(VOut v) : SV_Target
{
    if (v.world.x < v.clip.x || v.world.y < v.clip.y || v.world.x > v.clip.z || v.world.y > v.clip.w)
        discard;
    const uint kind = uint(round(v.params.w));
    const float scale = uiScale();
    const float aa = 1.0 / scale;

    if (kind == KIND_TRIANGLE)
    {
        // The pixel centre itself, not the interpolated `world`: the shared-edge test must be exact.
        const float2 p = v.pos.xy / scale;
        const uint edges = uint(round(v.border_color.z));
        const float2 a = v.seg.xy;
        const float2 b = v.seg.zw;
        const float2 c = v.border_color.xy;
        float cov = triangle_edge(p, a, b, (edges & 1u) != 0u, aa);
        cov = min(cov, triangle_edge(p, b, c, (edges & 2u) != 0u, aa));
        cov = min(cov, triangle_edge(p, c, a, (edges & 4u) != 0u, aa));
        return premul(v.color) * cov;
    }
    if (kind == KIND_LINE)
    {
        float d = sd_segment(v.world, v.seg.xy, v.seg.zw) - v.params.x;
        // Dashes: params.y on, params.z off, from border_color.x into the pattern at seg.xy.
        const float on = v.params.y;
        const float off = v.params.z;
        if (on > 0.0 && off > 0.0)
        {
            const float2 ba = v.seg.zw - v.seg.xy;
            const float len = max(length(ba), 1e-6);
            const float s = dot(v.world - v.seg.xy, ba) / len + v.border_color.x;
            const float period = on + off;
            const float m = s - floor(s / period) * period;
            float along;
            if (m < on)
                along = -min(m, on - m);
            else
                along = min(m - on, period - m);
            d = max(d, along);
        }
        const float m = clamp(0.5 - d / aa, 0.0, 1.0);
        return premul(v.color) * m;
    }
    if (kind == KIND_IMAGE)
    {
        const float r = min(v.params.x, min(v.half_size.x, v.half_size.y));
        const float d = sd_round_rect(v.local, v.half_size, r);
        const float m = clamp(0.5 - d / aa, 0.0, 1.0);
        // params.y: 0 ignores the texture's alpha, 1 reads it premultiplied, 2 straight.
        const uint mode = uint(round(v.params.y));
        if (mode == 0u)
            return premul(float4(sample_bilinear(v.uv).rgb * v.color.rgb, v.color.a)) * m;
        float4 s;
        if (mode == 2u)
            s = sample_bilinear_premul(v.uv);
        else
            s = sample_bilinear(v.uv);
        return float4(s.rgb * v.color.rgb * v.color.a, s.a * v.color.a) * m;
    }
    if (kind == KIND_GLYPH)
        return premul(v.color) * sample_bilinear(v.uv).r;

    const float r = min(v.params.x, min(v.half_size.x, v.half_size.y));
    const float soft = v.params.z + aa;
    const float d = sd_round_rect(v.local, v.half_size, r);
    const float fill = 1.0 - smoothstep(-soft * 0.5, soft * 0.5, d);
    float4 col = premul(v.color);
    const float bw = v.params.y;
    if (bw > 0.0)
    {
        const float inner = sd_round_rect(v.local, v.half_size - float2(bw, bw), max(r - bw, 0.0));
        const float b = smoothstep(-aa * 0.5, aa * 0.5, inner);
        col = lerp(col, premul(v.border_color), b);
    }
    return col * fill;
}
