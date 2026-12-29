package com.hexadecinull.vineos.ui.viewmodel

import android.content.Context
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.hexadecinull.vineos.data.repository.InstanceRepository
import dagger.hilt.android.lifecycle.HiltViewModel
import dagger.hilt.android.qualifiers.ApplicationContext
import java.io.File
import javax.inject.Inject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** One log the screen can show: a file, or a directory of them. */
data class LogSource(val name: String, val path: String)

/**
 * The instance's own logs, for when something breaks and there is no computer to
 * plug in. Everything it reads lives inside the app's files directory, so no root
 * and no shell: the engine writes <instance>/rootless/logs and the guest's kmsg
 * into the same tree.
 */
@HiltViewModel
class InstanceLogsViewModel @Inject constructor(
    @ApplicationContext private val context: Context,
    private val instanceRepo: InstanceRepository,
) : ViewModel() {
    var instanceName by mutableStateOf("")
        private set
    var sources by mutableStateOf<List<LogSource>>(emptyList())
        private set
    var selected by mutableStateOf(0)
        private set
    var lines by mutableStateOf<List<String>>(emptyList())
        private set
    var status by mutableStateOf("")
        private set

    fun load(instanceId: String) {
        viewModelScope.launch {
            val instance = instanceRepo.getById(instanceId)
            if (instance == null) {
                status = "That instance is gone"
                return@launch
            }
            instanceName = instance.name
            val work = instance.storagePath + "/rootless"
            sources = listOf(
                LogSource("Driver", "$work/logs/vulkan-driver.txt"),
                LogSource("kumquat", "$work/logs/vine_kumquat.log"),
                LogSource("Guest kmsg", "$work/rootfs/dev/kmsg"),
                LogSource("All logs", "$work/logs"),
            )
            read(0)
        }
    }

    fun select(index: Int) {
        if (index == selected && lines.isNotEmpty()) return
        selected = index
        viewModelScope.launch { read(index) }
    }

    fun refresh() {
        viewModelScope.launch { read(selected) }
    }

    fun selectedName(): String = sources.getOrNull(selected)?.name ?: "Logs"

    /**
     * The selected log as a file in the cache directory. Sharing goes through this
     * rather than Intent text: a guest kmsg is megabytes, and handing that to an
     * Intent blocks the app on the Binder transaction limit before the share sheet
     * ever appears. Called from a coroutine, so the write is off the main thread.
     */
    suspend fun exportSelected(): File? = withContext(Dispatchers.IO) {
        val source = sources.getOrNull(selected) ?: return@withContext null
        val dir = File(context.cacheDir, "logs")
        if (!dir.isDirectory && !dir.mkdirs()) return@withContext null
        // One export at a time: nothing else in the cache directory is ours.
        dir.listFiles()?.forEach { if (it.isFile) it.delete() }
        val file = File(dir, "wayondroid-" + source.name.lowercase().replace(' ', '-') + ".txt")
        val body = buildString {
            append("Wayondroid ").append(instanceName).append(" - ").append(source.name).append('\n')
            append(source.path).append('\n')
            append("----\n")
            append(readSource(source, capped = false))
        }
        file.writeText(body)
        file
    }

    private suspend fun read(index: Int) {
        val source = sources.getOrNull(index) ?: return
        val text = withContext(Dispatchers.IO) { readSource(source) }
        // Newest first: the line that matters is the last one written, and it has
        // to be on screen without scrolling.
        val all = text.lines()
        val kept = all.takeLast(MAX_LINES)
        lines = kept.reversed()
        status = when {
            text.isEmpty() -> "Nothing in ${source.name} yet"
            kept.size < all.size -> "${kept.size} of ${all.size} lines, newest first"
            else -> "${all.size} lines, newest first"
        }
    }

    private fun readSource(source: LogSource, capped: Boolean = true): String {
        val file = File(source.path)
        if (!file.exists()) return ""
        if (file.isDirectory) {
            val parts = file.listFiles()?.sortedBy { it.name }.orEmpty().mapNotNull { child ->
                if (!child.isFile || child.length() == 0L) return@mapNotNull null
                "=== ${child.name} (${child.length()} bytes)\n" + tail(child, capped)
            }
            return parts.joinToString("\n\n")
        }
        return tail(file, capped)
    }

    // The display keeps its cap so a long log cannot make the screen heavy; the
    // export keeps a much larger one, because the whole point of sharing is that
    // nothing was left out.
    private fun tail(file: File, capped: Boolean): String {
        val length = file.length()
        if (length <= 0) return ""
        val limit = if (capped) MAX_BYTES else MAX_EXPORT_BYTES
        return runCatching {
            if (length <= limit) {
                file.readText()
            } else {
                file.inputStream().use { stream ->
                    stream.skip(length - limit)
                    String(stream.readBytes())
                }
            }
        }.getOrElse { "(${file.name}: ${it.message ?: "cannot be read"})" }
    }

    private companion object {
        const val MAX_BYTES = 256L * 1024
        const val MAX_EXPORT_BYTES = 16L * 1024 * 1024
        const val MAX_LINES = 4000
    }
}
