// The shading's CPU reference (gfx.renderer:shading): the BRDF's integrals against closed forms, the DFG table, a white furnace,
// the lights' falloffs; photometric profiles (gfx.renderer:ies); the scene's materials, lights and generated tangents.
#include <gtest/gtest.h>

import std;
import gfx;
import gfx.core.math;
import gfx.renderer;

namespace
{

using namespace gfx;
using namespace gfx::renderer;
namespace shading = gfx::renderer::shading;
using shading::Double3;

constexpr double PI = 3.14159265358979323846;

/// ∫ over the hemisphere of @p integrand(direction) dω, by the midpoint rule in (cos θ, φ) (dω = d(cos θ) dφ).
template<class Integrand>
auto
hemisphere_integral(std::uint32_t steps,
                    Integrand&& integrand) -> Double3
{
    Double3 sum{};
    for (std::uint32_t i = 0; i < steps; ++i)
    {
        const double cosine = (i + 0.5) / steps;
        const double sine = std::sqrt(1.0 - cosine * cosine);
        for (std::uint32_t j = 0; j < steps; ++j)
        {
            const double phi = 2.0 * PI * (j + 0.5) / steps;
            const Double3 value = integrand(Double3{.x = sine * std::cos(phi), .y = sine * std::sin(phi), .z = cosine});
            sum = {.x = sum.x + value.x, .y = sum.y + value.y, .z = sum.z + value.z};
        }
    }
    const double weight = 2.0 * PI / (static_cast<double>(steps) * steps);
    return {.x = sum.x * weight, .y = sum.y * weight, .z = sum.z * weight};
}

TEST(ShadingTest, TheGgxDistributionIntegratesToOneOverProjectedHalfVectors)
{
    // ∫ D(h) (n·h) dω_h = 1 for every roughness (the normalization of the microfacet distribution).
    for (const double alpha : {0.05, 0.1, 0.25, 0.5, 1.0})
    {
        double sum = 0.0;
        constexpr std::uint32_t STEPS = 200000;
        for (std::uint32_t step = 0; step < STEPS; ++step)
        {
            // In cos θ, denser near the peak: cos θ = 1 − t², d(cos θ) = 2t dt.
            const double t = (step + 0.5) / STEPS;
            const double cosine = 1.0 - t * t;
            sum += shading::ggx_distribution(cosine, alpha) * cosine * 2.0 * t / STEPS;
        }
        EXPECT_NEAR(sum * 2.0 * PI, 1.0, 2e-3) << "alpha " << alpha;
    }
}

TEST(ShadingTest, SmoothSurfacesReflectSchlicksFresnelAlone)
{
    // At the smallest roughness every half vector is the normal: the DFG table's entries are 1 − F_w(n·v) and F_w(n·v), with
    // F_w(c) = (1 − c)⁵ (the visibility term is 1 / (4 n·v n·l) there).
    for (const double n_dot_v : {0.2, 0.5, 0.9})
    {
        const auto [first, second] = shading::dfg(n_dot_v, 1e-4, 1024);
        const double weight = std::pow(1.0 - n_dot_v, 5.0);
        EXPECT_NEAR(first, 1.0 - weight, 2e-3) << "n·v " << n_dot_v;
        EXPECT_NEAR(second, weight, 2e-3) << "n·v " << n_dot_v;
    }
}

TEST(ShadingTest, TheDfgTableHoldsTheSpecularLobesIntegral)
{
    // The table's F0 and F90 parts against the specular lobe integrated directly over the hemisphere (rough enough for a grid).
    for (const double perceptual : {0.5, 0.75, 1.0})
    {
        for (const double n_dot_v : {0.25, 0.6, 1.0})
        {
            const double alpha = shading::alpha_of(perceptual);
            const Double3 view{.x = std::sqrt(1.0 - n_dot_v * n_dot_v), .y = 0.0, .z = n_dot_v};
            const Double3 integral = hemisphere_integral(1024, [&](Double3 light) -> Double3
            {
                const Double3 half = shading::normalized({.x = view.x + light.x, .y = view.y + light.y, .z = view.z + light.z});
                const double lobe = shading::ggx_distribution(half.z, alpha) * shading::smith_visibility(n_dot_v, light.z, alpha) * light.z;
                const double weight = shading::schlick_weight(std::clamp(shading::dot(view, half), 0.0, 1.0));
                return {.x = lobe * (1.0 - weight), .y = lobe * weight};
            });
            const auto [first, second] = shading::dfg(n_dot_v, alpha, 4096);
            EXPECT_NEAR(integral.x, first, 0.01) << "roughness " << perceptual << ", n·v " << n_dot_v;
            EXPECT_NEAR(integral.y, second, 0.01) << "roughness " << perceptual << ", n·v " << n_dot_v;
        }
    }
}

TEST(ShadingTest, AWhiteFurnaceReflectsWhatItReceivesOnTheCpu)
{
    // White dielectrics and white metals under a uniform radiance of 1: the reflected radiance integrated over every direction
    // (diffuse lobe scaled by the specular albedo's complement, specular lobe compensated for multiple scattering) is 1, and the
    // ambient term the shading uses (the DFG table's albedo) is 1 too.
    const std::vector<std::pair<double, double>> table = shading::dfg_table();
    const auto lookup = [&table](double n_dot_v, double roughness) { return shading::dfg_lookup(table, n_dot_v, roughness); };
    for (const double metallic : {0.0, 1.0})
    {
        for (const double perceptual : {0.5, 0.75, 1.0})
        {
            for (const double n_dot_v : {0.3, 0.7, 1.0})
            {
                const shading::Surface surface{.base_color = {.x = 1.0, .y = 1.0, .z = 1.0}, .metallic = metallic, .perceptual_roughness = perceptual};
                const Double3 view{.x = std::sqrt(1.0 - n_dot_v * n_dot_v), .y = 0.0, .z = n_dot_v};
                const Double3 reflected = hemisphere_integral(1024, [&](Double3 light) { return shading::reflected(surface, view, light, lookup); });
                EXPECT_NEAR(reflected.x, 1.0, 0.02) << "metallic " << metallic << ", roughness " << perceptual << ", n·v " << n_dot_v;
                const Double3 ambient = shading::ambient_reflected(surface, n_dot_v, lookup);
                EXPECT_NEAR(ambient.x, 1.0, 1e-12);
            }
        }
    }
}

TEST(ShadingTest, LightsFallOffAsTheirUnitsSay)
{
    // A point light's falloff: 1/d² well inside its range, 0 at and beyond it.
    EXPECT_NEAR(shading::distance_falloff(1.0, 100.0), 1.0, 1e-6);
    EXPECT_NEAR(shading::distance_falloff(4.0, 100.0), 0.25, 1e-6);
    EXPECT_EQ(shading::distance_falloff(100.0 * 100.0, 100.0), 0.0);
    EXPECT_EQ(shading::distance_falloff(200.0 * 200.0, 100.0), 0.0);
    // A spot: full intensity inside its inner cone, none outside its outer cone (glTF's KHR_lights_punctual).
    const auto [scale, offset] = shading::spot_scale_offset(0.3, 0.6);
    EXPECT_NEAR(shading::spot_falloff(std::cos(0.3), scale, offset), 1.0, 1e-9);
    EXPECT_NEAR(shading::spot_falloff(std::cos(0.6), scale, offset), 0.0, 1e-9);
    EXPECT_EQ(shading::spot_falloff(std::cos(0.0), scale, offset), 1.0);
    EXPECT_EQ(shading::spot_falloff(std::cos(1.0), scale, offset), 0.0);
    // Dielectric reflectance from the index of refraction.
    EXPECT_NEAR(shading::dielectric_reflectance(1.5), 0.04, 1e-12);
    EXPECT_EQ(shading::dielectric_reflectance(1.0), 0.0);
    // Specular anti-aliasing: unchanged without variation, widened up to its threshold.
    EXPECT_NEAR(shading::antialiased_roughness(0.3, 0.0), 0.3, 1e-12);
    EXPECT_NEAR(shading::antialiased_roughness(0.0, 100.0), std::sqrt(std::sqrt(RENDERER_SPECULAR_ANTIALIASING_THRESHOLD)), 1e-12);
    // The scene's automatic range: where the light's peak falls to RENDERER_LIGHT_CUTOFF lux, plus its radius.
    Scene scene{{.maximum_instances = 4, .maximum_meshes = 2, .maximum_materials = 2, .maximum_lights = 4, .maximum_ies_profiles = 1, .maximum_vertices = 64,
                 .maximum_indices = 64}};
    const LightHandle point = scene.add_light({.kind = LightKind::POINT, .color = {.x = 0.5F, .y = 1.0F, .z = 0.25F}, .intensity = 5.0F, .radius = 0.1F});
    const GpuLight record = scene.light_record(point, {});
    EXPECT_NEAR(record.range, std::sqrt(5.0 / RENDERER_LIGHT_CUTOFF) + 0.1, 1e-4);
    EXPECT_FLOAT_EQ(record.intensity[0], 2.5F);
    EXPECT_FLOAT_EQ(record.spot_scale, 0.0F);
    EXPECT_FLOAT_EQ(record.spot_offset, 1.0F);
}

constexpr std::string_view PROFILE_TEXT = R"ies(IESNA:LM-63-2002
[TEST] a profile written for the renderer's tests
[MANUFAC] gfx
TILT=NONE
1 1000 1 5 3 1 2 0.1 0.1 0
1 1 100
0 45 90 135 180
0 45 90
1000 800 400 100 0
900 700 350 80 0
800 600 300 60 0
)ies";

