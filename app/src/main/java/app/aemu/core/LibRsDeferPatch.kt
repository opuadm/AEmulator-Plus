/* AEmulator Sunset addition, 2026-11-29. GPL-3.0. */
package app.aemu.core

/**
 * Eclair (Android 2.0 / 2.0.1 / 2.1) libRS.so, ARM Thumb-2: Froyo's deferred uploads.
 *
 * Eclair's Allocation::uploadToTexture() and uploadToBufferObject() call glGenTextures()/glGenBuffers() at once and keep
 * what comes back, which assumes the window and its GL context exist. The stock Launcher2 (AllAppsView, RenderScript on a
 * SurfaceView) uploads right after its first surfaceChanged(), and when that Surface has no window yet there is no EGL
 * surface and no context: the names stay 0. Froyo (android-2.2, rsAllocation.cpp) fixed the class of problem twice over:
 *
 *   - `Context::checkDriver()` (mEGL.mSurface != 0) gates both uploads, which leave mUploadDefered set and return;
 *   - `Allocation::uploadCheck()` makes the upload when the allocation is next bound, from ProgramFragment::setupGL()
 *     (textures) and SimpleMesh::renderRange() (vertex and index buffers).
 *
 * Eclair has no mUploadDefered, but it does not need one: an allocation whose mTextureID / mBufferID is 0 is not uploaded
 * yet, which is what ProgramFragment::setupGL() already tests (the "hack for eclair to try to fix the white squares bug").
 * What is missing is the rest, and this patch adds it (every address and offset is read from the file):
 *
 *  1. uploadToTexture():      `if (!mRSC->mEGL.mSurface) return;`  before the first GL call (after the LOD assert).
 *  2. uploadToBufferObject(): the same, as the first thing it does.
 *  3. SimpleMesh::renderRange(): before each glBindBuffer(GL_ARRAY_BUFFER / GL_ELEMENT_ARRAY_BUFFER, buf->mBufferID), a
 *     buffer that has no id yet is uploaded (uploadCheck); when it still has none, the draw is skipped instead of being
 *     made from a NULL offset (SIGSEGV).
 *  4. ProgramFragment::setupGL(): a texture that is still 0 after its retry is bound as 0 (what Froyo does) instead of
 *     logging "Multiple failures during texture upload" and writing through NULL; the per-bind "rsAssert failed" log for
 *     the same state is dropped (it would be one line per texture per frame while the window is missing).
 *
 * The new code (two gates, the uploadCheck helper, two bind-time trampolines) lives in the zero padding that follows the
 * executable segment up to its page end, which the loader maps with the segment anyway; the program header is extended to
 * cover it. Only an Eclair-shaped libRS is touched: the five functions are found through the dynamic symbol table by their
 * exact mangled names (Froyo's differ, so it reports [ABSENT]), each patch site has to match the shape described in its
 * function, and nothing is written unless all of them do. The existing [LibRsUploadPatch] (assert becomes a return) is
 * independent and compatible; apply it first or after.
 *
 * What a deferred upload does not keep is the baseMipLevel passed to rsAllocationUploadToTexture: the retry, like Eclair's
 * own, uploads from level 0 (Froyo stores it in mTextureLOD; Eclair has no field for it).
 */
internal object LibRsDeferPatch {
    const val PATCHED = 1
    const val ALREADY = 0
    /** Not a 32-bit ARM ELF, or not an Eclair libRS (one of the five functions is missing). */
    const val ABSENT = -1
    /** Eclair-shaped, but a patch site is not in the code this patch knows, or there is no room for the new code. */
    const val UNEXPECTED = -2

    private const val TAG = "AEFROYO1"
    private const val TEXTURE = "Allocation15uploadToTextureEPNS0_7ContextEj"
    private const val BUFFER = "Allocation20uploadToBufferObjectEv"
    private const val RENDER = "SimpleMesh11renderRangeEjj"
    private const val SETUP = "ProgramFragment7setupGLEPKNS0_7ContextEPNS0_20ProgramFragmentStateE"
    private const val SURFACE = "Context10setSurfaceEjjPNS_7SurfaceE"
    private const val R1 = 1
    private const val R12 = 12
    private const val LR = 14

