/* Cg sources of the Vita renderer (port/vita/gxm_render.c), compiled on the Vita by
   libshacccg.suprx through vitaShaRK and kept in the shader cache.

   The draw program is a translation of port/gs/native.wgsl's native_vertex, texel, fetch and
   combine for the cases the Vita build uses: whole resolution scales (the Vita renders at 1x),
   RGBA8 textures, no texture packs, no translated VU1 meshes. Integer state arrives as floats
   (gxm_render.c unpacks the flags), because the Vita's Cg works on floats; every value involved is
   an integer below 2^24, so the float arithmetic is exact. Vertex programs and fragment programs
   are both compiled in full precision: texel coordinates and Z need it.

   GPL-3.0-or-later, like the rest of the port. */
#ifndef PORT_VITA_GXM_SHADERS_H
#define PORT_VITA_GXM_SHADERS_H

/* native_vertex's output: gxm_render.c maps GS pixels to the target's NDC while it copies the
   vertices for the GPU (draw_vertices), so the program only passes them on. (The first build did
   the mapping here from a vertex uniform; in Vita3K that uniform arrived as zero and nothing was
   drawn, and the copy already touches every vertex.) */
static const char gxm_draw_vertex_cg[] =
"void main(float3 aPosition, float4 aStqf, float4 aColor,\n"
"          float4 out vPosition : POSITION, float4 out vStqf : TEXCOORD0, float4 out vColor : TEXCOORD1)\n"
"{\n"
"    vPosition = float4(aPosition, 1.0);\n"
"    vStqf = aStqf;\n"
"    vColor = aColor;\n"
"}\n";

/* The GS draw's pixel: native.wgsl's fetch + combine, one program for every draw state.
   uFlags0: textured (1), texture alpha used (2), TFX (0-3), bilinear (32)
   uFlags1: alpha test on (64), its function (0-7), fail keeps (128), AREF
   uFlags2: fog (16), colour times A / 128 (512), As as colour (16384), TEXA alpha (256)
   uFog:    fog colour (0-255) and the TEXA alpha
   uTex:    tex_size (GS texels) and tex_offset
   uWrap:   wrap modes U and V, alpha_scale, output mode (0: A / 255, 1: A / 128, 2: the blend
            constant as A, for the FIX blends the GPU has no constant for)
   uRegion: the CLAMP region (u low, u high, v low, v high)
   uScale:  S (the texture's scale), E (the draw's), the blend constant / 128, 0
   uTexDim: the bound texture's size in its pixels and the reciprocals
   uScissor: the draw's scissor in target pixels [x0, x1) x [y0, y1) */
