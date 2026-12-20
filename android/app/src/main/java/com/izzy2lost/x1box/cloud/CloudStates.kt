package com.izzy2lost.x1box.cloud

import android.content.Context
import android.util.Log
import com.izzy2lost.x1box.hakux.HakuxStateStore
import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import java.util.Locale

/**
 * hakuX savestates in the cloud, beside the game saves (CloudSaves' connection, its own
 * "x1box-states" folder). A state is a snapshot, not a history: each slot keeps its newest
 * version, from whichever device made it, and the older ones are deleted from the cloud.
 *
 * States are kept per game by its title ID, read from the state's own header, since each
 * device keeps its states in a folder named after its own path to the disc. The library
 * remembers which disc each title is (rememberGames), so a state can come down for a game
 * this device has never saved. The core still refuses a state made from another dump of
 * the disc (save.c identity_check).
 *
 * In the cloud, per title and slot:
 *  - `<tid>_s<slot>_<time>_<nonce>.hxs` and `.jpg`, then `.json` (written last: a version
 *    counts only once it is there), time being the state file's modification time;
 *  - `<tid>_b_<blob>`, the cache-drive copies the states share (blobs/, named by content).
 * A slot deleted on this device after it synced isn't brought back, nor deleted elsewhere.
 */
object CloudStates {
  private const val TAG = "x1box-cloud-states"
  private const val PREFS = "x1box_cloud"
  private const val KEY_AUTO = "states_auto"
  private const val SUBFOLDER = "x1box-states"
  private const val TITLE_FILE = "hakux/title_uris.tsv"
  private val VERSION = Regex("^([0-9a-f]{8})_s(\\d{1,2})_(\\d{1,16})_([0-9a-f]{8})\\.json$")
  private val BLOB = Regex("^([0-9a-f]{8})_b_([0-9A-Za-z._-]{1,80})$")

  private val lock = Any()

  /** [complete] false: try again later. [unknownGames]: states for games this library doesn't have. */
  data class Report(
    val uploaded: Int,
    val downloaded: Int,
    val complete: Boolean,
    val error: String? = null,
    val unknownGames: Int = 0,
  )

  private fun prefs(context: Context) = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

  /** Sync states on their own, after a game and with the library open (Wi-Fi only). */
  fun isAuto(context: Context) = prefs(context).getBoolean(KEY_AUTO, false)

  fun setAuto(context: Context, on: Boolean) {
    prefs(context).edit().putBoolean(KEY_AUTO, on).apply()
    if (on) CloudSaveJob.schedule(context)
  }

  // ---- which disc each title is ------------------------------------------------------------

  /** The library's games: title ID to disc URI, so a state can come down for any of them. */
  fun rememberGames(context: Context, games: List<Pair<Long, String>>) {
    val lines = games.filter { it.first != 0L }
      .distinctBy { it.first }
      .joinToString("\n") { String.format(Locale.ROOT, "%08x", it.first) + "\t" + it.second }
    runCatching {
      val f = File(context.filesDir, TITLE_FILE)
      f.parentFile?.mkdirs()
      if (!f.isFile || f.readText() != lines) f.writeText(lines)
    }
  }

  private fun knownGames(context: Context): Map<String, String> =
    runCatching {
      File(context.filesDir, TITLE_FILE).readLines().mapNotNull { line ->
        val tab = line.indexOf('\t')
        if (tab != 8) null else line.substring(0, 8) to line.substring(9)
      }.toMap()
    }.getOrDefault(emptyMap())

  // ---- the local states ---------------------------------------------------------------------

  private class LocalSlot(val dir: File, val slot: Int, val state: File) {
    val time: Long get() = state.lastModified()
  }

