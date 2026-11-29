package app.aemu.core

/**
 * Added for AEmulator Plus (2026-11-28): sound that works at first and then dies for good (TouchWiz ICS, Doodle Jump).
 *
 * The guest log of such a run shows the same thing every time: a few dozen AudioTracks are created (UI click sounds,
 * a game's SoundPool) and then every new one fails with
 *
 *     E AudioFlinger: no more track names available
 *     E AudioTrack: AudioFlinger could not create track, status: -12
 *     E SoundPool: Error creating AudioTrack
 *
 * AudioFlinger's mixer has 32 track names (AudioMixer::MAX_NUM_TRACKS). A name is only given back when the track's
 * binder handle is destroyed in mediaserver. Here the count of tracks created since boot is already about 32 at the
 * first failure (sessions 2..36 in the log), so tracks that the clients have long dropped are still held. The binder
 * daemon of the universal engine is a prebuilt (no source), so the release path cannot be corrected from here.
 *
 * What can be done is to notice the exhaustion and start a clean AudioFlinger: mediaserver is restarted, every name
 * is free again, AudioService re-applies routing and volumes by itself (MSG_MEDIA_SERVER_DIED) and new tracks work.
 * Tracks that already existed are gone with the old mediaserver; SoundPool and MediaPlayer create new ones on the next
 * sound, which is why a short pause in sound is better than no sound until the VM is restarted by hand.
 *
 * This object only decides; GuestVm reads the log and does the restart.
 */
object AudioTrackGuard {
    /** the line AudioFlinger::PlaybackThread::Track writes when AudioMixer::getTrackName() returns -1 */
    const val NEEDLE = "no more track names available"
    const val TAG = "AudioFlinger"

    /** at most this many restarts of mediaserver per VM run: a firmware that leaks faster than that is not helped by more */
    const val MAX_RESTARTS = 40

    /** the shortest time between two restarts: the clients need a moment to reconnect before the next verdict */
    const val MIN_GAP_MS = 15_000L

    /** how many AudioFlinger records in [data] (a slice of dev/log/main) say that the mixer is out of track names */
    fun exhausted(data: ByteArray): Int =
        GuestLog.parse(data).count { it.tag == TAG && it.msg.contains(NEEDLE) }

    /**
     * Keeps the restart budget of one VM run. [verdict] is true when mediaserver should be restarted now:
     * the slice shows the failure, the gap since the last restart has passed and the budget is not used up.
     * Failures that were logged while the previous restart was still settling are not counted against the next one:
     * [now] is taken as the time of the slice, and a slice inside the gap is dropped.
     */
    class Budget(private val minGapMs: Long = MIN_GAP_MS, private val max: Int = MAX_RESTARTS) {
        var restarts = 0
            private set
        private var last = Long.MIN_VALUE

        fun verdict(data: ByteArray, now: Long): Boolean {
            if (restarts >= max) return false
            if (last != Long.MIN_VALUE && now - last < minGapMs) return false
            if (exhausted(data) == 0) return false
            restarts++
            last = now
            return true
        }
    }
}
