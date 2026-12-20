package com.izzy2lost.x1box

import android.os.ParcelFileDescriptor

fun interface ChdProgressCallback {
  fun onProgress(done: Long, total: Long)
}

/**
 * The CHD writer (CHDBOY's encoder, in libx1chd): a disc image to a CHD as
 * chdman createdvd writes one, zstd with 128 KiB hunks, which both cores
 * read. It works on the two descriptors directly, so nothing is staged.
 */
object ChdWriterNative {
  private val loaded: Boolean = runCatching { System.loadLibrary("x1chd") }.isSuccess

  fun isAvailable(): Boolean = loaded

  private external fun nativeConvert(srcFd: Int, dstFd: Int, name: String, progress: ChdProgressCallback?): String?
  private external fun nativeCancel()

  /**
   * Writes [source] as a CHD into [destination] (opened "rw"). Blocks for
   * minutes: never on the main thread. Takes both descriptors over.
   *
   * Returns null on success, [CANCELLED] if [cancel] stopped it, else why it
   * failed; either way the caller deletes the partial output.
   */
  fun convert(
    source: ParcelFileDescriptor,
    destination: ParcelFileDescriptor,
    name: String,
    progress: ChdProgressCallback?,
  ): String? {
    if (!loaded) {
      source.close()
      destination.close()
      return "The CHD writer is unavailable in this build"
    }
    return nativeConvert(source.detachFd(), destination.detachFd(), name, progress)
  }

  fun cancel() {
    if (loaded) {
      nativeCancel()
    }
  }

  const val CANCELLED = "cancelled"
}
