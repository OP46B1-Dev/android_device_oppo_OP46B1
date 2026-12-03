/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

package org.lineageos.camerahelper

import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.os.Handler
import android.util.Log

/** PCAM00's SSC fall detector. The motor driver also handles its own free-fall IRQ. */
class FallHandler(
    private val sensorManager: SensorManager,
    private val handler: Handler,
    private val onFall: () -> Unit,
) : SensorEventListener {
    private var activeSensor: Sensor? = null

    fun start() {
        if (activeSensor != null) return
        try {
            val sensor = sensorManager.getSensorList(FALL_SENSOR_TYPE).lastOrNull()
            if (sensor == null ||
                !sensorManager.registerListener(this, sensor, SensorManager.SENSOR_DELAY_FASTEST, handler)
            ) {
                Log.w(TAG, "SSC fall detector unavailable")
                return
            }
            activeSensor = sensor
        } catch (e: RuntimeException) {
            Log.w(TAG, "Unable to register SSC fall detector", e)
        }
    }

    fun stop() {
        val sensor = activeSensor ?: return
        activeSensor = null
        sensorManager.unregisterListener(this, sensor)
    }

    override fun onSensorChanged(event: SensorEvent) {
        if (event.sensor == activeSensor && event.values.isNotEmpty() && event.values[0] != 0f) {
            onFall()
        }
    }

    override fun onAccuracyChanged(sensor: Sensor, accuracy: Int) = Unit

    private companion object {
        const val TAG = "CameraFallHandler"
        const val FALL_SENSOR_TYPE = 33_171_006
    }
}
