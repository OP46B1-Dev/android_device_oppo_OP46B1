// SPDX-License-Identifier: Apache-2.0

package vendor.oplus.hardware.fusionlight;

/** The caller cannot select a display, region or pixel format. */
@VintfStability
interface IFusionLight {
    /** Leakage relative to white in the fixed ALS region, or -1 if unavailable. */
    float getScreenLevel();
}