  /** The title ID in a state's header (HXS1, container, info length, then the title ID). */
  internal fun titleOf(state: File): String? = runCatching {
    RandomAccessFile(state, "r").use { f ->
      val head = ByteArray(16)
      f.readFully(head)
      if (head[0] != 'H'.code.toByte() || head[1] != 'X'.code.toByte() ||
        head[2] != 'S'.code.toByte() || head[3] != '1'.code.toByte()
      ) return@use null
      val id = (head[12].toLong() and 0xFF) or ((head[13].toLong() and 0xFF) shl 8) or
        ((head[14].toLong() and 0xFF) shl 16) or ((head[15].toLong() and 0xFF) shl 24)
      String.format(Locale.ROOT, "%08x", id)
    }
  }.getOrNull()

  /** title -> slot -> the newest local copy (two discs of one game can each have a slot). */
  private fun localSlots(context: Context): Map<String, Map<Int, LocalSlot>> {
    val out = HashMap<String, HashMap<Int, LocalSlot>>()
    for (dir in HakuxStateStore.gameDirs(context)) {
      for (slot in 0..HakuxStateStore.SLOTS) {   // 0: the auto-save on exit (AutoSave)
        val f = File(dir, "slot$slot.hxs").takeIf { it.isFile } ?: continue
        val tid = titleOf(f) ?: continue
        val slots = out.getOrPut(tid) { HashMap() }
        val have = slots[slot]
        if (have == null || f.lastModified() > have.time) slots[slot] = LocalSlot(dir, slot, f)
      }
    }
    return out
  }

  // ---- the cloud's -------------------------------------------------------------------------

  private class Version(val title: String, val slot: Int, val time: Long, val base: String)

  private fun syncedKey(context: Context, tid: String, slot: Int) =
    "states_synced_${CloudSaves.connectionKey(context)}_${tid}_$slot"

  /**
   * Both ways: [upload] sends this device's newer slots, [download] brings the cloud's newer
   * ones down. The background job and the save manager's Sync do both.
   */
  fun sync(context: Context, upload: Boolean = true, download: Boolean = true, keepGoing: () -> Boolean = { true }): Report =
    synchronized(lock) {
      val folder = try {
        CloudSaves.folder(context, SUBFOLDER)
      } catch (e: Exception) {
        return Report(0, 0, false, e.message)
      } ?: return Report(0, 0, false, "not connected")
      /* a game running may be writing a state, or about to load one */
      if (CloudSaves.emulatorRunning(context)) return Report(0, 0, false, "a game is running")
      try {
        val names = folder.names()
        val versions = names.mapNotNull { n ->
          VERSION.matchEntire(n)?.let { m ->
            Version(m.groupValues[1], m.groupValues[2].toInt(), m.groupValues[3].toLong(), n.removeSuffix(".json"))
          }
        }
        val cloudBlobs = names.mapNotNull { n -> BLOB.matchEntire(n)?.let { it.groupValues[1] to it.groupValues[2] } }
          .groupBy({ it.first }, { it.second }).mapValues { it.value.toSet() }
        val newest = versions.groupBy { it.title to it.slot }.mapValues { (_, v) -> v.maxBy { it.time } }
        val local = localSlots(context)
        val games = knownGames(context)
        val p = prefs(context)
        var up = 0
        var down = 0
        val unknown = HashSet<String>()

        val keys = (local.flatMap { (t, s) -> s.keys.map { t to it } } + newest.keys).toSet()
        for ((tid, slot) in keys.sortedWith(compareBy({ it.first }, { it.second }))) {
          if (!keepGoing()) return Report(up, down, false)
          val mine = local[tid]?.get(slot)
          val theirs = newest[tid to slot]
          val synced = p.getLong(syncedKey(context, tid, slot), -1L)
          if (upload && mine != null && mine.time > (theirs?.time ?: -1L)) {
            push(folder, context, names, cloudBlobs[tid].orEmpty(), tid, mine)
            /* the slot's older versions go: one state per slot in the cloud */
            for (old in versions) {
              if (old.title == tid && old.slot == slot) removeVersion(folder, old.base)
            }
            p.edit().putLong(syncedKey(context, tid, slot), mine.time).apply()
            up++
          } else if (download && theirs != null && theirs.time > (mine?.time ?: -1L)) {
            if (mine == null && synced == theirs.time) continue          /* deleted here since */
            val dir = mine?.dir ?: local[tid]?.values?.firstOrNull()?.dir
              ?: games[tid]?.let { HakuxStateStore.dirOf(context, it) }
            if (dir == null) {
              unknown += tid                      /* no disc for it here: not a reason to retry */
              continue
            }
            pull(folder, context, dir, games[tid], cloudBlobs[tid].orEmpty(), tid, slot, theirs)
            p.edit().putLong(syncedKey(context, tid, slot), theirs.time).apply()
            down++
          }
        }
        return Report(up, down, true, unknownGames = unknown.size)
      } catch (e: Exception) {
        Log.w(TAG, "state sync failed", e)
        return Report(0, 0, false, e.message ?: e.javaClass.simpleName)
      }
    }