    private class Fn(val start: Int, val end: Int)
    private class Fail : Exception()
    private fun fail(): Nothing = throw Fail()

    fun apply(d: ByteArray): Int {
        if (d.size < 0x40 || d[0] != 0x7f.toByte() || d[1] != 'E'.code.toByte() || d[2] != 'L'.code.toByte() ||
            d[3] != 'F'.code.toByte() || d[4] != 1.toByte() || d[5] != 1.toByte() || u16(d, 16) != 3 || u16(d, 18) != 40) return ABSENT
        val syms = dynsym(d) ?: return ABSENT
        fun sym(s: String): Fn? = syms.entries.firstOrNull { it.key.endsWith(s) && it.key.startsWith("_ZN") }?.value
        val tex = sym(TEXTURE); val buf = sym(BUFFER); val rr = sym(RENDER); val setup = sym(SETUP); val surf = sym(SURFACE)
        if (tex == null || buf == null || rr == null || setup == null || surf == null) return ABSENT
        if (syms.keys.any { it.contains("deferedUploadTo") }) return ABSENT
        return try { patch(d, tex, buf, rr, setup, surf) } catch (_: Fail) { UNEXPECTED } catch (_: IndexOutOfBoundsException) { UNEXPECTED }
    }

    private fun patch(d: ByteArray, tex: Fn, buf: Fn, rr: Fn, setup: Fn, surf: Fn): Int {
        // ---- the executable segment and the room after it
        val phoff = u32(d, 0x1c); val phentsize = u16(d, 0x2a); val phnum = u16(d, 0x2c)
        if (phoff <= 0 || phentsize < 32 || phnum <= 0 || phoff.toLong() + phnum.toLong() * phentsize > d.size) fail()
        var rx = -1
        for (i in 0 until phnum) {
            val p = phoff + i * phentsize
            if (u32(d, p) == 1 && (u32(d, p + 24) and 1) != 0) { if (rx >= 0) fail(); rx = p }   // PT_LOAD with PF_X
        }
        if (rx < 0 || u32(d, rx + 4) != u32(d, rx + 8)) fail()                                    // p_offset == p_vaddr
        val segOff = u32(d, rx + 4); val filesz = u32(d, rx + 16); val memsz = u32(d, rx + 20)
        if (segOff != 0 || memsz < filesz) fail()
        val pageEnd = (segOff + filesz + 0xfff) and 0xfff.inv()
        if (pageEnd > d.size || pageEnd - 0x1000 < segOff) fail()
        if (indexOf(d, TAG.toByteArray(Charsets.ISO_8859_1), pageEnd - 0x1000, pageEnd) >= 0) return ALREADY
        for (i in 0 until phnum) {                                                                // nothing else may live in the room
            val p = phoff + i * phentsize
            if (p != rx && u32(d, p) == 1 && u32(d, p + 8) < pageEnd && u32(d, p + 8) + u32(d, p + 20) > segOff + filesz) fail()
        }
        val caveStart = (segOff + filesz + 7) and 7.inv()
        if (caveStart + 0x40 > pageEnd) fail()
        for (i in segOff + filesz until pageEnd) if (d[i] != 0.toByte()) fail()

        fun w(i: Int) = u16(d, 2 * i)

        // ---- Allocation field offsets, from uploadToTexture: `ldr r1,[this,#mRSC]; mov r2,this`, `add.w r1,this,#mTextureID; movs r0,#1`
        var rscOff = -1; var thisReg = -1
        run {
            var a = tex.start
            while (a + 4 <= tex.end) {
                val h = u16(d, a)
                if ((h and 0xf807) == 0x6801 && (u16(d, a + 2) and 0xff87) == 0x4602 && ((u16(d, a + 2) shr 3) and 0xf) == ((h shr 3) and 7)) {   // ldr r1,[rN,#imm]; mov r2,rN
                    rscOff = ((h shr 6) and 0x1f) * 4; thisReg = (h shr 3) and 7; break
                }
                a += if (is32(h)) 4 else 2
            }
        }
        if (rscOff < 0) fail()
        val texOff = addOffset(d, tex, thisReg)
        val bufThis = movThis(d, buf.start)
        val bufOff = addOffset(d, buf, bufThis)
        if (texOff < 0 || bufOff < 0 || bufOff > 0xfff) fail()

        // ---- Context::mEGL.mSurface, from setSurface: `ldr.w rX,[this,#off]; cbz rX` is the first thing it asks of the old surface,
        // and the same slot is cleared (`str.w rZ,[this,#off]`) once it is destroyed
        var surfOff = -1
        run {
            var a = surf.start; var seenCall = false
            while (a + 6 <= surf.end && surfOff < 0) {
                val h = u16(d, a)
                if (branchKind(d, a) != 0) seenCall = true
                if (seenCall && (h and 0xfff0) == 0xf8d0 && (u16(d, a + 2) and 0xf000) != 0xf000) {
                    val rt = (u16(d, a + 2) shr 12) and 0xf
                    val next = u16(d, a + 4)
                    if ((next and 0xf500) == 0xb100 && (next and 7) == rt && (next and 0x0800) == 0) { surfOff = u16(d, a + 2) and 0xfff; break }  // cbz rt
                }
                a += if (is32(h)) 4 else 2
            }
        }
        if (surfOff < 0 || surfOff % 4 != 0) fail()
        var cleared = false
        run {
            var a = surf.start
            while (a + 4 <= surf.end) {
                val h = u16(d, a)
                if ((h and 0xfff0) == 0xf8c0 && (u16(d, a + 2) and 0xfff) == surfOff) cleared = true   // str.w rt,[rn,#surfOff]
                a += if (is32(h)) 4 else 2
            }
        }
        if (!cleared) fail()

        // ---- patch sites
        // 1. uploadToTexture: `ldr.w lr,[this,#mType]; ldr.w r0,[lr,#..]` (mType->getElement()), the first GL-related work
        var texSite = -1; var texOrig = 0
        run {
            var a = tex.start
            while (a + 8 <= tex.end) {
                val h = u16(d, a)
                if (h == (0xf8d0 or thisReg) && (u16(d, a + 2) and 0xf000) == 0xe000 &&
                    u16(d, a + 4) == (0xf8d0 or LR) && (u16(d, a + 6) and 0xf000) == 0x0000) { texSite = a; break }
                a += if (is32(h)) 4 else 2
            }
        }
        if (texSite < 0) fail()
        val texEpi = epilogue(d, texSite + 4, tex.end, withAddSp = true)
        // 2. uploadToBufferObject: the prologue `push {..,lr}; mov rN,r0` and its matching `pop {..,pc}`
        val bufPush = u16(d, buf.start)
        if ((bufPush and 0xfe00) != 0xb400 || (bufPush and 0x0100) == 0 || is32(u16(d, buf.start + 2)) || bufThis < 0) fail()
        val bufEpi = epilogue(d, buf.start + 4, buf.end, withAddSp = false)
        // 3. renderRange: movw r0,#GL_ARRAY_BUFFER|GL_ELEMENT_ARRAY_BUFFER; ldr r1,[rX,#mBufferID]; blx glBindBuffer
        val rrSites = ArrayList<IntArray>()           // movw address, rX, address after the blx, blx target
        run {
            var a = rr.start
            while (a + 8 <= rr.end) {
                val h = u16(d, a)
                if (isMovwR0(h, u16(d, a + 2)) && movwImm(h, u16(d, a + 2)).let { it == 0x8892 || it == 0x8893 }) {
                    val l = u16(d, a + 4)
                    var rx = -1; var ln = 0
                    if ((l and 0xf807) == 0x6801 && ((l shr 6) and 0x1f) * 4 == bufOff) { rx = (l shr 3) and 7; ln = 2 }
                    else if ((l and 0xfff0) == 0xf8d0 && (u16(d, a + 6) and 0xf000) == 0x1000 && (u16(d, a + 6) and 0xfff) == bufOff) { rx = l and 0xf; ln = 4 }
                    if (rx >= 0 && rx != 0 && branchKind(d, a + 4 + ln) == 2) rrSites += intArrayOf(a, rx, a + 8 + ln, branchTarget(d, a + 4 + ln))
                }
                a += if (is32(h)) 4 else 2
            }
        }
        if (rrSites.size != 2 || rrSites.map { movwImm(u16(d, it[0]), u16(d, it[0] + 2)) }.toSet() != setOf(0x8892, 0x8893)) fail()
        val rrEpi = lastPopPc(d, rr)
        // 4. setupGL: `bl uploadToTexture; ldr..; ldr r5,[..,#mTextureID]; cbnz r5,T; <log + dumpDebug>; strb r5,[r5]` at T-2
        var crashAt = -1; var crashTo = 0
        var quietAt = -1; var quietTo = 0
        run {
            var a = setup.start
            var prevLoadTex = -1
            while (a + 4 <= setup.end) {
                val h = u16(d, a)
                if (branchKind(d, a) == 1 && branchTarget(d, a) == tex.start) {
                    var b = a + 4; var n = 0
                    while (b + 2 <= setup.end && n < 12) {
                        val c = u16(d, b)
                        if ((c and 0xfd00) == 0xb900) {                                 // cbnz rN, T
                            val t = b + 4 + ((((c shr 9) and 1) shl 6) or (((c shr 3) and 0x1f) shl 1))
                            if (t - 2 > b + 2 && t - 2 < setup.end && isNullStore(u16(d, t - 2)) && (u16(d, t - 2) and 7) == (c and 7)) {
                                crashAt = b + 2; crashTo = t
                            }
                            break
                        }
                        b += if (is32(c)) 4 else 2; n++
                    }
                } else if ((h and 0xfd00) == 0xb900 && prevLoadTex >= 0 && a - prevLoadTex <= 4) {     // cbnz r1,L after `ldr.w r1,[ip,#mTextureID]`
                    val t = a + 4 + ((((h shr 9) and 1) shl 6) or (((h shr 3) and 0x1f) shl 1))
                    var calls = 0; var skipsUpload = false; var x = a + 2
                    while (x < t) { val k = branchKind(d, x); if (k == 1 && branchTarget(d, x) == tex.start) skipsUpload = true; if (k != 0) calls++; x += if (is32(u16(d, x))) 4 else 2 }
                    if (t > a && t - a < 0x40 && calls == 1 && !skipsUpload && (h and 7) == R1) { quietAt = a; quietTo = t }
                }
                prevLoadTex = if ((h and 0xfff0) == 0xf8d0 && (u16(d, a + 2) and 0xf000) == 0x1000 && (u16(d, a + 2) and 0xfff) == texOff) a else prevLoadTex
                a += if (is32(h)) 4 else 2
            }
        }
        if (crashAt < 0) fail()

        // ---- the new code
        val cave = Cave(caveStart)
        cave.bytes(TAG.toByteArray(Charsets.ISO_8859_1))
        // uploadCheck: r0 = Allocation*, returns its mBufferID after uploading it if it had none
        val ensure = cave.pc
        cave.w32(0xf8d0, (R1 shl 12) or bufOff)                  // ldr.w r1,[r0,#mBufferID]
        val c1 = cave.cbnzHere(R1)
        cave.hw(0xb510)                                          // push {r4,lr}
        cave.hw(0x4604)                                          // mov r4,r0
        cave.bl(buf.start)                                       // Allocation::uploadToBufferObject()
        cave.w32(0xf8d0 or 4, (0 shl 12) or bufOff)              // ldr.w r0,[r4,#mBufferID]
        cave.hw(0xbd10)                                          // pop {r4,pc}
        cave.fixCbnz(c1)
        cave.hw(0x4608)                                          // mov r0,r1
        cave.hw(0x4770)                                          // bx lr
        while (cave.pc % 4 != 0) cave.hw(0xbf00)

        // uploadToTexture gate
        val gateTex = cave.pc
        cave.w32(0xf8d0 or thisReg, rscOff)                      // ldr.w r0,[this,#mRSC]
        cave.w32(0xf8d0, surfOff)                                // ldr.w r0,[r0,#mEGL.mSurface]
        val c2 = cave.cbnzHere(0)
        cave.bw(texEpi)                                          // no surface: return
        cave.fixCbnz(c2)
        cave.bytes(d.copyOfRange(texSite, texSite + 4))          // the instruction the site took
        cave.bw(texSite + 4)
        // uploadToBufferObject gate (entry)
        val gateBuf = cave.pc
        cave.bytes(d.copyOfRange(buf.start, buf.start + 4))      // push {..}; mov rN,r0
        cave.w32(0xf8d0 or bufThis, rscOff or (R1 shl 12))       // ldr.w r1,[this,#mRSC]
        cave.w32(0xf8d0 or R1, surfOff or (R1 shl 12))           // ldr.w r1,[r1,#mEGL.mSurface]
        val c3 = cave.cbnzHere(R1)
        cave.bw(bufEpi)
        cave.fixCbnz(c3)
        cave.hw(0x4600 or (bufThis shl 3) or 0)                  // mov r0,rN (this, as the entry left it)
        cave.bw(buf.start + 4)
        // renderRange bind trampolines
        val tramps = ArrayList<Int>()
        for (s in rrSites) {
            tramps += cave.pc
            cave.hw(0x4600 or (s[1] shl 3))                    // mov r0,rX
            cave.bl(ensure)                                    // r0 = mBufferID
            val c4 = cave.cbnzHere(0)
            cave.bw(rrEpi)                                     // still none: no draw
            cave.fixCbnz(c4)
            cave.hw(0x4601)                                    // mov r1,r0
            cave.bytes(d.copyOfRange(s[0], s[0] + 4))          // movw r0,#GL_(ELEMENT_)ARRAY_BUFFER
            cave.blx(s[3])                                     // glBindBuffer
            cave.bw(s[2])
            while (cave.pc % 4 != 0) cave.hw(0xbf00)
        }
        if (cave.pc > pageEnd) fail()

        // ---- commit
        val code = cave.toByteArray()
        System.arraycopy(code, 0, d, caveStart, code.size)
        put32(d, texSite, bwBytes(texSite, gateTex))
        put32(d, buf.start, bwBytes(buf.start, gateBuf))
        for ((i, s) in rrSites.withIndex()) put32(d, s[0], bwBytes(s[0], tramps[i]))
        // setupGL: skip the failure block (`b T`), and the "rsAssert failed" log
        putBranch(d, crashAt, crashTo)
        if (quietAt >= 0) putBranch(d, quietAt, quietTo)
        put32(d, rx + 16, pageEnd - segOff); put32(d, rx + 20, pageEnd - segOff)
        return PATCHED
    }

