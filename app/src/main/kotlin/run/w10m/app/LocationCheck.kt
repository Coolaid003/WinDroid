package run.w10m.app

import android.Manifest.permission.ACCESS_COARSE_LOCATION
import android.app.Activity
import android.content.pm.PackageManager
import android.location.LocationManager
import android.location.LocationRequest
import android.os.CancellationSignal
import android.os.Handler
import android.os.SystemClock
import android.widget.Button
import android.widget.TextView
import kotlin.math.ceil

/** Test whether Android can supply a recent fix. Read only the timestamp and horizontal
 * accuracy. There is no position field in Settings, the display link or saved state. */
internal class LocationCheck(private val activity: Activity, private val main: Handler, look: Look) {
    private val manager = activity.getSystemService(LocationManager::class.java)
    val status = look.text(13f, look.soft)
    val button: Button = look.button(R.string.location_check) { start() }
    private var visible = false
    private var asking = false
    private var answered = false
    private var request: CancellationSignal? = null
    private var timeout: Runnable? = null
    private val expire = Runnable { status.text = "" }

    // Android can deliver a permission result before focus returns from its dialog.
    fun foreground(yes: Boolean) {
        visible = yes
        if (!yes) {
            cancelProvider()
            main.removeCallbacks(expire)
            status.text = ""
            button.isEnabled = true
        } else if (answered) {
            answered = false
            if (allowed()) start() else status.setText(R.string.location_denied)
        }
    }

    fun leave() {
        asking = false
        answered = false
        foreground(false)
    }

    fun permissionResult() {
        if (!asking) return
        asking = false
        answered = true
        if (visible) foreground(true)
    }

    private fun allowed() = activity.checkSelfPermission(ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED

    private fun start() {
        if (!visible || asking || request != null) return
        main.removeCallbacks(expire)
        if (!manager.isLocationEnabled) return status.setText(R.string.location_disabled)
        if (!allowed()) {
            asking = true
            activity.requestPermissions(arrayOf(ACCESS_COARSE_LOCATION), PERMISSION)
            return
        }
        val providers = listOf(LocationManager.FUSED_PROVIDER, LocationManager.NETWORK_PROVIDER, LocationManager.GPS_PROVIDER)
            .filter { manager.hasProvider(it) && manager.isProviderEnabled(it) }
        button.isEnabled = false
        status.setText(R.string.location_waiting)
        tryNext(providers, SystemClock.elapsedRealtime() + 20_000)
    }

    private fun tryNext(providers: List<String>, deadline: Long) {
        if (!visible) return
        val left = deadline - SystemClock.elapsedRealtime()
        if (providers.isEmpty() || left <= 0) return finish(activity.getString(R.string.location_no_fix))
        val duration = if (providers.size == 1) left else minOf(left, 6_000L)
        val signal = CancellationSignal()
        request = signal
        val next = Runnable {
            if (signal === request) {
                cancelProvider()
                tryNext(providers.drop(1), deadline)
            }
        }
        timeout = next
        main.postDelayed(next, duration)
        val options = LocationRequest.Builder(1000L).setDurationMillis(duration)
            .setQuality(LocationRequest.QUALITY_BALANCED_POWER_ACCURACY).build()
        try {
            manager.getCurrentLocation(providers.first(), options, signal, activity.mainExecutor) { fix ->
                if (signal !== request || !visible) return@getCurrentLocation
                if (fix == null || !fix.hasAccuracy() || !fix.accuracy.isFinite() || fix.accuracy < 0 ||
                    SystemClock.elapsedRealtimeNanos() - fix.elapsedRealtimeNanos !in 0 until 30_000_000_000L ||
                    SystemClock.elapsedRealtime() >= deadline) return@getCurrentLocation next.run()
                finish(activity.getString(R.string.location_result, ceil(fix.accuracy).toInt()))
            }
        } catch (_: SecurityException) {
            finish(activity.getString(R.string.location_denied))
        } catch (_: IllegalArgumentException) {
            // A provider may have disappeared since the start of the check.
            next.run()
        }
    }

    private fun cancelProvider() {
        timeout?.let(main::removeCallbacks)
        timeout = null
        val signal = request
        request = null
        signal?.cancel()
    }

    private fun finish(message: String) {
        cancelProvider()
        button.isEnabled = true
        status.text = message
        main.postDelayed(expire, 30_000)
    }

    companion object {
        const val PERMISSION = 2
    }
}
