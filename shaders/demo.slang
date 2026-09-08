// Both rendering techniques for the demo live in this one file.
//
// Slang allows any number of entry points per module, so the shadow pass and
// the main scene pass share their vertex-input layout, their instance
// transform, and their material constants instead of duplicating them across
// four separate GLSL stage files.
//
// Each entry point declares which techniques it belongs to with a
// [[technique(...)]] annotation, and one entry point may serve several. The
// build extracts these into a .techniques manifest next to the SPIR-V
// (see cmake/ExtractTechniques.cmake); src/shader_catalog.cpp reads it and
// takes stage and existence from the module itself. Adding a pass here needs
// no matching change in C++.
//
//   shadowVertexMain            one draw per cube face
//   shadowMultiviewVertexMain   one draw for all six faces
//   shadowXmit*                 transparent casters, accumulating per-channel
//                               transmittance into the shadow cube's GBA
//   shadowFragmentMain          shared: the two shadow techniques differ only
//                               in their vertex stage
//   sceneVertexMain             shared with the depth prepass, which must
//                               produce exactly the depth the shading pass
//                               will - so both run the very same entry point
//   sceneFragmentMain           ambient + point light + PCF
//   sceneRefract*               the same shading, compositing a blurred copy of
//                               the scene behind a frosted surface
//
// The "depth" technique therefore has a vertex stage and no fragment stage at
// all, which is exactly what a depth-only pass wants.
//
// Slang has no user-defined attribute mechanism that survives into SPIR-V or
// its reflection JSON, so [[technique(...)]] is unknown to slangc; warning
// 31000 is disabled for these files and cmake/ExtractTechniques.cmake validates
// the annotations instead.
//
// Referencing SV_ViewID makes the module declare OpCapability MultiView, which
// is invalid on a device without that feature, so a second variant is compiled
// with -DVSD_NO_MULTIVIEW as a fallback.

// ---------------------------------------------------------------- resources

// Must match SceneUniforms in src/renderer.hpp (std140 layout).
struct SceneUniforms
{
    float4x4 view;
    float4x4 proj;
    float4   cameraPos;   // xyz = eye position
    // One entry per light; kLightCount must match src/config.hpp.
    float4   lightPos[3];    // xyz = light position, w = shadow far plane
    float4   lightColor[3];  // rgb = colour,         w = intensity
    float4   ambient;     // rgb = colour,         w = intensity
    float4   fog;         // rgb = sky colour,     w = density
    float4   params;      // x = const bias, y = normal bias, z = pcf radius, w = tinting on
    float4   frost;       // x = scatter radius scale (0 = no frosted casters),
                          // y = how fast frosting takes over from the sharp tap
    float4   screen;      // xy = 1 / render extent, z = backdrop top mip level,
                          // w = 1 when the backdrop holds this frame's scene
    float4   tonemap;     // x = exposure, y = ColorMode (0 sRGB, 1 scRGB, 2 HDR10)
};

// Must match ShadowUniforms in src/renderer.hpp. Eighteen mat4s go nowhere near
// the 128-byte push constant size Vulkan guarantees, so they live in a uniform
// buffer. Laid out light-major: view / 6 is the light, view % 6 the face.
struct ShadowUniforms
{
    float4x4 faceViewProj[18];
    float4   lightPos[3];   // xyz = that light's position, w = far plane
};

// Must match ShadowPushConstants in src/renderer.hpp.
struct ShadowPushConstants
{
    uint viewIndex;  // non-multiview path only; multiview reads SV_ViewID
};

// The two techniques use disjoint bindings, so each pipeline layout declares
// only what its own entry points touch.
[[vk::binding(0, 0)]] ConstantBuffer<SceneUniforms>  ubo;           // scene
// A cube ARRAY: every light's six faces in one image, so the scene pass reaches
// all of them through one descriptor. Sampled as float4(direction, light).
[[vk::binding(1, 0)]] SamplerCubeArray               shadowCube;    // scene
[[vk::binding(2, 0)]] ConstantBuffer<ShadowUniforms> shadowUbo;     // shadow
// How frosted the widest caster in front of a texel is. Its own image rather
// than a fourth channel of shadowCube, because it needs a MAX blend where the
// transmittance needs a multiplicative one, and Vulkan picks the blend op per
// attachment. Only sampled when ubo.frost.x > 0.
[[vk::binding(4, 0)]] SamplerCubeArray               shadowScatter; // scene
// The opaque scene, resolved and downscaled, for frosted surfaces to look
// through. Only ever read blurred, which is why it is small - see screen.z for
// how far up its mip chain a fully frosted surface reaches.
[[vk::binding(3, 0)]] Sampler2D                      backdrop;      // sceneRefract
// The scene, composited in linear floating point. Only the tonemap pass reads
// it, and only ever one texel per pixel.
[[vk::binding(5, 0)]] Sampler2D                      hdrScene;      // tonemap