    // ---- dynamic symbol table: name -> [start, end) of the function (Thumb bit dropped)
    private fun dynsym(d: ByteArray): Map<String, Fn>? {
        val shoff = u32(d, 0x20); val shentsize = u16(d, 0x2e); val shnum = u16(d, 0x30)
        if (shoff <= 0 || shentsize < 40 || shnum <= 0 || shoff.toLong() + shnum.toLong() * shentsize > d.size) return null
        val out = HashMap<String, Fn>()
        for (s in 0 until shnum) {
            val sh = shoff + s * shentsize
            if (u32(d, sh + 4) != 11) continue
            val symOff = u32(d, sh + 16); val symSize = u32(d, sh + 20); val link = u32(d, sh + 24)
            if (link !in 0 until shnum || symOff < 0 || symSize < 0 || symOff.toLong() + symSize > d.size) return null
            val strSh = shoff + link * shentsize
            val strOff = u32(d, strSh + 16); val strSize = u32(d, strSh + 20)
            if (strOff < 0 || strSize < 0 || strOff.toLong() + strSize > d.size) return null
            var o = symOff
            while (o + 16 <= symOff + symSize) {
                val name = u32(d, o); val value = u32(d, o + 4); val size = u32(d, o + 8)
                if (name in 1 until strSize && value > 0 && (value and 1) == 1 && size > 0 && (value and 1.inv()).toLong() + size <= d.size)
                    out.putIfAbsent(cstr(d, strOff + name, strOff + strSize), Fn(value and 1.inv(), (value and 1.inv()) + size))
                o += 16
            }
        }
        return out
    }

