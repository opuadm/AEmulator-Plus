/* AEmulator Plus addition, 2026-11-29: split-APK support. Reads the manifest of each APK of an app bundle (XAPK, APKS,
 * APKM, or the splits of an app installed on the phone) and picks the splits that fit the guest.
 * GPL-3.0; see LICENSE and NOTICE.md. */
package app.aemu.core

import java.io.InputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Locale

/** What an APK's AndroidManifest.xml says about where the APK sits in an app. */
internal class ApkMeta(
    val packageName: String?,
    /** The `split` attribute: null for a base APK. */
    val splitName: String?,
    val configForSplit: String?,
    val isFeatureSplit: Boolean,
)

/** Just enough of Android's compiled binary XML to read the attributes of the root `<manifest>` element. */
internal object Axml {
    private const val FILE = 0x0003
    private const val STRING_POOL = 0x0001
    private const val START_ELEMENT = 0x0102
    private const val TYPE_STRING = 0x03
    private const val TYPE_BOOLEAN = 0x12

    /** Null when [data] is not binary XML (e.g. the protobuf manifest of an .aab) or is damaged. */
    fun readMeta(data: ByteArray): ApkMeta? = runCatching { parse(data) }.getOrNull()

    private fun u16(b: ByteBuffer, at: Int) = b.getShort(at).toInt() and 0xFFFF

    private fun parse(data: ByteArray): ApkMeta? {
        val b = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
        if (data.size < 8 || u16(b, 0) != FILE) return null
        var strings: List<String> = emptyList()
        var pos = u16(b, 2)
        while (pos + 8 <= data.size) {
            val type = u16(b, pos)
            val size = b.getInt(pos + 4)
            if (size < 8 || pos + size > data.size) break
            if (type == STRING_POOL) {
                strings = stringPool(data, b, pos)
            } else if (type == START_ELEMENT && strings.isNotEmpty()) {
                // chunk header (8) + line number (4) + comment (4), then: ns (4), name (4), attributeStart, attributeSize, attributeCount
                val ext = pos + 16
                if (strings.getOrNull(b.getInt(ext + 4)) == "manifest") {
                    val attrStart = u16(b, ext + 8)
                    val attrSize = u16(b, ext + 10)
                    val attrCount = u16(b, ext + 12)
                    var pkg: String? = null
                    var split: String? = null
                    var configFor: String? = null
                    var feature = false
                    for (i in 0 until attrCount) {
                        val a = ext + attrStart + i * attrSize
                        val name = strings.getOrNull(b.getInt(a + 4))
                        val raw = b.getInt(a + 8)
                        val dataType = b.get(a + 15).toInt() and 0xFF
                        val value = b.getInt(a + 16)
                        val text = when {
                            raw >= 0 -> strings.getOrNull(raw)
                            dataType == TYPE_STRING -> strings.getOrNull(value)
                            else -> null
                        }
                        when (name) {
                            "package" -> pkg = text
                            "split" -> split = text
                            "configForSplit" -> configFor = text
                            "isFeatureSplit" -> feature = if (dataType == TYPE_BOOLEAN) value != 0 else text == "true"
                        }
                    }
                    return ApkMeta(pkg, split, configFor, feature)
                }
            }
            pos += size
        }
        return null
    }

    private fun stringPool(data: ByteArray, b: ByteBuffer, base: Int): List<String> {
        val count = b.getInt(base + 8)
        val flags = b.getInt(base + 16)
        val stringsStart = b.getInt(base + 20)
        val headerSize = u16(b, base + 2)
        val utf8 = (flags and 0x100) != 0
        return List(count) { i ->
            var p = base + stringsStart + b.getInt(base + headerSize + 4 * i)
            if (utf8) {
                // two lengths: in UTF-16 units (skipped), then in bytes; each is one byte, or two when the high bit is set
                if ((data[p++].toInt() and 0x80) != 0) p++
                var len = data[p++].toInt() and 0xFF
                if ((len and 0x80) != 0) len = ((len and 0x7F) shl 8) or (data[p++].toInt() and 0xFF)
                String(data, p, len, Charsets.UTF_8)
            } else {
                var len = u16(b, p)
                p += 2
                if ((len and 0x8000) != 0) {
                    len = ((len and 0x7FFF) shl 16) or u16(b, p)
                    p += 2
                }
                val chars = CharArray(len) { j -> u16(b, p + 2 * j).toChar() }
                String(chars)
            }
        }
    }
}