[[vk::push_constant]] ConstantBuffer<ShadowPushConstants> pc;      // shadow

static const float kPi = 3.14159265359;

// The transmittance a caster WRITES and the value a receiver DIVIDES BACK OUT
// must agree exactly, or a near-opaque caster shades itself: writing 0.005 and
// dividing by a floored 0.02 leaves it at 25% of its own light. Both clamp with
// this same floor, which also keeps the division away from zero.
static const float kMinTransmittance = 0.02;

// How far above display white the light markers sit. Under the old per-fragment
// tonemap they bypassed the curve entirely; now they go through it like
// everything else, so they have to be genuinely bright to come out bright.
static const float kMarkerEmissive = 6.0;

// Per-channel transmittance of one transparent surface: the fraction of each
// colour channel that survives passing through it. Caster and receiver BOTH
// call this, and the receiver divides its own value straight back out, so the
// two must agree bit for bit or a transparent surface shades itself.
//
// Shadow density has to keep following `transparency` alone, so the albedo is
// normalised to its brightest channel first: only hue and saturation survive,
// and a dark grey pane shadows exactly as a white one does. Then (1 - alpha) is
// the energy that gets through, and lerp(1, tint, alpha) is the filtering it
// picks up on the way - so a barely-there pane barely tints, and a white one
// reduces to the plain (1 - alpha) this used to be. The product is a cheap
// stand-in for Beer-Lambert with absorption proportional to (1 - tint), which
// it matches exactly at tint = 0 and tint = 1 and to within 0.03 between them.
float3 surfaceTransmittance(float3 albedo, float alpha)
{
    float  peak = max(albedo.r, max(albedo.g, albedo.b));
    float3 tint = albedo / max(peak, 1e-4);
    return max((1.0 - alpha) * lerp(float3(1.0), tint, alpha), float3(kMinTransmittance));
}

// ------------------------------------------------------- shared instance data

// A column-major model matrix arrives as four float4 vertex attributes.
// Applying the columns by hand keeps this independent of any matrix storage
// convention, and the instance transform is affine so the fourth row is
// implicitly (0,0,0,1).
struct InstanceTransform
{
    float4 col0;
    float4 col1;
    float4 col2;
    float4 col3;

    float3 transformPoint(float3 p)
    {
        return col0.xyz * p.x + col1.xyz * p.y + col2.xyz * p.z + col3.xyz;
    }

    // Instances use non-uniform scale, so normals need the inverse transpose.
    // The cofactor matrix is that, up to a determinant factor which
    // normalising in the fragment shader cancels anyway.
    float3 transformNormal(float3 n)
    {
        return cross(col1.xyz, col2.xyz) * n.x
             + cross(col2.xyz, col0.xyz) * n.y
             + cross(col0.xyz, col1.xyz) * n.z;
    }
};

// ------------------------------------------------------------ shadow technique

struct ShadowVertexInput
{
    // The distance-only pass needs neither normals nor albedo.
    [[vk::location(0)]] float3 position;
    // Occupies locations 2..5, one per column.
    [[vk::location(2)]] InstanceTransform instance;
};

struct ShadowVaryings
{
    float4 clipPosition : SV_Position;
    [[vk::location(0)]] float3 worldPosition;
    // Which light this view belongs to, carried as its position rather than an
    // index: the fragment stage needs only the position and the far plane, and
    // this way it works the same whether the view came from a push constant or
    // from SV_ViewID.
    [[vk::location(1)]] nointerpolation float4 lightPos;
};

ShadowVaryings shadowTransform(ShadowVertexInput input, uint view)
{
    float3 world = input.instance.transformPoint(input.position);

    ShadowVaryings output;
    output.worldPosition = world;
    output.lightPos      = shadowUbo.lightPos[view / 6];
    output.clipPosition  = mul(shadowUbo.faceViewProj[view], float4(world, 1.0));
    return output;
}

[shader("vertex")]
[[technique("shadow")]]
ShadowVaryings shadowVertexMain(ShadowVertexInput input)
{
    return shadowTransform(input, pc.viewIndex);
}