    /** `add.w r1,rThis,#imm8; movs r0,#1`: the id member passed to glGen*; returns imm8, or -1. */
    private fun addOffset(d: ByteArray, f: Fn, thisReg: Int): Int {
        var a = f.start
        while (a + 6 <= f.end) {
            val h = u16(d, a)
            if (is32(h) && h == (0xf100 or thisReg) && (u16(d, a + 2) and 0xff00) == 0x0100 && ((u16(d, a + 2) shr 12) and 7) == 0 && u16(d, a + 4) == 0x2001)
                return u16(d, a + 2) and 0xff
            a += if (is32(h)) 4 else 2
        }
        return -1
    }

    /** The register that `mov rN,r0` copies `this` into in the first two instructions, or -1. */
    private fun movThis(d: ByteArray, at: Int): Int {
        val h = u16(d, at + 2)
        return if ((h and 0xff78) == 0x4600) (h and 7) or ((h shr 4) and 8) else -1
    }

    /** First epilogue after [from] and before [end]: `add sp,#imm; pop {..,pc}` or a bare `pop {..,pc}`. Returns its address. */
    private fun epilogue(d: ByteArray, from: Int, end: Int, withAddSp: Boolean): Int {
        var a = from
        while (a + 2 <= end) {
            val h = u16(d, a)
            if (withAddSp) { if ((h and 0xff80) == 0xb000 && (u16(d, a + 2) and 0xff00) == 0xbd00) return a }
            else if ((h and 0xff00) == 0xbd00) return a
            a += if (is32(h)) 4 else 2
        }
        fail()
    }

