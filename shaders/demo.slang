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

// ------------------------------------------------------------ clip space

// Every vertex stage hands its clip position through here. Vulkan's clip
// space y points down and WebGPU's points up (the projection is built for
// Vulkan), so the browser build (-DVSD_WEB, WGSL) negates y: every target -
// the shadow cube faces included - then holds exactly the image Vulkan puts
// there, and nothing that samples one has to know which API drew it. Both
// APIs judge winding in framebuffer space, so the front faces stay the same.
float4 toTargetClip(float4 clip)
{
#ifdef VSD_WEB
    clip.y = -clip.y;
#endif
    return clip;
}

// ---------------------------------------------------------------- resources

// Must match SceneUniforms in src/renderer.hpp (std140 layout).
struct SceneUniforms
{
    float4x4 view;
    float4x4 proj;
    float4   cameraPos;   // xyz = eye position
    // Sized for kMaxLights in src/config.hpp; `lights` says how many are live.
    float4   lightPos[8];    // xyz = light position, w = shadow far plane
    float4   lightColor[8];  // rgb = colour,         w = intensity
    float4   ambient;     // rgb = colour,         w = intensity
    float4   fog;         // rgb = sky colour,     w = density
    float4   params;      // x = const bias, y = normal bias, z = pcf radius, w = tinting on
    float4   frost;       // x = scatter radius scale (0 = no frosted casters),
                          // y = how fast frosting takes over from the sharp tap
    float4   screen;      // xy = 1 / render extent, z = backdrop top mip level,
                          // w = 1 when the backdrop holds this frame's scene
    float4   tonemap;     // x = exposure, y = ColorMode (0 sRGB, 1 scRGB, 2 HDR10)
    float4   lights;      // x = live light count, y = how many of the first ones cast shadows
};

