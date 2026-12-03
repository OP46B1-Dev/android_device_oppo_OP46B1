/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

package org.lineageos.camerahelper

import android.app.ActivityManager
import android.app.AlertDialog
import android.app.Service
import android.content.Intent
import android.hardware.SensorManager
import android.hardware.camera2.CameraAccessException
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.IHwBinder
import android.os.Looper
import android.os.ServiceManager
import android.os.SystemClock
import android.util.Log
import android.view.WindowManager
import android.widget.Toast
import vendor.oplus.hardware.camera.signal.V1_0.CameraState
import vendor.oplus.hardware.camera.signal.V1_0.ICameraSignal
import vendor.oplus.hardware.camera.signal.V1_0.ICameraSignalListener
import vendor.oplus.hardware.motor.IMotor

class CameraMotorService : Service() {
    private lateinit var stateThread: HandlerThread
    private lateinit var stateHandler: Handler
    private lateinit var cameraManager: CameraManager
    private lateinit var sensorManager: SensorManager
    private val mainHandler = Handler(Looper.getMainLooper())

    private var signal: ICameraSignal? = null
    private var motor: IMotor? = null
    private var fallHandler: FallHandler? = null
    private var calibrationReady = false
    private var ownerCallbackRegistered = false
    // Retain the last owner through close, so a release arriving from the shim
    // can still use the foreground/background delay.
    private val cameraOwners = mutableMapOf<Int, String>()
    private var torchCallbackRegistered = false
    @Volatile private var destroyed = false

    private val sessions = mutableMapOf<SessionKey, Int>()
    private val lastSequence = mutableMapOf<SessionKey, Long>()
    private val latestSessionId = mutableMapOf<Int, Long>()
    private val cameraIdsAwaitingReplay = mutableSetOf<Int>()
    private val torchStates = mutableMapOf<String, Boolean>()
    private val torchInModule = mutableMapOf<String, Boolean>()

    private var commandedDirection = DIRECTION_UNKNOWN
    private var movingDirection = DIRECTION_UNKNOWN
    private var settledDirection = DIRECTION_UNKNOWN
    private var faultDirection = DIRECTION_UNKNOWN
    private val suppressedAbnormalUntilMillis = mutableMapOf<Int, Long>()
    private val staleMoveEventGuards = mutableMapOf<Int, StaleMoveEventGuard>()
    private var cameraReleaseAtUptime = 0L
    private var torchReleaseAtUptime = 0L
    private var lockedRetries = 0
    private var lastLockedRetryUptime = 0L
    private var safetyReason = SafetyReason.NONE
    private var safetySessions = emptySet<SessionKey>()
    private var resumeAfterFall = false
    private val pendingTorchDisableIds = mutableSetOf<String>()
    private var activeDialog: AlertDialog? = null
    private val lastMotorEventByCode = mutableMapOf<Int, Long>()

    private val signalListener = object : ICameraSignalListener.Stub() {
        override fun onCameraStateChanged(
            cameraId: Int,
            state: Int,
            sessionId: Long,
            sequence: Long,
            configurationId: Int,
        ) {
            if (destroyed) return
            stateHandler.post {
                if (!destroyed) {
                    handleCameraState(cameraId, state, sessionId, sequence)
                }
            }
        }

        override fun onMotorEvent(scanCode: Int, eventTimeNanos: Long) {
            if (destroyed) return
            stateHandler.post {
                if (!destroyed) handleMotorEvent(scanCode, eventTimeNanos)
            }
        }
    }

    private val ownerCallback = object : CameraManager.AvailabilityCallback() {
        override fun onCameraOpened(cameraId: String, packageId: String) {
            cameraId.toIntOrNull()?.let { cameraOwners[it] = packageId }
        }
    }

    private val torchCallback = object : CameraManager.TorchCallback() {
        override fun onTorchModeChanged(cameraId: String, enabled: Boolean) {
            if (destroyed) return
            if (!isMotorTorch(cameraId)) return
            val wasEnabled = torchStates[cameraId] == true
            torchStates[cameraId] = enabled
            if (enabled) {
                torchReleaseAtUptime = 0L
            } else if (wasEnabled) {
                torchReleaseAtUptime = SystemClock.uptimeMillis() + DEFAULT_RELEASE_MILLIS
            }
            if (!enabled) {
                pendingTorchDisableIds.remove(cameraId)
                cancelTorchDisableRetryIfIdle()
            }
            if (enabled && safetyReason != SafetyReason.NONE) {
                disableTorch(setOf(cameraId))
            }
            reconcileMotorState()
        }

        override fun onTorchModeUnavailable(cameraId: String) {
            if (destroyed) return
            if (!isMotorTorch(cameraId)) return
            if (torchStates.put(cameraId, false) == true) {
                torchReleaseAtUptime = SystemClock.uptimeMillis() + DEFAULT_RELEASE_MILLIS
            }
            pendingTorchDisableIds.remove(cameraId)
            cancelTorchDisableRetryIfIdle()
            reconcileMotorState()
        }
    }

    private val motorDeathRecipient = IBinder.DeathRecipient {
        if (!destroyed) {
            stateHandler.post {
                if (destroyed) return@post
                Log.e(TAG, "Motor HAL died")
                motor = null
                calibrationReady = false
                commandedDirection = DIRECTION_UNKNOWN
                movingDirection = DIRECTION_UNKNOWN
                settledDirection = DIRECTION_UNKNOWN
                resetLockedRetry()
                suppressedAbnormalUntilMillis.clear()
                staleMoveEventGuards.clear()
                scheduleReconnect()
            }
        }
    }

