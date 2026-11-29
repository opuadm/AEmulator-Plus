package app.aemu.core

import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/** Which images the libRS upload patch is tried on: Android 2.0/2.0.1/2.1 with com.android.launcher2 in system/app. */
class LibRsUploadGatingTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun app(name: String, manifestPackage: String? = null): File {
        val f = File(tmp.root, "system/app/$name").apply { parentFile!!.mkdirs() }
        if (manifestPackage == null) f.writeText("x")
        else ZipOutputStream(f.outputStream()).use { z ->
            z.putNextEntry(ZipEntry("AndroidManifest.xml"))
            z.write(byteArrayOf(3, 0, 8, 0) + manifestPackage.toByteArray(Charsets.UTF_16LE))
            z.closeEntry()
        }
        return f
    }

    @Test fun eclairIsApi5To7() {
        assertEquals(listOf(5, 6, 7), (0..30).filter { LibRsUploadPatch.eclairApi(it) })
    }

    @Test fun launcher2ApkByName() {
        app("Launcher2.apk")
        assertTrue(LibRsUploadPatch.hasLauncher2(tmp.root))
    }

    @Test fun odexedLauncher2() {
        app("Launcher2.odex")
        assertTrue(LibRsUploadPatch.hasLauncher2(tmp.root))
    }

    @Test fun renamedLauncherByManifest() {
        app("NDLauncher.apk", "com.android.launcher2.Launcher")
        assertTrue(LibRsUploadPatch.hasLauncher2(tmp.root))
    }

    @Test fun twoDimensionalLauncherIsNotLauncher2() {
        app("Launcher.apk", "com.android.launcher")
        assertFalse(LibRsUploadPatch.hasLauncher2(tmp.root))
    }

    @Test fun launcher2OutsideSystemAppDoesNotCount() {
        File(tmp.root, "data/app").apply { mkdirs() }
        File(tmp.root, "data/app/Launcher2.apk").writeText("x")
        File(tmp.root, "system/app").mkdirs()
        assertFalse(LibRsUploadPatch.hasLauncher2(tmp.root))
    }

    @Test fun noSystemAppDir() {
        assertFalse(LibRsUploadPatch.hasLauncher2(tmp.root))
    }

    @Test fun unreadableApkIsNotLauncher2() {
        app("MyLauncher.apk") // not a zip
        assertFalse(LibRsUploadPatch.hasLauncher2(tmp.root))
    }
}