#ifndef VSD_NO_MULTIVIEW
// One draw instead of six. Only the vertex stage differs between the two
// shadow techniques.
[shader("vertex")]
[[technique("shadowMultiview")]]
ShadowVaryings shadowMultiviewVertexMain(ShadowVertexInput input, uint viewIndex : SV_ViewID)
{
    // SV_ViewID becomes gl_ViewIndex: the driver broadcasts this one draw to
    // every layer, and each invocation learns which light and face it is for.
    return shadowTransform(input, viewIndex);
}
#endif

// Single-channel R32_SFLOAT target. Storing a *radial* distance rather than
// rasteriser depth is what makes one cubemap usable for all six directions.
//
// Shared by both shadow techniques: one entry point, two memberships.
[shader("fragment")]
[[technique("shadow", "shadowMultiview")]]
float shadowFragmentMain(ShadowVaryings input) : SV_Target
{
    return clamp(length(input.worldPosition - input.lightPos.xyz) / input.lightPos.w,
                 0.0, 1.0);
}

// -------------------------------------------------- transmittance technique

// Transparent shadow casters. The shadow cube is R16G16B16A16_SFLOAT whenever
// the scene contains any: R keeps the opaque radial distance exactly as before,
// and GBA accumulate the per-channel product of surfaceTransmittance() over the
// transparent surfaces between the light and the nearest opaque one - so a red
// pane leaves red light through and a blue one blue.
//
// The accumulation is a multiplicative blend (dst = dst * src), so it needs no
// sorting - multiplication commutes. Depth test LESS against the opaque depth
// is what bounds the product to surfaces actually in front of the receiver;
// depth write is off so casters do not hide one another.

struct ShadowXmitVertexInput
{
    [[vk::location(0)]] float3 position;
    // Occupies locations 2..5, one per column.
    [[vk::location(2)]] InstanceTransform instance;
    [[vk::location(6)]] float4 color;  // a = alpha = 1 - transparency
};

// The frosted variant reads one attribute more. Keeping the two apart is not
// tidiness: a vertex stage that passes a varying its fragment stage never reads
// is a pipeline diagnostic, and so is a fragment stage writing to an attachment
// the subpass does not have. A scene of clear glass has neither the blur
// attribute nor the scatter attachment, so it gets the pair that has neither.
struct ShadowXmitFrostVertexInput
{
    [[vk::location(0)]] float3 position;
    [[vk::location(2)]] InstanceTransform instance;
    [[vk::location(6)]] float4 color;
    [[vk::location(8)]] float  blur;   // frosting, 0 = clear glass
};

struct ShadowXmitVaryings
{
    float4 clipPosition : SV_Position;
    // Constant across the instance, so interpolating it would be a lie.
    [[vk::location(0)]] nointerpolation float4 color;  // rgb = albedo, a = alpha
};

struct ShadowXmitFrostVaryings
{
    float4 clipPosition : SV_Position;
    [[vk::location(0)]] nointerpolation float4 color;
    [[vk::location(1)]] nointerpolation float  blur;
};

// Both variants place the caster identically; only what rides along differs.
float4 shadowXmitPosition(InstanceTransform instance, float3 position, uint view)
{
    return mul(shadowUbo.faceViewProj[view], float4(instance.transformPoint(position), 1.0));
}

[shader("vertex")]
[[technique("shadowXmit")]]
ShadowXmitVaryings shadowXmitVertexMain(ShadowXmitVertexInput input)
{
    ShadowXmitVaryings output;
    output.color        = input.color;
    output.clipPosition = shadowXmitPosition(input.instance, input.position, pc.viewIndex);
    return output;
}

[shader("vertex")]
[[technique("shadowXmitFrost")]]
ShadowXmitFrostVaryings shadowXmitFrostVertexMain(ShadowXmitFrostVertexInput input)
{
    ShadowXmitFrostVaryings output;
    output.color        = input.color;
    output.blur         = input.blur;
    output.clipPosition = shadowXmitPosition(input.instance, input.position, pc.viewIndex);
    return output;
}

#ifndef VSD_NO_MULTIVIEW
[shader("vertex")]
[[technique("shadowXmitMultiview")]]
ShadowXmitVaryings shadowXmitMultiviewVertexMain(ShadowXmitVertexInput input,
                                                 uint viewIndex : SV_ViewID)
{
    ShadowXmitVaryings output;
    output.color        = input.color;
    output.clipPosition = shadowXmitPosition(input.instance, input.position, viewIndex);
    return output;
}