    /** The last `pop {..,pc}` (16- or 32-bit) of [f]: where renderRange returns. */
    private fun lastPopPc(d: ByteArray, f: Fn): Int {
        var a = f.start; var last = -1
        while (a + 2 <= f.end) {
            val h = u16(d, a)
            if ((h and 0xff00) == 0xbd00 || (h == 0xe8bd && a + 4 <= f.end && (u16(d, a + 2) and 0x8000) != 0)) last = a
            a += if (is32(h)) 4 else 2
        }
        if (last < 0) fail()
        return last
    }

    // ---- Thumb-2 pieces
    private fun is32(h: Int) = (h and 0xf800) >= 0xe800
    private fun isNullStore(h: Int) = (h and 0xffc0) == 0x7000 && ((h shr 3) and 7) == (h and 7)
    private fun isMovwR0(h1: Int, h2: Int) = (h1 and 0xfbf0) == 0xf240 && (h2 and 0x8f00) == 0x0000
    private fun movwImm(h1: Int, h2: Int) = ((h1 and 0xf) shl 12) or (((h1 shr 10) and 1) shl 11) or (((h2 shr 12) and 7) shl 8) or (h2 and 0xff)

    /** 0 none, 1 bl, 2 blx imm, 3 b.w, for the 32-bit instruction at [a]. */
    private fun branchKind(d: ByteArray, a: Int): Int {
        if (a + 4 > d.size) return 0
        val h1 = u16(d, a); val h2 = u16(d, a + 2)
        if ((h1 and 0xf800) != 0xf000) return 0
        return when (h2 and 0xd000) { 0xd000 -> 1; 0xc000 -> if ((h2 and 1) == 0) 2 else 0; 0x9000 -> 3; else -> 0 }
    }

