package app.aemu.importer

import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.RandomAccessFile

/**
 * Сборка system.img из блочной OTA (system.new.dat + system.transfer.list, Android 5.0+).
 * В полных OTA встречаются только команды new/zero/erase — их и поддерживаем.
 * Результат — разреженный файл (дыры не занимают место на диске).
 */
object TransferList {
    private const val BLOCK = 4096

    private val DATA_NAME = Regex("(?i)(?:.*/)?([a-z0-9_]+)\\.new\\.dat(?:\\.(br|xz|lzma|gz|zst|lz4|bz2))?(?:\\.(\\d+))?")

    fun isDataName(name: String) = DATA_NAME.matches(name)

    fun dataIndex(name: String): Int = DATA_NAME.matchEntire(name)?.groupValues?.get(3)?.toIntOrNull() ?: -1

    fun dataCodec(name: String): String? = when (DATA_NAME.matchEntire(name)?.groupValues?.get(2)?.lowercase()) {
        "br" -> "br"
        "xz" -> "xz"
        "lzma" -> "lzma"
        "gz" -> "gz"
        "zst" -> "zstd"
        "lz4" -> "lz4-framed"
        "bz2" -> "bzip2"
        else -> null
    }

    fun openData(parts: List<InputStream>, codec: String?): InputStream {
        val joined: InputStream = if (parts.size == 1) parts[0]
            else java.io.SequenceInputStream(java.util.Collections.enumeration(parts))
        return if (codec == null) joined else app.aemu.archive.ArcStreams.byName(codec, joined)
    }

    fun build(list: String, data: InputStream, out: File) {
        val lines = list.lines().map { it.trim() }.filter { it.isNotEmpty() }
        if (lines.size < 2) throw IOException("transfer.list: missing header")
        val version = lines[0].toIntOrNull() ?: throw IOException("transfer.list: no version")
        val totalBlocks = lines[1].toLongOrNull() ?: throw IOException("transfer.list: bad block count")
        if (totalBlocks < 0) throw IOException("transfer.list: negative block count")
        val cmdStart = if (version >= 2) 4 else 2
        val cmds = lines.drop(cmdStart).map { it.split(Regex("\\s+")).filter { t -> t.isNotEmpty() } }
        var imageBlocks = totalBlocks
        for (c in cmds) for (t in c) if (t.indexOf(',') > 0) {
            val v = t.split(',').mapNotNull { it.toLongOrNull() }
            var i = 2
            while (i < v.size) { if (v[i] > imageBlocks) imageBlocks = v[i]; i += 2 }
        }
        RandomAccessFile(out, "rw").use { raf ->
            raf.setLength(imageBlocks * BLOCK)
            val buf = ByteArray(BLOCK * 256)
            for (parts in cmds) {
                if (parts.isEmpty()) continue
                when (parts[0]) {
                    "new" -> {
                        if (parts.size < 2) throw IOException("transfer.list: malformed new command")
                        for ((a, b) in ranges(parts[1])) {
                        var blk = a
                        while (blk < b) {
                            val n = minOf(256L, b - blk).toInt()
                            readFully(data, buf, n * BLOCK)
                            var k = 0
                            while (k < n) {
                                var zero = true
                                for (j in k * BLOCK until (k + 1) * BLOCK) if (buf[j] != 0.toByte()) { zero = false; break }
                                if (!zero) {
                                    var e = k + 1
                                    while (e < n) {
                                        var z = true
                                        for (j in e * BLOCK until (e + 1) * BLOCK) if (buf[j] != 0.toByte()) { z = false; break }
                                        if (z) break
                                        e++
                                    }
                                    raf.seek((blk + k) * BLOCK)
                                    raf.write(buf, k * BLOCK, (e - k) * BLOCK)
                                    k = e
                                } else k++
                            }
                            blk += n
                        }
                    }
                    }
                    "zero", "erase" -> {} // дыры и так нулевые
                    "move", "bsdiff", "imgdiff", "stash", "free" -> throw IOException("this is an incremental OTA, a full firmware is required")
                }
            }
        }
    }

    private fun ranges(s: String): List<Pair<Long, Long>> {
        val v = s.split(',').mapNotNull { it.toLongOrNull() }
        if (v.isEmpty() || v[0] < 0 || v.size != v[0].toInt() + 1 || v[0] % 2L != 0L)
            throw IOException("transfer.list: invalid rangeset")
        val out = ArrayList<Pair<Long, Long>>()
        var i = 1
        while (i + 1 < v.size) {
            val a = v[i]; val b = v[i + 1]
            if (a < 0 || b < a) throw IOException("transfer.list: invalid range $a,$b")
            out.add(a to b); i += 2
        }
        return out
    }

    private fun readFully(i: InputStream, b: ByteArray, n: Int) {
        var off = 0
        while (off < n) {
            val k = i.read(b, off, n - off)
            if (k <= 0) throw IOException("system.new.dat is truncated: it has less data than the transfer list writes")
            off += k
        }
    }
}