[shader("vertex")]
[[technique("shadowXmitFrostMultiview")]]
ShadowXmitFrostVaryings shadowXmitFrostMultiviewVertexMain(ShadowXmitFrostVertexInput input,
                                                           uint viewIndex : SV_ViewID)
{
    ShadowXmitFrostVaryings output;
    output.color        = input.color;
    output.blur         = input.blur;
    output.clipPosition = shadowXmitPosition(input.instance, input.position, viewIndex);
    return output;
}
#endif

// R is masked off by colorWriteMask; GBA are the blend's source factors, so the
// target's GBA are multiplied by this surface's transmittance. Writing R here
// would multiply the distance channel by zero and turn the whole overlap into
// an occluder at distance 0.
[shader("fragment")]
[[technique("shadowXmit", "shadowXmitMultiview")]]
float4 shadowXmitFragmentMain(ShadowXmitVaryings input) : SV_Target
{
    return float4(0.0, surfaceTransmittance(input.color.rgb, input.color.a));
}

// The same transmittance, plus the scatter channel the receiver widens its
// lookup by.
struct ShadowXmitFrostTargets
{
    float4 transmittance : SV_Target0;
    float  scatter       : SV_Target1;
};

[shader("fragment")]
[[technique("shadowXmitFrost", "shadowXmitFrostMultiview")]]
ShadowXmitFrostTargets shadowXmitFrostFragmentMain(ShadowXmitFrostVaryings input)
{
    ShadowXmitFrostTargets output;
    output.transmittance = float4(0.0, surfaceTransmittance(input.color.rgb, input.color.a));
    // MAX-blended, so the frostiest caster in front of a texel wins and the
    // result does not depend on draw order - the same property the transmittance
    // product has, for the same reason.
    output.scatter = input.blur;
    return output;
}

// ------------------------------------------------------------- scene technique

struct SceneVertexInput
{
    [[vk::location(0)]] float3 position;
    [[vk::location(1)]] float3 normal;
    // Occupies locations 2..5, one per column.
    [[vk::location(2)]] InstanceTransform instance;
    [[vk::location(6)]] float4 color;    // rgb = albedo, a = alpha
    [[vk::location(7)]] float4 surface;  // x metallic, y roughness, z emissive, w grid
};

struct SceneVaryings
{
    float4 clipPosition : SV_Position;
    [[vk::location(0)]] float3 worldPosition;
    [[vk::location(1)]] float3 normal;
    [[vk::location(2)]] float4 color;
    [[vk::location(3)]] float4 surface;
};

// Shared with the "depth" technique. A depth prepass is only sound if it writes
// exactly the depth the shading pass computes; running literally the same entry
// point guarantees that, where a separate depth-only shader would merely be
// likely to agree. The depth technique has no fragment stage, so the varyings
// below are simply unused there.
[shader("vertex")]
[[technique("scene", "depth")]]
SceneVaryings sceneVertexMain(SceneVertexInput input)
{
    float3 world = input.instance.transformPoint(input.position);

    SceneVaryings output;
    output.worldPosition = world;
    output.normal        = input.instance.transformNormal(input.normal);
    output.color         = input.color;
    output.surface       = input.surface;
    output.clipPosition  = mul(ubo.proj, mul(ubo.view, float4(world, 1.0)));
    return output;
}

// 20 offset directions (cube corners + face-axis midpoints) for cubemap PCF.
static const float3 kPcfDirections[20] = {
    float3( 1,  1,  1), float3( 1, -1,  1), float3(-1, -1,  1), float3(-1,  1,  1),
    float3( 1,  1, -1), float3( 1, -1, -1), float3(-1, -1, -1), float3(-1,  1, -1),
    float3( 1,  1,  0), float3( 1, -1,  0), float3(-1, -1,  0), float3(-1,  1,  0),
    float3( 1,  0,  1), float3(-1,  0,  1), float3( 1,  0, -1), float3(-1,  0, -1),
    float3( 0,  1,  1), float3( 0, -1,  1), float3( 0, -1, -1), float3( 0,  1, -1)
};

