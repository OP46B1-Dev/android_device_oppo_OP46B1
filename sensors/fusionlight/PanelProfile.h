// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstdint>
#include <iterator>

namespace op46b1 {

// ColorOS 11.1, project 18097 (710R), /my_product/etc/fusionlight_profile/
// oplus_fusion_light_args_panel.xml v1. The RGBW polynomials, gray weights and
// MaxCal values come from the panel profile. RGB Max was fitted to STK2x2x
// measurements of red, green, blue and mid-gray at five backlight levels,
// weighting by white leakage at each level and retaining the original WMax.
inline float screenLevel(uint8_t r, uint8_t g, uint8_t b) {
    constexpr auto response = [](float red, float green, float blue) {
        constexpr float rMax = 574.0f;
        constexpr float gMax = 636.0f;
        constexpr float bMax = 420.0f;
        constexpr float wMax = 1352.0f;
        const float gray = 0.321f * red + 0.404f * green + 0.275f * blue;
        const float rc = ((0.0000117099f * red + 0.00196f) * red + 0.36023f) * red;
        const float gc = ((0.0000188689f * green + 0.00218f) * green + 0.29956f) * green;
        const float bc = ((0.0000112183f * blue + 0.00255f) * blue + 0.16966f) * blue;
        const float wc = ((0.0000204754f * gray - 0.00371f) * gray + 0.46549f) * gray;
        return rc * (rMax / 413.0f) + gc * (gMax / 527.0f) + bc * (bMax / 392.0f) -
               wc * ((rMax + gMax + bMax - wMax) / 206.0f);
    };
    constexpr float white = response(255, 255, 255);
    return std::clamp(response(r, g, b) / white, 0.0f, 1.0f);
}

// White minus black lux measured on OP46B1 at nominal 10-bit panel levels.
// Use the median after the sensor settles, averaging repeated measurements.
inline float whiteLeakage(int dbv) {
    struct Point {
        int dbv;
        float lux;
    };
    static constexpr Point curve[] = {
            {0, 0.0f},     {12, 16.5f},   {36, 44.0f},   {77, 81.0f},   {157, 169.7f},
            {298, 302.0f}, {399, 406.0f}, {640, 647.5f}, {801, 808.0f}, {1023, 1038.2f},
    };
    if (dbv <= 0) return 0.0f;
    for (std::size_t i = 1; i < std::size(curve); ++i) {
        const auto& lo = curve[i - 1];
        const auto& hi = curve[i];
        if (dbv <= hi.dbv) {
            const float t = static_cast<float>(dbv - lo.dbv) / (hi.dbv - lo.dbv);
            return lo.lux + t * (hi.lux - lo.lux);
        }
    }
    return curve[std::size(curve) - 1].lux;
}

}  // namespace op46b1