// Must match ShadowUniforms in src/renderer.hpp. Up to 48 mat4s go nowhere near
// the 128-byte push constant size Vulkan guarantees, so they live in a uniform
// buffer. Laid out light-major: view / 6 is the light, view % 6 the face.
struct ShadowUniforms
{
    float4x4 faceViewProj[48];
    float4   lightPos[8];   // xyz = that light's position, w = far plane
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

// ------------------------------------------------ depth of field resources

// Must match DofUniforms in src/renderer.hpp (std140, 2704 bytes) and the
// constants in src/dof_lens.hpp. A block of its own rather than more fields in
// SceneUniforms, which every scene shader reads.
struct DofUniforms
{
    float4 lens;       // x = K (px), y = focus distance (m), z = radius cap (full px), w = debug view
    float4 depth;      // x = proj[3][2], y = proj[2][2], z = MSAA sample count, w = tile size (half px)
    float4 halfRes;    // xy = half extent, zw = 1 / half extent
    float4 fullRes;    // xy = full extent, zw = 1 / full extent
    float4 tiles;      // xy = tile extent
    float4 taps[164];  // xy = offset in radii (uv orientation), z = ring radius, w = area weight
};

// Only the depth-of-field techniques reach these, so no other pipeline layout
// sees them, and the renderer lists those techniques only when it built them.
[[vk::binding(6, 0)]]  ConstantBuffer<DofUniforms> dofUbo;         // dof*, tonemapDof*
// The scene's own depth, kept by the depth-of-field twin of the scene pass and
// read in DEPTH_STENCIL_READ_ONLY_OPTIMAL. Only the variant matching the MSAA
// mode is in the layout.
[[vk::binding(7, 0)]]  Texture2DMS<float>          sceneDepthMs;   // dofPrefilterMs, tonemapDofMs
[[vk::binding(8, 0)]]  Texture2D<float>            sceneDepth;     // dofPrefilterSingle, tonemapDofSingle
[[vk::binding(9, 0)]]  Texture2D<float4>           dofPrefilter;   // rgb, a = front-most CoC (half px)
[[vk::binding(10, 0)]] Texture2D<float>            dofTileRows;    // horizontal max of the near radius
[[vk::binding(11, 0)]] Texture2D<float>            dofTileMax;     // near radius, dilated, per tile
[[vk::binding(12, 0)]] Texture2D<float4>           dofNearGather;  // premultiplied
[[vk::binding(13, 0)]] Texture2D<float4>           dofFarGather;   // a = signed CoC (half px)
[[vk::binding(14, 0)]] Texture2D<float4>           dofNearLayer;
[[vk::binding(15, 0)]] Texture2D<float4>           dofFarLayer;
// The one new sampler: bilinear, clamped. Every point read is a Load instead,
// which needs no sampler, and that keeps the fragment stage's sampler count low.
[[vk::binding(16, 0)]] SamplerState                dofLinear;      // dofGather, dofFill

[[vk::push_constant]] ConstantBuffer<ShadowPushConstants> pc;      // shadow

// ----------------------------------------------------------- material textures

// Set 1 is per material rather than per frame, and it is bound again for every
// draw. That split is forced: without VK_EXT_descriptor_indexing a descriptor
// index has to be dynamically uniform, so an instanced draw cannot let each
// instance pick its own maps out of an array. One set per material, one draw
// per material, and the batching in scene.cpp is keyed to match.

// Slot order, shared with MaterialTextures::Slot in src/scene.hpp and with the
// binding numbers below - all three are the same list, and it is written out
// once per language because neither can include the other.
static const uint kSlotBaseColor         = 0;
static const uint kSlotMetallicRoughness = 1;
static const uint kSlotNormal            = 2;
static const uint kSlotOcclusion         = 3;
static const uint kSlotEmissive          = 4;
static const uint kSlotCount             = 5;

// Must match MaterialUniforms in src/renderer.hpp.
struct MaterialUniforms
{
    // KHR_texture_transform, per slot: xy = scale, zw = offset.
    float4 uvTransform[kSlotCount];
    // x = which TEXCOORD set this slot reads, y = 1 when it has a map at all.
    // Both are constant across a draw, so the branches they drive are uniform
    // control flow - which matters, because one of them contains ddx/ddy.
    float4 uvControl[kSlotCount];
    float4 emissive;  // rgb = emissive factor; the map, if any, multiplies it
    float4 scales;    // x = normal scale, y = occlusion strength
};

[[vk::binding(0, 1)]] ConstantBuffer<MaterialUniforms> material;
[[vk::binding(1, 1)]] Sampler2D baseColorMap;
[[vk::binding(2, 1)]] Sampler2D metallicRoughnessMap;
[[vk::binding(3, 1)]] Sampler2D normalMap;
[[vk::binding(4, 1)]] Sampler2D occlusionMap;
[[vk::binding(5, 1)]] Sampler2D emissiveMap;

// A slot's texture coordinate: its own choice of set, through its own
// transform. An absent slot still resolves to something samplable - the
// renderer fills it with a 1x1 default - so this needs no guard of its own.
float2 materialUv(uint slot, float4 uv)
{
    float2 source = material.uvControl[slot].x > 0.5 ? uv.zw : uv.xy;
    return source * material.uvTransform[slot].xy + material.uvTransform[slot].zw;
}

bool hasMap(uint slot)
{
    return material.uvControl[slot].y > 0.5;
}

// Normal mapping without vertex tangents. glTF only guarantees TANGENT when it
// feels like it - the helmet's one normal-mapped mesh supplies none, the
// watch's band does - and this vertex format carries none either way, so the
// tangent frame is recovered from how the surface position and the texture
// coordinate change across the triangle. That is the same information a baked
// tangent encodes, and it costs an attribute and a varying less to carry.
//
// Degenerate cases are real: a primitive whose UVs are all zero gives a frame
// with no length at all, and normalizing that would turn the surface black.
float3 applyNormalMap(float3 N, float3 worldPosition, float2 uv, float3 tangentNormal)
{
    float3 dp1  = ddx(worldPosition);
    float3 dp2  = ddy(worldPosition);
    float2 duv1 = ddx(uv);
    float2 duv2 = ddy(uv);

    float3 dp2perp = cross(dp2, N);
    float3 dp1perp = cross(N, dp1);
    float3 T       = dp2perp * duv1.x + dp1perp * duv2.x;
    float3 B       = dp2perp * duv1.y + dp1perp * duv2.y;

    float longest = max(dot(T, T), dot(B, B));
    if (longest < 1e-12) return N;

    float invMax = rsqrt(longest);
    return normalize(tangentNormal.x * T * invMax + tangentNormal.y * B * invMax +
                     tangentNormal.z * N);
}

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
    output.clipPosition  = toTargetClip(mul(shadowUbo.faceViewProj[view], float4(world, 1.0)));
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
#ifdef VSD_WEB
// WebGPU wants a fragment output with at least as many components as the
// target has, write mask or not, and the cube is RGBA16F with transmittance.
// The mask still writes R alone.
float4 shadowFragmentMain(ShadowVaryings input) : SV_Target
{
    return float4(clamp(length(input.worldPosition - input.lightPos.xyz) / input.lightPos.w,
                        0.0, 1.0), 0.0, 0.0, 0.0);
}
#else
float shadowFragmentMain(ShadowVaryings input) : SV_Target
{
    return clamp(length(input.worldPosition - input.lightPos.xyz) / input.lightPos.w,
                 0.0, 1.0);
}
#endif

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
    return toTargetClip(
        mul(shadowUbo.faceViewProj[view], float4(instance.transformPoint(position), 1.0)));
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
    [[vk::location(9)]] float4 uv;       // xy = TEXCOORD_0, zw = TEXCOORD_1
};