    private fun branchTarget(d: ByteArray, a: Int): Int {
        val h1 = u16(d, a); val h2 = u16(d, a + 2)
        val s = (h1 shr 10) and 1
        val i1 = ((h2 shr 13) and 1 xor s) xor 1
        val i2 = ((h2 shr 11) and 1 xor s) xor 1
        var off = (s shl 24) or (i1 shl 23) or (i2 shl 22) or ((h1 and 0x3ff) shl 12) or ((h2 and 0x7ff) shl 1)
        if (s == 1) off = off or (-1 shl 25)
        val base = if ((h2 and 0xd000) == 0xc000) (a + 4) and 3.inv() else a + 4
        return base + off
    }

    /** Encoding T4 `b.w`, T1 `bl` or T2 `blx` from [at] to [target], as two halfwords. */
    private fun branchHw(at: Int, target: Int, kind: Int): Pair<Int, Int> {
        val base = if (kind == 2) (at + 4) and 3.inv() else at + 4
        val off = target - base
        if (off < -(1 shl 24) || off >= (1 shl 24) || (kind == 2 && (target and 3) != 0) || (kind != 2 && (target and 1) != 0)) fail()
        val s = (off shr 24) and 1
        val j1 = (((off shr 23) and 1) xor s) xor 1
        val j2 = (((off shr 22) and 1) xor s) xor 1
        val hi = (if (kind == 2) (off shr 12) and 0x3ff else (off shr 12) and 0x3ff)
        val lo = (off shr 1) and 0x7ff
        val h2 = when (kind) { 1 -> 0xd000; 2 -> 0xc000; else -> 0x9000 } or (j1 shl 13) or (j2 shl 11) or (if (kind == 2) lo and 0x7fe else lo)
        return (0xf000 or (s shl 10) or hi) to h2
    }