auto
bytes_of(std::string_view text) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes(text.size());
    std::ranges::transform(text, bytes.begin(), [](char character) { return static_cast<std::byte>(character); });
    return bytes;
}

TEST(IesProfileTest, AProfileIsReadWithItsSymmetry)
{
    const std::vector<std::byte> bytes = bytes_of(PROFILE_TEXT);
    const std::expected<IesProfile, IesError> read = read_ies_profile(bytes);
    ASSERT_TRUE(read.has_value()) << read.error().line << ": " << read.error().message;
    const IesProfile& profile = *read;
    EXPECT_EQ(profile.keywords.size(), 2U);
    EXPECT_EQ(profile.vertical_angles, (std::vector<double>{0, 45, 90, 135, 180}));
    EXPECT_EQ(profile.horizontal_angles, (std::vector<double>{0, 45, 90}));
    EXPECT_DOUBLE_EQ(profile.maximum_candela, 1000.0);
    EXPECT_DOUBLE_EQ(profile.intensity(0.0, 0.0), 1000.0);
    EXPECT_DOUBLE_EQ(profile.intensity(45.0, 90.0), 600.0);
    EXPECT_DOUBLE_EQ(profile.intensity(22.5, 0.0), 900.0); // between 1000 and 800
    // A quadrant (0 to 90°) mirrors into the other three.
    EXPECT_DOUBLE_EQ(profile.intensity(45.0, 270.0), profile.intensity(45.0, 90.0));
    EXPECT_DOUBLE_EQ(profile.intensity(45.0, 180.0), profile.intensity(45.0, 0.0));
    EXPECT_DOUBLE_EQ(profile.intensity(45.0, 315.0), profile.intensity(45.0, 45.0));
    // The table the GPU reads: relative to the peak, IES_TABLE_VALUES values, looked up as the shader does.
    const std::vector<float> table = profile.resampled();
    ASSERT_EQ(table.size(), IES_TABLE_VALUES);
    EXPECT_FLOAT_EQ(*std::ranges::max_element(table), 1.0F);
    EXPECT_NEAR(ies_table_lookup(table, 0.0, 0.0), 1.0, 1e-6);
    EXPECT_NEAR(ies_table_lookup(table, 180.0, 0.0), 0.0, 1e-6);
    EXPECT_NEAR(ies_table_lookup(table, 90.0, 90.0), profile.intensity(90.0, 90.0) / 1000.0, 0.01);
    EXPECT_NEAR(ies_table_lookup(table, 60.0, 200.0), profile.intensity(60.0, 200.0) / 1000.0, 0.02);
}