// Returns the fraction of the light that reaches this fragment, per channel:
// 1 = fully lit, 0 = fully shadowed, and anything tinted in between is a
// coloured caster filtering the light on its way here.
//
// `selfTransmittance` is this surface's own surfaceTransmittance(), or 1 if it
// is opaque. A transparent receiver multiplies its own transmittance into GBA
// at its own texels - nothing masks that out - so it would otherwise shade
// itself and a transparency sweep would render as an inverted brightness ramp.
// Dividing it back out makes a single pane exact, and makes the rear of an
// overlapping pair exact too: (T_near * T_far) / T_far = T_near.
float3 shadowFactor(uint light, float3 fragPosition, float3 normal, float ndotl,
                    float3 selfTransmittance)
{
    float farPlane = ubo.lightPos[light].w;

    // Push the lookup off the surface along the normal; this is what kills most
    // of the self-shadowing acne on the large ground plane.
    float3 toFragment = (fragPosition + normal * ubo.params.y) - ubo.lightPos[light].xyz;
    float  distance   = length(toFragment);
    if (distance >= farPlane)
        return float3(1.0);  // outside the shadow map's range

    float current = distance / farPlane;
    // Slope-scaled constant bias, in normalised depth units.
    float bias = ubo.params.x * clamp(1.0 - ndotl, 0.05, 1.0);
    // Keep the filter kernel roughly texel-sized regardless of distance.
    float radius = ubo.params.z * distance;

    // A frosted caster scatters what it transmits, so its shadow has a soft
    // edge - while any opaque shadow in the same view must stay sharp. Those
    // two live in different channels, so they can be filtered differently: the
    // visibility term keeps its 20 narrow taps below, and the tint comes from a
    // mip instead, which is what a scattered signal actually is. Widening the
    // tap loop was the obvious alternative and it does not work: twenty taps
    // across a large radius stamp twenty shifted copies of the caster, and the
    // ghosting is plainly visible.
    //
    // frost.x is 0 unless the scene actually has a frosted caster, and the
    // branch is on a uniform, so clear-glass scenes never pay for this.
    float3 scatteredTint = float3(1.0);
    float  scatterMix    = 0.0;
    if (ubo.frost.x > 0.0)
    {
        // A coarse level of the scatter cube *is* the dilation. Asking level 0
        // along this fragment's own direction would find frosting only inside
        // the caster's footprint, so the soft edge would eat inwards and the
        // shadow would shrink; an average over roughly the widest reach any
        // scattering has falls off smoothly outside the caster instead.
        float dilateLod = log2(max(ubo.frost.x, 1.0));
        float scatter   = shadowScatter.SampleLevel(float4(toFragment, light),
                                                    dilateLod).r;
        if (scatter > 0.0)
        {
            // A blur of r texels is what level log2(r) already holds.
            scatteredTint =
                shadowCube.SampleLevel(float4(toFragment, light),
                                       log2(max(scatter * ubo.frost.x, 1.0))).gba;
            // Ramp in rather than switch: at a whisper of frosting the wide
            // lookup and the sharp tap must agree, or the material would step
            // visibly as blur crosses zero.
            scatterMix = saturate(scatter * ubo.frost.y);
        }
    }

    float3 lit = float3(0.0);
    for (int i = 0; i < 20; ++i)
    {
        // The transmittance rides in the texel the PCF tap already fetches, so
        // partial shadows cost no extra sample and no extra bandwidth.
        // Explicitly level 0: the cube carries a mip chain when frosting is on,
        // and an implicit-LOD fetch would let the opaque shadow soften too.
        float4 tap =
            shadowCube.SampleLevel(float4(toFragment + kPcfDirections[i] * radius, light),
                                   0.0);
        // lerp with 0 is exact, so a scene with no frosted caster takes the
        // sharp tap unchanged.
        float3 tint = lerp(tap.gba, scatteredTint, scatterMix);
        // params.w is 1 only when the cube actually carries transmittance
        // channels. At 0 this is exactly 1.0, which is what keeps opaque-only
        // scenes rendering as they did - and load-bearing, because the cube is
        // then a single-channel format whose GBA read back as (0, 0, 1).
        float3 transmittance =
            lerp(float3(1.0), saturate(tint / selfTransmittance), ubo.params.w);
        lit += step(current - bias, tap.r) * transmittance;
    }
    return lit * (1.0 / 20.0);
}

// Faint 10-unit grid so the huge ground plane reads as a surface, not a void.
float groundGrid(float2 p)
{
    float2 g = abs(frac(p * 0.1 - 0.5) - 0.5) / fwidth(p * 0.1);
    float  line = min(g.x, g.y);
    return 1.0 - 0.35 * (1.0 - min(line, 1.0));
}

