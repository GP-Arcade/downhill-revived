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

/* The GS draw's pixel: native.wgsl's fetch + combine, specialised per draw state the way the desktop
   renderer's native_spec does. gxm_render.c puts #define lines in front (draw_spec_source):
   TEX textured, BIL bilinear, TFX 0-3, TA texture alpha used (flag 2), ATST 0 off or the alpha test's
   function + 1, AINV a passing test discards (flag 128), FOG, P512 colour times A / 128, ASC As as
   colour (flag 16384), TEXA the TEXA alpha (flag 256), SCIS the scissor tested per pixel (only when it
   doesn't sit on 32-pixel tiles, where the region clip is exact), OUT 0 A / 255, 1 A / 128, 2 the FIX
   constant as A. A draw state's program is compiled at its first use and kept in the shader cache.
   (One program for every state with runtime branches ran the test picture at 9 fps on a Vita.)
   uDraw: 0 unused, 1 AREF, 2 unused, 3 fog colour + TEXA alpha, 4 tex_size + tex_offset,
   5 wrap U, wrap V, alpha_scale, 6 the CLAMP region, 7 S, E, FIX / 128, 8 texture size and
   reciprocals, 9 scissor in target pixels. */
static const char gxm_draw_fragment_cg[] =
"uniform float4 uDraw[10];\n"
"uniform sampler2D uTexture : TEXUNIT0;\n"
"\n"
"#if TEX\n"
"float wrapc(float c, float mode, float size, float low, float high)\n"
"{\n"
"    if (mode < 0.5) return c - size * floor(c / size);\n"
"    if (mode < 1.5) return clamp(c, 0.0, size - 1.0);\n"
"    if (mode < 2.5) return clamp(c, low, high);\n"
"    float m = low + 1.0;\n"
"    return (c - m * floor(c / m)) + high;\n"
"}\n"
"float2 texel_xy(float2 c)\n"
"{\n"
"    float S = uDraw[7].x;\n"
"    float E = uDraw[7].y;\n"
"    float2 whole = floor(c / E);\n"
"    float2 sub = c - whole * E;\n"
"    float stp = floor(S / E);\n"
"    float2 at = float2(wrapc(whole.x, uDraw[5].x, uDraw[4].x, uDraw[6].x, uDraw[6].y),\n"
"                       wrapc(whole.y, uDraw[5].y, uDraw[4].y, uDraw[6].z, uDraw[6].w));\n"
"    return (uDraw[4].zw + at) * S + sub * stp + floor(stp * 0.5);\n"
"}\n"
"float4 texel_at(float2 xy)\n"
"{\n"
"    float4 t = tex2D(uTexture, (xy + 0.5) * uDraw[8].zw);\n"
"    float inside = step(0.0, xy.x) * step(0.0, xy.y) * step(xy.x, uDraw[8].x - 1.0) * step(xy.y, uDraw[8].y - 1.0);\n"
"    float3 rgb = floor(t.rgb * 255.0 + 0.5) * inside;\n"
"#if TEXA\n"
"    float a = uDraw[3].w;\n"
"#else\n"
"    float a = floor(t.a * uDraw[5].z + 0.5) * inside;\n"
"#endif\n"
"    return float4(rgb, a);\n"
"}\n"
"#endif\n"
"\n"
"#if SCIS\n"
"float4 main(float4 vStqf : TEXCOORD0, float4 vColor : TEXCOORD1, float4 fragCoord : WPOS) : COLOR\n"
"#else\n"
"float4 main(float4 vStqf : TEXCOORD0, float4 vColor : TEXCOORD1) : COLOR\n"
"#endif\n"
"{\n"
"#if SCIS\n"
"    if (fragCoord.x < uDraw[9].x || fragCoord.y < uDraw[9].y || fragCoord.x >= uDraw[9].z || fragCoord.y >= uDraw[9].w)\n"
"        discard;\n"
"#endif\n"
"    float a = vColor.a;\n"
"    float3 rgb = vColor.rgb;\n"
"#if TEX\n"
"    float q = abs(vStqf.z) > 1e-30 ? vStqf.z : 1e-30;\n"
"#if BIL\n"
"    float2 uv = vStqf.xy / q * uDraw[4].xy * uDraw[7].y - 0.5;\n"
"    float2 b = floor(uv);\n"
"    float2 f = uv - b;\n"
"    float4 t = lerp(lerp(texel_at(texel_xy(b)), texel_at(texel_xy(b + float2(1.0, 0.0))), f.x),\n"
"                    lerp(texel_at(texel_xy(b + float2(0.0, 1.0))), texel_at(texel_xy(b + float2(1.0, 1.0))), f.x), f.y);\n"
"#else\n"
"    float4 t = texel_at(texel_xy(floor(vStqf.xy / q * uDraw[4].xy * uDraw[7].y)));\n"
"#endif\n"
"#if TA\n"
"#if TFX == 0\n"
"    a = min(floor(t.a * vColor.a / 128.0), 255.0);\n"
"#elif TFX == 2\n"
"    a = min(t.a + vColor.a, 255.0);\n"
"#else\n"
"    a = t.a;\n"
"#endif\n"
"#endif\n"
"#endif\n"
"#if ATST\n"
"    float r = uDraw[1].w;\n"
"#if ATST == 1\n"
"    bool passed = false;\n"
"#elif ATST == 2\n"
"    bool passed = true;\n"
"#elif ATST == 3\n"
"    bool passed = a < r;\n"
"#elif ATST == 4\n"
"    bool passed = a <= r;\n"
"#elif ATST == 5\n"
"    bool passed = a == r;\n"
"#elif ATST == 6\n"
"    bool passed = a >= r;\n"
"#elif ATST == 7\n"
"    bool passed = a > r;\n"
"#else\n"
"    bool passed = a != r;\n"
"#endif\n"
"#if AINV\n"
"    if (passed) discard;\n"
"#else\n"
"    if (!passed) discard;\n"
"#endif\n"
"#endif\n"
"#if TEX\n"
"#if TFX == 1\n"
"    rgb = t.rgb;\n"
"#else\n"
"    rgb = min(floor(t.rgb * vColor.rgb / 128.0), float3(255.0, 255.0, 255.0));\n"
"#endif\n"
"#if TFX >= 2\n"
"    rgb = min(rgb + vColor.a, float3(255.0, 255.0, 255.0));\n"
"#endif\n"
"#endif\n"
"#if FOG\n"
"    rgb = floor(lerp(uDraw[3].rgb, rgb, vStqf.w));\n"
"#endif\n"
"#if P512\n"
"    rgb = floor(rgb * a / 128.0);\n"
"#endif\n"
"#if ASC\n"
"    rgb = float3(1.0, 1.0, 1.0) * min(a * 255.0 / 128.0, 255.0);\n"
"#endif\n"
"#if OUT == 0\n"
"    return float4(rgb / 255.0, saturate(a / 255.0));\n"
"#elif OUT == 1\n"
"    return float4(rgb / 255.0, saturate(a / 128.0));\n"
"#else\n"
"    return float4(rgb / 255.0, uDraw[7].z);\n"
"#endif\n"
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
