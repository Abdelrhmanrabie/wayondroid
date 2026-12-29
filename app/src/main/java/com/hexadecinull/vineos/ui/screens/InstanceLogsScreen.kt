package com.hexadecinull.vineos.ui.screens

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.widget.Toast
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.Share
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.content.FileProvider
import androidx.hilt.navigation.compose.hiltViewModel
import com.hexadecinull.vineos.BuildConfig
import com.hexadecinull.vineos.ui.viewmodel.InstanceLogsViewModel
import kotlinx.coroutines.launch

/**
 * What the app itself saw: the Vulkan driver line, kumquat's log and the guest's
 * kmsg for one instance, newest line first. One tap on a line copies it; share
 * hands the whole view over as text, so it can be sent without hunting for files.
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun InstanceLogsScreen(
    instanceId: String,
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    vm: InstanceLogsViewModel = hiltViewModel(),
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    LaunchedEffect(instanceId) { vm.load(instanceId) }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        topBar = {
            TopAppBar(
                title = { Text(if (vm.instanceName.isBlank()) "Logs" else "Logs - ${vm.instanceName}") },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(Icons.Filled.ArrowBack, contentDescription = "Back")
                    }
                },
                actions = {
                    IconButton(onClick = { vm.refresh() }) {
                        Icon(Icons.Filled.Refresh, contentDescription = "Reload")
                    }
                    IconButton(
                        onClick = {
                            scope.launch {
                                val file = vm.exportSelected()
                                if (file == null) {
                                    Toast.makeText(context, "Nothing to share yet", Toast.LENGTH_SHORT).show()
                                    return@launch
                                }
                                val uri = FileProvider.getUriForFile(context, "${BuildConfig.APPLICATION_ID}.logfiles", file)
                                val intent = Intent(Intent.ACTION_SEND).apply {
                                    type = "text/plain"
                                    putExtra(Intent.EXTRA_STREAM, uri)
                                    putExtra(Intent.EXTRA_SUBJECT, "Wayondroid logs: ${vm.instanceName}")
                                    putExtra(
                                        Intent.EXTRA_TEXT,
                                        "Wayondroid ${vm.instanceName} - ${vm.selectedName()} (${file.length()} bytes)",
                                    )
                                    addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                                }
                                context.startActivity(Intent.createChooser(intent, "Share logs"))
                            }
                        },
                        enabled = vm.sources.isNotEmpty(),
                    ) {
                        Icon(Icons.Filled.Share, contentDescription = "Share logs")
                    }
                },
            )
        },
    ) { padding ->
        Column(modifier = Modifier.fillMaxSize().padding(padding)) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState())
                    .padding(horizontal = 12.dp, vertical = 4.dp),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                vm.sources.forEachIndexed { index, source ->
                    FilterChip(
                        selected = vm.selected == index,
                        onClick = { vm.select(index) },
                        label = { Text(source.name) },
                    )
                }
            }
            Text(
                text = vm.status,
                style = MaterialTheme.typography.labelSmall,
                modifier = Modifier.padding(horizontal = 12.dp, vertical = 2.dp),
            )
            Box(modifier = Modifier.fillMaxSize()) {
                LazyColumn(modifier = Modifier.fillMaxSize()) {
                    items(vm.lines) { line ->
                        Text(
                            text = line,
                            fontFamily = FontFamily.Monospace,
                            fontSize = 11.sp,
                            color = Color.White,
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable {
                                    // A single log line can itself be enormous (kmsg records
                                    // are), and a ClipData entry is a Binder transaction like any
                                    // other: bound it rather than risk the same freeze.
                                    val copied = if (line.length > MAX_COPY_CHARS) {
                                        line.take(MAX_COPY_CHARS) + " ..."
                                    } else {
                                        line
                                    }
                                    val clipboard = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                                    clipboard.setPrimaryClip(ClipData.newPlainText("log line", copied))
                                    Toast.makeText(context, "Line copied", Toast.LENGTH_SHORT).show()
                                }
                                .background(if (line.isBlank()) Color.Transparent else Color(0xFF161616))
                                .padding(horizontal = 12.dp, vertical = 1.dp),
                        )
                    }
                }
            }
        }
    }
}

// A copied line goes through the clipboard binder: keep it small.
private const val MAX_COPY_CHARS = 8_000