// ------------------------------------------------------- Cook-Torrance GGX

// Normal distribution: how much of the surface is oriented towards the half
// vector. This is what turns roughness into a broad or a tight highlight.
float distributionGGX(float ndoth, float roughness)
{
    float a  = roughness * roughness;
    float a2 = a * a;
    float d  = ndoth * ndoth * (a2 - 1.0) + 1.0;
    return a2 / max(kPi * d * d, 1e-6);
}

// Geometry term: microfacets shadowing and masking each other.
float geometrySchlickGGX(float ndotx, float roughness)
{
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return ndotx / max(ndotx * (1.0 - k) + k, 1e-6);
}

float geometrySmith(float ndotv, float ndotl, float roughness)
{
    return geometrySchlickGGX(ndotv, roughness) * geometrySchlickGGX(ndotl, roughness);
}

// Fresnel: reflectance rising towards grazing angles.
float3 fresnelSchlick(float cosTheta, float3 f0)
{
    return f0 + (1.0 - f0) * pow(saturate(1.0 - cosTheta), 5.0);
}

// A two-tone gradient standing in for an environment map: the fog colour below
// the horizon, the ambient sky colour above it. Crude, but it gives reflective
// surfaces something to reflect, which is what makes roughness legible.
float3 environmentColor(float3 direction)
{
    float t = saturate(direction.y * 0.5 + 0.5);
    return lerp(ubo.fog.rgb * 1.5, ubo.ambient.rgb, t) * ubo.ambient.w;
}

// The whole shading model, shared by the plain and the refracting fragment
// stages so a frosted surface is lit exactly as an unfrosted one is - the only
// difference between them is what happens to what is *behind* the surface.
float4 shadeScene(SceneVaryings input)
{
    float3 albedo    = input.color.rgb;
    float  alpha     = input.color.a;
    float  metallic  = saturate(input.surface.x);
    float  roughness = clamp(input.surface.y, 0.03, 1.0);

    if (input.surface.z > 0.5)
    {
        // The little marker cube sitting on the light itself. Emissive, so it
        // is written well above 1: it is a light source, and in an HDR pipeline
        // that is exactly what the extra range is for.
        return float4(albedo * kMarkerEmissive, 1.0);
    }

    float3 N = normalize(input.normal);
    float3 V = normalize(ubo.cameraPos.xyz - input.worldPosition);

    if (input.surface.w > 0.5 && N.y > 0.5)
    {
        albedo *= groundGrid(input.worldPosition.xz);
    }

    // Metals have no diffuse response and tint their reflections; dielectrics
    // reflect a flat 4% and keep their albedo for diffuse.
    float3 diffuseColor = albedo * (1.0 - metallic);
    float3 f0           = lerp(float3(0.04, 0.04, 0.04), albedo, metallic);

    float ndotv = max(dot(N, V), 1e-4);

    // A transparent receiver has to discount its own contribution to the
    // transmittance channels; an opaque one divides by 1. This reads the raw
    // instance colour, not `albedo`: the ground grid darkens the latter, and
    // the caster pass has no grid to darken. It does not depend on the light,
    // so it is computed once outside the loop.
    // 0.999 mirrors Material::isTransparent() in C++ (transparency > 0.001).
    float3 selfTransmittance = (alpha < 0.999)
                                   ? surfaceTransmittance(input.color.rgb, alpha)
                                   : float3(1.0);

    // Every light contributes its own BRDF evaluation and its own shadow
    // lookup, into its own slice of the shadow cube array.
    float3 direct = float3(0.0);
    for (uint light = 0; light < 3; ++light)
    {
        float3 toLight  = ubo.lightPos[light].xyz - input.worldPosition;
        float  distance = length(toLight);
        float3 L        = toLight / max(distance, 1e-4);
        float3 H        = normalize(L + V);

        float ndotl = max(dot(N, L), 0.0);
        float ndoth = max(dot(N, H), 0.0);
        float vdoth = max(dot(V, H), 0.0);

        // Quadratic falloff, tuned so a lamp still reaches across a scene
        // hundreds of units wide instead of dying within a few metres.
        float atten = ubo.lightColor[light].w /
                      (1.0 + 0.014 * distance + 0.0007 * distance * distance);

        float3 shadow =
            (ndotl > 0.0)
                ? shadowFactor(light, input.worldPosition, N, ndotl, selfTransmittance)
                : float3(1.0);

        float  D = distributionGGX(ndoth, roughness);
        float  G = geometrySmith(ndotv, ndotl, roughness);
        float3 F = fresnelSchlick(vdoth, f0);

        float3 specular = (D * G * F) / max(4.0 * ndotv * ndotl, 1e-4);
        float3 kD       = (1.0 - F) * (1.0 - metallic);

        float3 radiance = ubo.lightColor[light].rgb * atten * shadow;
        direct += (kD * diffuseColor / kPi + specular) * radiance * ndotl;
    }

    // Ambient, with a cheap stand-in for an environment map (see below). Metals
    // have no diffuse response at all, so without something to reflect they
    // would read as flat dark blobs and roughness would be invisible.
    float3 ambientFresnel = fresnelSchlick(ndotv, f0);
    float3 ambientTerm    = environmentColor(N) * diffuseColor +
                            environmentColor(reflect(-V, N)) * ambientFresnel *
                                (1.0 - roughness * 0.7);

    // Linear HDR, deliberately un-tonemapped and un-clamped. The curve is
    // applied once, later, to the whole composited image - so the transparent
    // blend below happens in linear light rather than against colour that has
    // already been squashed into [0,1].
    float3 color = ambientTerm + direct;

    // Exponential distance fog fades the plane out instead of ending abruptly.
    // Also linear, and now genuinely so: it used to blend towards the sky colour
    // *after* the tonemap, which is not a physical mix of anything.
    float viewDistance = length(ubo.cameraPos.xyz - input.worldPosition);
    float fogAmount    = 1.0 - exp(-ubo.fog.w * viewDistance);
    color = lerp(color, ubo.fog.rgb, clamp(fogAmount, 0.0, 1.0));

    return float4(color, alpha);
}

