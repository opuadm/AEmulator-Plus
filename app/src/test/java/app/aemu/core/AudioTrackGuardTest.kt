package app.aemu.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AudioTrackGuardTest {
    private fun rec(prio: Int, tag: String, msg: String) = "${prio.toChar()}$tag\u0000$msg\u0000".toByteArray()

    private val exhausted = rec(6, "AudioFlinger", "no more track names available") +
        rec(6, "AudioTrack", "AudioFlinger could not create track, status: -12")

    @Test fun countsOnlyAudioFlingerRecordsThatSayTheMixerIsFull() {
        val log = rec(4, "AudioFlinger", "AudioFlinger's thread 0x10eb0 ready to run") + exhausted + exhausted +
            rec(6, "SoundPool", "Error creating AudioTrack") +
            rec(6, "SomeApp", "no more track names available")   // another tag: not AudioFlinger's report
        assertEquals(2, AudioTrackGuard.exhausted(log))
    }

    @Test fun aSliceStartingInTheMiddleOfARecordStillFindsTheNextOne() {
        val cut = "ioFlinger\u0000half of an earlier record\u0000".toByteArray() + exhausted
        assertEquals(1, AudioTrackGuard.exhausted(cut))
    }

    @Test fun quietLogNeverRestarts() {
        val b = AudioTrackGuard.Budget()
        assertFalse(b.verdict(rec(4, "AudioFlinger", "all fine"), 1_000))
        assertEquals(0, b.restarts)
    }

    @Test fun failureRestartsOnceThenWaitsForTheGap() {
        val b = AudioTrackGuard.Budget(minGapMs = 15_000, max = 5)
        assertTrue(b.verdict(exhausted, 100_000))
        assertFalse(b.verdict(exhausted, 105_000))   // still settling after the restart
        assertTrue(b.verdict(exhausted, 116_000))
        assertEquals(2, b.restarts)
    }

    @Test fun budgetEndsTheRestarts() {
        val b = AudioTrackGuard.Budget(minGapMs = 1, max = 2)
        assertTrue(b.verdict(exhausted, 10))
        assertTrue(b.verdict(exhausted, 20))
        assertFalse(b.verdict(exhausted, 30))
        assertEquals(2, b.restarts)
    }
}