TEST(IesProfileTest, DamagedProfilesAreRefusedWithTheirLine)
{
    const auto refusal = [](std::string text) -> IesError
    {
        const std::vector<std::byte> bytes = bytes_of(text);
        const std::expected<IesProfile, IesError> read = read_ies_profile(bytes);
        EXPECT_FALSE(read.has_value()) << text;
        return read.has_value() ? IesError{} : read.error();
    };
    const std::string text{PROFILE_TEXT};
    const auto replaced = [&text](std::string_view from, std::string_view to)
    {
        std::string copy = text;
        copy.replace(copy.find(from), from.size(), to);
        return copy;
    };
    EXPECT_NE(refusal(replaced("TILT=NONE", "TILT=lamp.tlt")).message.find("names another file"), std::string::npos);
    EXPECT_NE(refusal(replaced("TILT=NONE\n", "")).message.find("no TILT="), std::string::npos);
    EXPECT_NE(refusal(replaced("1 1000 1 5 3 1 2", "1 1000 1 5 3 2 2")).message.find("photometric type 2"), std::string::npos);
    EXPECT_NE(refusal(replaced("0 45 90 135 180", "0 45 45 135 180")).message.find("vertical angles"), std::string::npos);
    EXPECT_NE(refusal(replaced("0 45 90\n", "0 45 100\n")).message.find("horizontal angles"), std::string::npos);
    const IesError missing = refusal(replaced("800 600 300 60 0\n", "800 600\n"));
    EXPECT_NE(missing.message.find("candela value"), std::string::npos);
    EXPECT_GT(missing.line, 8U);
    EXPECT_NE(refusal(replaced("1000 800 400 100 0\n900 700 350 80 0\n800 600 300 60 0", "0 0 0 0 0\n0 0 0 0 0\n0 0 0 0 0")).message.find("every candela value is 0"),
              std::string::npos);
}

constexpr SceneDescription SMALL{.maximum_instances = 16, .maximum_meshes = 8, .maximum_materials = 8, .maximum_lights = 8, .maximum_ies_profiles = 2,
                                 .maximum_vertices = 1024, .maximum_indices = 2048};

/// A quad in the xz plane facing +y, u along +x (or −x when @p mirrored), v along +z.
auto
quad(bool mirrored) -> std::array<MeshVertex, 4>
{
    std::array<MeshVertex, 4> vertices{};
    for (std::uint32_t corner = 0; corner < 4; ++corner)
    {
        const float x = static_cast<float>(corner & 1U);
        const float z = static_cast<float>(corner >> 1U);
        vertices[corner] = {.position = {.x = x, .z = z}, .normal = {.y = 1.0F}, .uv = {.x = mirrored ? 1.0F - x : x, .y = z}};
    }
    return vertices;
}

TEST(SceneMaterialTest, TangentsAreGeneratedFromTheTextureCoordinates)
{
    // The tangent follows increasing u; the sign makes cross(normal, tangent) × sign point toward decreasing v (glTF: the normal
    // map's green channel points up the image).
    Scene scene{SMALL};
    constexpr std::array<std::uint32_t, 6> INDICES{0, 2, 1, 1, 2, 3};
    for (const bool mirrored : {false, true})
    {
        const std::array<MeshVertex, 4> vertices = quad(mirrored);
        const MeshHandle mesh = scene.add_mesh({.vertices = vertices, .indices = INDICES});
        const std::span<const GpuVertex> packed = scene.pending_vertices(mesh);
        ASSERT_EQ(packed.size(), 4U);
        for (const GpuVertex& vertex : packed)
        {
            const auto [tangent, sign] = unpack_octahedral_tangent(vertex.tangent);
            EXPECT_NEAR(tangent.x, mirrored ? -1.0F : 1.0F, 1e-3F);
            EXPECT_NEAR(tangent.y, 0.0F, 1e-3F);
            EXPECT_NEAR(tangent.z, 0.0F, 1e-3F);
            const Vector3 bitangent = cross(Vector3{.y = 1.0F}, tangent) * sign;
            EXPECT_NEAR(bitangent.z, -1.0F, 1e-3F) << (mirrored ? "mirrored" : "plain") << ": toward decreasing v (−z)";
        }
    }
    // Given tangents are kept; a zero one is refused with the vertex named.
    std::array<MeshVertex, 4> given = quad(false);
    for (MeshVertex& vertex : given)
    {
        vertex.tangent = {.z = 1.0F, .w = -1.0F};
    }
    const MeshHandle mesh = scene.add_mesh({.vertices = given, .indices = INDICES});
    const auto [tangent, sign] = unpack_octahedral_tangent(scene.pending_vertices(mesh)[0].tangent);
    EXPECT_NEAR(tangent.z, 1.0F, 1e-3F);
    EXPECT_EQ(sign, -1.0F);
    given[2].tangent = {.w = 1.0F};
    try
    {
        (void)scene.add_mesh({.vertices = given, .indices = INDICES});
        FAIL() << "a zero tangent was accepted";
    }
    catch (const InvalidUsageError& error)
    {
        EXPECT_NE(std::string_view{error.what()}.find("vertex 2 has a tangent"), std::string_view::npos) << error.what();
    }
}