[shader("fragment")]
[[technique("scene")]]
float4 sceneFragmentMain(SceneVaryings input) : SV_Target
{
    return shadeScene(input);
}

// ---------------------------------------------------- refraction technique

// Frosting also scatters what passes *through* the surface, so a frosted pane
// shows a blurred version of whatever is behind it. That needs the scene behind
// the surface as a texture, which the plain blend does not have.
//
// The saving grace is that the blurred half is the ONLY half that needs one.
// The sharp view through clear glass still arrives as the framebuffer's own
// dst through the hardware blend, exactly as before, so the texture is only
// ever read blurred - and something only ever read blurred can be small. The
// backdrop is the opaque scene at half width and height with a mip chain, and
// the frosting picks the level.

struct SceneRefractVertexInput
{
    [[vk::location(0)]] float3 position;
    [[vk::location(1)]] float3 normal;
    // Occupies locations 2..5, one per column.
    [[vk::location(2)]] InstanceTransform instance;
    [[vk::location(6)]] float4 color;
    [[vk::location(7)]] float4 surface;
    [[vk::location(8)]] float  blur;
};

// The scene varyings plus the frosting. Flat rather than nesting SceneVaryings,
// because a struct member carrying its own [[vk::location]] inside another
// struct is what Slang rejects as mixing implicit and explicit bindings.
struct SceneRefractVaryings
{
    float4 clipPosition : SV_Position;
    [[vk::location(0)]] float3 worldPosition;
    [[vk::location(1)]] float3 normal;
    [[vk::location(2)]] float4 color;
    [[vk::location(3)]] float4 surface;
    [[vk::location(4)]] nointerpolation float blur;
};

[shader("vertex")]
[[technique("sceneRefract")]]
SceneRefractVaryings sceneRefractVertexMain(SceneRefractVertexInput input)
{
    float3 world = input.instance.transformPoint(input.position);

    SceneRefractVaryings output;
    output.worldPosition = world;
    output.normal        = input.instance.transformNormal(input.normal);
    output.color         = input.color;
    output.surface       = input.surface;
    output.blur          = input.blur;
    output.clipPosition  = mul(ubo.proj, mul(ubo.view, float4(world, 1.0)));
    return output;
}