struct SceneVaryings
{
    float4 clipPosition : SV_Position;
    [[vk::location(0)]] float3 worldPosition;
    [[vk::location(1)]] float3 normal;
    [[vk::location(2)]] float4 color;
    [[vk::location(3)]] float4 surface;
    [[vk::location(4)]] float4 uv;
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
    output.uv            = input.uv;
    output.clipPosition  = toTargetClip(mul(ubo.proj, mul(ubo.view, float4(world, 1.0))));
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

    // The material's maps, over the constants the instance already carries.
    // Each map MULTIPLIES its factor rather than replacing it, which is what
    // glTF specifies and is also why an untextured material needs no special
    // case here: its default set has every factor at 1 and every `hasMap`
    // false, so this whole block is a handful of uniform branches not taken.
    float  occlusion = 1.0;
    float3 emissive  = material.emissive.rgb;

    if (hasMap(kSlotBaseColor))
    {
        float4 sampled = baseColorMap.Sample(materialUv(kSlotBaseColor, input.uv));
        albedo *= sampled.rgb;
        // Only where the surface was already transparent. glTF's OPAQUE alpha
        // mode ignores base colour alpha outright, and this renderer decides
        // opaque-versus-blended when the scene is built - so folding a map's
        // alpha in unconditionally would make an opaque draw see-through with
        // no blending behind it to make sense of it. 0.999 is the same
        // threshold Material::isTransparent() uses.
        if (alpha < 0.999) alpha *= sampled.a;
    }

    if (hasMap(kSlotMetallicRoughness))
    {
        // glTF packs roughness in green and metalness in blue, deliberately
        // leaving red free for the occlusion map to share the same image.
        float3 sampled = metallicRoughnessMap.Sample(
                             materialUv(kSlotMetallicRoughness, input.uv)).rgb;
        roughness = clamp(roughness * sampled.g, 0.03, 1.0);
        metallic  = saturate(metallic * sampled.b);
    }

    if (hasMap(kSlotNormal))
    {
        float3 tangentNormal =
            normalMap.Sample(materialUv(kSlotNormal, input.uv)).rgb * 2.0 - 1.0;
        tangentNormal.xy *= material.scales.x;
        N = applyNormalMap(N, input.worldPosition,
                           materialUv(kSlotNormal, input.uv), tangentNormal);
    }

    if (hasMap(kSlotOcclusion))
    {
        float sampled = occlusionMap.Sample(materialUv(kSlotOcclusion, input.uv)).r;
        occlusion = lerp(1.0, sampled, material.scales.y);
    }

    if (hasMap(kSlotEmissive))
    {
        emissive *= emissiveMap.Sample(materialUv(kSlotEmissive, input.uv)).rgb;
    }

    // Metals have no diffuse response and tint their reflections; dielectrics
    // reflect a flat 4% and keep their albedo for diffuse.
    float3 diffuseColor = albedo * (1.0 - metallic);
    float3 f0           = lerp(float3(0.04, 0.04, 0.04), albedo, metallic);

    // After the normal map, not before: N is what the surface faces now.
    float ndotv = max(dot(N, V), 1e-4);

    // A transparent receiver has to discount its own contribution to the
    // transmittance channels; an opaque one divides by 1. This reads the raw
    // instance colour and the raw instance alpha - not `albedo`, which the
    // ground grid darkens, and not the `alpha` above, which the base colour
    // map's own alpha has already modulated. The caster pass wrote neither: it
    // has no grid, and its layout has no set 1 to sample a map from. What a
    // caster writes and what a receiver divides back out have to agree exactly
    // or the surface shades itself, so this is the one place the map must not
    // be allowed in. It does not depend on the light, so it is computed once
    // outside the loop.
    // 0.999 mirrors Material::isTransparent() in C++ (transparency > 0.001).
    float3 selfTransmittance = (input.color.a < 0.999)
                                   ? surfaceTransmittance(input.color.rgb, input.color.a)
                                   : float3(1.0);

