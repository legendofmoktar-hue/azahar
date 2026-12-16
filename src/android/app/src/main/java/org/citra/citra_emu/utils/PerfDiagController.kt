// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.utils

import android.content.ContentValues
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import android.os.Build
import android.os.Environment
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.provider.MediaStore
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.io.File
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R

/**
 * Start / stop / export of the on-device performance diagnostics. All measuring and report
 * generation happens natively on background threads; this class only drives the UI, pushes the
 * thermal status (not readable from native code) and copies the finished reports to Downloads.
 */
object PerfDiagController {
    private const val PREFS = "perf_diag"
    private const val KEY_WORKERS = "workers_per_pool"
    private const val THERMAL_INTERVAL_MS = 2000L
    private const val POLL_INTERVAL_MS = 500L

    private val FILES = listOf(
        "Azahar_Performance_Report.txt" to "text/plain",
        "Azahar_Performance_Events.csv" to "text/csv",
        "Azahar_Performance_Summary.json" to "application/json"
    )

    private val handler = Handler(Looper.getMainLooper())

    private val thermalTick = object : Runnable {
        override fun run() {
            if (NativeLibrary.perfDiagStatus() != "recording") {
                return
            }
            pushThermal(CitraApplication.appContext)
            handler.postDelayed(this, THERMAL_INTERVAL_MS)
        }
    }

    private fun prefs(context: Context) = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    /** Worker preset chosen for the next game start: 0 = default (2+2), or 1, 2, 4. */
    fun applyStoredWorkerPreset(context: Context) {
        NativeLibrary.perfDiagSetWorkerPreset(prefs(context).getInt(KEY_WORKERS, 0))
    }

    private fun pushThermal(context: Context) {
        var thermal = -1
        var batteryTemp = -1
        try {
            val pm = context.getSystemService(Context.POWER_SERVICE) as PowerManager
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                thermal = pm.currentThermalStatus
            }
        } catch (_: Exception) {
        }
        try {
            val intent: Intent? =
                context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
            batteryTemp = intent?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1) ?: -1
        } catch (_: Exception) {
        }
        NativeLibrary.perfDiagReportThermal(thermal, batteryTemp)
    }

    fun showDialog(activity: AppCompatActivity) {
        val builder = MaterialAlertDialogBuilder(activity).setTitle(R.string.perf_diag_title)
        when (NativeLibrary.perfDiagStatus()) {
            "recording" -> {
                builder.setMessage(R.string.perf_diag_recording_message)
                builder.setPositiveButton(R.string.perf_diag_stop_export) { _, _ ->
                    stopAndExport(activity)
                }
                builder.setNegativeButton(android.R.string.cancel, null)
            }

            "exporting" -> {
                builder.setMessage(R.string.perf_diag_exporting_message)
                builder.setPositiveButton(android.R.string.ok, null)
            }

            else -> {
                val label = workerPresetLabel(activity)
                builder.setMessage(activity.getString(R.string.perf_diag_idle_message, label))
                builder.setPositiveButton(R.string.perf_diag_start) { _, _ -> start(activity) }
                builder.setNeutralButton(R.string.perf_diag_worker_preset) { _, _ ->
                    chooseWorkers(activity)
                }
                builder.setNegativeButton(android.R.string.cancel, null)
            }
        }
        builder.show()
    }

    private fun workerPresetLabel(context: Context): String =
        when (val v = prefs(context).getInt(KEY_WORKERS, 0)) {
            1, 2, 4 -> "$v+$v"
            else -> "default (2+2)"
        }

    private fun chooseWorkers(activity: AppCompatActivity) {
        val values = intArrayOf(0, 1, 2, 4)
        val labels = arrayOf("Default (2+2)", "1 + 1", "2 + 2", "4 + 4")
        val current = values.indexOf(prefs(activity).getInt(KEY_WORKERS, 0)).coerceAtLeast(0)
        MaterialAlertDialogBuilder(activity)
            .setTitle(R.string.perf_diag_worker_preset)
            .setSingleChoiceItems(labels, current) { dialog, which ->
                prefs(activity).edit().putInt(KEY_WORKERS, values[which]).apply()
                NativeLibrary.perfDiagSetWorkerPreset(values[which])
                Toast.makeText(
                    activity,
                    R.string.perf_diag_worker_preset_applied,
                    Toast.LENGTH_LONG
                ).show()
                dialog.dismiss()
            }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
    }

    private fun start(activity: AppCompatActivity) {
        if (NativeLibrary.perfDiagStart()) {
            pushThermal(activity)
            handler.postDelayed(thermalTick, THERMAL_INTERVAL_MS)
            Toast.makeText(activity, R.string.perf_diag_started, Toast.LENGTH_LONG).show()
        } else {
            Toast.makeText(activity, R.string.perf_diag_start_failed, Toast.LENGTH_LONG).show()
        }
    }

    private fun stopAndExport(activity: AppCompatActivity) {
        val context = activity.applicationContext
        val dir = File(context.cacheDir, "perf_diag").apply { mkdirs() }
        FILES.forEach { File(dir, it.first).delete() }
        if (!NativeLibrary.perfDiagStopAndExport(dir.absolutePath)) {
            Toast.makeText(context, R.string.perf_diag_not_recording, Toast.LENGTH_LONG).show()
            return
        }
        Toast.makeText(context, R.string.perf_diag_exporting_message, Toast.LENGTH_SHORT).show()
        val poll = object : Runnable {
            override fun run() {
                val status = NativeLibrary.perfDiagStatus()
                when {
                    status == "ready" -> {
                        // Copying is file I/O, keep it off the main thread.
                        Thread {
                            val ok = copyToDownloads(context, dir)
                            val message = if (ok) {
                                R.string.perf_diag_exported
                            } else {
                                R.string.perf_diag_export_failed
                            }
                            handler.post {
                                Toast.makeText(context, message, Toast.LENGTH_LONG).show()
                            }
                        }.start()
                    }

                    status.startsWith("error") -> Toast.makeText(
                        context,
                        context.getString(R.string.perf_diag_error, status),
                        Toast.LENGTH_LONG
                    ).show()

                    else -> handler.postDelayed(this, POLL_INTERVAL_MS)
                }
            }
        }
        handler.postDelayed(poll, POLL_INTERVAL_MS)
    }

    private fun copyToDownloads(context: Context, dir: File): Boolean {
        var allOk = true
        for ((name, mime) in FILES) {
            val source = File(dir, name)
            if (!source.exists()) {
                allOk = false
                continue
            }
            try {
                val values = ContentValues().apply {
                    put(MediaStore.Downloads.DISPLAY_NAME, name)
                    put(MediaStore.Downloads.MIME_TYPE, mime)
                    put(MediaStore.Downloads.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS)
                }
                val resolver = context.contentResolver
                val uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)
                if (uri == null) {
                    allOk = false
                    continue
                }
                resolver.openOutputStream(uri)?.use { out ->
                    source.inputStream().use { it.copyTo(out) }
                } ?: run { allOk = false }
            } catch (e: Exception) {
                allOk = false
            }
        }
        return allOk
    }
}