    private val signalDeathRecipient = IHwBinder.DeathRecipient {
        if (!destroyed) {
            stateHandler.post {
                if (destroyed) return@post
                Log.e(TAG, "Camera signal broker died")
                signal = null
                // The restarted broker may replay the same camera generation.
                lastSequence.clear()
                cameraIdsAwaitingReplay.clear()
                latestSessionId.keys.toCollection(cameraIdsAwaitingReplay)
                stateHandler.removeCallbacks(signalReplayTimeoutRunnable)
                if (cameraIdsAwaitingReplay.isNotEmpty()) {
                    stateHandler.postDelayed(
                        signalReplayTimeoutRunnable,
                        SIGNAL_REPLAY_TIMEOUT_MILLIS,
                    )
                }
                scheduleReconnect()
            }
        }
    }

    private val reconnectRunnable = Runnable { connectServices() }
    private val inputRetryRunnable = Runnable { startInputObservers() }
    private val torchDisableRetryRunnable = Runnable {
        if (destroyed || pendingTorchDisableIds.isEmpty()) return@Runnable
        disableTorch(pendingTorchDisableIds.toSet())
        reconcileMotorState()
    }

    private val downRunnable = Runnable { reconcileMotorState() }

    private val lockedRetryRunnable = Runnable {
        val direction = faultDirection
        if (direction == DIRECTION_UNKNOWN || destroyed) return@Runnable
        val targetUp = hasRaiseDemand() && safetyReason == SafetyReason.NONE
        if ((direction == IMotor.DIRECTION_UP) != targetUp) {
            resetLockedRetry()
            reconcileMotorState()
            return@Runnable
        }
        lockedRetries++
        lastLockedRetryUptime = SystemClock.uptimeMillis()
        requestMove(direction, IMotor.START_FORCE, force = true)
        if (direction == IMotor.DIRECTION_UP && lockedRetries == 5) notifyRaiseFailure()
    }

    // Recover a lost key event from the driver's actual position and motion state.
    private val moveWatchdogRunnable = object : Runnable {
        override fun run() {
            if (destroyed || !moveInFlight()) return
            val target = commandedDirection
            val state = readHardwareMotorState()
            if (state == null || state.movingDirection != DIRECTION_UNKNOWN) {
                if (state != null) applyHardwareMotorState(state)
                stateHandler.postDelayed(this, MOVE_WATCHDOG_INTERVAL_MILLIS)
                return
            }
            if (target != DIRECTION_UNKNOWN && state.positionDirection != target) {
                handleMoveAbnormal(target)
                return
            }
            applyHardwareMotorState(state)
            commandedDirection = state.positionDirection
            resetLockedRetry()
            reconcileMotorState()
        }
    }

    private val signalReplayTimeoutRunnable = Runnable {
        if (cameraIdsAwaitingReplay.isEmpty()) return@Runnable

        val unreplayedCameraIds = cameraIdsAwaitingReplay.toSet()
        cameraIdsAwaitingReplay.clear()
        sessions.keys.removeAll { it.cameraId in unreplayedCameraIds }
        lastSequence.keys.removeAll { it.cameraId in unreplayedCameraIds }
        deferCameraRelease(CAMERA_RELEASE_MILLIS)
        Log.w(
            TAG,
            "Camera signal replay timed out for ${unreplayedCameraIds.sorted()}; " +
                "discarding stale sessions",
        )
        reconcileMotorState()
    }

