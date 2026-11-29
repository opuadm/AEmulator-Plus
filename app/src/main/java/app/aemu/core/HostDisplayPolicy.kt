/* AEmulator Sunset addition, 2026-10-03. GPL-3.0. */
package app.aemu.core

/**
 * Host window policy never transforms the guest framebuffer or its input axes. The whole VM window (tab bar, guest screen,
 * navigation bar, floating pads) follows the host's rotation as one; the guest keeps its own orientation and size.
 */
internal object HostDisplayPolicy {
    /** Every device follows the host's rotation (phones used to stay locked to their natural orientation). */
    @Suppress("UNUSED_PARAMETER")
    fun rotateWindow(smallestWidthDp: Int) = true
    fun controlsTurns(tablet: Boolean, rotateNavbar: Boolean, windowTurns: Int) =
        if (tablet && !rotateNavbar) Math.floorMod(windowTurns, 4) else 0
    fun controlIconRotation(tablet: Boolean, rotateNavbar: Boolean, physicalTurns: Int, windowTurns: Int) =
        if (tablet) if (rotateNavbar) 0f else -Math.floorMod(windowTurns, 4) * 90f
        else iconRotation(physicalTurns, windowTurns)
    /** The floating button bar is laid out in the window's own frame: a tablet's window already turns with the device. */
    fun floatingIconRotation(tablet: Boolean, physicalTurns: Int, windowTurns: Int) =
        if (tablet) 0f else iconRotation(physicalTurns, windowTurns)
    fun iconRotation(physicalTurns: Int, windowTurns: Int): Float =
        -Math.floorMod(physicalTurns - windowTurns, 4) * 90f
    fun iconTurns(angle: Int, previous: Int): Int {
        if (angle !in 0..359) return previous
        val candidate = ((angle + 45) / 90) % 4
        val center = candidate * 90
        val distance = minOf(Math.floorMod(angle - center, 360), Math.floorMod(center - angle, 360))
        return if (distance <= 30) candidate else previous // hysteresis around diagonal positions
    }
}
