package com.izzy2lost.x1box

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import com.izzy2lost.x1box.hakux.HakuxStateStore
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Auto-save on exit: leaving a game for the library saves where the player was, and the
 * next start of that game asks whether to continue from there or start fresh.
 *
 * hakuX keeps one per game: slot 0 of the game's states (HakuxStateStore), out of the
 * menu's ten. xemu's snapshots live inside the hard disk image, each one costing the
 * console's RAM, so it keeps one in all: the snapshot "android_auto", with the game it
 * belongs to written beside its frame.
 */
object AutoSave {
  private const val PREFS = "x1box_prefs"
  private const val KEY_ENABLED = "auto_save_on_exit"

  /** hakuX's auto slot. */
  const val HAKUX_SLOT = 0

  /** MainActivity's snapshot slot number for the auto snapshot (slots 1-10 are the menu's). */
  const val XEMU_SLOT = 100
  const val XEMU_SNAPSHOT = "android_auto"

  fun isEnabled(context: Context): Boolean =
    context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY_ENABLED, true)

  fun setEnabled(context: Context, on: Boolean) {
    context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean(KEY_ENABLED, on).apply()
  }

  /** A save the library can offer: when it was made and the frame on screen then. */
  class Found(val savedAt: Long, private val thumb: () -> Bitmap?) {
    fun thumbnail(): Bitmap? = runCatching { thumb() }.getOrNull()
  }

  // ---------------------------------------------------------------- hakuX

  fun hakux(context: Context, gameKey: String): Found? {
    val store = HakuxStateStore(context, gameKey)
    val state = store.state(HAKUX_SLOT).takeIf { it.isFile } ?: return null
    val thumb = store.thumb(HAKUX_SLOT)
    return Found(state.lastModified()) {
      thumb.takeIf { it.isFile }?.let { BitmapFactory.decodeFile(it.path) }
    }
  }

  // ---------------------------------------------------------------- xemu

  private fun xemuDir(context: Context) = File(context.filesDir, "x1box/snapshots")
  private fun xemuGameFile(context: Context) = File(xemuDir(context), "$XEMU_SNAPSHOT.game")

  /** After the auto snapshot saved: the disc it was made with ("uri:..." or "path:..."). */
  fun rememberXemuGame(context: Context, disc: String) {
    runCatching {
      xemuDir(context).mkdirs()
      xemuGameFile(context).writeText(disc)
    }
  }

  /** The auto snapshot no longer matches any game (a failed save may have changed the image). */
  fun forgetXemuGame(context: Context) {
    xemuGameFile(context).delete()
  }

  /** The disc key the library and MainActivity both use for the game in prefs. */
  fun xemuDiscKey(dvdUri: String?, dvdPath: String?): String? = when {
    !dvdPath.isNullOrBlank() -> "path:$dvdPath"
    !dvdUri.isNullOrBlank() -> "uri:$dvdUri"
    else -> null
  }

  fun xemu(context: Context, disc: String): Found? {
    val game = xemuGameFile(context)
    if (!game.isFile || runCatching { game.readText() }.getOrNull() != disc) return null
    val thm = File(xemuDir(context), "$XEMU_SNAPSHOT.thm")
    return Found(game.lastModified()) { decodeXemuThumbnail(thm) }
  }

  private const val THM_HEADER = 12

  /** A snapshot's .thm (xemu_snapshots_stub.c): "X1TH", u16 version, width, height, channels, then RGBA rows bottom-up. */
  fun decodeXemuThumbnail(file: File): Bitmap? {
    val bytes = runCatching { file.readBytes() }.getOrNull() ?: return null
    if (bytes.size < THM_HEADER) return null
    if (bytes[0] != 'X'.code.toByte() || bytes[1] != '1'.code.toByte() ||
      bytes[2] != 'T'.code.toByte() || bytes[3] != 'H'.code.toByte()) return null
    val header = ByteBuffer.wrap(bytes, 4, 8).order(ByteOrder.LITTLE_ENDIAN)
    val version = header.short.toInt() and 0xFFFF
    val width = header.short.toInt() and 0xFFFF
    val height = header.short.toInt() and 0xFFFF
    val channels = header.short.toInt() and 0xFFFF
    if (version != 1 || channels != 4 || width <= 0 || height <= 0) return null
    val pixelBytes = width.toLong() * height * channels
    if (pixelBytes > Int.MAX_VALUE || bytes.size < THM_HEADER + pixelBytes) return null
    val pixels = IntArray(width * height)
    var src = THM_HEADER
    for (y in 0 until height) {
      val dstRow = (height - 1 - y) * width
      for (x in 0 until width) {
        val r = bytes[src].toInt() and 0xFF
        val g = bytes[src + 1].toInt() and 0xFF
        val b = bytes[src + 2].toInt() and 0xFF
        pixels[dstRow + x] = (0xFF shl 24) or (r shl 16) or (g shl 8) or b
        src += 4
      }
    }
    return Bitmap.createBitmap(pixels, width, height, Bitmap.Config.ARGB_8888)
  }
}