    override fun onCreate() {
        super.onCreate()

        stateThread = HandlerThread("CameraMotorCoordinator")
        stateThread.start()
        stateHandler = Handler(stateThread.looper)
        cameraManager = requireNotNull(getSystemService(CameraManager::class.java)) {
            "CameraManager unavailable"
        }
        sensorManager = requireNotNull(getSystemService(SensorManager::class.java)) {
            "SensorManager unavailable"
        }
        stateHandler.post { connectServices() }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        return START_STICKY
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onDestroy() {
        destroyed = true
        if (::stateHandler.isInitialized) {
            stateHandler.post {
                stateHandler.removeCallbacksAndMessages(null)
                try {
                    signal?.unregisterListener(signalListener)
                } catch (e: Exception) {
                    Log.w(TAG, "Unable to unregister camera listener", e)
                }
                unlinkSignalDeathRecipient()
                unlinkMotorDeathRecipient()
                if (torchCallbackRegistered) {
                    try {
                        cameraManager.unregisterTorchCallback(torchCallback)
                    } catch (e: RuntimeException) {
                        Log.w(TAG, "Unable to unregister torch callback", e)
                    }
                    torchCallbackRegistered = false
                }
                if (ownerCallbackRegistered) cameraManager.unregisterAvailabilityCallback(ownerCallback)
                fallHandler?.stop()
                stateThread.quitSafely()
            }
        }
        mainHandler.removeCallbacksAndMessages(null)
        activeDialog?.dismiss()
        activeDialog = null
        super.onDestroy()
    }

    private fun connectServices() {
        if (destroyed) return

        if (motor == null && !connectMotor()) {
            scheduleReconnect()
            return
        }

        if (!calibrationReady) {
            val service = motor ?: run {
                scheduleReconnect()
                return
            }
            try {
                service.initializeCalibration()
                calibrationReady = true
                settledDirection = when (service.getPosition()) {
                    IMotor.POSITION_UP -> IMotor.DIRECTION_UP
                    IMotor.POSITION_DOWN -> IMotor.DIRECTION_DOWN
                    else -> DIRECTION_UNKNOWN
                }
                movingDirection = when (service.getMoveState()) {
                    MOTOR_MOVE_STATE_UP -> IMotor.DIRECTION_UP
                    MOTOR_MOVE_STATE_DOWN -> IMotor.DIRECTION_DOWN
                    else -> DIRECTION_UNKNOWN
                }
                if (movingDirection != DIRECTION_UNKNOWN) {
                    settledDirection = DIRECTION_UNKNOWN
                    stateHandler.postDelayed(moveWatchdogRunnable, MOVE_WATCHDOG_DELAY_MILLIS)
                }
                commandedDirection = if (movingDirection != DIRECTION_UNKNOWN) {
                    movingDirection
                } else {
                    settledDirection
                }
                val exposed = settledDirection != IMotor.DIRECTION_DOWN
                updateFallMonitoring(exposed)
                if (exposed && !hasRaiseDemand()) {
                    // The torch status and broker's session replay arrive asynchronously.
                    deferCameraRelease(DEFAULT_RELEASE_MILLIS)
                }
                resetLockedRetry()
                suppressedAbnormalUntilMillis.clear()
                Log.i(TAG, "Motor calibration initialized")
            } catch (e: Exception) {
                Log.e(TAG, "Unable to initialize motor calibration", e)
                unlinkMotorDeathRecipient()
                motor = null
                calibrationReady = false
                commandedDirection = DIRECTION_UNKNOWN
                movingDirection = DIRECTION_UNKNOWN
                settledDirection = DIRECTION_UNKNOWN
                resetLockedRetry()
                suppressedAbnormalUntilMillis.clear()
                staleMoveEventGuards.clear()
                scheduleReconnect()
                return
            }
        }

        startInputObservers()
        if (signal == null && !connectSignal()) {
            scheduleReconnect()
        }
        reconcileMotorState()
    }

    private fun connectMotor(): Boolean {
        val binder = ServiceManager.checkService(MOTOR_SERVICE) ?: return false
        val service = IMotor.Stub.asInterface(binder) ?: return false
        return try {
            binder.linkToDeath(motorDeathRecipient, 0)
            motor = service
            true
        } catch (e: Exception) {
            Log.w(TAG, "Motor HAL disappeared while connecting", e)
            motor = null
            false
        }
    }

    private fun connectSignal(): Boolean {
        return try {
            val service = ICameraSignal.getService(SIGNAL_INSTANCE, false) ?: return false
            if (!service.asBinder().linkToDeath(signalDeathRecipient, SIGNAL_DEATH_COOKIE)) {
                return false
            }
            service.registerListener(signalListener)
            signal = service
            Log.i(TAG, "Registered with camera signal broker")
            true
        } catch (e: Exception) {
            Log.w(TAG, "Camera signal broker disappeared while connecting", e)
            signal = null
            false
        }
    }

    private fun scheduleReconnect() {
        if (destroyed) return
        stateHandler.removeCallbacks(reconnectRunnable)
        stateHandler.postDelayed(reconnectRunnable, RECONNECT_DELAY_MILLIS)
    }

    private fun startInputObservers() {
        if (destroyed) return
        stateHandler.removeCallbacks(inputRetryRunnable)
        var retryNeeded = false

        if (!ownerCallbackRegistered) {
            try {
                cameraManager.registerAvailabilityCallback(ownerCallback, stateHandler)
                ownerCallbackRegistered = true
            } catch (e: RuntimeException) {
                retryNeeded = true
                Log.e(TAG, "Unable to register camera owner callback; retrying", e)
            }
        }

        if (!torchCallbackRegistered) {
            try {
                cameraManager.registerTorchCallback(torchCallback, stateHandler)
                torchCallbackRegistered = true
            } catch (e: RuntimeException) {
                retryNeeded = true
                Log.e(TAG, "Unable to register torch callback; retrying", e)
            }
        }

        if (retryNeeded) {
            stateHandler.postDelayed(inputRetryRunnable, INPUT_RETRY_DELAY_MILLIS)
        }
    }

    private fun handleCameraState(cameraId: Int, state: Int, sessionId: Long, sequence: Long) {
        val latestSession = latestSessionId[cameraId]
        if (latestSession != null && sessionId < latestSession) return
        val previousState = latestSession?.let { sessions[SessionKey(cameraId, it)] }
        if (latestSession == null || sessionId > latestSession) {
            latestSessionId[cameraId] = sessionId
            sessions.keys.removeAll { it.cameraId == cameraId }
            lastSequence.keys.removeAll { it.cameraId == cameraId }
        }
        val key = SessionKey(cameraId, sessionId)
        val previousSequence = lastSequence[key] ?: Long.MIN_VALUE
        if (sequence <= previousSequence) return
        lastSequence[key] = sequence

        cameraIdsAwaitingReplay.remove(cameraId)
        if (cameraIdsAwaitingReplay.isEmpty()) stateHandler.removeCallbacks(signalReplayTimeoutRunnable)
        when (state) {
            CameraState.FRONT_CAMERA, CameraState.REAR_AUTO_FLASH, CameraState.REAR_ALWAYS_FLASH -> {
                if (state != previousState || latestSession != sessionId) cancelPendingDown()
                sessions[key] = state
            }
            else -> {
                sessions.remove(key)
                if (previousState != null) {
                    val backgroundClose = previousState == CameraState.FRONT_CAMERA &&
                        isCameraOwnerInForeground(cameraId) == false
                    deferCameraRelease(if (backgroundClose) DEFAULT_RELEASE_MILLIS else CAMERA_RELEASE_MILLIS)
                }
            }
        }
        reconcileMotorState()
    }

    private fun reconcileMotorState() {
        if (destroyed || !calibrationReady || motor == null) return
        maybeReleaseSafetyLatch()
        val targetUp = safetyReason == SafetyReason.NONE && hasRaiseDemand()
        val direction = if (targetUp) IMotor.DIRECTION_UP else IMotor.DIRECTION_DOWN
        if (faultDirection != DIRECTION_UNKNOWN && faultDirection != direction) resetLockedRetry()

        if (!targetUp && safetyReason == SafetyReason.NONE) {
            val releaseAt = maxOf(cameraReleaseAtUptime, torchReleaseAtUptime)
            if (SystemClock.uptimeMillis() < releaseAt) {
                stateHandler.removeCallbacks(downRunnable)
                stateHandler.postAtTime(downRunnable, releaseAt)
                return
            }
        }
        requestMove(direction, IMotor.START_NORMAL)
    }

    private fun hasRaiseDemand(): Boolean =
        sessions.isNotEmpty() || torchStates.values.any { it }

    private fun deferCameraRelease(delayMillis: Long) {
        cameraReleaseAtUptime = maxOf(cameraReleaseAtUptime, SystemClock.uptimeMillis() + delayMillis)
    }

    private fun cancelPendingDown() {
        cameraReleaseAtUptime = 0L
        torchReleaseAtUptime = 0L
        stateHandler.removeCallbacks(downRunnable)
    }

    private fun moveInFlight(): Boolean =
        movingDirection != DIRECTION_UNKNOWN ||
            (commandedDirection != DIRECTION_UNKNOWN &&
                settledDirection != commandedDirection)

    private fun resetLockedRetry() {
        stateHandler.removeCallbacks(lockedRetryRunnable)
        faultDirection = DIRECTION_UNKNOWN
        lockedRetries = 0
        lastLockedRetryUptime = 0L
    }

    private fun requestMove(direction: Int, startMode: Int, force: Boolean = false) {
        if (destroyed) return
        if (!calibrationReady) return
        if (!force && faultDirection == direction) return
        val alreadyFollowingCommand = commandedDirection == direction &&
            (movingDirection == direction || settledDirection == direction)
        if (!force && (alreadyFollowingCommand || moveInFlight())) return

        val service = motor ?: run {
            scheduleReconnect()
            return
        }
        val interruptedDirection = when {
            movingDirection != DIRECTION_UNKNOWN && movingDirection != direction -> movingDirection
            commandedDirection != DIRECTION_UNKNOWN &&
                commandedDirection != direction &&
                commandedDirection != settledDirection -> commandedDirection
            else -> null
        }
        val previousDirection = when {
            movingDirection != DIRECTION_UNKNOWN && movingDirection != direction -> movingDirection
            commandedDirection != DIRECTION_UNKNOWN && commandedDirection != direction ->
                commandedDirection
            settledDirection != DIRECTION_UNKNOWN && settledDirection != direction -> settledDirection
            else -> null
        }
        try {
            service.move(direction, startMode)
            suppressedAbnormalUntilMillis.remove(direction)
            staleMoveEventGuards.remove(direction)
            if (interruptedDirection != null) {
                suppressedAbnormalUntilMillis[interruptedDirection] =
                    SystemClock.elapsedRealtime() + ABNORMAL_SUPPRESSION_MILLIS
            }
            if (previousDirection != null) suppressStaleMoveEvents(previousDirection)
            commandedDirection = direction
            syncMotorStateAfterMove(service, direction)
            stateHandler.removeCallbacks(moveWatchdogRunnable)
            stateHandler.postDelayed(moveWatchdogRunnable, MOVE_WATCHDOG_DELAY_MILLIS)
            Log.i(TAG, "Motor request direction=$direction mode=$startMode")
        } catch (e: Exception) {
            Log.e(TAG, "Motor request failed", e)
            unlinkMotorDeathRecipient()
            motor = null
            calibrationReady = false
            commandedDirection = DIRECTION_UNKNOWN
            movingDirection = DIRECTION_UNKNOWN
            settledDirection = DIRECTION_UNKNOWN
            resetLockedRetry()
            suppressedAbnormalUntilMillis.clear()
            staleMoveEventGuards.clear()
            scheduleReconnect()
        }
    }

    private fun syncMotorStateAfterMove(service: IMotor, requestedDirection: Int) {
        movingDirection = when (service.getMoveState()) {
            MOTOR_MOVE_STATE_UP -> IMotor.DIRECTION_UP
            MOTOR_MOVE_STATE_DOWN -> IMotor.DIRECTION_DOWN
            else -> DIRECTION_UNKNOWN
        }
        if (movingDirection != DIRECTION_UNKNOWN) {
            settledDirection = DIRECTION_UNKNOWN
            updateFallMonitoring(true)
            return
        }

        settledDirection = when (service.getPosition()) {
            IMotor.POSITION_UP -> IMotor.DIRECTION_UP
            IMotor.POSITION_DOWN -> IMotor.DIRECTION_DOWN
            else -> DIRECTION_UNKNOWN
        }
        updateFallMonitoring(settledDirection != IMotor.DIRECTION_DOWN || requestedDirection == IMotor.DIRECTION_UP)
    }

    private fun readHardwareMotorState(): HardwareMotorState? {
        val service = motor ?: return null
        return try {
            val movingDirection = when (service.getMoveState()) {
                MOTOR_MOVE_STATE_UP -> IMotor.DIRECTION_UP
                MOTOR_MOVE_STATE_DOWN -> IMotor.DIRECTION_DOWN
                else -> DIRECTION_UNKNOWN
            }
            val positionDirection = when (service.getPosition()) {
                IMotor.POSITION_UP -> IMotor.DIRECTION_UP
                IMotor.POSITION_DOWN -> IMotor.DIRECTION_DOWN
                else -> DIRECTION_UNKNOWN
            }
            HardwareMotorState(movingDirection, positionDirection)
        } catch (e: Exception) {
            Log.w(TAG, "Unable to read motor hardware state", e)
            null
        }
    }

    private fun applyHardwareMotorState(state: HardwareMotorState) {
        movingDirection = state.movingDirection
        settledDirection = if (movingDirection == DIRECTION_UNKNOWN) {
            state.positionDirection
        } else {
            DIRECTION_UNKNOWN
        }
        updateFallMonitoring(movingDirection != DIRECTION_UNKNOWN || settledDirection != IMotor.DIRECTION_DOWN)
    }

    private fun updateFallMonitoring(exposed: Boolean) {
        if (exposed) {
            val detector = fallHandler ?: FallHandler(sensorManager, stateHandler, ::handleFall).also {
                fallHandler = it
            }
            detector.start()
        } else {
            fallHandler?.stop()
        }
    }

    @Suppress("DEPRECATION")
    private fun foregroundPackage(): String? = try {
        getSystemService(ActivityManager::class.java)?.getRunningTasks(1)
            ?.firstOrNull()?.topActivity?.packageName
    } catch (e: SecurityException) {
        Log.w(TAG, "Unable to identify the foreground task", e)
        null
    }

    private fun isCameraOwnerInForeground(cameraId: Int): Boolean? {
        val owner = cameraOwners[cameraId] ?: return null
        return foregroundPackage()?.let { it == owner }
    }

    private fun handleFall() {
        if (destroyed || (safetyReason == SafetyReason.FALL && !resumeAfterFall)) return
        latchRetraction(SafetyReason.FALL)
        // The IRQ may already be retracting. START_NORMAL also checks the real
        // direction in the HAL if its DOWN key is still queued.
        val alreadyRetracting = commandedDirection == IMotor.DIRECTION_DOWN ||
            movingDirection == IMotor.DIRECTION_DOWN
        val atBottom = settledDirection == IMotor.DIRECTION_DOWN &&
            commandedDirection != IMotor.DIRECTION_UP
        if (!alreadyRetracting && !atBottom) {
            requestMove(IMotor.DIRECTION_DOWN, IMotor.START_NORMAL, force = true)
        }

        val standaloneTorchOn = enabledTorchIds().isNotEmpty()
        disableTorch()
        val foreground = foregroundPackage()
        val frontCamera = sessions.any { (key, state) ->
            state == CameraState.FRONT_CAMERA && cameraOwners[key.cameraId] != "android"
        }
        val foregroundFillLight = sessions.any { (key, state) ->
            state != CameraState.FRONT_CAMERA && foreground != null && cameraOwners[key.cameraId] == foreground
        }
        val builtInCamera = foreground in BUILT_IN_CAMERA_PACKAGES
        reconcileMotorState()
        if (foregroundFillLight && !builtInCamera) goHome()
        if ((frontCamera && !standaloneTorchOn) || (foregroundFillLight && builtInCamera)) showFallDialog()
    }

    private fun latchRetraction(reason: SafetyReason) {
        safetyReason = reason
        safetySessions = sessions.keys.toSet()
        resumeAfterFall = false
        resetLockedRetry()
        cancelPendingDown()
    }

    private fun maybeReleaseSafetyLatch() {
        if (safetyReason == SafetyReason.NONE || movingDirection != DIRECTION_UNKNOWN ||
            settledDirection != IMotor.DIRECTION_DOWN
        ) return
        if (!resumeAfterFall && (safetySessions.any { it in sessions } || enabledTorchIds().isNotEmpty())) return
        if (safetyReason == SafetyReason.FALL) dismissFallDialog()
        safetyReason = SafetyReason.NONE
        safetySessions = emptySet()
        resumeAfterFall = false
    }

    private fun handleMotorEvent(scanCode: Int, eventTimeNanos: Long) {
        if (destroyed) return
        val eventAgeNanos = SystemClock.uptimeMillis() * NANOS_PER_MILLISECOND - eventTimeNanos
        if (eventAgeNanos < -MOTOR_EVENT_MAX_FUTURE_NANOS) {
            Log.w(TAG, "Ignoring future motor event $scanCode ageNanos=$eventAgeNanos")
            return
        }
        if (eventAgeNanos > MOTOR_EVENT_MAX_AGE_NANOS) {
            Log.w(TAG, "Ignoring expired motor event $scanCode ageNanos=$eventAgeNanos")
            return
        }
        val previous = lastMotorEventByCode[scanCode] ?: Long.MIN_VALUE
        if (eventTimeNanos <= previous) return
        lastMotorEventByCode[scanCode] = eventTimeNanos
        val eventDirection = when (scanCode) {
            MOTOR_EVENT_UP,
            MOTOR_EVENT_UP_ABNORMAL,
            MOTOR_EVENT_UP_NORMAL -> IMotor.DIRECTION_UP
            MOTOR_EVENT_DOWN,
            MOTOR_EVENT_DOWN_ABNORMAL,
            MOTOR_EVENT_DOWN_NORMAL -> IMotor.DIRECTION_DOWN
            else -> DIRECTION_UNKNOWN
        }
        if (eventDirection != DIRECTION_UNKNOWN &&
            shouldSuppressStaleMoveEvent(eventDirection, eventTimeNanos)
        ) {
            Log.i(TAG, "Ignoring stale motor event $scanCode for direction=$eventDirection")
            return
        }

        when (scanCode) {
            MOTOR_EVENT_MANUAL_TO_UP -> {
                if (settledDirection == IMotor.DIRECTION_UP) return
                dismissFallDialog()
                latchRetraction(SafetyReason.MANUAL_PULL)
                updateFallMonitoring(true)
                requestMove(IMotor.DIRECTION_DOWN, IMotor.START_FORCE, force = true)
            }
            MOTOR_EVENT_MANUAL_TO_DOWN -> {
                // The Hall IRQ starts the down stroke immediately after this key.
                latchRetraction(SafetyReason.MANUAL_PRESS)
                commandedDirection = IMotor.DIRECTION_DOWN
                movingDirection = IMotor.DIRECTION_DOWN
                settledDirection = DIRECTION_UNKNOWN
                stateHandler.removeCallbacks(moveWatchdogRunnable)
                stateHandler.postDelayed(moveWatchdogRunnable, MOVE_WATCHDOG_DELAY_MILLIS)
                disableTorch()
            }
            MOTOR_EVENT_UP -> handleMoveStarted(IMotor.DIRECTION_UP)
            MOTOR_EVENT_UP_NORMAL -> handleMoveCompleted(IMotor.DIRECTION_UP)
            MOTOR_EVENT_DOWN -> handleMoveStarted(IMotor.DIRECTION_DOWN)
            MOTOR_EVENT_DOWN_NORMAL -> handleMoveCompleted(IMotor.DIRECTION_DOWN)
            MOTOR_EVENT_UP_ABNORMAL -> handleMoveAbnormal(IMotor.DIRECTION_UP)
            MOTOR_EVENT_DOWN_ABNORMAL -> handleMoveAbnormal(IMotor.DIRECTION_DOWN)
        }
    }

    private fun handleMoveStarted(direction: Int) {
        if (direction == IMotor.DIRECTION_UP && commandedDirection != direction) {
            Log.i(TAG, "Ignoring unsolicited upward motor event")
            return
        }
        val unsolicitedSafetyRetraction = direction == IMotor.DIRECTION_DOWN &&
            commandedDirection != IMotor.DIRECTION_DOWN &&
            suppressedAbnormalUntilMillis[IMotor.DIRECTION_DOWN]
                ?.let { SystemClock.elapsedRealtime() <= it } != true &&
            safetyReason == SafetyReason.NONE
        commandedDirection = direction
        movingDirection = direction
        settledDirection = DIRECTION_UNKNOWN
        updateFallMonitoring(true)
        if (unsolicitedSafetyRetraction) {
            // The free-fall IRQ can retract the module before SensorService
            // delivers the SSC event. Only the sensor confirms a fall for UI.
            latchRetraction(SafetyReason.KERNEL_RETRACTION)
            disableTorch()
        } else if (direction == IMotor.DIRECTION_DOWN && safetyReason == SafetyReason.MANUAL_PRESS) {
            if (sessions.keys.any { isCameraOwnerInForeground(it.cameraId) == true }) goHome()
        }
        stateHandler.removeCallbacks(moveWatchdogRunnable)
        stateHandler.postDelayed(moveWatchdogRunnable, MOVE_WATCHDOG_DELAY_MILLIS)
        reconcileMotorState()
    }

    private fun handleMoveCompleted(direction: Int) {
        if (commandedDirection != direction) {
            Log.i(TAG, "Ignoring completion for non-commanded direction=$direction")
            return
        }
        val expectedPosition = if (direction == IMotor.DIRECTION_UP) {
            IMotor.POSITION_UP
        } else {
            IMotor.POSITION_DOWN
        }
        val actualPosition = try {
            motor?.getPosition() ?: IMotor.POSITION_UNKNOWN
        } catch (e: Exception) {
            Log.w(TAG, "Unable to verify motor completion direction=$direction", e)
            IMotor.POSITION_UNKNOWN
        }
        if (actualPosition != expectedPosition) {
            Log.i(
                TAG,
                "Ignoring completion for direction=$direction at position=$actualPosition",
            )
            return
        }
        commandedDirection = direction
        if (movingDirection == direction) movingDirection = DIRECTION_UNKNOWN
        settledDirection = direction
        resetLockedRetry()
        stateHandler.removeCallbacks(moveWatchdogRunnable)
        updateFallMonitoring(direction != IMotor.DIRECTION_DOWN)
        suppressedAbnormalUntilMillis.remove(direction)

        reconcileMotorState()
    }

    private fun handleMoveAbnormal(direction: Int) {
        if (consumeSuppressedAbnormal(direction)) {
            Log.i(TAG, "Ignoring expected abnormal event for interrupted direction=$direction")
            if (movingDirection == direction) movingDirection = DIRECTION_UNKNOWN
            if (settledDirection == direction) settledDirection = DIRECTION_UNKNOWN
            reconcileMotorState()
            return
        }
        if (commandedDirection != direction && movingDirection != direction) {
            Log.i(TAG, "Ignoring abnormal event for non-commanded direction=$direction")
            return
        }

        if (movingDirection == direction) movingDirection = DIRECTION_UNKNOWN
        settledDirection = DIRECTION_UNKNOWN
        commandedDirection = DIRECTION_UNKNOWN
        stateHandler.removeCallbacks(moveWatchdogRunnable)
        if (faultDirection != direction) resetLockedRetry()
        faultDirection = direction

        val targetUp = safetyReason == SafetyReason.NONE && hasRaiseDemand()
        if ((direction == IMotor.DIRECTION_UP) != targetUp) {
            reconcileMotorState()
            return
        }
        val now = SystemClock.uptimeMillis()
        val retryAt = when {
            direction == IMotor.DIRECTION_UP && lockedRetries >= 6 -> {
                disableTorch()
                reconcileMotorState()
                return
            }
            lockedRetries < 6 -> now + LOCKED_RECHECK_MILLIS
            // Stock's down-lock counter skips actuation at count 8. Its timer
            // then changes from 4 to 8 to 16 seconds before the final attempt.
            lockedRetries == 6 -> now + LOCKED_RECHECK_MILLIS + 4_000L
            lockedRetries <= 18 -> lastLockedRetryUptime + 4_000L
            lockedRetries == 19 -> lastLockedRetryUptime + 8_000L
            lockedRetries <= 21 -> lastLockedRetryUptime + 16_000L
            else -> {
                Log.w(TAG, "Motor remains blocked after 22 retraction retries")
                return
            }
        }
        stateHandler.removeCallbacks(lockedRetryRunnable)
        stateHandler.postAtTime(lockedRetryRunnable, retryAt)
    }

    private fun consumeSuppressedAbnormal(direction: Int): Boolean {
        val deadline = suppressedAbnormalUntilMillis.remove(direction) ?: return false
        return SystemClock.elapsedRealtime() <= deadline
    }

    private fun suppressStaleMoveEvents(direction: Int) {
        staleMoveEventGuards[direction] = StaleMoveEventGuard(
            SystemClock.uptimeMillis() * NANOS_PER_MILLISECOND,
            SystemClock.elapsedRealtime() + STALE_MOVE_EVENT_SUPPRESSION_MILLIS,
        )
    }

    private fun shouldSuppressStaleMoveEvent(direction: Int, eventTimeNanos: Long): Boolean {
        val guard = staleMoveEventGuards[direction] ?: return false
        if (SystemClock.elapsedRealtime() > guard.expiresAtMillis) {
            staleMoveEventGuards.remove(direction)
            return false
        }
        if (commandedDirection == direction || movingDirection == direction) {
            staleMoveEventGuards.remove(direction)
            return false
        }
        if (eventTimeNanos > guard.cutoffEventTimeNanos) {
            staleMoveEventGuards.remove(direction)
            return false
        }
        return true
    }

    private fun enabledTorchIds(): Set<String> =
        torchStates.filterValues { it }.keys.toSet()

    private fun disableTorch(cameraIds: Set<String> = enabledTorchIds()) {
        for (cameraId in cameraIds) {
            try {
                cameraManager.setTorchMode(cameraId, false)
                torchStates[cameraId] = false
                pendingTorchDisableIds.remove(cameraId)
            } catch (e: CameraAccessException) {
                Log.w(TAG, "Unable to disable torch $cameraId", e)
                torchStates[cameraId] = true
                pendingTorchDisableIds.add(cameraId)
            } catch (e: SecurityException) {
                Log.w(TAG, "Not permitted to disable torch $cameraId", e)
                torchStates[cameraId] = true
                pendingTorchDisableIds.add(cameraId)
            }
        }
        if (pendingTorchDisableIds.isEmpty()) {
            cancelTorchDisableRetryIfIdle()
        } else {
            scheduleTorchDisableRetry()
        }
    }

    private fun scheduleTorchDisableRetry() {
        if (destroyed) return
        stateHandler.removeCallbacks(torchDisableRetryRunnable)
        stateHandler.postDelayed(torchDisableRetryRunnable, TORCH_DISABLE_RETRY_MILLIS)
    }

    private fun cancelTorchDisableRetryIfIdle() {
        if (pendingTorchDisableIds.isEmpty()) {
            stateHandler.removeCallbacks(torchDisableRetryRunnable)
        }
    }

    private var fallDialog: AlertDialog? = null

    private fun dismissFallDialog() {
        mainHandler.post { fallDialog?.dismiss() }
    }

    private fun showFallDialog() {
        showDialog(replaceExisting = true) {
            AlertDialog.Builder(this)
                .setTitle(R.string.free_fall_detected_message)
                .setPositiveButton(R.string.raise_the_camera) { _, _ ->
                    stateHandler.post {
                        if (safetyReason == SafetyReason.FALL) {
                            resumeAfterFall = true
                            reconcileMotorState()
                        }
                    }
                }
                .setNegativeButton(R.string.close) { _, _ ->
                    stateHandler.post {
                        if (safetyReason == SafetyReason.FALL &&
                            safetySessions.any { it in sessions && isCameraOwnerInForeground(it.cameraId) == true }
                        ) goHome()
                    }
                }
                .create().also { fallDialog = it }
        }
    }

    private fun notifyRaiseFailure() {
        val focused = foregroundPackage()
        val focusedState = sessions.entries.firstOrNull { (key, _) ->
            focused != null && cameraOwners[key.cameraId] == focused
        }?.value
        if (focusedState == CameraState.FRONT_CAMERA) {
            showDialog {
                AlertDialog.Builder(this)
                    .setTitle(R.string.motor_cannot_go_up_message)
                    .setPositiveButton(R.string.acknowledge, null)
                    .create()
            }
        } else if (focusedState != null || enabledTorchIds().isNotEmpty()) {
            mainHandler.post {
                if (!destroyed) Toast.makeText(this, R.string.flash_cannot_go_up_message, Toast.LENGTH_SHORT).show()
            }
        }
    }

    private fun showDialog(
        replaceExisting: Boolean = false,
        createDialog: () -> AlertDialog,
    ) {
        if (destroyed) return
        mainHandler.post {
            if (destroyed) return@post
            if (activeDialog?.isShowing == true) {
                if (!replaceExisting) return@post
                activeDialog?.dismiss()
            }

            val dialog = createDialog()
            activeDialog = dialog
            dialog.setCancelable(false)
            dialog.setCanceledOnTouchOutside(false)
            dialog.setOnDismissListener {
                if (activeDialog === dialog) activeDialog = null
                if (fallDialog === dialog) fallDialog = null
            }
            dialog.window?.setType(WindowManager.LayoutParams.TYPE_SYSTEM_ALERT)
            dialog.window?.addFlags(WindowManager.LayoutParams.FLAG_SHOW_WHEN_LOCKED)
            dialog.show()
        }
    }

    private fun goHome() {
        if (destroyed) return
        mainHandler.post {
            if (destroyed) return@post
            val intent = Intent(Intent.ACTION_MAIN).apply {
                addCategory(Intent.CATEGORY_HOME)
                flags = Intent.FLAG_ACTIVITY_NEW_TASK
            }
            startActivity(intent)
        }
    }

    private fun isMotorTorch(cameraId: String): Boolean {
        torchInModule[cameraId]?.let { return it }
        return try {
            val characteristics = cameraManager.getCameraCharacteristics(cameraId)
            val facing = characteristics.get(CameraCharacteristics.LENS_FACING)
            val builtIn = facing == CameraCharacteristics.LENS_FACING_BACK ||
                facing == CameraCharacteristics.LENS_FACING_FRONT
            val inModule = builtIn &&
                characteristics.get(CameraCharacteristics.FLASH_INFO_AVAILABLE) == true
            torchInModule[cameraId] = inModule
            inModule
        } catch (e: CameraAccessException) {
            // A torch callback for PCAM00's own cameras can race camera service startup.
            // Leave the cache empty so their characteristics are checked again.
            cameraId == "0" || cameraId == "1"
        } catch (e: SecurityException) {
            Log.w(TAG, "Unable to read flash characteristics for $cameraId", e)
            false
        } catch (e: IllegalArgumentException) {
            // An external camera may have disconnected since the callback was posted.
            false
        }
    }

    private fun unlinkMotorDeathRecipient() {
        motor?.asBinder()?.let { binder ->
            runCatching { binder.unlinkToDeath(motorDeathRecipient, 0) }
        }
    }

    private fun unlinkSignalDeathRecipient() {
        signal?.asBinder()?.let { binder ->
            runCatching { binder.unlinkToDeath(signalDeathRecipient) }
        }
    }

    private data class SessionKey(val cameraId: Int, val sessionId: Long)

    private data class StaleMoveEventGuard(
        val cutoffEventTimeNanos: Long,
        val expiresAtMillis: Long,
    )

    private data class HardwareMotorState(
        val movingDirection: Int,
        val positionDirection: Int,
    )

    private enum class SafetyReason {
        NONE,
        FALL,
        MANUAL_PRESS,
        MANUAL_PULL,
        KERNEL_RETRACTION,
    }

    private companion object {
        const val TAG = "OPlusCameraHelper"
        val BUILT_IN_CAMERA_PACKAGES = setOf("com.oppo.camera", "org.lineageos.aperture")
        const val DIRECTION_UNKNOWN = -1
        const val NANOS_PER_MILLISECOND = 1_000_000L
        const val MOTOR_EVENT_MAX_AGE_NANOS = 2_500L * NANOS_PER_MILLISECOND
        const val MOTOR_EVENT_MAX_FUTURE_NANOS = 250L * NANOS_PER_MILLISECOND
        const val RECONNECT_DELAY_MILLIS = 1_000L
        const val SIGNAL_REPLAY_TIMEOUT_MILLIS = 20_000L
        const val INPUT_RETRY_DELAY_MILLIS = 5_000L
        const val CAMERA_RELEASE_MILLIS = 900L
        const val DEFAULT_RELEASE_MILLIS = 600L
        const val LOCKED_RECHECK_MILLIS = 100L
        const val MOVE_WATCHDOG_DELAY_MILLIS = 1_200L
        const val MOVE_WATCHDOG_INTERVAL_MILLIS = 500L
        const val STALE_MOVE_EVENT_SUPPRESSION_MILLIS = 2_500L
        const val TORCH_DISABLE_RETRY_MILLIS = 1_000L
        const val ABNORMAL_SUPPRESSION_MILLIS = 10_000L

        const val MOTOR_MOVE_STATE_UP = 1
        const val MOTOR_MOVE_STATE_DOWN = 2

        const val SIGNAL_INSTANCE = "default"
        const val SIGNAL_DEATH_COOKIE = 1L
        val MOTOR_SERVICE = "${IMotor.DESCRIPTOR}/default"

        const val MOTOR_EVENT_MANUAL_TO_UP = 183
        const val MOTOR_EVENT_MANUAL_TO_DOWN = 184
        const val MOTOR_EVENT_UP = 185
        const val MOTOR_EVENT_UP_ABNORMAL = 186
        const val MOTOR_EVENT_UP_NORMAL = 187
        const val MOTOR_EVENT_DOWN = 188
        const val MOTOR_EVENT_DOWN_ABNORMAL = 189
        const val MOTOR_EVENT_DOWN_NORMAL = 190
    }
}