    private fun bwBytes(at: Int, target: Int): Int { val (a, b) = branchHw(at, target, 3); return a or (b shl 16) }
    private fun put32(d: ByteArray, o: Int, v: Int) { d[o] = v.toByte(); d[o + 1] = (v ushr 8).toByte(); d[o + 2] = (v ushr 16).toByte(); d[o + 3] = (v ushr 24).toByte() }

    /** `b` over the instruction at [at]: 16-bit when it is one (T2, +-2 KB), `b.w` otherwise. */
    private fun putBranch(d: ByteArray, at: Int, target: Int) {
        if (is32(u16(d, at))) put32(d, at, bwBytes(at, target))
        else {
            val off = target - (at + 4)
            if (off < -2048 || off > 2046 || (off and 1) != 0) fail()
            val v = 0xe000 or ((off shr 1) and 0x7ff)
            d[at] = v.toByte(); d[at + 1] = (v ushr 8).toByte()
        }
    }

    private class Cave(val base: Int) {
        private val b = java.io.ByteArrayOutputStream()
        val pc get() = base + b.size()
        fun hw(v: Int) { b.write(v and 0xff); b.write((v ushr 8) and 0xff) }
        fun w32(h1: Int, h2: Int) { hw(h1); hw(h2) }
        fun bytes(x: ByteArray) { b.write(x) }
        fun toByteArray(): ByteArray = b.toByteArray()
        fun bw(target: Int) { val (x, y) = branchHw(pc, target, 3); w32(x, y) }
        fun bl(target: Int) { val (x, y) = branchHw(pc, target, 1); w32(x, y) }
        fun blx(target: Int) { val (x, y) = branchHw(pc, target, 2); w32(x, y) }
        /** A forward `cbnz rn, <later>`: returns the offset of its halfword; [fixCbnz] points it at the current position. */
        fun cbnzHere(rn: Int): Int { val at = b.size(); hw(0xb900 or rn); return at }
        fun fixCbnz(at: Int) {
            val dist = b.size() - (at + 4)
            if (dist < 0 || dist > 126) fail()
            val cur = b.toByteArray()
            val v = (cur[at].toInt() and 0xff) or ((cur[at + 1].toInt() and 0xff) shl 8) or (((dist shr 6) and 1) shl 9) or (((dist shr 1) and 0x1f) shl 3)
            b.reset(); b.write(cur, 0, at); hw(v); b.write(cur, at + 2, cur.size - at - 2)
        }
    }

    private fun indexOf(d: ByteArray, n: ByteArray, from: Int, to: Int): Int {
        outer@ for (i in from..to - n.size) { for (j in n.indices) if (d[i + j] != n[j]) continue@outer; return i }
        return -1
    }

    private fun cstr(d: ByteArray, from: Int, limit: Int): String {
        var e = from
        while (e < limit && d[e] != 0.toByte()) e++
        return String(d, from, e - from, Charsets.ISO_8859_1)
    }

    private fun u16(d: ByteArray, o: Int) = (d[o].toInt() and 0xff) or ((d[o + 1].toInt() and 0xff) shl 8)
    private fun u32(d: ByteArray, o: Int) = u16(d, o) or (u16(d, o + 2) shl 16)
}