  private fun push(folder: CloudFolder, context: Context, names: Set<String>, cloudBlobs: Set<String>, tid: String, s: LocalSlot) {
    File(s.dir, "blobs").listFiles()?.filter { it.isFile && it.name != "index" && !it.name.endsWith(".tmp") }?.forEach { b ->
      if (b.name !in cloudBlobs && BLOB.matches("${tid}_b_${b.name}")) folder.upload("${tid}_b_${b.name}", b)
    }
    val nonce = String.format(Locale.ROOT, "%08x", (Math.random() * 0xFFFFFFFFL).toLong())
    val base = "${tid}_s${s.slot}_${s.time}_$nonce"
    /* a copy: the core may write the slot again while it uploads */
    val copy = File(context.cacheDir, "state-upload.hxs")
    try {
      s.state.copyTo(copy, overwrite = true)
      File(s.dir, "slot${s.slot}.jpg").takeIf { it.isFile }?.let { folder.upload("$base.jpg", it) }
      folder.upload("$base.hxs", copy)
    } finally {
      copy.delete()
    }
    val name = runCatching { File(s.dir, "game.txt").readLines().getOrNull(1) }.getOrNull().orEmpty()
    folder.uploadBytes(
      "$base.json",
      JSONObject().put("game", name).put("device", CloudSaves.deviceName()).put("time", s.time)
        .toString().toByteArray(),
    )
  }

  private fun pull(
    folder: CloudFolder,
    context: Context,
    dir: File,
    uri: String?,
    cloudBlobs: Set<String>,
    tid: String,
    slot: Int,
    v: Version,
  ) {
    dir.mkdirs()
    if (!File(dir, "game.txt").isFile && uri != null) {
      val name = runCatching { JSONObject(String(folder.readSmall("${v.base}.json", 4096))).optString("game") }
        .getOrNull().orEmpty().ifEmpty { uri.substringAfterLast("%2F").substringBeforeLast('.') }
      runCatching { File(dir, "game.txt").writeText("$uri\n$name\n") }
    }
    val blobs = File(dir, "blobs")
    for (b in cloudBlobs) {
      val target = File(blobs, b)
      if (target.isFile) continue
      blobs.mkdirs()
      val tmp = File(blobs, "$b.tmp")
      folder.download("${tid}_b_$b", tmp)
      if (!tmp.renameTo(target)) throw IOException("Can't keep $b")
    }
    val state = File(dir, "slot$slot.hxs")
    val tmp = File(dir, "slot$slot.hxs.tmp")
    folder.download("${v.base}.hxs", tmp)
    if (titleOf(tmp) != tid) {
      tmp.delete()
      throw IOException("The cloud's slot $slot of $tid isn't a state of that game")
    }
    if (!tmp.renameTo(state)) throw IOException("Can't keep slot $slot")
    state.setLastModified(v.time)
    val thumb = File(dir, "slot$slot.jpg")
    runCatching { folder.download("${v.base}.jpg", thumb) }.onFailure { thumb.delete() }
  }

  private fun removeVersion(folder: CloudFolder, base: String) {
    /* the marker first: a version half removed no longer counts */
    for (ext in listOf(".json", ".hxs", ".jpg")) runCatching { folder.delete(base + ext) }
  }
}
