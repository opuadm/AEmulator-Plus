/* AEmulator Plus: a fling that cannot run away, for the classic library list. */
package app.aemu.ui

import androidx.compose.foundation.gestures.FlingBehavior
import androidx.compose.foundation.gestures.ScrollScope
import kotlin.math.abs

/**
 * The platform fling ([base]) with two limits: a throw faster than [maxVelocity] (px/s) is treated as one at that speed, and a
 * fling stops once it has moved the list [maxDistance] px (read when each scroll step happens, so it follows the list's size).
 * A fling that ends because the list reached its end is unchanged: the base behaviour already stops there.
 */
internal class BoundedFling(
    private val base: FlingBehavior,
    private val maxVelocity: Float,
    private val maxDistance: () -> Float,
) : FlingBehavior {
    override suspend fun ScrollScope.performFling(initialVelocity: Float): Float {
        val outer = this
        var travelled = 0f
        val bounded = object : ScrollScope {
            override fun scrollBy(pixels: Float): Float {
                // a step that moves nothing ends the base fling (it stops when the list takes less than it was offered)
                if (travelled >= maxDistance()) return 0f
                val used = outer.scrollBy(pixels)
                travelled += abs(used)
                return used
            }
        }
        return with(base) { bounded.performFling(initialVelocity.coerceIn(-maxVelocity, maxVelocity)) }
    }
}
