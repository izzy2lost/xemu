package com.izzy2lost.x1box

import android.os.ParcelFileDescriptor
import java.io.Closeable

/**
 * A CCI, CSO or ZSO disc image, or a split image (name.1.iso, name.2.iso ...), read as
 * the plain image it holds (libx1chd: x1box_disc.c). Both cores read these themselves;
 * this is for the library's reads (XbeMetadataReader).
 */
class DiscImageNative private constructor(private var handle: Long) : Closeable {
  /** The size of the image it holds, in bytes. */
  val size: Long get() = nativeSize(handle)

  /** length bytes of the image at offset; null past its end or on a damaged block. */
  fun read(offset: Long, length: Int): ByteArray? {
    if (offset < 0 || length < 0 || offset + length > size) return null
    val bytes = ByteArray(length)
    return if (nativeRead(handle, offset, bytes)) bytes else null
  }

  override fun close() {
    if (handle != 0L) {
      nativeClose(handle)
      handle = 0L
    }
  }

  companion object {
    private val MAGICS = listOf("CCIM", "CISO", "ZISO").map { it.toByteArray(Charsets.US_ASCII) }

    private val isLibraryLoaded: Boolean = try {
      System.loadLibrary("x1chd")
      true
    } catch (_: UnsatisfiedLinkError) {
      false
    }

    /** True when head (a file's first bytes) is a CCI's, CSO's or ZSO's. */
    fun isCompressed(head: ByteArray): Boolean =
      MAGICS.any { magic -> head.size >= magic.size && magic.indices.all { head[it] == magic[it] } }

    /** Opens the image made of these parts, in order (dups: the descriptors stay the caller's). */
    fun open(parts: List<ParcelFileDescriptor>): DiscImageNative? {
      if (!isLibraryLoaded || parts.isEmpty()) return null
      val fds = IntArray(parts.size)
      for ((i, part) in parts.withIndex()) {
        val fd = runCatching { part.dup().detachFd() }.getOrNull()
        if (fd == null) {
          for (j in 0 until i) runCatching { ParcelFileDescriptor.adoptFd(fds[j]).close() }
          return null
        }
        fds[i] = fd
      }
      val handle = nativeOpen(fds)
      return if (handle != 0L) DiscImageNative(handle) else null
    }

    @JvmStatic private external fun nativeOpen(fds: IntArray): Long
    @JvmStatic private external fun nativeSize(handle: Long): Long
    @JvmStatic private external fun nativeRead(handle: Long, offset: Long, out: ByteArray): Boolean
    @JvmStatic private external fun nativeClose(handle: Long)
  }
}