    // Every light contributes its own BRDF evaluation; each shadow-casting
    // one also its own lookup, into its own slice of the shadow cube array.
    uint lightCount       = (uint)ubo.lights.x;
    uint shadowLightCount = (uint)ubo.lights.y;
    float3 direct = float3(0.0);
    for (uint light = 0; light < lightCount; ++light)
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
            (ndotl > 0.0 && light < shadowLightCount)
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
    // Baked occlusion darkens the indirect term only. It is a record of what
    // the geometry hides from the surroundings, and the direct lights are
    // already shadowed by the geometry itself - applying it to them as well
    // would count the same occlusion twice.
    ambientTerm *= occlusion;

    // Linear HDR, deliberately un-tonemapped and un-clamped. The curve is
    // applied once, later, to the whole composited image - so the transparent
    // blend below happens in linear light rather than against colour that has
    // already been squashed into [0,1].
    float3 color = ambientTerm + direct + emissive;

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
    [[vk::location(9)]] float4 uv;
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
    [[vk::location(4)]] float4 uv;
    [[vk::location(5)]] nointerpolation float blur;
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
    output.uv            = input.uv;
    output.blur          = input.blur;
    output.clipPosition  = toTargetClip(mul(ubo.proj, mul(ubo.view, float4(world, 1.0))));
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
    shading.uv            = input.uv;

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
[[technique("tonemap", "dofPrefilterMs", "dofPrefilterSingle", "dofTileRows", "dofTileMax", "dofGather", "dofFill", "tonemapDofMs", "tonemapDofSingle")]]
TonemapVaryings tonemapVertexMain(TonemapVertexInput input)
{
    TonemapVaryings output;
    output.clipPosition = toTargetClip(float4(input.position, 1.0));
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

// ---------------------------------------------------------- depth of field

// A thin lens gives every pixel a signed circle of confusion (CoC) from the
// scene's depth: a radius in pixels, negative in front of the focus plane. The
// blur is a gather at half resolution, split into a near field that may spill
// over sharp things behind it and a far field that must not bleed onto what is
// in front of it:
//
//   prefilter  full -> half, colour weighted against sparkle, front-most CoC
//   tile rows  \ the near radius, max-dilated over 24 px tiles so a disc can
//   tile max   / reach pixels outside its own silhouette
//   gather     ring-table taps into two layers (near premultiplied, far)
//   fill       a small tent that hides the rings
//   composite  full res, inside the tonemap pass
//
// Units: everything computed at full resolution is in full-res pixels, every
// half-res texel stores half-res pixels. The prefilter's output is the one
// place that halves a CoC, the composite's far test the one place that doubles it.
//
// `half`, `near` and `far` are reserved words in this syntax family, hence
// halfRes, nearField and farField.

static const int   kDofTileSize      = 24;   // half px; see kDofTileSize in dof_lens.hpp
static const float kDofRingSpacing   = 6.0;  // half px between rings
static const int   kDofTableStart[5] = { 0, 0, 9, 34, 83 };
// Colour is clamped to this luma before blurring, and weighted down smoothly
// above the knee, so one hot texel does not become a flickering disc.
static const float kDofColourClamp   = 64.0;
static const float kDofSparkleKnee   = 16.0;

float dofViewDepth(float d) { return dofUbo.depth.x / (d + dofUbo.depth.y); }

// Signed radius in FULL-res pixels; negative in front of the focus plane.
float dofSignedCoc(float d)
{
    float z = dofViewDepth(d);
    return clamp(dofUbo.lens.x * (z - dofUbo.lens.y) / z, -dofUbo.lens.z, dofUbo.lens.z);
}

// A one-pixel soft edge: 1 well inside a disc of radius `reach`, 0 beyond it.
float dofSpread(float dist, float reach) { return saturate(reach - dist + 1.0); }
int   dofRingCount(float radius) { return clamp(int(ceil(radius / kDofRingSpacing)), 1, 4); }
int   dofTapCount(int rings)     { return 1 + 4 * rings * (rings + 1); }
float dofLuma(float3 c)          { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// How many taps of an n-ring table a sample's disc of radius `coc` covers, with
// dofSpread's soft edge. Ring k sits at k*R/(n+0.5) and its weights sum to 8k,
// so this is exact for any blade count. Dividing a sample's weight by it is
// what makes a uniform near region sum to exactly 1 even when its CoC is
// smaller than the tile's radius. Mirrors tapsWithin() in dof_lens.hpp.
float dofTapsWithin(float R, int rings, float coc)
{
    float n = 1.0;  // the centre tap: spread(0, coc) = 1 for coc >= 0
    for (int k = 1; k <= rings; ++k)
        n += float(8 * k) * dofSpread(float(k) * R / (float(rings) + 0.5), coc);
    return n;
}

// Exponent bits all ones = Inf or NaN. Integer arithmetic on purpose: MoltenVK
// compiles this module with Metal fast math (no float-controls modes are
// declared), which may fold isnan/isinf to false; it cannot fold a bit test.
bool dofFinite(float x) { return (bit_cast<uint>(x) & 0x7F800000u) != 0x7F800000u; }

// NEAREST through the existing combined sampler, at an exact texel centre.
float3 dofSharpTexel(int2 p)
{
    return hdrScene.SampleLevel((float2(p) + 0.5) * dofUbo.fullRes.zw, 0.0).rgb;
}

// The two ways the scene depth can be bound. Each entry point below is a
// concrete wrapper around a generic body, so each variant reaches exactly one
// of the two depth bindings.
interface IDofDepth
{
    static float nearestDepth(int2 pixel);  // min over samples: thin foreground edges stay near
    // x = mean signed CoC over samples, like the resolved colour; y = mean |CoC|.
    // They differ only where one pixel holds samples on both sides of focus.
    static float2 cocStats(int2 pixel);
}

struct DofDepthMs : IDofDepth
{
    static float nearestDepth(int2 pixel)
    {
        int   n = int(dofUbo.depth.z);
        float d = 1.0;
        for (int i = 0; i < n; ++i) d = min(d, sceneDepthMs.Load(pixel, i));
        return d;
    }
    static float2 cocStats(int2 pixel)
    {
        int    n   = int(dofUbo.depth.z);
        float2 sum = float2(0.0);
        for (int i = 0; i < n; ++i)
        {
            float c = dofSignedCoc(sceneDepthMs.Load(pixel, i));
            sum += float2(c, abs(c));
        }
        return sum / float(n);
    }
}

struct DofDepthSingle : IDofDepth
{
    static float nearestDepth(int2 pixel) { return sceneDepth.Load(int3(pixel, 0)); }
    static float2 cocStats(int2 pixel)
    {
        float c = dofSignedCoc(sceneDepth.Load(int3(pixel, 0)));
        return float2(c, abs(c));
    }
}

// ---- prefilter: full -> half, a = front-most CoC in HALF px
float4 dofPrefilterBody<D : IDofDepth>(float2 fragCoord)
{
    int2   h        = int2(fragCoord);
    int2   lastFull = int2(dofUbo.fullRes.xy) - 1;
    float3 colour[4];
    float  coc[4];
    float  front = dofUbo.lens.z;
    for (int i = 0; i < 4; ++i)
    {
        int2   q = min(h * 2 + int2(i & 1, i >> 1), lastFull);
        float3 c = dofSharpTexel(q);
        if (!(dofFinite(c.r) && dofFinite(c.g) && dofFinite(c.b))) c = float3(0.0);
        c = max(c, float3(0.0));
        float l = dofLuma(c);
        if (l > kDofColourClamp) c *= kDofColourClamp / l;
        colour[i] = c;
        coc[i]    = dofSignedCoc(D.nearestDepth(q));
        front     = min(front, coc[i]);
    }
    // Karis-style weights, softened, against sparkle; and a CoC-similarity term
    // that keeps background colour out of a texel whose CoC is the foreground's.
    // The front texel has similarity 1, so the sum is never zero.
    float3 sum  = float3(0.0);
    float  wsum = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        float karis   = 1.0 / (1.0 + dofLuma(colour[i]) / kDofSparkleKnee);
        float similar = saturate(1.0 - abs(coc[i] - front) / max(1.0, 0.5 * abs(front)));
        sum  += colour[i] * (karis * similar);
        wsum += karis * similar;
    }
    return float4(sum / max(wsum, 1e-6), front * 0.5);  // the single full -> half conversion
}

[shader("fragment")]
[[technique("dofPrefilterMs")]]
float4 dofPrefilterMsMain(TonemapVaryings input) : SV_Target
{
    return dofPrefilterBody<DofDepthMs>(input.clipPosition.xy);
}

[shader("fragment")]
[[technique("dofPrefilterSingle")]]
float4 dofPrefilterSingleMain(TonemapVaryings input) : SV_Target
{
    return dofPrefilterBody<DofDepthSingle>(input.clipPosition.xy);
}

// ---- tiles: the near radius (-CoC, clamped at 0), max over a 3x3 block of
// tiles around each tile, separably. First x = tile column, y = half-res row;
// then x = tile column, y = tile row.
[shader("fragment")]
[[technique("dofTileRows")]]
float dofTileRowsMain(TonemapVaryings input) : SV_Target
{
    int2  t  = int2(input.clipPosition.xy);
    int   x0 = max((t.x - 1) * kDofTileSize, 0);
    int   x1 = min((t.x + 2) * kDofTileSize, int(dofUbo.halfRes.x)) - 1;
    float r  = 0.0;
    for (int x = x0; x <= x1; ++x) r = max(r, -dofPrefilter.Load(int3(x, t.y, 0)).a);
    return r;
}

[shader("fragment")]
[[technique("dofTileMax")]]
float dofTileMaxMain(TonemapVaryings input) : SV_Target
{
    int2  t  = int2(input.clipPosition.xy);
    int   y0 = max((t.y - 1) * kDofTileSize, 0);
    int   y1 = min((t.y + 2) * kDofTileSize, int(dofUbo.halfRes.y)) - 1;
    float r  = 0.0;
    for (int y = y0; y <= y1; ++y) r = max(r, dofTileRows.Load(int3(t.x, y, 0)));
    return r;
}

// ---- gather: half -> near (premultiplied) + far (a = centre CoC)
struct DofLayers
{
    float4 nearField : SV_Target0;
    float4 farField  : SV_Target1;
};

// The [require] sits BEFORE [[technique]]: ExtractTechniques takes the first
// call-shaped token after the annotation as the entry point's name.
[shader("fragment")]
#ifndef VSD_WEB
[require(spvImageGatherExtended)]
#endif
[[technique("dofGather")]]
DofLayers dofGatherMain(TonemapVaryings input)
{
    int2   p    = int2(input.clipPosition.xy);
    float2 uv   = input.clipPosition.xy * dofUbo.halfRes.zw;
    float  tile = dofTileMax.Load(int3(p / kDofTileSize, 0));
    float4 c0   = dofPrefilter.Load(int3(p, 0));

    DofLayers o;
    o.nearField = float4(0.0);  // literal zero: the composite's in-focus test relies on it
    o.farField  = c0;
    bool doNear = tile >= 0.25;
    bool doFar  = abs(c0.a) >= 0.5;
    if (!doNear && !doFar) return o;  // two fetches for most in-focus pixels

    if (doNear)
    {
        // Gather with the tile's radius: any disc that can reach this pixel
        // is no larger. Each sample counts where its own disc reaches.
        float  R     = tile;
        int    rings = dofRingCount(R);
        int    first = kDofTableStart[rings];
        int    count = dofTapCount(rings);
        float3 sum   = float3(0.0);
        float  wsum  = 0.0;
        for (int i = 0; i < count; ++i)
        {
            float4 t  = dofUbo.taps[first + i];
            float4 s  = dofPrefilter.SampleLevel(dofLinear, uv + t.xy * R * dofUbo.halfRes.zw, 0.0);
            float  cs = -s.a;
            // Share the sample's energy among the taps its disc actually covers.
            // tapsWithin >= 1 wherever the in-focus factor is non-zero.
            float  w  = dofSpread(t.z * R, cs) * saturate((cs - 0.25) * 2.0) * t.w
                      / dofTapsWithin(R, rings, max(cs, 0.0));
            sum  += s.rgb * w;
            wsum += w;
        }
        float a = saturate(wsum);
        o.nearField = wsum > 0.0 ? float4(sum / wsum * a, a) : float4(0.0);
    }

    if (doFar)
    {
        float  R       = min(abs(c0.a), 0.5 * dofUbo.lens.z);
        bool   inpaint = c0.a < 0.0;  // a near pixel: fill in what is behind it
        int    rings   = dofRingCount(R);
        int    first   = kDofTableStart[rings];
        int    count   = dofTapCount(rings);
        float3 sum     = float3(0.0);
        float  wsum    = 0.0;
        for (int i = 0; i < count; ++i)
        {
            float4 t    = dofUbo.taps[first + i];
            float2 tuv  = uv + t.xy * R * dofUbo.halfRes.zw;
            float3 rgb  = c0.rgb;
            float  cmin = c0.a;  // the centre tap is an exact texel: nothing blended
            if (i > 0)
            {
                rgb = dofPrefilter.SampleLevel(dofLinear, tuv, 0.0).rgb;
                // The four texels that colour came from, unblended. A blended CoC
                // lies at a silhouette: 40% foreground at -3.3 over sky at +2.4
                // reads +0.1, passes a sign test and takes the largest weight.
                float4 texels = dofPrefilter.GatherAlpha(dofLinear, tuv);
                cmin = min(min(texels.x, texels.y), min(texels.z, texels.w));
            }
            if (cmin < 0.0) continue;  // any foreground in it: the near layer's job
            // Inpainting averages the background plainly. Otherwise the tap's
            // least-blurred texel decides both how far it reaches and its weight,
            // so a sharp texel spreads no further than dofSpread's soft edge.
            float w = inpaint ? t.w
                              : dofSpread(t.z * R, min(cmin, R)) * t.w / max(cmin * cmin, 0.25);
            sum  += rgb * w;
            wsum += w;
        }
        o.farField = wsum > 1e-6 ? float4(sum / wsum, c0.a) : c0;
    }
    return o;
}

// ---- fill: 3x3 tent at half the ring pitch; near plain, far bilateral
[shader("fragment")]
[[technique("dofFill")]]
DofLayers dofFillMain(TonemapVaryings input)
{
    int2   p    = int2(input.clipPosition.xy);
    float2 uv   = input.clipPosition.xy * dofUbo.halfRes.zw;
    float  tile = dofTileMax.Load(int3(p / kDofTileSize, 0));

    DofLayers o;
    o.nearField = dofNearGather.Load(int3(p, 0));
    o.farField  = dofFarGather.Load(int3(p, 0));

    if (tile >= 0.25)
    {
        float  step = 0.5 * tile / float(dofRingCount(tile));
        float4 sum  = float4(0.0);
        for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            float tent = float((2 - abs(x)) * (2 - abs(y))) / 16.0;
            sum += tent * dofNearGather.SampleLevel(
                              dofLinear, uv + float2(x, y) * step * dofUbo.halfRes.zw, 0.0);
        }
        o.nearField = sum;
    }

    float c = o.farField.a;
    float R = abs(c);
    if (R >= 0.5)
    {
        float  step = 0.5 * R / float(dofRingCount(R));
        float3 sum  = float3(0.0);
        float  wsum = 0.0;
        for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            float4 s = dofFarGather.SampleLevel(
                           dofLinear, uv + float2(x, y) * step * dofUbo.halfRes.zw, 0.0);
            float w = float((2 - abs(x)) * (2 - abs(y))) / 16.0
                    * saturate(1.0 - abs(s.a - c) / max(1.0, 0.5 * R));
            sum  += s.rgb * w;
            wsum += w;
        }
        o.farField = float4(sum / max(wsum, 1e-6), c);
    }
    return o;
}

