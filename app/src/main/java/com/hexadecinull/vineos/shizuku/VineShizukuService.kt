package com.hexadecinull.vineos.shizuku

import android.content.Context
import androidx.annotation.Keep

// Instantiated by Shizuku's server inside the shell (ADB) or root process, not Wayondroid's own app process; both constructors and System.loadLibrary must stay reachable after ProGuard, hence @Keep
class VineShizukuService : IVineShizukuService.Stub {
    constructor() : super()

    @Keep
    constructor(context: Context) : this()

    override fun destroy() {
        System.exit(0)
    }

    override fun exit() {
        destroy()
    }

    override fun probeNamespaces(): String = nativeProbeNamespaces()

    // Copies the vendor Vulkan driver into a directory the app can read, from the
    // shell process: an app namespace cannot open /vendor/lib64 itself.
    override fun stageVulkanDriver(): String = nativeStageVulkanDriver()

    private external fun nativeProbeNamespaces(): String

    private external fun nativeStageVulkanDriver(): String

    companion object {
        init {
            System.loadLibrary("vine_runtime")
        }
    }
}