TEST(SceneMaterialTest, MaterialsAreCheckedWholeAndPackedWithTheirTextureTransforms)
{
    Scene scene{SMALL};
    try
    {
        (void)scene.add_material({.metallic = 1.5F, .roughness = -0.1F, .ior = 0.5F});
        FAIL() << "an invalid material was accepted";
    }
    catch (const InvalidUsageError& error)
    {
        const std::string_view message = error.what();
        EXPECT_NE(message.find("must lie in [0, 1]"), std::string_view::npos) << message;
        EXPECT_NE(message.find("index of refraction 0.5 is below 1"), std::string_view::npos) << message;
    }
    MaterialDescription description{.base_color = {.x = 0.5F, .y = 0.25F, .z = 1.0F, .w = 0.75F},
                                    .emissive = {.x = 1.0F, .y = 0.5F},
                                    .emissive_strength = 4.0F,
                                    .alpha_mode = AlphaMode::MASK,
                                    .alpha_cutoff = 0.3F,
                                    .double_sided = true,
                                    .ior = 1.5F,
                                    .specular_factor = 0.5F,
                                    .specular_color = {.x = 1.0F, .y = 0.5F, .z = 0.25F}};
    constexpr TextureTransform TRANSFORM{.offset = {.x = 0.25F, .y = -0.5F}, .rotation = 0.5F, .scale = {.x = 2.0F, .y = 3.0F}};
    description.textures[std::to_underlying(TextureSlot::NORMAL)] = {.image = SampledImageIndex{7}, .sampler = SamplerIndex{3}, .transform = TRANSFORM};
    const MaterialHandle material = scene.add_material(description);
    const GpuMaterial record = scene.material_record(material);
    // Emission × strength; F0 = ((ior − 1) / (ior + 1))² × specular color × factor (at most 1), F90 = the factor.
    EXPECT_FLOAT_EQ(record.emissive[0], 4.0F);
    EXPECT_FLOAT_EQ(record.emissive[1], 2.0F);
    EXPECT_NEAR(record.dielectric_f0[0], 0.04F * 1.0F * 0.5F, 1e-6F);
    EXPECT_NEAR(record.dielectric_f0[1], 0.04F * 0.5F * 0.5F, 1e-6F);
    EXPECT_NEAR(record.dielectric_f0[2], 0.04F * 0.25F * 0.5F, 1e-6F);
    EXPECT_FLOAT_EQ(record.dielectric_f90, 0.5F);
    EXPECT_FLOAT_EQ(record.alpha_cutoff, 0.3F);
    // Flags: shading model, alpha mode, double-sided, where the records' description puts them.
    const auto flag = [&record](std::string_view name) { return read_gpu_field(std::as_bytes(std::span{&record, 1}), 0, records::MATERIAL.field(name)); };
    EXPECT_EQ(flag("shading_model"), std::to_underlying(ShadingModel::STANDARD));
    EXPECT_EQ(flag("alpha_mode"), std::to_underlying(AlphaMode::MASK));
    EXPECT_EQ(flag("double_sided"), 1U);
    // KHR_texture_transform: u' = cos·sx·u + sin·sy·v + ox, v' = −sin·sx·u + cos·sy·v + oy.
    const GpuTextureSlot& slot = record.textures[std::to_underlying(TextureSlot::NORMAL)];
    EXPECT_EQ(slot.image_index, 7U);
    EXPECT_EQ(slot.sampler_index, 3U);
    const float cosine = std::cos(TRANSFORM.rotation);
    const float sine = std::sin(TRANSFORM.rotation);
    EXPECT_NEAR(slot.transform_u[0], cosine * 2.0F, 1e-6F);
    EXPECT_NEAR(slot.transform_u[1], sine * 3.0F, 1e-6F);
    EXPECT_NEAR(slot.transform_u[2], 0.25F, 1e-6F);
    EXPECT_NEAR(slot.transform_v[0], -sine * 2.0F, 1e-6F);
    EXPECT_NEAR(slot.transform_v[1], cosine * 3.0F, 1e-6F);
    EXPECT_NEAR(slot.transform_v[2], -0.5F, 1e-6F);
    EXPECT_EQ(record.textures[std::to_underlying(TextureSlot::BASE_COLOR)].image_index, NO_TEXTURE);
    // An image without a sampler is refused.
    MaterialDescription unsampled{};
    unsampled.textures[std::to_underlying(TextureSlot::EMISSIVE)].image = SampledImageIndex{2};
    EXPECT_THROW((void)scene.add_material(unsampled), InvalidUsageError);
}

// ----------------------------------------------------------------------------------- extended materials (render-design.md R12b)

TEST(TransmissionShadingTest, TheTransmissionFunctionsFollowTheirDefinitions)
{
    // No blur through a surface of index 1; the roughness itself from index 1.5 up.
    EXPECT_EQ(shading::transmission_roughness(0.6, 1.0), 0.0);
    EXPECT_DOUBLE_EQ(shading::transmission_roughness(0.6, 1.25), 0.3);
    EXPECT_DOUBLE_EQ(shading::transmission_roughness(0.6, 2.0), 0.6);
    EXPECT_DOUBLE_EQ(shading::transmission_level(1024.0, 0.5, 1.5), 5.0);
    // The attenuation color after its distance exactly, its square after twice the distance; nothing without attenuation.
    const Double3 once = shading::volume_attenuation({.x = 0.3, .y = 0.7, .z = 1.0}, 0.5, 0.5);
    EXPECT_NEAR(once.x, 0.3, 1e-12);
    EXPECT_NEAR(once.y, 0.7, 1e-12);
    EXPECT_NEAR(once.z, 1.0, 1e-12);
    const Double3 twice = shading::volume_attenuation({.x = 0.3, .y = 0.7, .z = 1.0}, 0.5, 1.0);
    EXPECT_NEAR(twice.x, 0.09, 1e-12);
    const Double3 none = shading::volume_attenuation({.x = 0.3, .y = 0.7, .z = 1.0}, 0.0, 1.0);
    EXPECT_EQ(none.x, 1.0);
    // Dispersion 20 / Abbe number: Abbe's definition (n_d − 1) / (n_F − n_C) over the spread's two ends (as Khronos' extension).
    const Double3 iors = shading::dispersion_iors(1.5, 20.0 / 40.0);
    EXPECT_DOUBLE_EQ(iors.y, 1.5);
    EXPECT_NEAR((1.5 - 1.0) / (iors.z - iors.x), 40.0, 1e-9);
    EXPECT_EQ(shading::dispersion_iors(1.5, 0.0).x, 1.5);
    // Snell's law: sin θt = sin θi / n; total internal reflection gives nothing.
    const double angle = 0.6;
    const Double3 incident{.x = std::sin(angle), .z = -std::cos(angle)};
    const Double3 through = shading::refracted(incident, {.z = 1.0}, 1.0 / 1.5);
    EXPECT_NEAR(through.x, std::sin(angle) / 1.5, 1e-12);
    EXPECT_NEAR(shading::dot(through, through), 1.0, 1e-12);
    EXPECT_LT(through.z, 0.0);
    const Double3 reflected_back = shading::refracted({.x = std::sin(1.2), .z = -std::cos(1.2)}, {.z = 1.0}, 1.5);
    EXPECT_EQ(shading::dot(reflected_back, reflected_back), 0.0);
}

