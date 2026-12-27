// The CPU references of the renderer's post-processing (render-design.md R11b): the tonemappers at points their definitions give, the
// PQ transfer function at published values, BT.2390's display mapping, the HDR encodings, grading LUTs, metering and adaptation.
#include <gtest/gtest.h>

import std;
import gfx.renderer;

namespace
{

using namespace gfx::renderer;

TEST(PostReferenceTest, TonemappersAreTheirPublishedCurves)
{
    // Narkowicz's ACES fit: 0 → 0, 1 → 2.54 / 3.16, saturating at 1.
    EXPECT_FLOAT_EQ(tonemap_aces_fitted({0.0F, 0.0F, 0.0F})[0], 0.0F);
    EXPECT_NEAR(tonemap_aces_fitted({1.0F, 1.0F, 1.0F})[0], 2.54 / 3.16, 1.0e-6);
    EXPECT_FLOAT_EQ(tonemap_aces_fitted({1000.0F, 1000.0F, 1000.0F})[0], 1.0F);
    // Khronos PBR Neutral: below 0.76 the color less the 0.04 offset; white compressed to 1 − 0.24² / 0.44, gray kept gray.
    const LinearColor half = tonemap_pbr_neutral({0.5F, 0.5F, 0.5F});
    EXPECT_NEAR(half[0], 0.46, 1.0e-6);
    const LinearColor white = tonemap_pbr_neutral({1.0F, 1.0F, 1.0F});
    EXPECT_NEAR(white[0], 1.0 - 0.24 * 0.24 / 0.44, 1.0e-6);
    EXPECT_FLOAT_EQ(white[0], white[1]);
    EXPECT_FLOAT_EQ(white[1], white[2]);
    // A dark color's offset is its smallest component's toe: x − 6.25 x².
    const LinearColor dark = tonemap_pbr_neutral({0.04F, 0.2F, 0.3F});
    EXPECT_NEAR(dark[1], 0.2 - (0.04 - 6.25 * 0.04 * 0.04), 1.0e-6);
    // AgX: black to black, grays increasing and staying (nearly) gray, everything in [0, 1].
    EXPECT_FLOAT_EQ(tonemap_agx({0.0F, 0.0F, 0.0F})[0], 0.0F);
    float previous = 0.0F;
    for (float exposure = -12.0F; exposure <= 8.0F; exposure += 0.25F)
    {
        const float value = std::exp2(exposure);
        const LinearColor gray = tonemap_agx({value, value, value});
        EXPECT_GE(gray[0], previous) << exposure;
        EXPECT_LE(gray[0], 1.0F);
        EXPECT_NEAR(gray[0], gray[1], 2.0e-3) << exposure;
        EXPECT_NEAR(gray[1], gray[2], 2.0e-3) << exposure;
        previous = gray[0];
    }
    EXPECT_GT(tonemap_agx({0.18F, 0.18F, 0.18F})[0], 0.1F);
    // NONE clamps.
    EXPECT_FLOAT_EQ(tonemap(Tonemapper::NONE, {2.0F, -1.0F, 0.5F})[0], 1.0F);
    EXPECT_FLOAT_EQ(tonemap(Tonemapper::NONE, {2.0F, -1.0F, 0.5F})[1], 0.0F);
}

TEST(PostReferenceTest, PqIsTheSt2084Curve)
{
    // Published values of SMPTE ST 2084: 100 cd/m² → 0.5081, 1000 → 0.7518, 10 000 → 1.
    EXPECT_NEAR(encode_pq(100.0F), 0.50808, 5.0e-5);
    EXPECT_NEAR(encode_pq(1000.0F), 0.75183, 5.0e-5);
    EXPECT_NEAR(encode_pq(10000.0F), 1.0, 1.0e-6);
    for (float nits = 0.01F; nits <= 10000.0F; nits *= 1.37F)
    {
        EXPECT_NEAR(decode_pq(encode_pq(nits)), nits, nits * 2.0e-3) << nits;
    }
}

TEST(PostReferenceTest, TheDisplayMappingKeepsWhatFitsAndRollsOffToThePeak)
{
    // BT.2390: the identity below the knee 1.5 PQ(peak) − 0.5, PQ(peak) at the top, increasing and continuous (slope 1 at the knee).
    for (const float peak : {400.0F, 1000.0F, 4000.0F})
    {
        const float maximum = encode_pq(peak);
        const float knee = 1.5F * maximum - 0.5F;
        EXPECT_FLOAT_EQ(display_mapping(knee * 0.5F, peak), knee * 0.5F);
        EXPECT_NEAR(display_mapping(1.0F, peak), maximum, 1.0e-6);
        float previous = 0.0F;
        for (float signal = 0.0F; signal <= 1.0F; signal += 1.0F / 512.0F)
        {
            const float mapped = display_mapping(signal, peak);
            EXPECT_GE(mapped, previous) << signal;
            EXPECT_LE(mapped, maximum + 1.0e-6F);
            previous = mapped;
        }
        const float step = 1.0e-3F;
        EXPECT_NEAR((display_mapping(knee + step, peak) - display_mapping(knee, peak)) / step, 1.0, 0.01) << peak;
    }
}

TEST(PostReferenceTest, OutputsEncodeTheirDisplays)
{
    // Paper white on HDR10: PQ(203 cd/m²) on every channel (BT.2020 keeps white); on scRGB: 203 / 80. SRGB: the tonemapper then sRGB.
    const LinearColor hdr10 = encode_output(OutputEncoding::HDR10, Tonemapper::ACES_FITTED, {1.0F, 1.0F, 1.0F}, 203.0F, 1000.0F);
    EXPECT_NEAR(hdr10[0], encode_pq(203.0F), 1.0e-5);
    EXPECT_NEAR(hdr10[1], encode_pq(203.0F), 1.0e-5);
    const LinearColor scrgb = encode_output(OutputEncoding::SCRGB, Tonemapper::ACES_FITTED, {1.0F, 0.5F, 0.25F}, 203.0F, 1000.0F);
    EXPECT_NEAR(scrgb[0], 203.0 / 80.0, 1.0e-4);
    EXPECT_NEAR(scrgb[1], 0.5 * 203.0 / 80.0, 1.0e-4);
    // Past the display: the largest component at the peak, the hue kept.
    const LinearColor bright = encode_output(OutputEncoding::SCRGB, Tonemapper::NONE, {400.0F, 200.0F, 100.0F}, 203.0F, 1000.0F);
    EXPECT_NEAR(bright[0] * 80.0F, 1000.0, 1.0);
    EXPECT_NEAR(bright[1] / bright[0], 0.5, 1.0e-5);
    const LinearColor sdr = encode_output(OutputEncoding::SRGB, Tonemapper::PBR_NEUTRAL, {0.5F, 0.25F, 0.125F}, 203.0F, 1000.0F);
    EXPECT_FLOAT_EQ(sdr[0], encode_srgb(tonemap_pbr_neutral({0.5F, 0.25F, 0.125F})[0]));
    // BT.2087's matrix keeps white and sends pure BT.709 red inside BT.2020.
    const LinearColor wide_white = bt709_to_bt2020({1.0F, 1.0F, 1.0F});
    EXPECT_NEAR(wide_white[0], 1.0, 1.0e-6);
    EXPECT_NEAR(wide_white[2], 1.0, 1.0e-6);
    const LinearColor wide_red = bt709_to_bt2020({1.0F, 0.0F, 0.0F});
    EXPECT_NEAR(wide_red[0], 0.6274, 1.0e-4);
    EXPECT_NEAR(wide_red[1], 0.0691, 1.0e-4);
}

TEST(PostReferenceTest, AnIdentityGradingLutGivesTheColorBack)
{
    // The shaper and its inverse; an identity LUT returns colors between 2^−15 and 2^8 to rounding, at any size; other LUTs act in
    // the log encoding (a constant added to every texel: a gain).
    for (float exposure = -14.5F; exposure <= 7.5F; exposure += 0.37F)
    {
        const float value = std::exp2(exposure);
        EXPECT_NEAR(grading_unshaper(grading_shaper(value)), value, value * 1.0e-5) << exposure;
    }
    for (const std::uint32_t size : {2U, 17U, 32U})
    {
        const std::vector<float> lut = identity_grading_lut(size);
        ASSERT_EQ(lut.size(), std::size_t{size} * size * size * 3);
        for (const LinearColor color : {LinearColor{0.18F, 0.5F, 0.02F}, LinearColor{4.0F, 0.001F, 1.0F}, LinearColor{100.0F, 30.0F, 0.0001F}})
        {
            const LinearColor result = graded(lut, size, color);
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                EXPECT_NEAR(result[channel], color[channel], color[channel] * 2.0e-5) << size << ", channel " << channel;
            }
        }
    }
    // One stop brighter: every encoded value + 1/23.
    std::vector<float> gain = identity_grading_lut(17);
    for (float& value : gain)
    {
        value += 1.0F / 23.0F;
    }
    const LinearColor brighter = graded(gain, 17, {0.25F, 0.5F, 2.0F});
    EXPECT_NEAR(brighter[0], 0.5, 1.0e-5);
    EXPECT_NEAR(brighter[2], 4.0, 1.0e-4);
}

