// The built-in shaders' GLSL (present, post passes, clear, SMAA ...), by name: the runtime (shaders.c vk_builtin_shader)
// compiles them, and the host tool that builds cache/shaders.pack (ps5/offline_shader_packer.c) lists them with the
// same function, so each is packed under the key the game asks for.
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../maxwell/shader.h"

// ================================================================== built-in shaders
static const char *builtin_src(const char *name, int *stage) {
    if (!strcmp(name, "present.vert")) {
        *stage = STAGE_VERTEX;
        // pv[0].x: flip (lower-left origin), pv[1]: uv crop (origin, size). Fullscreen triangle; Vulkan NDC y points down.
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 a; vec4 crop; } pc;\n"
               "layout(location = 0) out vec2 uv;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "  vec2 u = vec2(p.x, pc.a.x > 0.5 ? 1.0 - p.y : p.y);\n"
               "  uv = pc.crop.xy + u * pc.crop.zw;\n"
               "}\n";
    }
    if (!strcmp(name, "present.frag")) {
        *stage = STAGE_FRAGMENT;
        // The picture into the window (exec.c present_colour fills the constants). Its values are sRGB-encoded: 0..1
        // as the game's 8-bit window, or above 1 for highlights when HDR keeps them (the window texture in half
        // floats, translate.c rt_kind 4). c.y: 0 = SDR bytes (as before), 1 = HDR10 (decoded, x UI brightness in nits,
        // BT.709 -> BT.2020, PQ), 2 = as it is (an already presented window image drawn again). c.w = 1: decoded with
        // gamma 2.2 (what an SDR display does with the game's sRGB values) instead of the sRGB curve. e.x = UI
        // brightness (nits).
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { layout(offset = 32) vec4 c; vec4 d; vec4 e; vec4 f; } pc;\n"
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)); }\n"
               "vec3 enc(vec3 c) { return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c)); }\n"
               "vec3 pq(vec3 nits) {\n"
               "  vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));\n"
               "  return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));\n"
               "}\n"
               "void main() {\n"
               "  vec4 s4 = texture(t, uv);\n"
               "  if (pc.c.y > 1.5) { o = s4; return; }\n"
               "  vec3 s = max(s4.rgb, vec3(0.0));\n"
               "  if (pc.c.y < 0.5) { o = vec4(min(s, vec3(1.0)), 1.0); return; }\n"
               "  vec3 l = pc.c.w > 0.5 ? mix(pow(s, vec3(2.2)), dec(s), step(vec3(1.0), s)) : dec(s);\n"
               "  vec3 n = l * pc.e.x;\n"
               "  n = mat3(0.6274040, 0.0690970, 0.0163916, 0.3292820, 0.9195400, 0.0880132, 0.0433136, 0.0113612, 0.8955950) * n;\n"
               "  o = vec4(pq(n), 1.0);\n"
               "}\n";
    }
    // HDR output: the menu and overlays (ImGui, drawn into an SDR image of their own: premultiplied sRGB colour, alpha
    // = coverage) over the HDR10 window, at UI brightness (a.x, nits; b.x = 1: gamma 2.2), blended in PQ (device.c
    // overlay_draw; the "flush" blend: out = src + window x src.a, so src = (PQ x coverage, 1 - coverage)).
    if (!strcmp(name, "ui_hdr.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D ui;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)); }\n"
               "void main() {\n"
               "  vec4 u = texelFetch(ui, ivec2(gl_FragCoord.xy), 0);\n"
               "  if (u.a <= 0.0) discard;\n"
               "  vec3 n = (pc.b.x > 0.5 ? pow(clamp(u.rgb / u.a, 0.0, 1.0), vec3(2.2)) : dec(clamp(u.rgb / u.a, 0.0, 1.0))) * pc.a.x;\n"
               "  n = mat3(0.6274040, 0.0690970, 0.0163916, 0.3292820, 0.9195400, 0.0880132, 0.0433136, 0.0113612, 0.8955950) * n;\n"
               "  vec3 y = pow(clamp(n / 10000.0, 0.0, 1.0), vec3(0.1593017578125));\n"
               "  o = vec4(pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375)) * u.a, 1.0 - u.a);\n"
               "}\n";
    }
    // ---- post passes before the present (Video tab "Anti-aliasing" / "Upscaler"): exec.c vk_present_draw.
    // Each draws a fullscreen triangle into an image the size of its output; push constants: two vec4.
    if (!strcmp(name, "post.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "}\n";
    }
    // SMAA 1x (third_party/smaa, runtime/nvn/smaa_data.c): the reference SMAA.hlsl in its GLSL mode, High preset,
    // with an entry point per pass. a = SMAA_RT_METRICS (1 / size, size). The vertex-stage offset helpers run per
    // pixel here. Luma edges (t0 = colour) -> blending weights (t0 = edges, t1 = area, t2 = search) -> neighbourhood
    // blending (t0 = colour, t1 = weights). Vulkan's texture origin is top-left, as SMAA expects (no flips).
    if (!strncmp(name, "smaa_", 5)) {
        *stage = STAGE_FRAGMENT;
        static char *src[3];
        int k = !strcmp(name, "smaa_edge.frag") ? 0 : !strcmp(name, "smaa_weight.frag") ? 1 : !strcmp(name, "smaa_blend.frag") ? 2 : -1;
        if (k < 0) return NULL;
        if (!src[k]) {
            extern const char smaa_hlsl_src[];
            static const char *head =
                "#version 450\n"
                "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
                "#define SMAA_RT_METRICS pc.a\n"
                "#define SMAA_GLSL_4\n"
                "#define SMAA_PRESET_HIGH\n";
            static const char *mains[3] = {
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off[3];\n"
                "  SMAAEdgeDetectionVS(uv, off);\n"
                "  o = vec4(SMAALumaEdgeDetectionPS(uv, off, t0), 0.0, 0.0);\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy, pix;\n"
                "  vec4 off[3];\n"
                "  SMAABlendingWeightCalculationVS(uv, pix, off);\n"
                "  o = SMAABlendingWeightCalculationPS(uv, pix, off, t0, t1, t2, vec4(0.0));\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off;\n"
                "  SMAANeighborhoodBlendingVS(uv, off);\n"
                "  o = vec4(SMAANeighborhoodBlendingPS(uv, off, t0, t1).rgb, 1.0);\n"
                "}\n"};
            size_t n = strlen(head) + strlen(smaa_hlsl_src) + strlen(mains[k]) + 1;
            src[k] = malloc(n);
            snprintf(src[k], n, "%s%s%s", head, smaa_hlsl_src, mains[k]);
        }
        return src[k];
    }
    // AMD FidelityFX Super Resolution 1 (MIT), EASU: edge-adaptive upscale. a = (in / out scale xy, offset zw),
    // b.xy = input size. 12 taps around the source pixel, direction / edge length from luma, Lanczos-2-like
    // weights stretched along the edge, clamped to the nearest 4 (no ringing).
    if (!strcmp(name, "easu.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void setf(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {\n"
               "  float dx = lD - lB, dy = lE - lA;\n"
               "  float lx = clamp(abs(dx) / max(max(abs(lD - lC), abs(lC - lB)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  float ly = clamp(abs(dy) / max(max(abs(lE - lC), abs(lC - lA)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  dir += vec2(dx, dy) * w;\n"
               "  len += (lx * lx + ly * ly) * w;\n"
               "}\n"
               "void tapf(inout vec3 ac, inout float aw, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec3 c) {\n"
               "  vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len2;\n"
               "  float d2 = min(dot(v, v), clp);\n"
               "  float wb = 0.4 * d2 - 1.0, wa = lob * d2 - 1.0;\n"
               "  wb *= wb; wa *= wa;\n"
               "  float w = (1.5625 * wb - 0.5625) * wa;\n"
               "  ac += c * w; aw += w;\n"
               "}\n"
               "void main() {\n"
               "  vec2 pp = floor(gl_FragCoord.xy) * pc.a.xy + pc.a.zw;\n"
               "  vec2 fpf = floor(pp); pp -= fpf;\n"
               "  ivec2 fp = ivec2(fpf);\n"
               "  //    b c\n"
               "  //  e f g h\n"
               "  //  i j k l\n"
               "  //    n o\n"
               "  vec3 bC = tap(fp + ivec2(0, -1)), cC = tap(fp + ivec2(1, -1));\n"
               "  vec3 eC = tap(fp + ivec2(-1, 0)), fC = tap(fp), gC = tap(fp + ivec2(1, 0)), hC = tap(fp + ivec2(2, 0));\n"
               "  vec3 iC = tap(fp + ivec2(-1, 1)), jC = tap(fp + ivec2(0, 1)), kC = tap(fp + ivec2(1, 1)), lC = tap(fp + ivec2(2, 1));\n"
               "  vec3 nC = tap(fp + ivec2(0, 2)), oC = tap(fp + ivec2(1, 2));\n"
               "  float bL = lum(bC), cL = lum(cC), eL = lum(eC), fL = lum(fC), gL = lum(gC), hL = lum(hC);\n"
               "  float iL = lum(iC), jL = lum(jC), kL = lum(kC), lL = lum(lC), nL = lum(nC), oL = lum(oC);\n"
               "  vec2 dir = vec2(0.0);\n"
               "  float len = 0.0;\n"
               "  setf(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
               "  setf(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
               "  setf(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
               "  setf(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);\n"
               "  float dr = dot(dir, dir);\n"
               "  bool zro = dr < 1.0 / 32768.0;\n"
               "  dir = zro ? vec2(1.0, 0.0) : dir * inversesqrt(dr);\n"
               "  len = len * 0.5; len *= len;\n"
               "  float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));\n"
               "  vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
               "  float lob = 0.5 - 0.29 * len, clp = 1.0 / lob;\n"
               "  vec3 mn = min(min(fC, gC), min(jC, kC)), mx = max(max(fC, gC), max(jC, kC));\n"
               "  vec3 ac = vec3(0.0);\n"
               "  float aw = 0.0;\n"
               "  tapf(ac, aw, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, bC);\n"
               "  tapf(ac, aw, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, cC);\n"
               "  tapf(ac, aw, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, iC);\n"
               "  tapf(ac, aw, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, jC);\n"
               "  tapf(ac, aw, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, fC);\n"
               "  tapf(ac, aw, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, eC);\n"
               "  tapf(ac, aw, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, kC);\n"
               "  tapf(ac, aw, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, lC);\n"
               "  tapf(ac, aw, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, hC);\n"
               "  tapf(ac, aw, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, gC);\n"
               "  tapf(ac, aw, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, oC);\n"
               "  tapf(ac, aw, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, nC);\n"
               "  o = vec4(min(mx, max(mn, ac / aw)), 1.0);\n"
               "}\n";
    }
    // The HUD layer over the picture (exec.c hud_composite): t0 the picture (sRGB-encoded bytes), t1 the layer (linear
    // HUD over black, alpha: how much of the picture shows through). a.xy = 1 / the output size.
    // The HUD layer into the game's picture (exec.c hud_flush; blended: rgb + picture x alpha). a.xy = 1 / its size.
    if (!strcmp(name, "hud_flush.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D hud;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "void main() { vec4 h = texture(hud, gl_FragCoord.xy * pc.a.xy); o = vec4(h.rgb, clamp(h.a, 0.0, 1.0)); }\n";
    }
    if (!strcmp(name, "hud_over.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D src;\n"
               "layout(binding=1) uniform sampler2D hud;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)); }\n"
               "vec3 enc(vec3 c) { return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c)); }\n"
               "void main() {\n"
               "  vec2 uv = gl_FragCoord.xy * pc.a.xy;\n"
               "  vec4 h = texture(hud, uv);\n"
               "  vec3 s = dec(max(texture(src, uv).rgb, vec3(0.0)));\n"  // (HDR: highlights above 1 stay)
               "  o = vec4(enc(max(s * clamp(h.a, 0.0, 1.0) + h.rgb, vec3(0.0))), 1.0);\n"
               "}\n";
    }
    // AMD FidelityFX CAS (MIT), sharpening only. Soften the local extrema with the diagonals,
    // then adapt the cross filter to the contrast per channel. pc.a.x is the strength from 0 to 1.
    if (!strcmp(name, "cas.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D src;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "vec3 sampleLinear(ivec2 p) {\n"
               "  return max(texelFetch(src, clamp(p, ivec2(0), textureSize(src,0)-1), 0).rgb, vec3(0.0));\n"
               "}\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec3 e=sampleLinear(p), n=sampleLinear(p+ivec2(0,-1)), s=sampleLinear(p+ivec2(0,1));\n"
               "  vec3 w=sampleLinear(p+ivec2(-1,0)), r=sampleLinear(p+ivec2(1,0));\n"
               "  vec3 nw=sampleLinear(p+ivec2(-1,-1)), ne=sampleLinear(p+ivec2(1,-1));\n"
               "  vec3 sw=sampleLinear(p+ivec2(-1,1)), se=sampleLinear(p+ivec2(1,1));\n"
               "  vec3 lo=min(e,min(min(n,s),min(w,r))), hi=max(e,max(max(n,s),max(w,r)));\n"
               "  lo += min(lo,min(min(nw,ne),min(sw,se)));\n"
               "  hi += max(hi,max(max(nw,ne),max(sw,se)));\n"
               "  float peak = max(1.0, max(max(hi.r, hi.g), hi.b) * 0.5);\n"  // (SDR: peak=1.0; HDR: preserves >1.0 highlights)
               "  vec3 amp=sqrt(clamp(min(lo,2.0*peak-hi)/max(hi,vec3(1e-6)),0.0,1.0));\n"
               "  vec3 weight=-amp/mix(8.0,5.0,pc.a.x);\n"
               "  vec3 sharp=max((e+weight*(n+s+w+r))/(1.0+4.0*weight),vec3(0.0));\n"
               "  o=vec4(sharp,1);\n"
               "}\n";
    }
    // FXAA (Graphics > Anti-aliasing): one pass over the game image, in the manner of FXAA 3.11's quality path - the
    // luma contrast around the pixel (skipped below a threshold), the edge's orientation from second derivatives, a
    // search along the edge both ways in growing steps for where it ends, a blend across it by the pixel's position
    // on that span, and a sub-pixel term for single-pixel features. a.xy = 1 / image size. (Our own code.)
    if (!strcmp(name, "fxaa.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D src;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "float L(vec3 c) { return dot(clamp(c, 0.0, 1.0), vec3(0.299, 0.587, 0.114)); }\n"
               "float Lat(vec2 uv) { return L(textureLod(src, uv, 0.0).rgb); }\n"
               "void main() {\n"
               "  vec2 r = pc.a.xy, uv = gl_FragCoord.xy * r;\n"
               "  vec3 cm = textureLod(src, uv, 0.0).rgb;\n"
               "  float m = L(cm), n = Lat(uv + vec2(0, -r.y)), s = Lat(uv + vec2(0, r.y));\n"
               "  float w = Lat(uv + vec2(-r.x, 0)), e = Lat(uv + vec2(r.x, 0));\n"
               "  float hi = max(m, max(max(n, s), max(w, e))), lo = min(m, min(min(n, s), min(w, e)));\n"
               "  float range = hi - lo;\n"
               "  if (range < max(0.0312, hi * 0.125)) { o = vec4(cm, 1); return; }\n"
               "  float nw = Lat(uv + vec2(-r.x, -r.y)), ne = Lat(uv + vec2(r.x, -r.y));\n"
               "  float sw = Lat(uv + vec2(-r.x, r.y)), se = Lat(uv + vec2(r.x, r.y));\n"
               "  float eh = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);\n"
               "  float ev = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);\n"
               "  bool horz = eh >= ev;\n"  // (a horizontal edge: the luma changes up / down)
               "  float l1 = horz ? n : w, l2 = horz ? s : e;\n"
               "  float g1 = l1 - m, g2 = l2 - m;\n"
               "  bool steep1 = abs(g1) >= abs(g2);\n"
               "  float grad = 0.25 * max(abs(g1), abs(g2));\n"
               "  float stp = horz ? r.y : r.x;\n"
               "  float avg;\n"
               "  if (steep1) { stp = -stp; avg = 0.5 * (l1 + m); } else avg = 0.5 * (l2 + m);\n"
               "  vec2 c = uv; if (horz) c.y += 0.5 * stp; else c.x += 0.5 * stp;\n"
               "  vec2 off = horz ? vec2(r.x, 0) : vec2(0, r.y);\n"
               "  vec2 u1 = c - off, u2 = c + off;\n"
               "  float e1 = Lat(u1) - avg, e2 = Lat(u2) - avg;\n"
               "  bool d1 = abs(e1) >= grad, d2 = abs(e2) >= grad;\n"
               "  const float q[11] = float[](1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0);\n"
               "  for (int i = 0; i < 11 && !(d1 && d2); i++) {\n"
               "    if (!d1) { u1 -= off * q[i]; e1 = Lat(u1) - avg; d1 = abs(e1) >= grad; }\n"
               "    if (!d2) { u2 += off * q[i]; e2 = Lat(u2) - avg; d2 = abs(e2) >= grad; }\n"
               "  }\n"
               "  float dist1 = horz ? uv.x - u1.x : uv.y - u1.y, dist2 = horz ? u2.x - uv.x : u2.y - uv.y;\n"
               "  bool near1 = dist1 < dist2;\n"
               "  float span = dist1 + dist2, pix = -min(dist1, dist2) / max(span, 1e-6) + 0.5;\n"
               "  bool ok = ((near1 ? e1 : e2) < 0.0) != (m < avg);\n"
               "  float f = ok ? pix : 0.0;\n"
               "  float la = (2.0 * (n + s + w + e) + nw + ne + sw + se) / 12.0;\n"
               "  float s1 = clamp(abs(la - m) / range, 0.0, 1.0), s2 = (-2.0 * s1 + 3.0) * s1 * s1;\n"
               "  f = max(f, s2 * s2 * 0.75);\n"
               "  vec2 fu = uv; if (horz) fu.y += f * stp; else fu.x += f * stp;\n"
               "  o = vec4(textureLod(src, fu, 0.0).rgb, 1);\n"
               "}\n";
    }
    // FSR 1 RCAS: contrast-adaptive sharpening of the EASU output (same size). a.x = sharpness (exp2(-stops)),
    // b.xy = image size. The lobe is limited so the result stays inside the neighbours' range; noise is damped.
    if (!strcmp(name, "rcas.frag") || !strcmp(name, "dlss_rcas.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void main() {\n"
               "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
               "  //    b\n"
               "  //  d e f\n"
               "  //    h\n"
               "  vec3 b = tap(ip + ivec2(0, -1)), d = tap(ip + ivec2(-1, 0)), e = tap(ip), f = tap(ip + ivec2(1, 0)), h = tap(ip + ivec2(0, 1));\n"
               "  float bL = lum(b), dL = lum(d), eL = lum(e), fL = lum(f), hL = lum(h);\n"
               "  float nz = 0.25 * (bL + dL + fL + hL) - eL;\n"
               "  float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);\n"
               "  nz = 1.0 - 0.5 * clamp(abs(nz) / max(rng, 1.0 / 65536.0), 0.0, 1.0);\n"
               "  vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
               "  vec3 mxPeak = max(vec3(1.0), max(mx4, e));\n"  // (SDR: 1.0; HDR: avoids negative hitMax on >1.0 highlights)
               "  vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1.0 / 65536.0));\n"
               "  vec3 hitMax = (mxPeak - max(mx4, e)) / min(4.0 * mn4 - 4.0 * mxPeak, vec3(-1.0 / 65536.0));\n"
               "  vec3 lobeRGB = max(-hitMin, hitMax);\n"
               "  float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * pc.a.x * nz;\n"
               "  o = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 1.0);\n"
               "}\n";
    }
    if (!strcmp(name, "clear.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, pc.d.x, 1.0);\n"
               "}\n";
    }
    // clear.frag.<f|i|u><index>: writes the push-constant colour to colour target <index>
    if (!strncmp(name, "clear.frag.", 11)) {
        *stage = STAGE_FRAGMENT;
        static __thread char buf[512];
        char k = name[11];
        int idx = atoi(name + 12);
        const char *ty = k == 'i' ? "ivec4" : k == 'u' ? "uvec4" : "vec4";
        const char *cv = k == 'i' ? "floatBitsToInt(pc.c)" : k == 'u' ? "floatBitsToUint(pc.c)" : "pc.c";
        snprintf(buf, sizeof buf,
                 "#version 450\n"
                 "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
                 "layout(location = %d) out %s o;\n"
                 "void main() { o = %s; }\n", idx, ty, cv);
        return buf;
    }
    if (!strcmp(name, "clear.frag.none")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\nvoid main() {}\n";
    }
    return NULL;
}