internal enum class ConfigKind { ABI, DENSITY, LANGUAGE, OTHER }

/** A configuration split (`config.arm64_v8a`, `config.xxhdpi`, `config.de`...) taken apart. */
internal class ConfigSplit(
    val kind: ConfigKind,
    /** The split it configures: "" for the base APK, else the name of a feature split. */
    val owner: String,
    val abi: String? = null,
    val dpi: Int = 0,
    val lang: String? = null,
)

internal object SplitNames {
    private val ABIS = mapOf(
        "arm64_v8a" to "arm64-v8a", "armeabi_v7a" to "armeabi-v7a", "armeabi" to "armeabi", "x86_64" to "x86_64",
        "x86" to "x86", "mips64" to "mips64", "mips" to "mips", "riscv64" to "riscv64",
    )
    private val DENSITIES = mapOf("ldpi" to 120, "mdpi" to 160, "tvdpi" to 213, "hdpi" to 240, "xhdpi" to 320, "xxhdpi" to 480, "xxxhdpi" to 640)
    private val LANGS = Locale.getISOLanguages().toSet() + setOf("in", "iw", "ji", "fil", "ceb", "haw", "yue", "ast")
    private val ABI_IN_NAME = Regex("(?<![a-z0-9])(arm64_v8a|armeabi_v7a|x86_64|armeabi|x86|mips64|mips|riscv64)(?![a-z0-9])")
    private val DPI_IN_NAME = Regex("(?<![a-z0-9])(xxxhdpi|xxhdpi|xhdpi|hdpi|mdpi|ldpi|tvdpi)(?![a-z0-9])")

    /** Null for a base APK or a feature split; the parts of the name for a `config.*` split. */
    fun parse(meta: ApkMeta): ConfigSplit? {
        val name = meta.splitName ?: return null
        val at = if (name.startsWith("config.")) 0 else name.indexOf(".config.").let { if (it < 0) return null else it + 1 }
        val token = name.substring(at + "config.".length)
        val owner = meta.configForSplit?.takeIf { it.isNotEmpty() } ?: if (at > 0) name.substring(0, at - 1) else ""
        ABIS[token]?.let { return ConfigSplit(ConfigKind.ABI, owner, abi = it) }
        DENSITIES[token]?.let { return ConfigSplit(ConfigKind.DENSITY, owner, dpi = it) }
        val lang = token.substringBefore('_').lowercase(Locale.ROOT)
        return if (lang in LANGS) ConfigSplit(ConfigKind.LANGUAGE, owner, lang = lang) else ConfigSplit(ConfigKind.OTHER, owner)
    }

    /** `standalone-armeabi_v7a_hdpi.apk` and the like: the ABI named in a file name, as `ro.product.cpu.abi` writes it. */
    fun abiInName(name: String): String? =
        ABI_IN_NAME.find(name.lowercase(Locale.ROOT))?.groupValues?.get(1)?.let { ABIS[it] }

    fun dpiInName(name: String): Int? =
        DPI_IN_NAME.find(name.lowercase(Locale.ROOT))?.groupValues?.get(1)?.let { DENSITIES[it] }

    /** When an APK's manifest cannot be read: what the file name says (`split_config.x86.apk`, `base-xxhdpi.apk`...). */
    fun fallbackMeta(entryName: String): ApkMeta {
        val n = entryName.substringAfterLast('/').let { if (it.endsWith(".apk", true)) it.dropLast(4) else it }
        val config = Regex("^(?:split_)?config[._-](.+)$").find(n)?.groupValues?.get(1)
            ?: Regex("^base-(?!master$)(.+)$").find(n)?.groupValues?.get(1)
        val split = when {
            config != null -> "config.$config"
            n.startsWith("split_") -> n.removePrefix("split_")
            else -> null
        }
        return ApkMeta(null, split, null, false)
    }
}

internal enum class ApkGroup {
    /** The base APK and its splits (an XAPK, an APKM, `splits/` of an APKS, an installed app). */
    SPLIT,
    /** `standalones/` of an APKS: complete APKs for firmware without split support. */
    STANDALONE,
    UNIVERSAL,
}

/** One APK file of a bundle, with a way to read it. */
internal class ApkPart(
    val name: String,
    val meta: ApkMeta,
    val group: ApkGroup = ApkGroup.SPLIT,
    val open: () -> InputStream,
)