TEST(ExtendedShadingTest, TheSheenAndAnisotropicDistributionsIntegrateToOneOverProjectedHalfVectors)
{
    // ∫ D(h) (n·h) dω_h = 1: Charlie's sheen distribution for every sheen roughness, the anisotropic GGX one for stretched lobes.
    for (const double alpha : {0.1, 0.25, 0.5, 1.0})
    {
        const Double3 sheen = hemisphere_integral(2000, [alpha](Double3 half)
                                                  {
                                                      const double value = shading::sheen_distribution(half.z, alpha) * half.z;
                                                      return Double3{.x = value};
                                                  });
        EXPECT_NEAR(sheen.x, 1.0, 2e-3) << "sheen alpha " << alpha;
    }
    for (const auto& [alpha_t, alpha_b] : {std::pair{0.3, 0.3}, std::pair{0.6, 0.2}, std::pair{1.0, 0.25}, std::pair{0.4, 0.8}})
    {
        const Double3 lobe = hemisphere_integral(3000, [alpha_t, alpha_b](Double3 half)
                                                 {
                                                     const double value = shading::anisotropic_distribution(half.x, half.y, half.z, alpha_t, alpha_b) * half.z;
                                                     return Double3{.x = value};
                                                 });
        EXPECT_NEAR(lobe.x, 1.0, 3e-3) << "alphas " << alpha_t << ", " << alpha_b;
    }
}

TEST(ExtendedShadingTest, IsotropicAnisotropicLobesAreTheGgxLobe)
{
    // With αt = αb the anisotropic distribution and visibility are GGX's and the height-correlated Smith's, at any frame.
    for (const double alpha : {0.05, 0.3, 0.9})
    {
        for (const double n_dot_h : {0.2, 0.7, 0.99})
        {
            const double side = std::sqrt(1.0 - n_dot_h * n_dot_h);
            EXPECT_NEAR(shading::anisotropic_distribution(side * 0.6, side * 0.8, n_dot_h, alpha, alpha), shading::ggx_distribution(n_dot_h, alpha),
                        1e-9 * shading::ggx_distribution(n_dot_h, alpha));
        }
        const Double3 view{.x = 0.3, .y = -0.4, .z = std::sqrt(1.0 - 0.25)};
        const Double3 light{.x = -0.6, .y = 0.0, .z = 0.8};
        EXPECT_NEAR(shading::anisotropic_visibility(view, light, alpha, alpha), shading::smith_visibility(view.z, light.z, alpha), 1e-12);
    }
    EXPECT_DOUBLE_EQ(shading::anisotropic_alpha(0.2, 0.0), 0.2);
    EXPECT_DOUBLE_EQ(shading::anisotropic_alpha(0.2, 1.0), 1.0);
    EXPECT_DOUBLE_EQ(shading::anisotropic_alpha(0.2, 0.5), 0.2 + 0.8 * 0.25);
}

TEST(ExtendedShadingTest, TheSheenAlbedoIsTheLobesIntegralWithinOne)
{
    // The table's grid (RENDERER_SHEEN_ALBEDO_STEPS²) agrees with a finer one; the albedo of a white sheen stays in [0, 1].
    for (const double roughness : {0.1, 0.3, 0.6, 1.0})
    {
        for (const double n_dot_v : {0.05, 0.3, 0.7, 1.0})
        {
            const double table = shading::sheen_albedo(n_dot_v, roughness);
            const double fine = shading::sheen_albedo(n_dot_v, roughness, 512);
            EXPECT_GE(table, 0.0);
            EXPECT_LE(table, 1.0) << "roughness " << roughness << ", n·v " << n_dot_v;
            EXPECT_NEAR(table, fine, 0.01 + 0.02 * fine) << "roughness " << roughness << ", n·v " << n_dot_v;
        }
    }
    // Rough sheens reflect more than smooth ones seen from the front (the lobe spreads toward the view).
    EXPECT_GT(shading::sheen_albedo(1.0, 1.0), shading::sheen_albedo(1.0, 0.2));
    // The entry function reads the table's grid: column = n·v (size − 1), row = roughness (size − 1).
    EXPECT_DOUBLE_EQ(shading::sheen_albedo_entry(RENDERER_DFG_SIZE - 1, 0), shading::sheen_albedo(1.0, 0.0));
}

TEST(ExtendedShadingTest, ThinFilmsOfNoThicknessReflectAsTheBaseAlone)
{
    // Without a film (thickness 0: its index fades to air's) the base's reflectance at normal incidence is its F0, whatever the
    // film's index; a film of a few hundred nanometers colors the reflection (the channels differ) and keeps it in [0, 1].
    for (const double f0 : {0.04, 0.2, 0.9})
    {
        const Double3 base{.x = f0, .y = f0, .z = f0};
        const Double3 bare = shading::thin_film_fresnel(1.5, 0.0, 1.0, base);
        EXPECT_NEAR(bare.x, f0, 0.01 * f0 + 1e-4) << "F0 " << f0;
        EXPECT_NEAR(bare.y, f0, 0.01 * f0 + 1e-4) << "F0 " << f0;
        EXPECT_NEAR(bare.z, f0, 0.01 * f0 + 1e-4) << "F0 " << f0;
    }
    bool colored = false;
    for (const double thickness : {150.0, 300.0, 450.0})
    {
        for (const double cosine : {0.2, 0.6, 1.0})
        {
            const Double3 film = shading::thin_film_fresnel(1.33, thickness, cosine, {.x = 0.04, .y = 0.04, .z = 0.04});
            for (const double channel : {film.x, film.y, film.z})
            {
                EXPECT_GE(channel, 0.0);
                EXPECT_LE(channel, 1.0) << "thickness " << thickness << ", cosine " << cosine;
            }
            colored = colored || std::max({film.x, film.y, film.z}) - std::min({film.x, film.y, film.z}) > 0.02;
        }
    }
    EXPECT_TRUE(colored) << "films of 150 to 450 nm color their reflections";
    // Total internal reflection cannot happen entering a denser film from air: every cosine gives finite values.
    const Double3 grazing = shading::thin_film_fresnel(2.0, 300.0, 0.0, {.x = 0.5, .y = 0.5, .z = 0.5});
    EXPECT_TRUE(std::isfinite(grazing.x) && std::isfinite(grazing.y) && std::isfinite(grazing.z));
}

