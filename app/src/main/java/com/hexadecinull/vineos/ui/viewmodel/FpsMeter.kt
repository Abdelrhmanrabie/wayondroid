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
class FpsMeter(private val keepSamples: Int = 25) {
    /** What the screen shows. */
    data class Snapshot(
        /** Frames a second over the last second of samples. */
        val fps: Double,
        /** The same for the frames the guest posted: a gap between the two is the pipeline. */
        val guestFps: Double,
        /** The slowest window seen in the run, one poll wide (0.4 s), 0 until there is one. */
        val worstFps: Double,
        /** Seconds measured so far. */
        val seconds: Int,
    )

    private var lastAtMs = 0L
    private var lastDrawn = 0L
    private var lastGuest = 0L
    private var haveLast = false

    /** Frames a second in each poll window, oldest first. */
    private val rates = ArrayList<Double>()

    /**
     * One poll: the phone's frame counter, the guest's, and the clock in
     * milliseconds. Returns null until a full second has been measured.
     *
     * The rate is worked out per poll window rather than per whole second: a
     * second that straddles the poll grid would hide a bad 400 ms window inside
     * a 1.2 s average, and the stutter is the thing worth seeing. The rate on
     * screen is the last second of those windows.
     */
    fun sample(drawn: Long, guest: Long, nowMs: Long): Snapshot? {
        if (!haveLast) {
            lastAtMs = nowMs
            lastDrawn = drawn
            lastGuest = guest
            haveLast = true
            return null
        }
        // A counter that went backwards is a new display (the guest restarted):
        // start again rather than report a negative rate.
        val elapsed = nowMs - lastAtMs
        if (drawn < lastDrawn || guest < lastGuest || elapsed <= 0) {
            reset()
            return null
        }
        val windowRate = (drawn - lastDrawn) * 1000.0 / elapsed
        rates.add(windowRate)
        while (rates.size > keepSamples) rates.removeAt(0)
        val guestDelta = guest - lastGuest
        lastAtMs = nowMs
        lastDrawn = drawn
        lastGuest = guest

        // A second of samples at the display loop's 400 ms poll is three of them.
        if (rates.size < 3) return null
        val recent = rates.takeLast(3)
        return Snapshot(
            fps = recent.average(),
            guestFps = guestDelta.toDouble(),
            worstFps = rates.min(),
            seconds = rates.size * POLL_MS / 1000,
        )
    }

    fun reset() {
        haveLast = false
        lastDrawn = 0
        lastGuest = 0
        lastAtMs = 0
        rates.clear()
    }

    /** The run so far, in the words a report keeps. */
    fun summary(): String {
        if (rates.size < 3) return ""
        val avg = rates.average()
        val worst = rates.min()
        return "%.0f fps average, worst window %.0f, %d samples".format(avg, worst, rates.size)
    }

    companion object {
        /** The display loop's poll interval; the window width, so it is named once. */
        const val POLL_MS = 400
    }
}