static const char gxm_draw_fragment_cg[] =
"/* All of a draw's state in one block, set with one call per draw (gxm_render.c draw_uniforms). */\n"
"uniform float4 uDraw[10];\n"
"#define uFlags0 uDraw[0]\n"
"#define uFlags1 uDraw[1]\n"
"#define uFlags2 uDraw[2]\n"
"#define uFog uDraw[3]\n"
"#define uTex uDraw[4]\n"
"#define uWrap uDraw[5]\n"
"#define uRegion uDraw[6]\n"
"#define uScale uDraw[7]\n"
"#define uTexDim uDraw[8]\n"
"#define uScissor uDraw[9]\n"
"uniform sampler2D uTexture : TEXUNIT0;\n"
"\n"
"float wrapc(float c, float mode, float size, float low, float high)\n"
"{\n"
"    if (mode < 0.5) return c - size * floor(c / size);\n"
"    if (mode < 1.5) return clamp(c, 0.0, size - 1.0);\n"
"    if (mode < 2.5) return clamp(c, low, high);\n"
"    float m = low + 1.0;\n"
"    return (c - m * floor(c / m)) + high;\n"
"}\n"
"\n"
"/* The texture pixel of GS texel c (native.wgsl's texel_xy at whole scales). */\n"
"float2 texel_xy(float2 c)\n"
"{\n"
"    float S = uScale.x;\n"
"    float E = uScale.y;\n"
"    float2 whole = floor(c / E);\n"
"    float2 sub = c - whole * E;\n"
"    float stp = floor(S / E);\n"
"    float2 at = float2(wrapc(whole.x, uWrap.x, uTex.x, uRegion.x, uRegion.y),\n"
"                       wrapc(whole.y, uWrap.y, uTex.y, uRegion.z, uRegion.w));\n"
"    return (uTex.zw + at) * S + sub * stp + floor(stp * 0.5);\n"
"}\n"
"\n"
"/* One texel in GS units, zero outside the texture. The read is never inside a branch: the Vita's\n"
"   compiler gave wrong channels for reads in branches (Vita3K, 2026-12-22). */\n"
"float4 texel_at(float2 xy)\n"
"{\n"
"    float4 t = tex2D(uTexture, (xy + 0.5) * uTexDim.zw);\n"
"    float inside = step(0.0, xy.x) * step(0.0, xy.y) * step(xy.x, uTexDim.x - 1.0) * step(xy.y, uTexDim.y - 1.0);\n"
"    float3 rgb = floor(t.rgb * 255.0 + 0.5) * inside;\n"
"    float a = lerp(floor(t.a * uWrap.z + 0.5) * inside, uFog.w, uFlags2.w);\n"
"    return float4(rgb, a);\n"
"}\n"
"\n"
"float4 main(float4 vStqf : TEXCOORD0, float4 vColor : TEXCOORD1, float4 fragCoord : WPOS) : COLOR\n"
"{\n"
"    if (fragCoord.x < uScissor.x || fragCoord.y < uScissor.y || fragCoord.x >= uScissor.z || fragCoord.y >= uScissor.w)\n"
"        discard;\n"
"    float textured = uFlags0.x;\n"
"    float q = abs(vStqf.z) > 1e-30 ? vStqf.z : 1e-30;\n"
"    float2 uv = vStqf.xy / q * uTex.xy * uScale.y - 0.5 * uFlags0.w;\n"
"    float2 b = floor(uv);\n"
"    float2 f = (uv - b) * uFlags0.w;\n"
"    float4 t00 = texel_at(texel_xy(b));\n"
"    float4 t10 = texel_at(texel_xy(b + float2(1.0, 0.0)));\n"
"    float4 t01 = texel_at(texel_xy(b + float2(0.0, 1.0)));\n"
"    float4 t11 = texel_at(texel_xy(b + float2(1.0, 1.0)));\n"
"    float4 t = lerp(lerp(t00, t10, f.x), lerp(t01, t11, f.x), f.y) * textured;\n"
"    float tfx = uFlags0.z;\n"
"    float a = vColor.a;\n"
"    if (textured > 0.5 && uFlags0.y > 0.5) {\n"
"        if (tfx < 0.5) a = min(floor(t.a * vColor.a / 128.0), 255.0);\n"
"        else if (tfx > 1.5 && tfx < 2.5) a = min(t.a + vColor.a, 255.0);\n"
"        else a = t.a;\n"
"    }\n"
"    if (uFlags1.x > 0.5) {\n"
"        float r = uFlags1.w;\n"
"        float test = uFlags1.y;\n"
"        bool passed = (test > 0.5 && test < 1.5) || (test > 1.5 && test < 2.5 && a < r) ||\n"
"                      (test > 2.5 && test < 3.5 && a <= r) || (test > 3.5 && test < 4.5 && a == r) ||\n"
"                      (test > 4.5 && test < 5.5 && a >= r) || (test > 5.5 && test < 6.5 && a > r) ||\n"
"                      (test > 6.5 && a != r);\n"
"        bool keep = uFlags1.z > 0.5;\n"
"        if (passed == keep) discard;\n"
"    }\n"
"    float3 rgb = vColor.rgb;\n"
"    if (textured > 0.5) {\n"
"        rgb = (tfx > 0.5 && tfx < 1.5) ? t.rgb : min(floor(t.rgb * vColor.rgb / 128.0), float3(255.0, 255.0, 255.0));\n"
"        if (tfx > 1.5) rgb = min(rgb + vColor.a, float3(255.0, 255.0, 255.0));\n"
"    }\n"
"    if (uFlags2.x > 0.5) rgb = floor(lerp(uFog.rgb, rgb, vStqf.w));\n"
"    if (uFlags2.y > 0.5) rgb = floor(rgb * a / 128.0);\n"
"    if (uFlags2.z > 0.5) rgb = float3(1.0, 1.0, 1.0) * min(a * 255.0 / 128.0, 255.0);\n"
"    float outa = saturate(a / 255.0);\n"
"    if (uWrap.w > 0.5 && uWrap.w < 1.5) outa = saturate(a / 128.0);\n"
"    else if (uWrap.w > 1.5) outa = uScale.z;\n"
"    return float4(rgb / 255.0, outa);\n"
"}\n";