TEST(ExtendedShadingTest, TheCoatsFresnelIsSchlicksWithItsOwnReflectance)
{
    EXPECT_DOUBLE_EQ(shading::clearcoat_fresnel(1.0), RENDERER_CLEARCOAT_F0);
    EXPECT_DOUBLE_EQ(shading::clearcoat_fresnel(0.0), 1.0);
    EXPECT_NEAR(shading::clearcoat_fresnel(0.5), RENDERER_CLEARCOAT_F0 + (1.0 - RENDERER_CLEARCOAT_F0) * 0.03125, 1e-12);
}

TEST(SceneMaterialTest, ExtensionsMakeStandardMaterialsExtendedAndAreCheckedWhole)
{
    Scene scene{SMALL};
    try
    {
        MaterialDescription description{};
        description.clearcoat.factor = 1.5F;
        description.iridescence = {.factor = 1.0F, .ior = 0.5F, .thickness_minimum = 300.0F, .thickness_maximum = 100.0F};
        description.extension_textures[std::to_underlying(ExtensionTextureSlot::SHEEN_COLOR)].image = SampledImageIndex{4};
        description.volume.thickness = -1.0F;
        description.extension_textures[std::to_underlying(ExtensionTextureSlot::ANISOTROPY)] = {.image = SampledImageIndex{6},
                                                                                              .sampler = SamplerIndex{1},
                                                                                              .coordinates = TextureCoordinates::WORLD_XZ};
        (void)scene.add_material(description);
        FAIL() << "an invalid material was accepted";
    }
    catch (const InvalidUsageError& error)
    {
        const std::string_view message = error.what();
        EXPECT_NE(message.find("must lie in [0, 1]"), std::string_view::npos) << message;
        EXPECT_NE(message.find("iridescence's index of refraction 0.5 is below 1"), std::string_view::npos) << message;
        EXPECT_NE(message.find("SHEEN_COLOR extension texture has an image but no sampler"), std::string_view::npos) << message;
        EXPECT_NE(message.find("the volume's thickness -1"), std::string_view::npos) << message;
        EXPECT_NE(message.find("ANISOTROPY extension texture is read at the world's x and z"), std::string_view::npos) << message;
    }
    EXPECT_THROW((void)scene.add_material({.shading_model = ShadingModel::EXTENDED}), InvalidUsageError);

    const auto flag = [](const GpuMaterial& record, std::string_view name)
    { return read_gpu_field(std::as_bytes(std::span{&record, 1}), 0, records::MATERIAL.field(name)); };
    // A plain material: STANDARD, no extensions; none counted.
    const MaterialHandle plain = scene.add_material({});
    EXPECT_EQ(flag(scene.material_record(plain), "shading_model"), std::to_underlying(ShadingModel::STANDARD));
    EXPECT_EQ(flag(scene.material_record(plain), "extensions"), 0U);
    EXPECT_EQ(scene.extended_materials(), 0U);
    // Specular textures alone keep it STANDARD (they change the G-buffer's F0 and F90 only).
    MaterialDescription specular{.ior = 1.5F, .specular_factor = 0.5F, .specular_color = {.x = 1.0F, .y = 0.5F, .z = 0.25F}};
    specular.extension_textures[std::to_underlying(ExtensionTextureSlot::SPECULAR_COLOR)] = {.image = SampledImageIndex{8}, .sampler = SamplerIndex{2}};
    const MaterialHandle textured = scene.add_material(specular);
    const GpuMaterial textured_record = scene.material_record(textured);
    EXPECT_EQ(flag(textured_record, "shading_model"), std::to_underlying(ShadingModel::STANDARD));
    EXPECT_EQ(flag(textured_record, "extensions"), std::to_underlying(MaterialExtension::SPECULAR));
    EXPECT_FLOAT_EQ(textured_record.extension.specular_color[1], 0.5F);
    EXPECT_NEAR(textured_record.extension.specular_reflectance, 0.04F, 1e-6F);
    EXPECT_EQ(textured_record.extension.textures[std::to_underlying(ExtensionTextureSlot::SPECULAR_COLOR)].image_index, 8U);
    EXPECT_EQ(scene.extended_materials(), 0U);
    // Every extension at once: EXTENDED, its values in the extension block.
    MaterialDescription extended{.roughness = 0.4F};
    extended.clearcoat = {.factor = 0.8F, .roughness = 0.1F, .normal_scale = 0.5F};
    extended.sheen = {.color = {.x = 0.5F, .y = 0.2F, .z = 0.1F}, .roughness = 0.3F};
    extended.anisotropy = {.strength = 0.6F, .rotation = 0.5F};
    extended.iridescence = {.factor = 1.0F, .ior = 1.4F, .thickness_minimum = 200.0F, .thickness_maximum = 500.0F};
    const MaterialHandle layered = scene.add_material(extended);
    const GpuMaterial record = scene.material_record(layered);
    EXPECT_EQ(flag(record, "shading_model"), std::to_underlying(ShadingModel::EXTENDED));
    EXPECT_EQ(flag(record, "extensions"), std::to_underlying(MaterialExtension::CLEARCOAT | MaterialExtension::SHEEN | MaterialExtension::ANISOTROPY |
                                                             MaterialExtension::IRIDESCENCE));
    EXPECT_FLOAT_EQ(record.extension.clearcoat, 0.8F);
    EXPECT_FLOAT_EQ(record.extension.clearcoat_roughness, 0.1F);
    EXPECT_FLOAT_EQ(record.extension.clearcoat_normal_scale, 0.5F);
    EXPECT_FLOAT_EQ(record.extension.sheen_color[0], 0.5F);
    EXPECT_FLOAT_EQ(record.extension.sheen_roughness, 0.3F);
    EXPECT_FLOAT_EQ(record.extension.anisotropy, 0.6F);
    EXPECT_NEAR(record.extension.anisotropy_cosine, std::cos(0.5F), 1e-6F);
    EXPECT_NEAR(record.extension.anisotropy_sine, std::sin(0.5F), 1e-6F);
    EXPECT_FLOAT_EQ(record.extension.iridescence_ior, 1.4F);
    EXPECT_FLOAT_EQ(record.extension.iridescence_thickness_maximum, 500.0F);
    EXPECT_EQ(record.extension.textures[std::to_underlying(ExtensionTextureSlot::CLEARCOAT)].image_index, NO_TEXTURE);
    EXPECT_EQ(scene.extended_materials(), 1U);
    static_assert(sizeof(GpuMaterial) == RENDERER_MATERIAL_WORDS * 4);
    // UNLIT materials ignore their extensions; updates and removals keep the count.
    MaterialDescription unlit = extended;
    unlit.shading_model = ShadingModel::UNLIT;
    const MaterialHandle flat = scene.add_material(unlit);
    EXPECT_EQ(flag(scene.material_record(flat), "shading_model"), std::to_underlying(ShadingModel::UNLIT));
    EXPECT_EQ(scene.extended_materials(), 1U);
    scene.update_material(plain, extended);
    EXPECT_EQ(scene.extended_materials(), 2U);
    scene.update_material(layered, {});
    EXPECT_EQ(scene.extended_materials(), 1U);
    scene.remove_material(plain);
    EXPECT_EQ(scene.extended_materials(), 0U);
}

