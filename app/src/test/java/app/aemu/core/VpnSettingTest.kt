/* AEmulator Plus addition, 2026-11-29. GPL-3.0; see LICENSE. */
package app.aemu.core

import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Test

class VpnSettingTest {
    @Test fun onByDefaultAlsoForSavedVmsThatNeverHadIt() {
        assertTrue(VmSettings().vpn)
        assertTrue(VmSettings.fromJson(JSONObject()).vpn)
        assertTrue(VmSettings.fromJson(null).vpn)
    }

    @Test fun survivesJsonRoundTrip() {
        assertFalse(VmSettings.fromJson(VmSettings(vpn = false).toJson()).vpn)
        assertTrue(VmSettings.fromJson(VmSettings(vpn = true).toJson()).vpn)
    }
}