/** What the splits are chosen for: the guest's Android version, instruction sets (best first), screen density, languages. */
internal class GuestTarget(val api: Int, val abis: List<String>, val density: Int, val languages: Set<String>)

internal enum class SelectError { NO_APK, NO_BASE, NEEDS_SPLIT_SUPPORT }

/** [missingAbis]: native-library splits the bundle has, none of which the guest can run. */
internal class Selection(val chosen: List<ApkPart>, val error: SelectError? = null, val missingAbis: Set<String> = emptySet())

internal object SplitSelector {
    /**
     * Picks what to install: the base APK, every feature split, the native-library split of the best ABI the guest runs, the
     * resource split of the closest density and the language splits the person reads ([allLanguages]: all, which is what an
     * app taken from the phone gets: it only has the splits the phone needed). A firmware before Android 5.0 cannot install
     * splits, so it gets a standalone or universal APK where the bundle has one.
     */
    fun select(parts: List<ApkPart>, t: GuestTarget, allLanguages: Boolean): Selection {
        if (parts.isEmpty()) return Selection(emptyList(), SelectError.NO_APK)
        val splits = parts.filter { it.group == ApkGroup.SPLIT }
        val bases = splits.filter { it.meta.splitName == null }
        if (bases.isNotEmpty() && (t.api >= 21 || splits.size == 1)) return splitSet(splits, bases.first(), t, allLanguages)
        pickStandalone(parts.filter { it.group != ApkGroup.SPLIT }, t)?.let { return Selection(listOf(it)) }
        return Selection(emptyList(), if (bases.isNotEmpty()) SelectError.NEEDS_SPLIT_SUPPORT else SelectError.NO_BASE)
    }

    private fun splitSet(splits: List<ApkPart>, base: ApkPart, t: GuestTarget, allLanguages: Boolean): Selection {
        val keep = LinkedHashSet<ApkPart>()
        val abis = LinkedHashMap<String, MutableList<Pair<ApkPart, String>>>()
        val densities = LinkedHashMap<String, MutableList<Pair<ApkPart, Int>>>()
        for (p in splits) {
            if (p === base || p.meta.splitName == null) continue
            val cfg = SplitNames.parse(p.meta)
            if (cfg == null) {   // feature splits and asset packs: left to the package manager
                keep.add(p)
                continue
            }
            when (cfg.kind) {
                ConfigKind.ABI -> abis.getOrPut(cfg.owner) { ArrayList() }.add(p to cfg.abi!!)
                ConfigKind.DENSITY -> densities.getOrPut(cfg.owner) { ArrayList() }.add(p to cfg.dpi)
                ConfigKind.LANGUAGE -> if (allLanguages || cfg.lang in t.languages) keep.add(p)
                ConfigKind.OTHER -> keep.add(p)   // texture formats, screen sizes...
            }
        }
        val missing = LinkedHashSet<String>()
        for (list in abis.values) {
            val best = t.abis.firstNotNullOfOrNull { want -> list.firstOrNull { it.second == want } }
            if (best != null) keep.add(best.first) else list.forEach { missing.add(it.second) }
        }
        for (list in densities.values) keep.add(closest(list, t.density) { it.second }.first)
        return Selection(listOf(base) + splits.filter { it in keep }, null, missing)
    }

    private fun pickStandalone(candidates: List<ApkPart>, t: GuestTarget): ApkPart? {
        val standalones = candidates.filter { it.group == ApkGroup.STANDALONE }
        val universal = candidates.firstOrNull { it.group == ApkGroup.UNIVERSAL }
        if (standalones.isEmpty()) return universal
        val fits = standalones.filter { s -> SplitNames.abiInName(s.name)?.let { it in t.abis } ?: true }
        if (fits.isEmpty()) return universal ?: standalones.first()
        val best = t.abis.firstNotNullOfOrNull { want -> fits.filter { SplitNames.abiInName(it.name) == want }.takeIf { it.isNotEmpty() } } ?: fits
        return closest(best, t.density) { SplitNames.dpiInName(it.name) }
    }

    /** The item of the density Android itself would choose: the lowest one at or above [target], else the highest below. */
    private fun <T> closest(items: List<T>, target: Int, dpi: (T) -> Int?): T {
        val known = items.mapNotNull { item -> dpi(item)?.let { item to it } }
        if (known.isEmpty()) return items.first()
        return (known.filter { it.second >= target }.minByOrNull { it.second } ?: known.maxByOrNull { it.second }!!).first
    }
}