TEST(SceneMaterialTest, VirtualTexturesAndUdimSetsAreNamedInTheirSlots)
{
    Scene scene{SMALL};
    MaterialDescription description{};
    description.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = {.sampler = SamplerIndex{5}, .virtual_texture = {.texture = 300, .layer = 2}};
    description.textures[std::to_underlying(TextureSlot::NORMAL)] = {.sampler = SamplerIndex{5}, .virtual_texture = {.texture = 7, .layer = 1, .udim = true}};
    const GpuMaterial record = scene.material_record(scene.add_material(description));
    EXPECT_EQ(record.textures[std::to_underlying(TextureSlot::BASE_COLOR)].image_index,
              RENDERER_TEXTURE_VIRTUAL | 2U << RENDERER_VIRTUAL_TEXTURE_LAYER_SHIFT | 300U);
    EXPECT_EQ(record.textures[std::to_underlying(TextureSlot::NORMAL)].image_index,
              RENDERER_TEXTURE_VIRTUAL | RENDERER_TEXTURE_UDIM | 1U << RENDERER_VIRTUAL_TEXTURE_LAYER_SHIFT | 7U);
    EXPECT_EQ(record.textures[std::to_underlying(TextureSlot::NORMAL)].sampler_index, 5U);
    EXPECT_EQ(record.textures[std::to_underlying(TextureSlot::EMISSIVE)].image_index, NO_TEXTURE);

    // Both an image and a virtual texture, a layer and a texture out of range, no sampler: every problem at once.
    MaterialDescription refused{};
    refused.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = {.image = SampledImageIndex{3}, .sampler = SamplerIndex{1}, .virtual_texture = {.texture = 1}};
    refused.textures[std::to_underlying(TextureSlot::NORMAL)] = {.sampler = SamplerIndex{1}, .virtual_texture = {.texture = RENDERER_MAXIMUM_VIRTUAL_TEXTURES}};
    refused.textures[std::to_underlying(TextureSlot::EMISSIVE)] = {.sampler = SamplerIndex{1}, .virtual_texture = {.texture = 2, .layer = RENDERER_VIRTUAL_TEXTURE_LAYERS}};
    refused.textures[std::to_underlying(TextureSlot::OCCLUSION)] = {.virtual_texture = {.texture = 2}};
    try
    {
        static_cast<void>(scene.add_material(refused));
        ADD_FAILURE() << "the material was accepted";
    }
    catch (const InvalidUsageError& error)
    {
        const std::string_view message = error.what();
        EXPECT_NE(message.find("names both an image and a virtual texture"), std::string_view::npos) << message;
        EXPECT_NE(message.find("virtual texture 65536 layer 0 is out of range"), std::string_view::npos) << message;
        EXPECT_NE(message.find("virtual texture 2 layer 4 is out of range"), std::string_view::npos) << message;
        EXPECT_NE(message.find("has an image but no sampler"), std::string_view::npos) << message;
    }
}