TEST(PostReferenceTest, MeteringAveragesTheMiddleOfTheHistogram)
{
    // Every pixel in one bin: its center. A tenth of the pixels much brighter: outside the high fraction 0.9, not metered.
    constexpr float MINIMUM = -9.0F;
    constexpr float MAXIMUM = 15.0F;
    const float width = (MAXIMUM - MINIMUM) / static_cast<float>(RENDERER_EXPOSURE_BINS);
    std::vector<std::uint32_t> histogram(RENDERER_EXPOSURE_BINS, 0);
    histogram[100] = 900;
    EXPECT_NEAR(metered_log2_luminance(histogram, MINIMUM, MAXIMUM, 0.4F, 0.9F), MINIMUM + 100.5F * width, 1.0e-5);
    histogram[250] = 100;
    EXPECT_NEAR(metered_log2_luminance(histogram, MINIMUM, MAXIMUM, 0.4F, 0.9F), MINIMUM + 100.5F * width, 1.0e-5);
    // Half the pixels in bin 50, half in bin 150, metered over all: the mean of the centers.
    std::ranges::fill(histogram, 0U);
    histogram[50] = 500;
    histogram[150] = 500;
    EXPECT_NEAR(metered_log2_luminance(histogram, MINIMUM, MAXIMUM, 0.0F, 1.0F), MINIMUM + 100.5F * width, 1.0e-4);
    EXPECT_TRUE(std::isnan(metered_log2_luminance(std::vector<std::uint32_t>(RENDERER_EXPOSURE_BINS, 0), MINIMUM, MAXIMUM, 0.4F, 0.9F)));
    // Bins: below the range bin 0, above it the last, black and non-finite values none.
    EXPECT_EQ(exposure_bin(std::exp2(MINIMUM - 3.0F), MINIMUM, MAXIMUM), 0);
    EXPECT_EQ(exposure_bin(std::exp2(MAXIMUM + 3.0F), MINIMUM, MAXIMUM), static_cast<std::int32_t>(RENDERER_EXPOSURE_BINS - 1));
    EXPECT_EQ(exposure_bin(0.0F, MINIMUM, MAXIMUM), -1);
    EXPECT_EQ(exposure_bin(std::numeric_limits<float>::infinity(), MINIMUM, MAXIMUM), -1);
    // The target: log2 L + 3 − compensation, clamped; adaptation: 1 − e^(−rate t) of the way, the rate by the direction.
    EXPECT_FLOAT_EQ(target_ev100(5.0F, 1.0F, -6.0F, 18.0F), 7.0F);
    EXPECT_FLOAT_EQ(target_ev100(20.0F, 0.0F, -6.0F, 18.0F), 18.0F);
    EXPECT_NEAR(adapted_ev100(4.0F, 8.0F, 0.5F, 3.0F, 1.0F), 4.0 + 4.0 * (1.0 - std::exp(-1.5)), 1.0e-5);
    EXPECT_NEAR(adapted_ev100(8.0F, 4.0F, 0.5F, 3.0F, 1.0F), 8.0 - 4.0 * (1.0 - std::exp(-0.5)), 1.0e-5);
}

