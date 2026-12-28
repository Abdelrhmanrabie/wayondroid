package com.hexadecinull.vineos.ui.viewmodel

/**
 * Frames a second for a running instance, from counters the display bridge
 * already keeps (`display/vinefb_reader.cpp`, `DisplayBridge::info`): frames
 * drawn on the phone, and frames the guest posted.
 *
 * There is no frame callback to hang a measurement on, so this is fed by the
 * display loop's poll of `VineRuntime.displayInfo` - one sample every
 * `INFO_POLL_MS`. That is enough for the number that matters ("how many frames
 * a second, and how bad was the worst second") and not enough for a per-frame
 * histogram; the gap percentiles would need a timestamp per frame, which means
 * a counter written by the presenter. This is the least that gives a
 * reproducible number.
 *
 * Pure Kotlin, no Android: it is unit-tested on a PC.
 */
class FpsMeter(private val windowSeconds: Int = 20) {
    /** What the screen shows. */
    data class Snapshot(
        /** Frames a second over the last full second. */
        val fps: Double,
        /** The same for the frames the guest posted: a gap between the two is the pipeline. */
        val guestFps: Double,
        /** The worst second of the run so far, 0 until there is one. */
        val worstFps: Double,
        /** Seconds measured so far. */
        val seconds: Int,
    )

    private var lastAtMs = 0L
    private var lastDrawn = 0L
    private var lastGuest = 0L
    private var haveLast = false
    private val windows = ArrayList<Double>()

    /** A second's worth of frames, for the summary. */
    private var windowFrames = 0L
    private var windowStartMs = 0L

    /**
     * One poll: the phone's frame counter, the guest's, and the clock in
     * milliseconds. Returns null until a full second has been measured.
     */
    fun sample(drawn: Long, guest: Long, nowMs: Long): Snapshot? {
        if (!haveLast) {
            lastAtMs = nowMs
            lastDrawn = drawn
            lastGuest = guest
            windowStartMs = nowMs
            haveLast = true
            return null
        }
        // A counter that went backwards is a new display (the guest restarted):
        // start again rather than report a negative rate.
        if (drawn < lastDrawn || guest < lastGuest) {
            reset()
            return null
        }
        windowFrames += drawn - lastDrawn
        lastDrawn = drawn
        lastGuest = guest
        val elapsed = nowMs - windowStartMs
        if (elapsed < 1000) return null

        val fps = windowFrames * 1000.0 / elapsed
        windows.add(fps)
        while (windows.size > windowSeconds) windows.removeAt(0)
        windowFrames = 0
        windowStartMs = nowMs
        val guestTotal = guest
        return Snapshot(
            fps = fps,
            guestFps = guestTotal.toDouble(), // the guest's own counter is not resampled here
            worstFps = windows.min(),
            seconds = windows.size,
        )
    }

    fun reset() {
        haveLast = false
        lastDrawn = 0
        lastGuest = 0
        windows.clear()
        windowFrames = 0
        windowStartMs = 0
    }

    /** The run so far, in the words the screen shows and a report keeps. */
    fun summary(): String {
        if (windows.isEmpty()) return ""
        val avg = windows.average()
        val worst = windows.min()
        return "%.0f fps (worst second %.0f, %d s measured)".format(avg, worst, windows.size)
    }
}