TEST(SceneMaterialTest, RuntimeAndWorldMappedSlotsAreWrittenRelativeToTheOrigin)
{
    Scene scene{SMALL};
    const TextureTransform transform{.offset = {.x = 0.25F, .y = -0.5F}, .rotation = 0.3F, .scale = {.x = 1.0F / 32.0F, .y = 1.0F / 48.0F}};
    MaterialDescription description{};
    // A runtime texture read at the world's x and z (repeating), an image read at the world's x and z (not repeating), a streamed
    // texture read at the mesh's coordinates.
    description.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = {
        .sampler = SamplerIndex{3},
        .transform = transform,
        .virtual_texture = {.texture = 7, .runtime = true, .repeating = true},
        .coordinates = TextureCoordinates::WORLD_XZ};
    description.textures[std::to_underlying(TextureSlot::OCCLUSION)] = {
        .image = SampledImageIndex{9}, .sampler = SamplerIndex{3}, .transform = transform, .coordinates = TextureCoordinates::WORLD_XZ};
    description.textures[std::to_underlying(TextureSlot::EMISSIVE)] = {.sampler = SamplerIndex{3}, .virtual_texture = {.texture = 2}};
    const MaterialHandle material = scene.add_material(description);

    const WorldPoint far{.x = 1048576.0, .y = 0.0, .z = -2097152.0};
    for (const WorldPoint origin : {WorldPoint{}, far})
    {
        const GpuMaterial record = scene.material_record(material, origin);
        const GpuRecordField& mapped = records::MATERIAL.field("world_mapped");
        EXPECT_EQ((record.flags >> mapped.shift) & ((1U << mapped.bits) - 1U),
                  (1U << std::to_underlying(TextureSlot::BASE_COLOR)) | (1U << std::to_underlying(TextureSlot::OCCLUSION)));
        const GpuTextureSlot& base = record.textures[std::to_underlying(TextureSlot::BASE_COLOR)];
        EXPECT_EQ(base.image_index, RENDERER_TEXTURE_VIRTUAL | RENDERER_TEXTURE_RUNTIME | 7U);
        EXPECT_EQ(record.textures[std::to_underlying(TextureSlot::EMISSIVE)].image_index, RENDERER_TEXTURE_VIRTUAL | 2U);
        // The offsets: u = a x + b z + c at the origin, in double from the transform's values; a turn of it for the repeating texture.
        const double cosine = std::cos(double{transform.rotation});
        const double sine = std::sin(double{transform.rotation});
        const double scale_x = transform.scale.x;
        const double scale_y = transform.scale.y;
        const double u = cosine * scale_x * origin.x + sine * scale_y * origin.z + double{transform.offset.x};
        const double v = -sine * scale_x * origin.x + cosine * scale_y * origin.z + double{transform.offset.y};
        EXPECT_NEAR(base.transform_u[2], u - std::floor(u), 1e-6);
        EXPECT_NEAR(base.transform_v[2], v - std::floor(v), 1e-6);
        const GpuTextureSlot& occlusion = record.textures[std::to_underlying(TextureSlot::OCCLUSION)];
        EXPECT_NEAR(occlusion.transform_u[2], u, std::abs(u) * 1e-7 + 1e-7);
        EXPECT_NEAR(occlusion.transform_v[2], v, std::abs(v) * 1e-7 + 1e-7);
        // The linear part does not depend on the origin.
        EXPECT_FLOAT_EQ(base.transform_u[0], static_cast<float>(cosine * scale_x));
        EXPECT_FLOAT_EQ(base.transform_v[1], static_cast<float>(cosine * scale_y));
    }

    // A MASK material's base color: neither at the world's x and z nor from a runtime texture.
    description.alpha_mode = AlphaMode::MASK;
    EXPECT_THROW(static_cast<void>(scene.add_material(description)), InvalidUsageError);
    description.textures[std::to_underlying(TextureSlot::BASE_COLOR)].coordinates = TextureCoordinates::MESH;
    EXPECT_THROW(static_cast<void>(scene.add_material(description)), InvalidUsageError);
    description.textures[std::to_underlying(TextureSlot::BASE_COLOR)].virtual_texture.runtime = false;
    EXPECT_NO_THROW(static_cast<void>(scene.add_material(description)));
}

TEST(SceneMaterialTest, LightsAreCheckedWhole)
{
    Scene scene{SMALL};
    const auto problems = [&scene](const LightDescription& description) -> std::string
    {
        try
        {
            (void)scene.add_light(description);
        }
        catch (const InvalidUsageError& error)
        {
            return error.what();
        }
        return {};
    };
    EXPECT_NE(problems({.kind = LightKind::POINT, .intensity = -1.0F, .range = -2.0F}).find("must be finite and not negative"), std::string::npos);
    EXPECT_NE(problems({.kind = LightKind::SPOT, .inner_cone_angle = 0.5F, .outer_cone_angle = 0.4F}).find("cone angles"), std::string::npos);
    EXPECT_NE(problems({.kind = LightKind::DIRECTIONAL, .radius = 1.0F}).find("quarter turn"), std::string::npos);
    EXPECT_NE(problems({.kind = LightKind::RECTANGLE, .width = 1.0F}).find("width and a height"), std::string::npos);
    EXPECT_NE(problems({.kind = LightKind::DISK}).find("disk needs a radius"), std::string::npos);
    EXPECT_NE(problems({.kind = LightKind::RECTANGLE, .direction = {.x = 1.0F}, .axis = {.x = 1.0F}, .width = 1.0F, .height = 1.0F}).find("parallel to its direction"),
              std::string::npos);
    EXPECT_NE(problems({.kind = LightKind::POINT, .direction = {}}).find("direction is zero"), std::string::npos);
    // Profiles: only point and spot lights take one, and it must be live.
    IesProfile profile = *read_ies_profile(bytes_of(PROFILE_TEXT));
    const IesProfileHandle handle = scene.add_ies_profile(profile);
    EXPECT_NE(problems({.kind = LightKind::TUBE, .length = 1.0F, .ies_profile = handle}).find("only point and spot"), std::string::npos);
    const LightHandle shaped = scene.add_light({.kind = LightKind::SPOT, .axis = {.x = 1.0F, .y = 1.0F}, .ies_profile = handle});
    // The axis is made perpendicular to the direction (−y): x remains.
    const GpuLight record = scene.light_record(shaped, {});
    EXPECT_NEAR(record.axis[0], 1.0F, 1e-6F);
    EXPECT_NEAR(record.axis[1], 0.0F, 1e-6F);
    // Until its table is uploaded the light shines without its profile; then its record names the profile's slot.
    EXPECT_EQ(record.ies_profile, NO_IES_PROFILE);
    std::vector<std::byte> staging(IES_TABLE_VALUES * sizeof(float));
    std::vector<GeometryCopy> copies{};
    scene.plan_geometry(staging, copies);
    ASSERT_EQ(copies.size(), 1U);
    EXPECT_EQ(copies[0].target, GeometryTarget::IES_TABLES);
    EXPECT_EQ(scene.light_record(shaped, {}).ies_profile, scene.slot(handle));
    EXPECT_THROW(scene.remove_ies_profile(handle), InvalidUsageError) << "a profile in use cannot be removed";
    scene.remove_light(shaped);
    scene.remove_ies_profile(handle);
    EXPECT_NE(problems({.kind = LightKind::POINT, .ies_profile = handle}).find("removed"), std::string::npos);
}

} // namespace
