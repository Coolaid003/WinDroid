package run.w10m.app

import android.annotation.SuppressLint
import android.graphics.Insets
import android.graphics.Rect
import android.view.Gravity
import android.view.MotionEvent
import android.view.RoundedCorner
import android.view.ViewConfiguration
import android.view.WindowInsets
import android.widget.FrameLayout
import kotlin.math.abs

/** Leave room around the Windows surface without changing its aspect ratio or its input space. */
@SuppressLint("ViewConstructor")
internal class Viewport(private val screen: Screen) : FrameLayout(screen.context) {
    private var safe = Insets.NONE
    private var leftCorner = 0
    private var rightCorner = 0
    private var holes = emptyList<Rect>()

    var edges: Boolean
        get() = screen.edges
        set(enabled) {
            if (screen.edges == enabled) return
            watching = false
            screen.edges = enabled
            updateGestureArea()
        }

    init {
        isMotionEventSplittingEnabled = false
        addView(screen, LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.CENTER))
    }

    fun fit(insets: WindowInsets, protect: Boolean) {
        // A transient swipe to show the system bars must not resize the surface under the finger.
        val cut = insets.getInsetsIgnoringVisibility(WindowInsets.Type.displayCutout() or WindowInsets.Type.mandatorySystemGestures())
        fun corner(at: Int) = insets.getRoundedCorner(at)?.radius ?: 0
        leftCorner = corner(RoundedCorner.POSITION_TOP_LEFT)
        rightCorner = corner(RoundedCorner.POSITION_TOP_RIGHT)
        val bottom = maxOf(corner(RoundedCorner.POSITION_BOTTOM_LEFT), corner(RoundedCorner.POSITION_BOTTOM_RIGHT))
        holes = insets.displayCutout?.boundingRects.orEmpty()
        safe = Insets.of(cut.left, maxOf(cut.top, leftCorner, rightCorner), cut.right, maxOf(cut.bottom, bottom))
        val room = if (protect) safe else Insets.NONE
        setPadding(room.left, room.top, room.right, room.bottom)
    }

    /** Use the space beside a central camera where possible. Keep the gear and FPS away from a corner notch. */
    fun buttons(size: Int, badge: Int, free: Int, minY: Int): Rect {
        val l = maxOf(safe.left, leftCorner)
        val r = width - maxOf(safe.right, rightCorner)
        val y = maxOf(minY, (free - size) / 2)
        val rtl = layoutDirection == LAYOUT_DIRECTION_RTL
        val left = if (rtl) size else badge
        val right = if (rtl) badge else size
        if (r - l >= left + right && holes.none {
            Rect.intersects(it, Rect(l, y, l + left, y + size)) || Rect.intersects(it, Rect(r - right, y, r, y + size))
        }) return Rect(l, y, r, y + size)
        val below = maxOf(y, safe.top)
        return Rect(safe.left, below, width - safe.right, below + size)
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        if (watching) screen.cancelTouches()
        watching = false
        updateGestureArea()
    }

    /** Keep a thumb-sized region on each side for direct navigation. Android retains its
     * mandatory gestures and all other edge areas, including both corners. */
    private fun updateGestureArea() {
        val density = resources.displayMetrics.density
        val area = minOf(height, (180 * density).toInt())
        val top = (height * 0.55f - area / 2f).toInt().coerceIn(0, height - area)
        val margin = minOf(width / 4, (24 * density).toInt())
        val rects = if (edges && area > 0 && margin > 0) listOf(
            Rect(0, top, margin, top + area), Rect(width - margin, top, width, top + area)
        ) else emptyList()
        if (rects != systemGestureExclusionRects) systemGestureExclusionRects = rects
    }

    private val slop = ViewConfiguration.get(context).scaledTouchSlop
    private var fromTop = false
    private var entered = false
    private var watching = false
    private var startX = 0f
    private var startY = 0f
    private var side = false

    // Only events outside the child arrive here. Begin at the exact edge once a swipe enters
    // Windows. A tap or a drag along the black strip must never press a Windows control.
    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(event: MotionEvent): Boolean {
        val action = event.actionMasked
        if (action == MotionEvent.ACTION_DOWN) {
            fromTop = event.y < screen.top
            startX = event.x - screen.left
            startY = event.y - screen.top
            entered = false
            side = startX < 0 || startX >= screen.width
            // Ignore the four corners where neither axis intersects the screen.
            val outsideY = fromTop || event.y >= screen.bottom
            watching = edges && side != outsideY
            return watching
        }
        if (!watching) return false
        if (!screen.edges || action == MotionEvent.ACTION_CANCEL || event.pointerCount != 1) {
            if (entered) screen.cancelTouches()
            watching = false
            return true
        }
        val y = event.y - screen.top
        if (side) {
            if (action == MotionEvent.ACTION_UP) {
                watching = false
                val right = startX >= screen.width
                val dx = event.x - screen.left - startX
                val distance = if (right) -dx else dx
                if (distance > abs(y - startY) && distance >= screen.edgeDistance) screen.onEdge(right)
            }
            return true
        }
        val travel = if (fromTop) y else screen.height - y
        if (!entered && travel > slop && travel > abs(event.x - screen.left - startX)) {
            entered = true
            val down = MotionEvent.obtain(event)
            down.action = MotionEvent.ACTION_DOWN
            down.setLocation(startX, if (fromTop) 0f else screen.height.toFloat())
            screen.dispatchTouchEvent(down)
            down.recycle()
        }
        if (entered) {
            val copy = MotionEvent.obtain(event)
            copy.offsetLocation(-screen.left.toFloat(), -screen.top.toFloat())
            screen.dispatchTouchEvent(copy)
            copy.recycle()
        }
        if (action == MotionEvent.ACTION_UP) watching = false
        return true
    }

    override fun onWindowFocusChanged(hasWindowFocus: Boolean) {
        super.onWindowFocusChanged(hasWindowFocus)
        if (!hasWindowFocus) {
            watching = false
            screen.cancelTouches()
        }
    }
}