// ---- composite: full res, inside the tonemap pass

// A COPY of tonemapFragmentMain's tail, kept in step by hand. tonemapFragmentMain
// itself is not refactored to call this: that would change the SPIR-V of the one
// entry point every depth-of-field-off frame goes through.
float4 encodeForDisplay(float3 hdr)
{
    uint mode = (uint)(ubo.tonemap.y + 0.5);
    if (mode == 0) return float4(hdr / (hdr + float3(1.0)), 1.0);
    float3 open = min(hdr, float3(kHdrPeak));
    if (mode == 1) return float4(open, 1.0);
    float3 rec2020 = mul(kRec709ToRec2020, open);
    return float4(encodePq(rec2020 * (kReferenceWhiteNits / 10000.0)), 1.0);
}

// Inverts the sRGB path's Reinhard curve, so a debug value v shows as v.
float4 dofDebugColour(float3 v)
{
    v = saturate(v);
    return encodeForDisplay(v / max(float3(1.0) - v, float3(0.05)));
}

float4 tonemapDofBody<D : IDofDepth>(TonemapVaryings input)
{
    // Exactly tonemapFragmentMain's fetch: same varyings, same sampler, same LOD.
    float3 sharp = hdrScene.SampleLevel(input.uv, 0.0).rgb;
    int2   p     = int2(input.clipPosition.xy);
    float2 stats = D.cocStats(p);
    float  c     = stats.x;
    int    view  = int(dofUbo.lens.w + 0.5);
    // A silhouette pixel whose samples sit on both sides of focus averages to
    // a CoC near zero, but its resolved colour still holds the foreground,
    // which the near layer already carries. Behind it only background belongs,
    // and every far texel around it is a background estimate - the near ones
    // inpainted - so none is rejected for its CoC.
    bool   straddle = stats.y - abs(c) >= 1.0;

    if (view == 1)
        return dofDebugColour(float3(-c / 48.0, abs(c) < 0.5 ? 1.0 : 0.0, c / 48.0));
    if (view == 5)
    {
        float3 tint = abs(c) < 0.5 ? float3(0.5, 1.0, 0.5)
                    : (c < 0.0 ? float3(1.0, 0.5, 0.5) : float3(0.5, 0.5, 1.0));
        return encodeForDisplay(sharp * ubo.tonemap.x * tint);
    }

    // Manual bilinear over the half-res layers, so the far layer can be
    // weighted per texel against this pixel's CoC.
    float2 hp   = input.clipPosition.xy * 0.5 - 0.5;  // (p + 0.5) * 0.5 - 0.5
    int2   base = int2(floor(hp));
    float2 fr   = hp - float2(base);
    int2   last = int2(dofUbo.halfRes.xy) - 1;
    float4 nearSum = float4(0.0);
    float3 farSum  = float3(0.0);
    float  farW    = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        int2  o  = int2(i & 1, i >> 1);
        int2  q  = clamp(base + o, int2(0), last);
        float bw = (o.x == 1 ? fr.x : 1.0 - fr.x) * (o.y == 1 ? fr.y : 1.0 - fr.y);
        nearSum += bw * dofNearLayer.Load(int3(q, 0));
        float4 s = dofFarLayer.Load(int3(q, 0));
        // A background texel never lands on a foreground pixel. The one x2.
        float  w = straddle ? bw
                            : bw * saturate(1.0 - abs(2.0 * s.a - c) / max(2.0, 0.5 * abs(c)));
        farSum += w * s.rgb;
        farW   += w;
    }
    float  nearA = nearSum.a;
    float3 far   = farW > 1e-4 ? farSum / farW : sharp;

    // Magenta shows through wherever coverage is short of 1: a see-through
    // foreground or a tile seam is visible at a glance.
    if (view == 2)
        return encodeForDisplay(nearSum.rgb * ubo.tonemap.x + (1.0 - nearA) * float3(1.0, 0.0, 1.0));
    if (view == 3) return encodeForDisplay(far * ubo.tonemap.x);
    if (view == 4)
    {
        int2  hpix = p / 2;
        float r    = dofTileMax.Load(int3(hpix / kDofTileSize, 0)) / 24.0;
        float grid = any((hpix % kDofTileSize) == int2(0)) ? 0.25 : 0.0;
        return dofDebugColour(float3(r, grid, grid));
    }

    // In focus and uncovered: the plain tonemap's arithmetic, bit for bit.
    // Both tests are exact where nothing blurs, because every layer texel
    // nothing reached is a literal zero.
    if (abs(c) < 0.5 && nearA <= 0.0)
        return encodeForDisplay(sharp * ubo.tonemap.x);

    float  tBlur  = smoothstep(0.5, 1.5, stats.y);
    float3 behind = lerp(sharp, far, tBlur);
    float3 hdr    = (behind * (1.0 - nearA) + nearSum.rgb) * ubo.tonemap.x;
    return encodeForDisplay(hdr);
}

[shader("fragment")]
[[technique("tonemapDofMs")]]
float4 tonemapDofMsMain(TonemapVaryings input) : SV_Target
{
    return tonemapDofBody<DofDepthMs>(input);
}

[shader("fragment")]
[[technique("tonemapDofSingle")]]
float4 tonemapDofSingleMain(TonemapVaryings input) : SV_Target
{
    return tonemapDofBody<DofDepthSingle>(input);
}