/* A rectangle in NDC, for the copies, the scanout and the present. */
static const char gxm_rect_vertex_cg[] =
"void main(float2 aPosition, float2 aUv, float4 out vPosition : POSITION, float2 out vUv : TEXCOORD0)\n"
"{\n"
"    vPosition = float4(aPosition, 0.0, 1.0);\n"
"    vUv = aUv;\n"
"}\n";

/* native_blit: target pixel p of scale uMap.z reads source pixel floor((p / uMap.z + uMap.xy) * uMap.w),
   zero outside the source. */
static const char gxm_blit_fragment_cg[] =
"uniform float4 uMap;\n"
"uniform float4 uSrcDim;\n"
"uniform sampler2D uSource : TEXUNIT0;\n"
"float4 main(float2 vUv : TEXCOORD0, float4 fragCoord : WPOS) : COLOR\n"
"{\n"
"    float2 xy = floor((floor(fragCoord.xy) / uMap.z + uMap.xy) * uMap.w);\n"
"    if (xy.x < 0.0 || xy.y < 0.0 || xy.x >= uSrcDim.x || xy.y >= uSrcDim.y) return float4(0.0, 0.0, 0.0, 0.0);\n"
"    return tex2D(uSource, (xy + 0.5) * uSrcDim.zw);\n"
"}\n";

/* native_scanout: output pixel (x, y) of the display reads the display surface at
   ((origin + at / S) mod 2048) * S + at mod S, at = (x, y / rows), alpha 1.
   uDisplay: origin x, origin y, S, rows (1, or 2 when interlaced rows repeat). */
static const char gxm_scanout_fragment_cg[] =
"uniform float4 uDisplay;\n"
"uniform float4 uSrcDim;\n"
"uniform sampler2D uSource : TEXUNIT0;\n"
"float4 main(float2 vUv : TEXCOORD0, float4 fragCoord : WPOS) : COLOR\n"
"{\n"
"    float2 at = float2(floor(fragCoord.x), floor(floor(fragCoord.y) / uDisplay.w));\n"
"    float S = uDisplay.z;\n"
"    float2 g = floor(at / S);\n"
"    float2 o = uDisplay.xy + g;\n"
"    o = o - 2048.0 * floor(o / 2048.0);\n"
"    float2 xy = o * S + (at - g * S);\n"
"    float3 c = float3(0.0, 0.0, 0.0);\n"
"    if (xy.x < uSrcDim.x && xy.y < uSrcDim.y) c = tex2D(uSource, (xy + 0.5) * uSrcDim.zw).rgb;\n"
"    return float4(c, 1.0);\n"
"}\n";

/* The present: the display picture, filtered, onto the screen. */
static const char gxm_present_fragment_cg[] =
"uniform sampler2D uSource : TEXUNIT0;\n"
"float4 main(float2 vUv : TEXCOORD0) : COLOR\n"
"{\n"
"    return float4(tex2D(uSource, vUv).rgb, 1.0);\n"
"}\n";

#endif