[shader("fragment")]
[[technique("sceneRefract")]]
float4 sceneRefractFragmentMain(SceneRefractVaryings input) : SV_Target
{
    SceneVaryings shading;
    shading.clipPosition  = input.clipPosition;
    shading.worldPosition = input.worldPosition;
    shading.normal        = input.normal;
    shading.color         = input.color;
    shading.surface       = input.surface;

    // Lit exactly as any other surface. Frosting changes what is behind the
    // glass, not the glass itself.
    float4 shaded = shadeScene(shading);
    float  alpha  = shaded.a;

    float blur = saturate(input.blur) * ubo.screen.w;

    // SV_Position is in pixels here, so this is the fragment's own place on
    // screen - the backdrop is a screen-space copy, not a reprojection, so a
    // thick pane does not refract what is behind it sideways. It scatters.
    float2 uv     = input.clipPosition.xy * ubo.screen.xy;
    float3 behind = backdrop.SampleLevel(uv, blur * ubo.screen.z).rgb;

    // Premultiplied output, so the blend can take the sharp half from dst and
    // the blurred half from the texture in one operation:
    //     final = a*shaded + (1-a) * [ (1-blur)*dst + blur*behind ]
    // is exactly srcColor = ONE, dstColor = ONE_MINUS_SRC_ALPHA over this.
    return float4(alpha * shaded.rgb + (1.0 - alpha) * blur * behind,
                  1.0 - (1.0 - alpha) * (1.0 - blur));
}

// ------------------------------------------------------- tonemap technique

// The whole scene arrives here as linear floating point: lighting, fog and the
// transparent blend have all happened in HDR, and nothing has been clamped. All
// that is left is to encode it for whatever the swapchain is.
//
// Doing it here rather than per fragment is not a refactor for its own sake.
// Compositing transparency against colour that has already been through a
// tonemap curve blends in the wrong space, and it is why a bright highlight
// behind glass used to lose its punch twice over.

// Scene units where 1.0 is display white.
static const float kHdrPeak = 8.0;
// What display white is worth in nits when the swapchain is absolute (HDR10).
static const float kReferenceWhiteNits = 200.0;

// Rec.709 primaries to Rec.2020, rows first - a local constant, so the module's
// column-major storage layout does not enter into it.
static const float3x3 kRec709ToRec2020 = {
    0.627404, 0.329283, 0.043313,
    0.069097, 0.919540, 0.011362,
    0.016391, 0.088013, 0.895595,
};

// SMPTE ST.2084 "PQ": the HDR10 transfer function. Input is normalised so that
// 1.0 means 10000 nits.
float3 encodePq(float3 luminance)
{
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;

    float3 shaped = pow(saturate(luminance), m1);
    return pow((c1 + c2 * shaped) / (1.0 + c3 * shaped), m2);
}

struct TonemapVaryings
{
    float4 clipPosition : SV_Position;
    [[vk::location(0)]] float2 uv;
};

struct TonemapVertexInput
{
    // Already in clip space; the three vertices live at the end of the shared
    // vertex buffer. Deriving them from SV_VertexID instead would be tidier but
    // pulls in the shaderDrawParameters device feature, because HLSL defines
    // SV_VertexID relative to the draw's base vertex and Slang emits the
    // subtraction that needs it.
    [[vk::location(0)]] float3 position;
};

[shader("vertex")]
[[technique("tonemap")]]
TonemapVaryings tonemapVertexMain(TonemapVertexInput input)
{
    TonemapVaryings output;
    output.clipPosition = float4(input.position, 1.0);
    output.uv           = input.position.xy * 0.5 + 0.5;
    return output;
}

[shader("fragment")]
[[technique("tonemap")]]
float4 tonemapFragmentMain(TonemapVaryings input) : SV_Target
{
    float3 hdr = hdrScene.SampleLevel(input.uv, 0.0).rgb * ubo.tonemap.x;
    uint   mode = (uint)(ubo.tonemap.y + 0.5);

    if (mode == 0)
    {
        // sRGB. Everything has to fit in [0,1], so the Reinhard curve that used
        // to run per fragment runs here instead - once, over the composite. The
        // swapchain format is _SRGB, so the hardware does the gamma encode.
        return float4(hdr / (hdr + float3(1.0)), 1.0);
    }

    // Both HDR paths skip the curve. That is the point of them: highlights that
    // Reinhard would have compressed towards white stay bright instead, and the
    // display is what runs out of range, not the framebuffer.
    float3 open = min(hdr, float3(kHdrPeak));

    if (mode == 1)
    {
        // scRGB: linear, Rec.709 primaries, 1.0 is display white and anything
        // above it is headroom the compositor keeps.
        return float4(open, 1.0);
    }

    // HDR10: Rec.2020 primaries, and PQ, which is absolute - so display white
    // has to be given a value in nits before the curve can mean anything.
    float3 rec2020 = mul(kRec709ToRec2020, open);
    return float4(encodePq(rec2020 * (kReferenceWhiteNits / 10000.0)), 1.0);
}