TEST(PostReferenceTest, VignettingFollowsTheCosineFourthLaw)
{
    // 1 at the center, 1 − vignette at the corners (to the pixel centers' distance), cos⁴ in between.
    EXPECT_NEAR(vignette_factor(50, 50, 101, 101, 0.4F), 1.0, 1.0e-6);
    const float corner = vignette_factor(0, 0, 1000, 1000, 0.4F);
    EXPECT_NEAR(corner, 0.6, 2.0e-3);
    EXPECT_GT(vignette_factor(250, 250, 1000, 1000, 0.4F), corner);
    // Grain noise: uniform in [0, 1), a new value each frame.
    double sum = 0.0;
    for (std::uint32_t pixel = 0; pixel < 10000; ++pixel)
    {
        const float noise = grain_noise(pixel % 100, pixel / 100, 7);
        EXPECT_GE(noise, 0.0F);
        EXPECT_LT(noise, 1.0F);
        sum += noise;
    }
    EXPECT_NEAR(sum / 10000.0, 0.5, 0.01);
    EXPECT_NE(grain_noise(3, 4, 1), grain_noise(3, 4, 2));
}

TEST(PostReferenceTest, CirclesOfConfusionFollowTheThinLens)
{
    // A 50 mm lens on a 24 mm sensor sees 2 atan(12 / 50) vertically.
    const float angle = 2.0F * std::atan(0.012F / 0.05F);
    EXPECT_NEAR(focal_length(angle, 0.024F), 0.05, 1.0e-7);
    // At f/2 focused at 5 m, a point infinitely far is a blur of diameter f² / (N (F − f)) on the sensor: 0.2525 mm; 1080 pixels on
    // 24 mm make it 11.36 pixels (a radius, as the shader takes it: the scale names the circle's size in the gather's units).
    const float scale = circle_of_confusion_scale(0.05F, 2.0F, 5.0F, 1080.0F / 0.024F);
    EXPECT_NEAR(scale, 0.05 * 0.05 / (2.0 * 4.95) * 45000.0, 1.0e-3);
    // Signed: 0 at the focus, negative in front, toward the scale far away (the background is the scale itself), clamped.
    EXPECT_EQ(circle_of_confusion(5.0F, scale, 5.0F, 32.0F), 0.0F);
    EXPECT_NEAR(circle_of_confusion(2.5F, scale, 5.0F, 32.0F), -scale, 1.0e-5);
    EXPECT_NEAR(circle_of_confusion(10.0F, scale, 5.0F, 32.0F), scale * 0.5F, 1.0e-5);
    EXPECT_GT(circle_of_confusion(1000.0F, scale, 5.0F, 32.0F), scale * 0.99F);
    EXPECT_EQ(circle_of_confusion(RENDERER_DEPTH_OF_FIELD_FAR, scale, 5.0F, 32.0F), scale);
    EXPECT_EQ(circle_of_confusion(0.5F, scale, 5.0F, 16.0F), -16.0F);
    EXPECT_EQ(circle_of_confusion(RENDERER_DEPTH_OF_FIELD_FAR, 40.0F, 5.0F, 16.0F), 16.0F);
    // The gather's disk: the first sample nearest the center, the radii growing, every sample inside the unit disk.
    const auto disk = depth_of_field_disk();
    for (std::size_t index = 1; index < disk.size(); ++index)
    {
        EXPECT_GT(std::hypot(disk[index][0], disk[index][1]), std::hypot(disk[index - 1][0], disk[index - 1][1]));
        EXPECT_LT(std::hypot(disk[index][0], disk[index][1]), 1.0F);
    }
}

} // namespace
