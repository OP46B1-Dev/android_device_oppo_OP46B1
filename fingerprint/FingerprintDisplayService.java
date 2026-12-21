/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package org.lineageos.op46b1;

import android.content.Context;
import android.hardware.biometrics.BiometricStateListener;
import android.hardware.fingerprint.FingerprintManager;
import android.os.PowerManager;
import android.util.Slog;

import com.android.server.SystemService;
import com.android.server.wm.ActivityTaskManagerInternal;

import java.io.FileOutputStream;
import java.io.IOException;

/** Allow fingerprint illumination before touch only during an awake session. */
public final class FingerprintDisplayService extends SystemService
        implements ActivityTaskManagerInternal.ScreenObserver {
    private static final String TAG = "FingerprintDisplay";
    private static final String IDLE_HBM =
            "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/fingerprint_idle_hbm";

    private final PowerManager mPower;
    private boolean mActive;

    public FingerprintDisplayService(Context context) {
        super(context);
        mPower = context.getSystemService(PowerManager.class);
    }

    @Override
    public void onStart() {
        setIdleHbm(false);
        getLocalService(ActivityTaskManagerInternal.class).registerScreenObserver(this);
        getContext().getSystemService(FingerprintManager.class).registerBiometricStateListener(
                new BiometricStateListener() {
                    @Override
                    public void onStateChanged(int state) {
                        onSessionChanged(state != STATE_IDLE);
                    }
                });
    }

    private synchronized void onSessionChanged(boolean active) {
        mActive = active;
        // Keyguard may start authentication before the screen observer runs.
        setIdleHbm(active && mPower.isInteractive());
    }

    @Override
    public synchronized void onAwakeStateChanged(boolean awake) {
        if (mActive) {
            setIdleHbm(awake && mPower.isInteractive());
        }
    }

    private static void setIdleHbm(boolean enable) {
        try (FileOutputStream out = new FileOutputStream(IDLE_HBM)) {
            out.write(enable ? '1' : '0');
        } catch (IOException e) {
            Slog.e(TAG, "Unable to update fingerprint illumination", e);
        }
    }
}
